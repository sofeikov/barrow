/* The join: the rows of the dimension table by their key, and the pairs that rows of facts form
 * with them. */
#include "exec.h"

#define UNSEEN (NONE - 1)       /* in x_worker.join_map: an entry that was not looked up yet */

/* ---- reading the dimension table ----
 *
 * Two passes over its row groups, on all threads. The first finds the rows that can matter and
 * their join keys. The second reads the group keys of these rows only.
 *
 * Before that, when the facts have predicates and the dimension table is large, the filter of the
 * facts runs. If it leaves few rows, then the rows of the dimension table that match none of them
 * are not kept. */

/* A dimension table from so many rows on is worth it to look at the facts first, and to leave out
 * its rows when it has so many times more of them than there are facts. */
#define LARGE_DIM 16384
#define MANY_TIMES 4

/* Below one row in so many, rows are read one by one. */
#define FEW_ROWS 8

/* What the first pass found in a row group. */
typedef struct {
    brw_arena arena;
    uint32_t n, at;             /* rows, and those in the row groups before */
    uint32_t *row;              /* numbers in the row group, rising */
    uint64_t *num;              /* join keys as the fact column has them, one of the two */
    brw_sv *str;
} piece;

typedef struct {
    x_query *x;
    const brw_col *fact, *dim;
    int64_t min, max;           /* of the join keys of the facts, when `bounded` */
    bool bounded;
    uint64_t *seen, mask;       /* a bit for each hash of a join key that facts have; NULL: not known */
    piece *piece;
    brw_fwork *work;            /* one for each worker */
} loader;

/* Open a chunk, and count its bytes at the first use of its column. `use` is a place in x->dim_use, which may name a
 * column twice. The filter decides which place comes first. */
static const brw_chunk *dim_chunk(x_query *x, uint32_t rg, int use)
{
    uint8_t *used = x->dim_used + (size_t)rg * (size_t)x->ndim_uses;
    const brw_chunk *c = brw_file_chunk(x->q->dim, rg, x->dim_use[use]);
    for (int u = 0; u < x->ndim_uses; u++) if (x->dim_use[u] == x->dim_use[use] && used[u]) return c;
    used[use] = 1;
    return c;
}

typedef struct { x_query *x; uint32_t rg; } dim_rows;

static int test_rows(void *ctx, int test, const uint64_t *sel, uint64_t *out)
{
    const dim_rows *d = ctx;
    const brw_file *f = d->x->q->dim;
    const brw_chunk *c = dim_chunk(d->x, d->rg, test);
    if (!c) return -1;
    brw_chunk_mask(c, &d->x->dim_filter.test[test], 0, brw_blocks(brw_rg_rows(f, d->rg)), sel, out);
    int bad = brw_chunk_check(f, d->rg, d->x->dim_use[test], c);
    brw_chunk_done(c);
    return bad;
}

/* The rows that satisfy the predicates: 0, or -1 on error. */
static int passing(const loader *l, uint32_t rg, int worker, uint64_t *mask)
{
    x_query *x = l->x;
    const brw_query *q = x->q;
    brw_file *f = q->dim;
    bool zones = !(q->flags & BRW_Q_NO_ZONEMAP);
    size_t count = brw_rg_rows(f, rg);
    uint32_t left;
    memset(mask, 0, brw_blocks(count) * BRW_BLOCK / 8);
    const brw_zone *z = brw_file_zone(f, rg, (uint32_t)q->dim_col);
    if (z->nulls == count) return 0;
    if (zones && l->bounded && (z->flags & BRW_ZONE_VALID) && l->fact->xform == l->dim->xform
        && ((int64_t)z->max < l->min || (int64_t)z->min > l->max)) return 0;
    if (brw_filter_rows(&x->dim_filter, &l->work[worker], rg, zones, test_rows, &(dim_rows){ x, rg }, NULL, mask, &left)) return -1;
    if (left == count) brw_set_bits(mask, 0, count);
    return 0;
}

static uint32_t list_bits(const uint64_t *mask, size_t words, uint32_t *out)
{
    uint32_t n = 0;
    for (size_t i = 0; i < words; i++) for (uint64_t w = mask[i]; w; w &= w - 1) out[n++] = (uint32_t)(i * 64) + (uint32_t)__builtin_ctzll(w);
    return n;
}

/* Values of the n rows listed, of which `count` are in the row group. `num` or `str` has room for whole blocks. */
static void read_rows(const brw_node *nd, const uint32_t *row, uint32_t n, uint32_t count, uint64_t *num, brw_sv *str, brw_heap *heap)
{
    bool few = n < count / FEW_ROWS;
    if (few && str) brw_str_ahead_of(nd, row, n);
    if (few && str) brw_str_gather(nd, row, n, str, heap);
    if (few && num) brw_num_gather(nd, row, n, num);
    if (few) return;
    if (str) brw_str_ahead(nd, 0, brw_blocks(count), NULL);
    if (str) brw_str_decode(nd, 0, brw_blocks(count), str, heap);
    if (num) brw_num_decode(nd, 0, brw_blocks(count), num);
    if (n == count) return;
    for (uint32_t i = 0; str && i < n; i++) str[i] = str[row[i]];
    for (uint32_t i = 0; num && i < n; i++) num[i] = num[row[i]];
}

static inline bool seen(const loader *l, uint64_t hash) { return l->seen[(hash & l->mask) / 64] >> (hash % 64) & 1; }

/* Drop the keys that no fact has. */
static uint32_t useful_strs(const loader *l, brw_sv *key, uint32_t *row, uint32_t n)
{
    if (!l->seen) return n;
    uint32_t m = 0;
    for (uint32_t i = 0; i < n; i++) {
        bool keep = seen(l, brw_sv_hash(&key[i]));
        key[m] = key[i];
        row[m] = row[i];
        m += keep;
    }
    return m;
}

/* Bring uint64 keys to the form that the fact column has, and drop those that no fact has. */
static uint32_t useful_keys(const loader *l, uint64_t *key, uint32_t *row, uint32_t n)
{
    bool from_u64 = l->dim->xform == BRW_XF_U64, convert = from_u64 != (l->fact->xform == BRW_XF_U64);
    if (!convert && !l->bounded) return n;
    uint32_t m = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t k = key[i];
        bool fits = !convert || (from_u64 ? k >> 63 : !(k >> 63));      /* below 2^63 either way */
        if (convert) k ^= UINT64_C(1) << 63;
        key[m] = k;
        row[m] = row[i];
        m += fits & ((!l->bounded) | (((int64_t)k >= l->min) & ((int64_t)k <= l->max)));
    }
    if (!l->seen) return m;
    n = m;
    m = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t k = key[i];
        key[m] = k;
        row[m] = row[i];
        m += seen(l, brw_mix(k));
    }
    return m;
}

/* The last use of a chunk of the dimension table: check it, and copy strings that would go with it. */
static int dim_done(x_query *x, uint32_t rg, int use, const brw_chunk *c, brw_sv *str, uint32_t n)
{
    int bad = brw_chunk_check(x->q->dim, rg, x->dim_use[use], c);
    if (!bad && !c->kept && str) bad = brw_views_keep(str, n, &x->dim.heap[rg]);
    brw_chunk_done(c);
    return bad;
}

static int find_rows(const loader *l, uint32_t rg, int worker)
{
    x_query *x = l->x;
    piece *p = &l->piece[rg];
    size_t count = brw_rg_rows(x->q->dim, rg), full = brw_blocks(count) * BRW_BLOCK;
    uint64_t *mask = brw_alloc_raw(&p->arena, full / 8);
    if (!mask || passing(l, rg, worker, mask)) return -1;
    size_t n = bm_count(mask, count);
    if (n == 0) return 0;
    int use = x->dim_filter.ntests;
    const brw_chunk *c = dim_chunk(x, rg, use);
    if (!c) return -1;
    if (!c->root) return dim_done(x, rg, use, c, NULL, 0);
    if (c->valid) {
        bm_binop(mask, c->valid, mask, count, BM_OP_AND);
        n = bm_count(mask, count);
    }
    bool str = c->root->cls == BRW_CLS_STR;
    p->row = brw_alloc_raw(&p->arena, brw_max(n, 1) * sizeof *p->row);
    if (str) p->str = brw_alloc_raw(&p->arena, full * sizeof *p->str);
    else p->num = brw_alloc_raw(&p->arena, full * 8);
    if (!p->row || (!p->str && !p->num)) { brw_chunk_done(c); return -1; }
    list_bits(mask, full / 64, p->row);
    read_rows(c->root, p->row, (uint32_t)n, (uint32_t)count, p->num, p->str, &x->dim.heap[rg]);
    p->n = str ? useful_strs(l, p->str, p->row, (uint32_t)n) : useful_keys(l, p->num, p->row, (uint32_t)n);
    return dim_done(x, rg, use, c, p->str, p->n);
}

static void find_task(void *ctx, size_t rg, int worker)
{
    const loader *l = ctx;
    if (atomic_load_explicit(&l->x->failed, memory_order_relaxed)) return;
    if (find_rows(l, (uint32_t)rg, worker)) brw_x_fail(l->x);
}

/* The group keys of the rows of a row group. */
static int read_keys(const loader *l, uint32_t rg)
{
    x_query *x = l->x;
    x_dim *d = &x->dim;
    piece *p = &l->piece[rg];
    uint32_t count = brw_rg_rows(x->q->dim, rg);
    size_t full = brw_blocks(count) * BRW_BLOCK;
    uint64_t *num = NULL;
    brw_sv *str = NULL;
    for (int k = 0; k < x->nkeys && p->n > 0; k++) {
        if (!x->q->keys[k].dim) continue;
        int use = x->dim_filter.ntests + 1 + k;
        const brw_chunk *c = dim_chunk(x, rg, use);
        if (!c) return -1;
        if (d->null[k]) for (uint32_t i = 0; i < p->n; i++) d->null[k][p->at + i] = !c->root || (c->valid && !(c->valid[p->row[i] / 64] >> (p->row[i] % 64) & 1));
        bool text = d->str[k] != NULL, any = c->root != NULL;
        if (any && text && !str) str = brw_alloc_raw(&p->arena, full * sizeof *str);
        if (any && !text && !num) num = brw_alloc_raw(&p->arena, full * 8);
        bool ready = any && (text ? str != NULL : num != NULL);
        if (ready) read_rows(c->root, p->row, p->n, count, text ? NULL : num, text ? str : NULL, &d->heap[rg]);
        if (dim_done(x, rg, use, c, ready && text ? str : NULL, p->n) || ready != any) return -1;
        if (ready && text) memcpy(d->str[k] + p->at, str, p->n * sizeof *str);
        if (ready && !text) memcpy(d->num[k] + p->at, num, p->n * 8);
    }
    return 0;
}

static void read_task(void *ctx, size_t rg, int worker)
{
    const loader *l = ctx;
    if (atomic_load_explicit(&l->x->failed, memory_order_relaxed)) return;
    if (read_keys(l, (uint32_t)rg)) brw_x_fail(l->x);
}

/* Room for the group keys of all rows. */
static int alloc_keys(x_query *x, const piece *piece)
{
    x_dim *d = &x->dim;
    for (int k = 0; k < x->nkeys; k++) {
        if (!x->q->keys[k].dim) continue;
        uint32_t col = (uint32_t)x->q->keys[k].col;
        bool nulls = false;
        for (uint32_t rg = 0; rg < d->nheaps; rg++) nulls |= piece[rg].n > 0 && brw_file_zone(x->q->dim, rg, col)->nulls > 0;
        if (nulls && !(d->null[k] = brw_alloc(&x->arena, d->n))) return -1;
        if (brw_file_col(x->q->dim, col)->cls == BRW_CLS_STR) d->str[k] = brw_alloc(&x->arena, d->n * sizeof **d->str);
        else d->num[k] = brw_alloc(&x->arena, d->n * 8);
        if (!d->str[k] && !d->num[k]) return -1;
    }
    return 0;
}

/* ---- numbers for the keys ---- */

/* At most half full. A small table gets more room, because most facts may have no match, and then
 * the first look should find a free place. */
static uint64_t table_size(size_t n)
{
    uint64_t size = 16;
    while (size < 2 * n || (size < 16 * n && size < 1 << 18)) size *= 2;
    return size;
}

static uint32_t *new_ids(x_query *x, size_t n)
{
    uint32_t *id = brw_alloc_raw(&x->arena, n * sizeof *id);
    if (id) memset(id, 0xff, n * sizeof *id);
    return id;
}

/* Where key k is in the table, or the free place where it belongs. */
static inline uint64_t int_slot(const x_dim *d, uint64_t k)
{
    uint64_t at = brw_mix(k) & d->ints.mask;
    while (d->ints.id[at] != NONE && d->ints.key[at] != k) at = (at + 1) & d->ints.mask;
    return at;
}

static uint32_t find_int(const x_dim *d, int64_t k)
{
    if (k < d->min || k > d->max) return NONE;
    if (d->direct) return d->direct[(uint64_t)k - (uint64_t)d->min];
    return d->ints.id[int_slot(d, (uint64_t)k)];
}

/* The numbers of up to VEC strings. New ones get the next number when `nkeys` is given, and NONE
 * otherwise. What the last loop needs is seldom in the cache, so the loops before it ask for it. */
static void find_strs(const x_dim *d, const brw_sv *k, size_t n, uint32_t *id, uint32_t *nkeys)
{
    uint64_t h[VEC], *table = d->strs.table, mask = d->strs.mask;
    brw_sv *key = d->strs.key;
    for (size_t i = 0; i < n; i++) brw_x_prefetch(&k[i]);
    for (size_t i = 0; i < n; i++) { h[i] = brw_x_hash(&k[i]); __builtin_prefetch(&table[h[i] & mask]); }
    for (size_t i = 0; i < n; i++) {
        uint64_t e = table[h[i] & mask];
        id[i] = e && e >> 32 == h[i] >> 32 ? (uint32_t)e - 1 : NONE;
        if (id[i] != NONE) __builtin_prefetch(&key[id[i]]);
    }
    for (size_t i = 0; i < n; i++) if (id[i] != NONE) brw_x_prefetch(&key[id[i]]);
    for (size_t i = 0; i < n; i++) {
        uint64_t at = h[i] & mask, e;
        while ((e = table[at]) && (e >> 32 != h[i] >> 32 || !brw_sv_eq(&key[(uint32_t)e - 1], &k[i]))) at = (at + 1) & mask;
        id[i] = e ? (uint32_t)e - 1 : NONE;
        if (e || !nkeys) continue;
        id[i] = (*nkeys)++;
        table[at] = brw_x_entry(h[i], id[i]);
        key[id[i]] = k[i];
    }
}

/* Give each distinct key the next number, and set id[row]. */
static int number_ints(x_query *x, const uint64_t *key, uint32_t *id, uint32_t *nkeys)
{
    x_dim *d = &x->dim;
    d->min = INT64_MAX;
    d->max = INT64_MIN;
    for (uint32_t i = 0; i < d->n; i++) {
        int64_t k = (int64_t)key[i];
        d->min = k < d->min ? k : d->min;
        d->max = k > d->max ? k : d->max;
    }
    uint64_t span = d->n ? (uint64_t)d->max - (uint64_t)d->min : 0;
    if (span < 65536 || span / 8 < d->n) {
        if (!(d->direct = new_ids(x, span + 1))) return -1;
    } else {
        uint64_t size = table_size(d->n);
        d->ints.mask = size - 1;
        d->ints.key = brw_alloc_raw(&x->arena, size * 8);
        d->ints.id = new_ids(x, size);
        if (!d->ints.key || !d->ints.id) return -1;
    }
    for (uint32_t i = 0; i < d->n; i++) {
        uint32_t *slot;
        if (d->direct) slot = &d->direct[key[i] - (uint64_t)d->min];
        else {
            uint64_t at = int_slot(d, key[i]);
            d->ints.key[at] = key[i];
            slot = &d->ints.id[at];
        }
        if (*slot == NONE) *slot = (*nkeys)++;
        id[i] = *slot;
    }
    return 0;
}

static int number_strs(x_query *x, const brw_sv *key, uint32_t *id, uint32_t *nkeys)
{
    x_dim *d = &x->dim;
    uint64_t size = table_size(d->n);
    d->strs.mask = size - 1;
    d->strs.key = brw_alloc_raw(&x->arena, d->n * sizeof *d->strs.key);
    d->strs.table = brw_alloc(&x->arena, size * 8);
    if (!d->strs.key || !d->strs.table) return -1;
    for (size_t i = 0; i < d->n; i += VEC) find_strs(d, key + i, brw_min(d->n - i, VEC), id + i, nkeys);
    return 0;
}

/* The rows of each key, when some key has several. */
static int list_rows(x_query *x, const uint32_t *id, uint32_t nkeys)
{
    x_dim *d = &x->dim;
    d->most = d->n > 0;
    d->unique = nkeys == d->n;
    if (d->unique) return 0;            /* keys were numbered in the order of their rows */
    d->start = brw_alloc(&x->arena, ((size_t)nkeys + 1) * sizeof *d->start);
    d->list = brw_alloc_raw(&x->arena, d->n * sizeof *d->list);
    if (!d->start || !d->list) return -1;
    for (uint32_t i = 0; i < d->n; i++) d->most = (uint32_t)brw_max(d->most, ++d->start[id[i]]);
    for (uint32_t k = 0, at = 0; k <= nkeys; k++) { at += d->start[k]; d->start[k] = at; }     /* ends */
    for (uint32_t i = d->n; i-- > 0;) d->list[--d->start[id[i]]] = i;
    return 0;
}

/* Whether two join columns hold the same kind of values. */
static bool same_kind(const brw_col *a, const brw_col *b)
{
    if (a->cls != b->cls || a->cls == BRW_CLS_F64 || a->xform == BRW_XF_F32 || b->xform == BRW_XF_F32) return false;
    if (a->is_null || b->is_null || a->scale != b->scale) return false;         /* an integer has the scale 0 */
    if (a->cls == BRW_CLS_STR) return true;
    bool ta = a->format[0] == 't', tb = b->format[0] == 't';
    if (!ta && !tb) return a->is_bool == b->is_bool;
    /* Of timestamps, such as "tsu:UTC", both have a time zone or none has. Which one does not matter. */
    return strncmp(a->format, b->format, 3) == 0 && (a->format[3] == 0 || (a->format[4] == 0) == (b->format[4] == 0));
}

/* ---- the facts first ---- */

typedef struct {
    loader *l;
    x_worker **worker;
    x_pre *pre;
    uint64_t **seen;            /* of each worker, as in loader */
    int64_t *min, *max;         /* of the join keys in each row group */
} scouts;

/* The filter needs no more of a worker than brw_x_scan_init makes. */
static int scout(scouts *s, size_t task, int worker)
{
    x_query *x = s->l->x;
    x_worker *w = s->worker[worker];
    if (!w) {
        if (!(w = s->worker[worker] = calloc(1, sizeof *w))) return brw_fail("out of memory");
        w->x = x;
        if (brw_x_scan_init(w)) return -1;
    }
    w->rg = x->rgs[task];
    int bad = brw_x_filter(w) || brw_x_check(w) ? -1 : 0;
    x_pre *p = &s->pre[task];       /* x->pre is set when all are known: brw_x_filter looks at it */
    p->left = w->left;
    p->all = w->all;
    for (int c = 0; c < x->ncols; c++) {
        p->used[c] = w->chunk[c] != NULL;
        p->chunk[c] = w->chunk[c] && w->chunk[c]->kept ? w->chunk[c] : NULL;
    }
    brw_x_done(w);
    if (!bad && !w->all) memcpy(p->mask, w->mask, (size_t)w->blocks * BRW_BLOCK / 8);
    return bad;
}

static void free_scout(x_worker *w)
{
    brw_heap_free(&w->heap);
    brw_arena_free(&w->arena);
    free(w);
}

static void scout_task(void *ctx, size_t task, int worker)
{
    scouts *s = ctx;
    if (atomic_load_explicit(&s->l->x->failed, memory_order_relaxed)) return;
    if (scout(s, task, worker)) brw_x_fail(s->l->x);
}

/* Set the bits of the join keys that the rows left in a row group have. Every worker has bits of
 * its own: when they shared them, the threads mostly waited for each other's cache lines. */
static int mark(scouts *s, size_t task, int worker)
{
    loader *l = s->l;
    x_query *x = l->x;
    x_pre *p = &x->pre[task];
    s->min[task] = INT64_MAX;
    s->max[task] = INT64_MIN;
    if (p->left == 0) return 0;
    uint32_t rg = x->rgs[task], count = brw_rg_rows(x->f, rg), n = p->left, col = x->col[x->join_col].col;
    const brw_chunk *c = brw_file_chunk(x->f, rg, col);
    if (!c) return -1;
    p->used[x->join_col] = true;
    if (c->kept) p->chunk[x->join_col] = c;
    if (!c->root) { brw_chunk_done(c); return 0; }
    size_t full = brw_blocks(count) * BRW_BLOCK;
    brw_arena a = { 0 };
    brw_heap heap = { .cur = NULL };
    bool text = c->root->cls == BRW_CLS_STR;
    if (!s->seen[worker] && !(s->seen[worker] = calloc(l->mask / 64 + 1, 8))) { brw_chunk_done(c); return brw_fail("out of memory"); }
    uint64_t *seen = s->seen[worker];
    uint32_t *row = brw_alloc_raw(&a, n * sizeof *row);
    void *key = brw_alloc_raw(&a, full * (text ? sizeof(brw_sv) : 8));
    if (row && key) {
        if (p->all) for (uint32_t i = 0; i < n; i++) row[i] = i;
        else list_bits(p->mask, full / 64, row);
        read_rows(c->root, row, n, count, text ? NULL : key, text ? key : NULL, &heap);
        for (uint32_t i = 0; i < n; i++) {
            if (c->valid && !(c->valid[row[i] / 64] >> (row[i] % 64) & 1)) continue;
            int64_t k = text ? 0 : ((const int64_t *)key)[i];
            uint64_t h = text ? brw_sv_hash((const brw_sv *)key + i) : brw_mix((uint64_t)k);
            s->min[task] = k < s->min[task] ? k : s->min[task];
            s->max[task] = k > s->max[task] ? k : s->max[task];
            seen[(h & l->mask) / 64] |= UINT64_C(1) << (h % 64);
        }
    }
    int bad = row && key ? brw_chunk_check(x->f, rg, col, c) : -1;
    brw_chunk_done(c);
    brw_heap_free(&heap);
    brw_arena_free(&a);
    return bad;
}

static void mark_task(void *ctx, size_t task, int worker)
{
    scouts *s = ctx;
    if (atomic_load_explicit(&s->l->x->failed, memory_order_relaxed)) return;
    if (mark(s, task, worker)) brw_x_fail(s->l->x);
}

/* Run the filter of the facts, and learn which join keys are left when these are few. */
static int look_at_facts(loader *l)
{
    x_query *x = l->x;
    if (brw_filter_none(&x->filter) || brw_num_rows(x->q->dim) < LARGE_DIM || (x->q->flags & (BRW_Q_NO_LATE | BRW_Q_NO_PUSHDOWN))) return 0;
    size_t words = 0, left = 0;
    for (uint32_t t = 0; t < x->nrgs; t++) words += brw_blocks(brw_rg_rows(x->f, x->rgs[t])) * BRW_BLOCK_WORDS;
    int nw = brw_workers(x->q->nthreads);
    scouts s = { .l = l };
    s.worker = brw_alloc(&x->arena, (size_t)nw * sizeof *s.worker);
    s.seen = brw_alloc(&x->arena, (size_t)nw * sizeof *s.seen);
    s.min = brw_alloc(&x->arena, x->nrgs * sizeof *s.min);
    s.max = brw_alloc(&x->arena, x->nrgs * sizeof *s.max);
    s.pre = brw_alloc(&x->arena, x->nrgs * sizeof *s.pre);
    const brw_chunk **chunk = brw_alloc(&x->arena, (size_t)x->nrgs * (size_t)x->ncols * sizeof *chunk);
    bool *used = brw_alloc(&x->arena, (size_t)x->nrgs * (size_t)x->ncols * sizeof *used);
    uint64_t *mask = brw_alloc_raw(&x->arena, words * 8);
    if (!s.worker || !s.seen || !s.min || !s.max || !s.pre || !chunk || !used || !mask) return -1;
    for (uint32_t t = 0; t < x->nrgs; t++) {
        size_t at = (size_t)t * (size_t)x->ncols;
        s.pre[t] = (x_pre){ .mask = mask, .used = used + at, .chunk = chunk + at };
        mask += brw_blocks(brw_rg_rows(x->f, x->rgs[t])) * BRW_BLOCK_WORDS;
    }
    x->npre = x->ncols;
    brw_parallel(x->q->nthreads, x->nrgs, scout_task, &s);
    for (int i = 0; i < nw; i++) if (s.worker[i]) free_scout(s.worker[i]);
    if (atomic_load(&x->failed)) return brw_fail("%s", x->error);
    for (uint32_t t = 0; t < x->nrgs; t++) left += s.pre[t].left;
    x->pre = s.pre;
    if (left > brw_num_rows(x->q->dim) / MANY_TIMES) return 0;

    uint64_t bits = 4096;
    while (bits < 16 * left) bits *= 2;
    l->mask = bits - 1;
    if (!(l->seen = brw_alloc(&x->arena, bits / 8))) return -1;
    brw_parallel(x->q->nthreads, x->nrgs, mark_task, &s);
    for (int i = 0; i < nw; i++) {
        for (size_t k = 0; s.seen[i] && k < bits / 64; k++) l->seen[k] |= s.seen[i][k];
        free(s.seen[i]);
    }
    if (atomic_load(&x->failed)) return brw_fail("%s", x->error);
    if (!l->bounded) return 0;
    l->min = INT64_MAX;
    l->max = INT64_MIN;
    for (uint32_t t = 0; t < x->nrgs; t++) {
        l->min = s.min[t] < l->min ? s.min[t] : l->min;
        l->max = s.max[t] > l->max ? s.max[t] : l->max;
    }
    return 0;
}

static int load(loader *l)
{
    x_query *x = l->x;
    const brw_query *q = x->q;
    x_dim *d = &x->dim;
    d->nheaps = brw_num_rgs(q->dim);
    d->heap = brw_alloc(&x->arena, d->nheaps * sizeof *d->heap);
    l->piece = brw_alloc(&x->arena, d->nheaps * sizeof *l->piece);
    if (brw_filter_compile(&x->dim_filter, q->dim, q->dim_preds, q->ndim_preds, &x->arena)) return -1;
    int ntests = x->dim_filter.ntests, nw = brw_workers(q->nthreads);
    l->work = brw_alloc(&x->arena, (size_t)nw * sizeof *l->work);
    x->ndim_uses = ntests + 1 + x->nkeys;
    x->dim_use = brw_alloc(&x->arena, (size_t)x->ndim_uses * sizeof *x->dim_use);
    x->dim_used = brw_alloc(&x->arena, d->nheaps * (size_t)x->ndim_uses);
    if (!d->heap || !l->piece || !l->work || !x->dim_use || !x->dim_used) return -1;
    for (int i = 0; i < nw; i++) if (brw_filter_work(&x->dim_filter, &l->work[i], &x->arena)) return -1;
    for (int i = 0; i < ntests; i++) x->dim_use[i] = (uint32_t)x->dim_filter.test[i].col;
    x->dim_use[ntests] = (uint32_t)q->dim_col;
    for (int k = 0; k < x->nkeys; k++) if (q->keys[k].dim) x->dim_use[ntests + 1 + k] = (uint32_t)q->keys[k].col;
    if (x->nrgs == 0) return 0;         /* no fact is left that could have a match */
    if (look_at_facts(l)) return -1;

    brw_parallel(q->nthreads, d->nheaps, find_task, l);
    if (atomic_load(&x->failed)) return brw_fail("%s", x->error);
    for (uint32_t rg = 0; rg < d->nheaps; rg++) {
        l->piece[rg].at = d->n;
        d->n += l->piece[rg].n;
    }
    if (alloc_keys(x, l->piece)) return -1;
    brw_parallel(q->nthreads, d->nheaps, read_task, l);
    if (atomic_load(&x->failed)) return brw_fail("%s", x->error);

    uint32_t nkeys = 0, *id = brw_alloc_raw(&x->arena, brw_max(d->n, 1) * sizeof *id);
    void *key = brw_alloc_raw(&x->arena, brw_max(d->n, 1) * sizeof(brw_sv));
    if (!id || !key) return -1;
    bool str = l->dim->cls == BRW_CLS_STR;
    for (uint32_t rg = 0; rg < d->nheaps; rg++) {
        const piece *p = &l->piece[rg];
        if (p->n && str) memcpy((brw_sv *)key + p->at, p->str, p->n * sizeof(brw_sv));
        if (p->n && !str) memcpy((uint64_t *)key + p->at, p->num, p->n * 8);
    }
    if (str ? number_strs(x, key, id, &nkeys) : number_ints(x, key, id, &nkeys)) return -1;
    return list_rows(x, id, nkeys);
}

int brw_x_dim_load(x_query *x)
{
    const brw_query *q = x->q;
    x_dim *d = &x->dim;
    loader l = { .x = x, .fact = brw_file_col(x->f, (uint32_t)q->fact_col), .dim = brw_file_col(q->dim, (uint32_t)q->dim_col) };
    if (!same_kind(l.fact, l.dim))
        return brw_fail("join: column '%s' of type '%s' and column '%s' of type '%s' do not go together", l.fact->name,
                        l.fact->format, l.dim->name, l.dim->format);
    if (brw_num_rows(q->dim) >= UNSEEN) return brw_fail("join: the second table has too many rows");
    d->num = brw_alloc(&x->arena, (size_t)x->nkeys * sizeof *d->num);
    d->str = brw_alloc(&x->arena, (size_t)x->nkeys * sizeof *d->str);
    d->null = brw_alloc(&x->arena, (size_t)x->nkeys * sizeof *d->null);
    if (!d->num || !d->str || !d->null) return -1;
    l.bounded = l.fact->cls == BRW_CLS_I64 && brw_x_int_range(x, x->join_col, &l.min, &l.max);
    int bad = load(&l);
    for (uint32_t rg = 0; l.piece && rg < d->nheaps; rg++) brw_arena_free(&l.piece[rg].arena);
    for (size_t u = 0; x->dim_used && u < (size_t)d->nheaps * (size_t)x->ndim_uses; u++)
        if (x->dim_used[u]) x->dim_bytes += brw_chunk_bytes(q->dim, (uint32_t)(u / (size_t)x->ndim_uses), x->dim_use[u % (size_t)x->ndim_uses]);
    return bad;
}

void brw_x_dim_free(x_query *x) { for (uint32_t i = 0; x->dim.heap && i < x->dim.nheaps; i++) brw_heap_free(&x->dim.heap[i]); }

/* ---- matching rows of facts ---- */

int brw_x_join_begin(x_worker *w)
{
    const brw_chunk *c = brw_x_chunk(w, w->x->join_col);
    if (!c) return -1;
    if (!c->root || c->root->enc != BRW_ENC_DICT) return 0;
    if (!w->join_map && !(w->join_map = brw_alloc_raw(&w->arena, BRW_MAX_DICT * sizeof *w->join_map))) return -1;
    for (uint32_t i = 0; i < c->root->u.dict.size; i++) w->join_map[i] = UNSEEN;
    return 0;
}

/* The number of the join key of each row, or NONE. */
static void find_keys(x_worker *w, const x_vec *v, uint32_t *id)
{
    const x_dim *d = &w->x->dim;
    int c = w->x->join_col;
    const brw_node *nd = w->chunk[c]->root;
    if (!nd) { for (size_t i = 0; i < v->n; i++) id[i] = NONE; return; }
    if (nd->enc == BRW_ENC_DICT) {
        uint32_t *map = w->join_map, unseen = 0;
        brw_x_codes(w, c, v, id);
        for (size_t i = 0; i < v->n; i++) unseen |= map[id[i]] == UNSEEN;
        for (size_t i = 0; unseen && i < v->n; i++) {
            uint32_t e = id[i];
            if (map[e] != UNSEEN) continue;
            if (nd->cls == BRW_CLS_STR) find_strs(d, &nd->u.dict.sv[e], 1, &map[e], NULL);
            else map[e] = find_int(d, (int64_t)nd->u.dict.val[e]);
        }
        for (size_t i = 0; i < v->n; i++) id[i] = map[id[i]];
    } else if (nd->cls == BRW_CLS_STR) {
        find_strs(d, brw_x_str(w, c, v), v->n, id, NULL);
    } else {
        const uint64_t *k = brw_x_num(w, c, v);
        for (size_t i = 0; i < v->n; i++) id[i] = find_int(d, (int64_t)k[i]);
    }
    uint16_t null[VEC];
    size_t n = brw_x_nulls(w, c, v, null);
    for (size_t i = 0; i < n; i++) id[null[i]] = NONE;
}

void brw_x_join_start(x_worker *w, const x_vec *v)
{
    find_keys(w, v, w->join_id);
    w->join_at = w->join_k = 0;
}

static inline uint32_t row_at(const x_vec *v, uint32_t i) { return v->idx ? v->idx[i] : v->block * BRW_BLOCK + i; }

bool brw_x_join_next(x_worker *w, const x_vec *v, x_vec *out, const uint32_t **dim_row)
{
    const x_dim *d = &w->x->dim;
    uint32_t n = 0, i = w->join_at;
    *out = *v;
    if (d->unique && i == 0) {          /* mostly every row has its match */
        uint32_t lost = 0;
        for (uint32_t k = 0; k < v->n; k++) lost |= w->join_id[k] == NONE;
        if (!lost) {
            w->join_at = v->n;
            *dim_row = w->join_id;
            return true;
        }
    }
    for (; i < v->n && n < VEC; i++) {
        uint32_t id = w->join_id[i];
        if (id == NONE) continue;
        if (d->unique) {
            w->join_idx[n] = row_at(v, i);
            w->join_row[n++] = id;
            continue;
        }
        uint32_t k = d->start[id] + w->join_k, stop = d->start[id + 1];
        for (; k < stop && n < VEC; k++) {
            w->join_idx[n] = row_at(v, i);
            w->join_row[n++] = d->list[k];
        }
        w->join_k = k < stop ? k - d->start[id] : 0;
        if (k < stop) break;            /* more of the same row next time */
    }
    w->join_at = i;
    w->now++;                           /* these are other rows than those whose values were read */
    out->n = n;
    out->idx = w->join_idx;
    *dim_row = w->join_row;
    return n > 0;
}
