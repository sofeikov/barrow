/* Joins: the rows of the other tables by their join key, and the rows of facts that match them.
 *
 * A table that is joined to a joined table is merged into it when that one is read. Example: orders are the facts, customers are
 * joined to them, and countries to the customers. Then the customers get the name of their country, and a customer without a country
 * goes. So for the orders there is only one other table.
 *
 * What is left are tables that are joined to the facts. Those that leave few rows, or that only say which rows stay, are a filter
 * like the predicates: brw_x_join_filter. The others are looked up row by row: brw_x_join_next. */
#include "exec.h"

#define UNSEEN (NONE - 1)       /* in x_worker.join_map: an entry that was not looked up yet */

/* ---- reading a table ----
 *
 * Two passes over its row groups, on all threads. The first finds the rows that can matter and
 * their join keys. The second reads the other columns of these rows only.
 *
 * Before that, when something leaves out rows of facts and the table is large, the filters of the facts run. If they leave few rows,
 * then the rows of the table that match none of them are not kept. */

/* A table from so many rows on is worth it to look at the facts first, and to leave out
 * its rows when it has so many times more of them than there are facts. */
#define LARGE_DIM 16384
#define MANY_TIMES 4

/* Below one row in so many, rows are read one by one. */
#define FEW_ROWS 8

/* A table filters the facts before the other columns are read when it leaves less than this share of them. */
#define FILTER_SHARE 0.7

/* A bitmap of join keys that are far apart has at most so many bits: 2 MB. */
#define MOST_BITS (1u << 24)

/* The same for keys without such a bitmap. Finding them costs far more than reading one bit. */
#define FAR_SHARE 0.2

/* When few facts have a match, one bit tells for most of the others that they have none: see make_maybe. There are so many bits for a key. */
#define MAYBE_SHARE 0.5
#define MAYBE_BITS 16

/* More columns than these in a join are an error. */
#define MOST_PAIRS 16

/* The values of the columns of a join key take so many bits together, at most, and the key itself is no negative number then. */
#define MOST_KEYS ((unsigned __int128)1 << 62)

/* When rows of a joined table match several rows of the tables joined to it, all of them together may take so many bytes. */
#define MOST_MERGED (256u << 20)

/* What the first pass found in a row group. */
typedef struct {
    brw_arena arena;
    uint32_t nrows, *row;       /* numbers in the row group, rising */
    uint64_t *num;              /* their join keys as the column on the other side has them, one of the two */
    brw_sv *str;
    uint32_t **id;              /* for each table that is joined to this one: the number of the join key of each row, or NONE */
    /* With the rows that these tables have for them. */
    uint32_t n, at;             /* rows, and those in the row groups before */
    uint32_t *from;             /* which of `row` each one is; NULL: the same */
    uint32_t **other;           /* and its row in each of these tables */
    uint32_t passed;            /* rows that satisfy the predicates */
    bool null_key;
} piece;

typedef struct {
    x_query *x;
    x_dim *d;
    brw_file *f;
    const brw_col *left, *key;  /* the two join columns: of the other side, and of this table */
    int64_t min, max;           /* of the join keys of the other side, when `bounded` */
    bool bounded;
    uint64_t *seen, mask;       /* a bit for each hash of a join key that facts have; NULL: not known */
    piece *piece;
    brw_fwork *work;            /* one for each worker */
    brw_arena arena;            /* until the table is read */
    x_dim **kid;                /* the tables that are joined to this one */
    bool *keep;                 /* whether their rows are needed, or only whether there is one */
    int *kid_use, own_use;      /* places in d->use of the columns that each of them is joined to, and of those of `own` */
    int *own;                   /* places in x->joined of the columns of this table itself */
    int nkids, nown;
    int *cond, nconds;          /* and of the conditions on it */
    brw_fwork *cond_work;       /* for each of them and each worker */
    size_t width;               /* bytes that a row takes at most */
    atomic_ullong merged;       /* rows so far */
    double matched, tried;      /* rows before and after the tables that are joined to it */
} loader;

static bool only_tests(const x_dim *d) { return d->join->kind >= BRW_JOIN_SEMI; }

/* Open a chunk, and count its bytes at the first use of its column. `use` is a place in d->use, which may name a
 * column twice. The filter decides which place comes first. */
static const brw_chunk *open_chunk(const loader *l, uint32_t rg, int use)
{
    const x_dim *d = l->d;
    uint8_t *used = d->used + (size_t)rg * (size_t)d->nuses;
    const brw_chunk *c = brw_file_chunk(l->f, rg, d->use[use]);
    for (int u = 0; u < d->nuses; u++) if (d->use[u] == d->use[use] && used[u]) return c;
    used[use] = 1;
    return c;
}

/* The last use of a chunk: check it, and copy strings that would go with it. */
static int chunk_done(const loader *l, uint32_t rg, int use, const brw_chunk *c, brw_sv *str, uint32_t n)
{
    int bad = brw_chunk_check(l->f, rg, l->d->use[use], c);
    if (!bad && !c->kept && str) bad = brw_views_keep(str, n, &l->d->heap[rg]);
    brw_chunk_done(c);
    return bad;
}

/* The same for several chunks. When one cannot be opened, none stays open. */
static int open_chunks(const loader *l, uint32_t rg, int use, int n, const brw_chunk **c)
{
    for (int i = 0; i < n; i++) {
        if ((c[i] = open_chunk(l, rg, use + i))) continue;
        while (i-- > 0) brw_chunk_done(c[i]);
        return -1;
    }
    return 0;
}

static int chunks_done(const loader *l, uint32_t rg, int use, int n, const brw_chunk **c, brw_sv *str, uint32_t nstr)
{
    int bad = 0;
    for (int i = 0; i < n; i++) if (chunk_done(l, rg, use + i, c[i], str, nstr)) bad = -1;
    return bad;
}

/* A row group, a filter on it, and the place in d->use of the filter's first column. */
typedef struct { const loader *l; uint32_t rg; const brw_filter *f; int use; } rows_of;

static int test_rows(void *ctx, int test, const uint64_t *sel, uint64_t *out)
{
    const rows_of *r = ctx;
    const brw_chunk *c[BRW_TEST_COLS];
    int first = r->f->at[test], n = r->f->at[test + 1] - first;
    if (open_chunks(r->l, r->rg, r->use + first, n, c)) return -1;
    int bad = brw_test_mask(r->f, test, r->rg, c, sel, out, !(r->l->x->q->flags & BRW_Q_NO_BITPLANE));
    return chunks_done(r->l, r->rg, r->use + first, n, c, NULL, 0) || bad ? -1 : 0;
}

/* The rows that satisfy the predicates: 0, or -1 on error. Rows whose join key says that they match nothing may be left out, but
 * NOT IN has to know whether there are any. */
static int passing(const loader *l, uint32_t rg, int worker, uint64_t *mask)
{
    const x_dim *d = l->d;
    bool zones = !(l->x->q->flags & BRW_Q_NO_ZONEMAP), all = d->join->kind == BRW_JOIN_NOT_IN;
    size_t count = brw_rg_rows(l->f, rg);
    uint32_t left;
    memset(mask, 0, brw_blocks(count) * BRW_BLOCK / 8);
    const brw_zone *z = brw_file_zone(l->f, rg, d->own[0]);
    if (z->nulls == count && !all) return 0;
    if (zones && l->bounded && !all && d->npairs == 1 && (z->flags & BRW_ZONE_VALID) && l->left->xform == l->key->xform
        && ((int64_t)z->max < l->min || (int64_t)z->min > l->max)) return 0;
    if (brw_filter_rows(&d->filter, &l->work[worker], rg, zones, test_rows, &(rows_of){ l, rg, &d->filter, 0 }, NULL, mask, &left)) return -1;
    if (left == count) brw_set_bits(mask, 0, count);
    if (left == 0) memset(mask, 0, brw_blocks(count) * BRW_BLOCK / 8);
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
    bool few = n < count / (str ? 2 : FEW_ROWS);         /* strings that nobody needs would stay in memory */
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

static inline bool is_valid(const brw_chunk *c, uint32_t row) { return !c->valid || (c->valid[row / 64] >> (row % 64) & 1); }

/* Of the rows listed, those that have a join key: none of its columns is null. Returns how many. */
static uint32_t with_key(const x_dim *d, const brw_chunk *const *c, uint32_t *row, uint32_t n)
{
    for (int p = 0; p < d->npairs; p++) {
        uint32_t m = 0;
        for (uint32_t i = 0; c[p]->root && i < n; i++) { row[m] = row[i]; m += is_valid(c[p], row[i]); }
        n = m;
    }
    return n;
}

/* Whether the join key is a string, and not a number. */
static bool text_key(const x_dim *d) { return !d->hashed && brw_file_col(d->join->file, d->own[0])->cls == BRW_CLS_STR; }

/* Add a column to the keys of n rows. `bias` is 2^63 for a uint64 column, as nodes hold the number - 2^63. */
static void hash_nums(uint64_t *key, const uint64_t *value, uint64_t bias, size_t n) { for (size_t i = 0; i < n; i++) key[i] = brw_mix(key[i] + (value[i] ^ bias)); }
static void hash_strs(uint64_t *key, const brw_sv *value, size_t n) { for (size_t i = 0; i < n; i++) key[i] = brw_mix(key[i] + brw_sv_hash(&value[i])); }
static uint64_t bias_of(const brw_file *f, uint32_t col) { return brw_file_col(f, col)->xform == BRW_XF_U64 ? UINT64_C(1) << 63 : 0; }

/* The join keys of the n rows listed, from the columns of one side: see x_dim.base. All of them have one. */
static int read_keys(const x_dim *d, int side, const brw_file *f, const brw_chunk *const *c, const uint32_t *row, uint32_t n, uint32_t count, uint64_t *num, brw_sv *str, brw_heap *heap)
{
    if (d->npairs == 1) { read_rows(c[0]->root, row, n, count, num, str, heap); return 0; }
    size_t full = brw_blocks(count) * BRW_BLOCK;
    brw_heap strings = { .cur = NULL };
    void *value = malloc(full * (d->hashed ? sizeof(brw_sv) : 8));
    if (!value) return brw_fail("out of memory");
    for (uint32_t i = 0; i < n; i++) num[i] = d->base[side];
    for (int p = 0; p < d->npairs; p++) {
        const brw_node *nd = c[p]->root;
        bool text = nd->cls == BRW_CLS_STR;
        uint64_t unit = d->unit[p];
        read_rows(nd, row, n, count, text ? NULL : value, text ? value : NULL, &strings);
        if (text) hash_strs(num, value, n);
        else if (d->hashed) hash_nums(num, value, bias_of(f, side ? d->own[p] : d->other[p]), n);
        else for (uint32_t i = 0; i < n; i++) num[i] += unit * ((const uint64_t *)value)[i];
        brw_heap_free(&strings);
        strings = (brw_heap){ .cur = NULL };
    }
    free(value);
    return 0;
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

/* Bring uint64 keys to the form that the column on the other side has, and drop those that no fact has. */
static uint32_t useful_keys(const loader *l, uint64_t *key, uint32_t *row, uint32_t n)
{
    bool from_u64 = l->key->xform == BRW_XF_U64, convert = l->d->npairs == 1 && from_u64 != (l->left->xform == BRW_XF_U64);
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

/* The join keys of the rows of a piece. Those without a key go, and those whose key the other side does not have may go. */
static int read_join_keys(const loader *l, uint32_t rg, piece *p)
{
    const x_dim *d = l->d;
    uint32_t count = brw_rg_rows(l->f, rg);
    size_t full = brw_blocks(count) * BRW_BLOCK;
    const brw_chunk *c[MOST_PAIRS];
    if (open_chunks(l, rg, d->key_use, d->npairs, c)) return -1;
    uint32_t n = with_key(d, c, p->row, p->nrows);
    p->null_key = n < p->nrows;
    p->nrows = n;
    int bad = 0;
    if (n > 0) {
        bool str = text_key(d);
        if (str) p->str = brw_alloc_raw(&p->arena, full * sizeof *p->str);
        else p->num = brw_alloc_raw(&p->arena, full * 8);
        bad = (!p->str && !p->num) || read_keys(d, 1, l->f, c, p->row, n, count, p->num, p->str, &d->heap[rg]) ? -1 : 0;
        if (!bad) p->nrows = str ? useful_strs(l, p->str, p->row, n) : useful_keys(l, p->num, p->row, n);
    }
    return chunks_done(l, rg, d->key_use, d->npairs, c, bad ? NULL : p->str, p->nrows) || bad ? -1 : 0;
}

static void find_ints(const x_dim *d, const uint64_t *k, size_t n, uint32_t *id);
static void find_strs(const x_dim *d, const brw_sv *k, size_t n, uint32_t *id, uint32_t *nkeys);

/* Whether a row whose join key has the number `id` in `d` stays. */
static inline bool stays(const x_dim *d, uint32_t id, bool null)
{
    switch (d->join->kind) {
    case BRW_JOIN_INNER: case BRW_JOIN_SEMI: return id != NONE;
    case BRW_JOIN_LEFT: return true;
    case BRW_JOIN_ANTI: return id == NONE;
    default: return d->no_rows || (!d->null_key && !null && id == NONE);
    }
}

/* Look up the rows of a piece in the table `k` of those that are joined to this one, and drop those that do not match. */
static int match_piece(const loader *l, uint32_t rg, piece *p, int k)
{
    const x_dim *kid = l->kid[k];
    uint32_t count = brw_rg_rows(l->f, rg), n = 0;
    size_t full = brw_blocks(count) * BRW_BLOCK;
    const brw_chunk *c[MOST_PAIRS];
    if (open_chunks(l, rg, l->kid_use[k], kid->npairs, c)) return -1;
    uint32_t *id = brw_alloc_raw(&p->arena, full * sizeof *id);
    brw_arena a = { 0 };
    brw_heap heap = { .cur = NULL };
    bool some = true, str = text_key(kid);
    for (int i = 0; i < kid->npairs; i++) some &= c[i]->root != NULL;
    void *key = brw_alloc_raw(&a, some ? full * (str ? sizeof(brw_sv) : 8) : 1);
    int bad = !id || !key || (some && read_keys(kid, 0, l->f, c, p->row, p->nrows, count, str ? NULL : key, str ? key : NULL, &heap)) ? -1 : 0;
    if (!bad) {
        for (uint32_t i = 0; i < p->nrows; i += VEC) {
            size_t m = brw_min(p->nrows - i, VEC);
            if (!some) memset(id + i, 0xff, m * sizeof *id);
            else if (str) find_strs(kid, (const brw_sv *)key + i, m, id + i, NULL);
            else find_ints(kid, (const uint64_t *)key + i, m, id + i);
        }
        for (uint32_t i = 0; i < p->nrows; i++) {
            bool null = !some;
            for (int o = 0; !null && o < kid->npairs; o++) null = !is_valid(c[o], p->row[i]);
            uint32_t found = null ? NONE : id[i];
            p->row[n] = p->row[i];
            if (p->num) p->num[n] = p->num[i];
            if (p->str) p->str[n] = p->str[i];
            for (int o = 0; o < k; o++) if (p->id[o]) p->id[o][n] = p->id[o][i];
            id[n] = found;
            n += stays(kid, found, null);
        }
        p->nrows = n;
        if (l->keep[k]) p->id[k] = id;
    }
    if (chunks_done(l, rg, l->kid_use[k], kid->npairs, c, NULL, 0)) bad = -1;
    brw_heap_free(&heap);
    brw_arena_free(&a);
    return bad;
}

static uint32_t rows_with(const x_dim *d, uint32_t id) { return id == NONE || d->unique ? 1 : d->start[id + 1] - d->start[id]; }

/* A row for each combination of the rows that match in the tables that are joined to this one. */
static int combine(loader *l, piece *p)
{
    bool several = false;
    uint64_t total = p->nrows, most = brw_max(brw_num_rows(l->f), MOST_MERGED / l->width);
    for (int k = 0; k < l->nkids; k++) several |= p->id[k] && !l->kid[k]->unique;
    if (several) {
        total = 0;
        for (uint32_t i = 0; i < p->nrows; i++) {
            uint64_t n = 1;
            for (int k = 0; k < l->nkids; k++) if (p->id[k] && n <= most) n *= rows_with(l->kid[k], p->id[k][i]);
            total += brw_min(n, most + 1);
        }
    }
    if (total + atomic_fetch_add(&l->merged, total) > brw_min(most, UNSEEN - 1))
        return brw_fail("join: the table with the join key '%s' and the tables joined to it match each other so often that their rows need more than %u MB. "
                        "Query that table, and join the others to it", l->key->name, MOST_MERGED >> 20);
    p->n = (uint32_t)total;
    if (several && !(p->from = brw_alloc_raw(&p->arena, total * sizeof *p->from))) return -1;
    for (int k = 0; k < l->nkids; k++)
        if (p->id[k] && !(p->other[k] = brw_alloc_raw(&p->arena, brw_max(total, 1) * sizeof **p->other))) return -1;
    if (!several) {
        for (int k = 0; k < l->nkids; k++) for (uint32_t i = 0; p->id[k] && i < p->n; i++) p->other[k][i] = p->id[k][i] == NONE ? l->kid[k]->n : p->id[k][i];
        return 0;
    }
    uint32_t to = 0;
    for (uint32_t i = 0; i < p->nrows; i++) {
        uint32_t first = to, n = 1;
        for (int k = 0; k < l->nkids; k++) if (p->id[k]) n *= rows_with(l->kid[k], p->id[k][i]);
        for (; to < first + n; to++) {
            uint32_t which = to - first;
            p->from[to] = i;
            for (int k = 0; k < l->nkids; k++) {
                if (!p->id[k]) continue;
                const x_dim *kid = l->kid[k];
                uint32_t id = p->id[k][i], m = rows_with(kid, id);
                p->other[k][to] = id == NONE ? kid->n : kid->unique ? id : kid->list[kid->start[id] + which % m];
                which /= m;
            }
        }
    }
    return 0;
}

static int match_pieces(const loader *l, uint32_t rg, piece *p)
{
    for (int k = 0; k < l->nkids && p->nrows > 0; k++) if (match_piece(l, rg, p, k)) return -1;
    return 0;
}

static int find_rows(loader *l, uint32_t rg, int worker)
{
    piece *p = &l->piece[rg];
    size_t count = brw_rg_rows(l->f, rg), full = brw_blocks(count) * BRW_BLOCK;
    uint64_t *mask = brw_alloc_raw(&p->arena, full / 8);
    p->id = brw_alloc(&p->arena, (size_t)l->nkids * sizeof *p->id);
    p->other = brw_alloc(&p->arena, (size_t)l->nkids * sizeof *p->other);
    if (!mask || !p->id || !p->other || passing(l, rg, worker, mask)) return -1;
    p->passed = p->nrows = (uint32_t)bm_count(mask, count);
    if (p->nrows == 0) return 0;
    if (!(p->row = brw_alloc_raw(&p->arena, p->nrows * sizeof *p->row))) return -1;
    list_bits(mask, full / 64, p->row);
    if (l->d->join->kind == BRW_JOIN_NOT_IN) {      /* only a row that is left at the end counts as a null */
        if (match_pieces(l, rg, p)) return -1;
        p->passed = p->nrows;
        if (p->nrows > 0 && read_join_keys(l, rg, p)) return -1;
    } else {
        if (read_join_keys(l, rg, p)) return -1;
        p->at = p->nrows;                           /* until the second pass: see load_table */
        if (match_pieces(l, rg, p)) return -1;
    }
    return combine(l, p);
}

static void find_task(void *ctx, size_t rg, int worker)
{
    loader *l = ctx;
    if (atomic_load_explicit(&l->x->failed, memory_order_relaxed)) return;
    if (find_rows(l, (uint32_t)rg, worker)) brw_x_fail(l->x);
}

/* The values of a column of the table itself, for the rows of a piece. */
static int read_own(const loader *l, uint32_t rg, int use, int j, uint64_t **num, brw_sv **str)
{
    const x_dim *d = l->d;
    piece *p = &l->piece[rg];
    uint32_t count = brw_rg_rows(l->f, rg);
    size_t full = brw_blocks(count) * BRW_BLOCK;
    const brw_chunk *c = open_chunk(l, rg, use);
    if (!c) return -1;
    bool text = d->str[j] != NULL, any = c->root != NULL;
    if (any && text && !*str) *str = brw_alloc_raw(&p->arena, full * sizeof **str);
    if (any && !text && !*num) *num = brw_alloc_raw(&p->arena, full * 8);
    bool ready = any && (text ? *str != NULL : *num != NULL);
    if (ready) read_rows(c->root, p->row, p->nrows, count, text ? NULL : *num, text ? *str : NULL, &d->heap[rg]);
    for (uint32_t i = 0; d->null[j] && i < p->n; i++) d->null[j][p->at + i] = !any || !is_valid(c, p->row[p->from ? p->from[i] : i]);
    if (chunk_done(l, rg, use, c, ready && text ? *str : NULL, p->nrows) || ready != any) return -1;
    if (!any) return 0;
    if (text) for (uint32_t i = 0; i < p->n; i++) d->str[j][p->at + i] = (*str)[p->from ? p->from[i] : i];
    else for (uint32_t i = 0; i < p->n; i++) d->num[j][p->at + i] = (*num)[p->from ? p->from[i] : i];
    return 0;
}

/* Which rows of a piece satisfy the conditions of an IF. */
static int read_condition(const loader *l, uint32_t rg, int worker, int k, int use)
{
    const x_dim *d = l->d;
    const piece *p = &l->piece[rg];
    const brw_filter *f = &l->x->joined[l->cond[k]].cond;
    uint8_t *out = d->holds[l->cond[k]] + p->at;
    brw_arena a = { 0 };
    size_t words = brw_blocks(brw_rg_rows(l->f, rg)) * BRW_BLOCK_WORDS;
    uint64_t *sel = brw_alloc(&a, words * 8), *mask = brw_alloc(&a, words * 8);
    uint32_t left;
    int bad = sel && mask ? 0 : -1;
    for (uint32_t i = 0; !bad && i < p->nrows; i++) sel[p->row[i] / 64] |= UINT64_C(1) << (p->row[i] % 64);
    bad = bad || brw_filter_rows(f, &l->cond_work[k * brw_workers(l->x->q->nthreads) + worker], rg, !(l->x->q->flags & BRW_Q_NO_ZONEMAP), test_rows,
                                 &(rows_of){ l, rg, f, use }, sel, mask, &left) ? -1 : 0;
    for (uint32_t i = 0; !bad && i < p->n; i++) {
        uint32_t row = p->row[p->from ? p->from[i] : i];
        out[i] = mask[row / 64] >> (row % 64) & 1;
    }
    brw_arena_free(&a);
    return bad;
}

/* All columns for the rows of a row group: those of the table itself, and those of the tables that are joined to it. */
static int read_values(const loader *l, uint32_t rg, int worker)
{
    const x_dim *d = l->d;
    const piece *p = &l->piece[rg];
    uint64_t *num = NULL;
    brw_sv *str = NULL;
    if (p->n == 0) return 0;
    int use = l->own_use;
    for (int i = 0; i < l->nown; i++) if (read_own(l, rg, use + i, l->own[i], &num, &str)) return -1;
    use += l->nown;
    for (int k = 0; k < l->nconds; use += l->x->joined[l->cond[k++]].cond.ncols) if (read_condition(l, rg, worker, k, use)) return -1;
    for (int k = 0; k < l->nkids; k++) {
        const x_dim *kid = l->kid[k];
        const uint32_t *row = p->other[k];
        for (int j = 0; row && j < l->x->njoined; j++) {
            if (kid->str[j]) for (uint32_t i = 0; i < p->n; i++) d->str[j][p->at + i] = kid->str[j][row[i]];
            if (kid->num[j]) for (uint32_t i = 0; i < p->n; i++) d->num[j][p->at + i] = kid->num[j][row[i]];
            if (kid->null[j]) for (uint32_t i = 0; i < p->n; i++) d->null[j][p->at + i] = kid->null[j][row[i]];
            if (kid->holds[j]) for (uint32_t i = 0; i < p->n; i++) d->holds[j][p->at + i] = kid->holds[j][row[i]];
        }
    }
    return 0;
}

static void read_task(void *ctx, size_t rg, int worker)
{
    const loader *l = ctx;
    if (atomic_load_explicit(&l->x->failed, memory_order_relaxed)) return;
    if (read_values(l, (uint32_t)rg, worker)) brw_x_fail(l->x);
}

/* Room for the values of a column of all rows, and of the row that is null. */
static int alloc_column(const loader *l, int j, bool nulls)
{
    x_query *x = l->x;
    x_dim *d = l->d;
    bool left = d->join->kind == BRW_JOIN_LEFT;
    size_t n = (size_t)d->n + 1;
    if (x->joined[j].col == NONE) {
        if (!(d->holds[j] = brw_alloc_raw(&x->arena, n))) return -1;
        d->holds[j][d->n] = brw_filter_nulls(&x->joined[j].cond);
        return 0;
    }
    if ((nulls || left) && !(d->null[j] = brw_alloc(&x->arena, n))) return -1;
    if (left) d->null[j][d->n] = 1;
    if (x->joined[j].type->cls == BRW_CLS_STR) d->str[j] = brw_alloc(&x->arena, n * sizeof **d->str);
    else d->num[j] = brw_alloc(&x->arena, n * 8);
    return d->str[j] || d->num[j] ? 0 : -1;
}

static int alloc_columns(const loader *l)
{
    x_dim *d = l->d;
    for (int i = 0; i < l->nown; i++) {
        bool nulls = false;
        for (uint32_t rg = 0; rg < d->nheaps; rg++) nulls |= l->piece[rg].n > 0 && brw_file_zone(l->f, rg, l->x->joined[l->own[i]].col)->nulls > 0;
        if (alloc_column(l, l->own[i], nulls)) return -1;
    }
    for (int k = 0; k < l->nconds; k++) if (alloc_column(l, l->cond[k], false)) return -1;
    for (int k = 0; k < l->nkids; k++)
        for (int j = 0; j < l->x->njoined; j++)
            if ((l->kid[k]->num[j] || l->kid[k]->str[j] || l->kid[k]->holds[j]) && alloc_column(l, j, l->kid[k]->null[j] != NULL)) return -1;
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

/* find_ints when few keys are there: the table is asked only for those that may be. */
static void find_few(const x_dim *d, const uint64_t *k, size_t n, uint32_t *id)
{
    uint32_t some[VEC];
    for (size_t from = 0; from < n; from += VEC) {
        size_t rows = brw_min(n - from, VEC), m = 0;
        for (size_t i = 0; i < rows; i++) {
            uint64_t h = brw_mix(k[from + i]) >> 32 & d->maybe_mask;
            some[m] = (uint32_t)(from + i);
            m += d->maybe[h / 64] >> (h % 64) & 1;
        }
        memset(id + from, 0xff, rows * sizeof *id);
        if (d->ints.mask >= LARGE_TABLE) for (size_t i = 0; i < m; i++) __builtin_prefetch(&d->ints.id[brw_mix(k[some[i]]) & d->ints.mask]);
        for (size_t i = 0; i < m; i++) id[some[i]] = d->ints.id[int_slot(d, k[some[i]])];
    }
}

/* The numbers of join keys, or NONE. */
static void find_ints(const x_dim *d, const uint64_t *k, size_t n, uint32_t *id)
{
    const uint64_t min = (uint64_t)d->min, span = (uint64_t)d->max - min;
    if (d->nkeys == 0) { memset(id, 0xff, n * sizeof *id); return; }
    if (d->direct) {
        for (size_t i = 0; i < n; i++) id[i] = k[i] - min <= span ? d->direct[k[i] - min] : NONE;
        return;
    }
    if (d->maybe) { find_few(d, k, n, id); return; }
    if (d->ints.mask >= LARGE_TABLE) for (size_t i = 0; i < n; i++) __builtin_prefetch(&d->ints.id[brw_mix(k[i]) & d->ints.mask]);
    for (size_t i = 0; i < n; i++) id[i] = k[i] - min <= span ? d->ints.id[int_slot(d, k[i])] : NONE;
}

/* The numbers of up to VEC strings. New ones get the next number when `nkeys` is given, and NONE
 * otherwise. What the last loop needs is seldom in the cache, so the loops before it ask for it. */
static void find_strs(const x_dim *d, const brw_sv *k, size_t n, uint32_t *id, uint32_t *nkeys)
{
    uint64_t h[VEC], *table = d->strs.table, mask = d->strs.mask;
    brw_sv *key = d->strs.key;
    if (d->n == 0) { memset(id, 0xff, n * sizeof *id); return; }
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
static int number_ints(x_query *x, x_dim *d, const uint64_t *key, uint32_t *id)
{
    d->min = INT64_MAX;
    d->max = INT64_MIN;
    for (uint32_t i = 0; i < d->n; i++) {
        int64_t k = (int64_t)key[i];
        d->min = k < d->min ? k : d->min;
        d->max = k > d->max ? k : d->max;
    }
    if (d->n == 0) return 0;
    uint64_t span = (uint64_t)d->max - (uint64_t)d->min;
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
        if (*slot == NONE) *slot = d->nkeys++;
        id[i] = *slot;
    }
    return 0;
}

static int number_strs(x_query *x, x_dim *d, const brw_sv *key, uint32_t *id)
{
    uint64_t size = table_size(d->n);
    d->strs.mask = size - 1;
    d->strs.key = brw_alloc_raw(&x->arena, d->n * sizeof *d->strs.key);
    d->strs.table = brw_alloc(&x->arena, size * 8);
    if (!d->strs.key || !d->strs.table) return -1;
    for (size_t i = 0; i < d->n; i += VEC) find_strs(d, key + i, brw_min(d->n - i, VEC), id + i, &d->nkeys);
    return 0;
}

/* The rows of each key, when some key has several. */
static int list_rows(x_query *x, x_dim *d, const uint32_t *id)
{
    uint32_t nkeys = d->nkeys;
    d->most = 1;
    d->unique = nkeys == d->n;          /* then keys were numbered in the order of their rows */
    if (d->unique || only_tests(d)) return 0;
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
    if (a->cls != b->cls || a->scale != b->scale) return false;         /* an integer has the scale 0 */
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
    uint64_t **seen;            /* of each worker, as in loader */
    int64_t *min, *max;         /* of the join keys in each row group */
} scouts;

/* The filters need no more of a worker than brw_x_scan_init and brw_x_join_init make. */
static int scout(scouts *s, size_t task, int worker)
{
    x_query *x = s->l->x;
    x_worker *w = s->worker[worker];
    if (!w) {
        if (!(w = s->worker[worker] = calloc(1, sizeof *w))) return brw_fail("out of memory");
        w->x = x;
        if (brw_x_scan_init(w) || brw_x_join_init(w)) return -1;
    }
    w->rg = x->rgs[task];
    w->task = task;
    uint64_t before = w->passed;
    int bad = brw_x_filter(w) || brw_x_check(w) ? -1 : 0;
    x_pre *p = &x->pre[task];
    p->known = true;
    p->passed = (uint32_t)(w->passed - before);
    p->left = w->left;
    p->all = w->all;
    for (int c = 0; c < x->ncols; c++) {
        p->used[c] |= w->chunk[c] != NULL;
        if (w->chunk[c] && w->chunk[c]->kept) p->chunk[c] = w->chunk[c];
    }
    brw_x_done(w);
    if (!bad && !w->all && w->left > 0) memcpy(p->mask, w->mask, (size_t)w->blocks * BRW_BLOCK / 8);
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
    const x_dim *d = l->d;
    uint32_t rg = x->rgs[task], count = brw_rg_rows(x->f, rg), n = p->left;
    const brw_chunk *c[MOST_PAIRS];
    for (int i = 0; i < d->npairs; i++) {
        if (!(c[i] = brw_file_chunk(x->f, rg, d->other[i]))) {
            while (i-- > 0) brw_chunk_done(c[i]);
            return -1;
        }
        p->used[d->cols[i]] = true;
        if (c[i]->kept) p->chunk[d->cols[i]] = c[i];
    }
    size_t full = brw_blocks(count) * BRW_BLOCK;
    brw_arena a = { 0 };
    brw_heap heap = { .cur = NULL };
    bool text = text_key(d);
    if (!s->seen[worker] && !(s->seen[worker] = calloc(l->mask / 64 + 1, 8))) brw_fail("out of memory");
    uint64_t *seen = s->seen[worker];
    uint32_t *row = brw_alloc_raw(&a, n * sizeof *row);
    void *key = brw_alloc_raw(&a, full * (text ? sizeof(brw_sv) : 8));
    int bad = seen && row && key ? 0 : -1;
    if (!bad) {
        if (p->all) for (uint32_t i = 0; i < n; i++) row[i] = i;
        else list_bits(p->mask, full / 64, row);
        n = with_key(d, c, row, n);
        bad = n > 0 ? read_keys(d, 0, x->f, c, row, n, count, text ? NULL : key, text ? key : NULL, &heap) : 0;
        for (uint32_t i = 0; !bad && i < n; i++) {
            int64_t k = text ? 0 : ((const int64_t *)key)[i];
            uint64_t h = text ? brw_sv_hash((const brw_sv *)key + i) : brw_mix((uint64_t)k);
            s->min[task] = k < s->min[task] ? k : s->min[task];
            s->max[task] = k > s->max[task] ? k : s->max[task];
            seen[(h & l->mask) / 64] |= UINT64_C(1) << (h % 64);
        }
    }
    for (int i = 0; i < d->npairs; i++) {
        if (brw_chunk_check(x->f, rg, d->other[i], c[i])) bad = -1;
        brw_chunk_done(c[i]);
    }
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

/* Room for what the filters find in each row group. */
static int alloc_pre(x_query *x)
{
    size_t words = 0, nc = (size_t)x->ncols;
    for (uint32_t t = 0; t < x->nrgs; t++) words += brw_blocks(brw_rg_rows(x->f, x->rgs[t])) * BRW_BLOCK_WORDS;
    x_pre *pre = brw_alloc(&x->arena, x->nrgs * sizeof *pre);
    const brw_chunk **chunk = brw_alloc(&x->arena, x->nrgs * nc * sizeof *chunk);
    bool *used = brw_alloc(&x->arena, x->nrgs * nc * sizeof *used);
    uint64_t *mask = brw_alloc_raw(&x->arena, words * 8);
    if (!pre || !chunk || !used || !mask) return -1;
    for (uint32_t t = 0; t < x->nrgs; t++) {
        pre[t] = (x_pre){ .mask = mask, .used = used + t * nc, .chunk = chunk + t * nc };
        mask += brw_blocks(brw_rg_rows(x->f, x->rgs[t])) * BRW_BLOCK_WORDS;
    }
    x->pre = pre;
    x->npre = x->ncols;
    return 0;
}

static int by_share(const void *a, const void *b)
{
    const x_dim *x = *(x_dim *const *)a, *y = *(x_dim *const *)b;
    return x->share != y->share ? (x->share > y->share) - (x->share < y->share) : (x > y) - (x < y);
}

/* The filters that did not run yet go by how much they leave out. */
static void sort_filters(x_query *x)
{
    if (x->nfilters > x->npre_filters) qsort(x->filters + x->npre_filters, (size_t)(x->nfilters - x->npre_filters), sizeof *x->filters, by_share);
}

/* Run the filters of the facts that are known, and learn which join keys are left when these are few. */
static int look_at_facts(loader *l)
{
    x_query *x = l->x;
    bool all = brw_filter_none(&x->filter) && x->nfilters == 0;
    if ((all && x->rows > brw_num_rows(l->f) / MANY_TIMES) || brw_num_rows(l->f) < LARGE_DIM || (x->q->flags & (BRW_Q_NO_LATE | BRW_Q_NO_PUSHDOWN))) return 0;
    int nw = brw_workers(x->q->nthreads);
    scouts s = { .l = l };
    s.worker = brw_alloc(&l->arena, (size_t)nw * sizeof *s.worker);
    s.seen = brw_alloc(&l->arena, (size_t)nw * sizeof *s.seen);
    s.min = brw_alloc(&l->arena, x->nrgs * sizeof *s.min);
    s.max = brw_alloc(&l->arena, x->nrgs * sizeof *s.max);
    if (!s.worker || !s.seen || !s.min || !s.max) return -1;
    if (!x->pre || x->nfilters > x->npre_filters) {
        if (!x->pre && alloc_pre(x)) return -1;
        sort_filters(x);
        brw_parallel(x->q->nthreads, x->nrgs, scout_task, &s);
        for (int i = 0; i < nw; i++) if (s.worker[i]) free_scout(s.worker[i]);
        if (atomic_load(&x->failed)) return brw_fail("%s", x->error);
        x->npre_filters = x->nfilters;
    }
    size_t left = 0;
    for (uint32_t t = 0; t < x->nrgs; t++) left += x->pre[t].left;
    if (left > brw_num_rows(l->f) / MANY_TIMES) return 0;

    uint64_t bits = 4096;
    while (bits < 16 * left) bits *= 2;
    l->mask = bits - 1;
    if (!(l->seen = brw_alloc(&l->arena, bits / 8))) return -1;
    brw_parallel(x->q->nthreads, x->nrgs, mark_task, &s);
    for (int i = 0; i < nw; i++) {
        for (size_t k = 0; s.seen[i] && k < bits / 64; k++) l->seen[k] |= s.seen[i][k];
        free(s.seen[i]);
    }
    if (atomic_load(&x->failed)) return brw_fail("%s", x->error);
    if (text_key(l->d)) return 0;
    l->bounded = true;
    l->min = INT64_MAX;
    l->max = INT64_MIN;
    for (uint32_t t = 0; t < x->nrgs; t++) {
        l->min = s.min[t] < l->min ? s.min[t] : l->min;
        l->max = s.max[t] > l->max ? s.max[t] : l->max;
    }
    return 0;
}

/* ---- one table ---- */

/* Whether keys, aggregates or expressions read a column of this table, or of one that is joined to it. */
static bool is_wanted(const x_query *x, const x_dim *d)
{
    for (int j = 0; j < x->njoined; j++)
        for (int t = x->joined[j].table; t >= 0; t = x->dim[t].up) if (&x->dim[t] == d) return true;
    return false;
}

/* Which tables are joined to this one, and which of its columns are read. */
static int plan_table(loader *l, bool rows_matter)
{
    x_query *x = l->x;
    x_dim *d = l->d;
    int me = (int)(d - x->dim);
    l->kid = brw_alloc(&l->arena, (size_t)x->ndims * sizeof *l->kid);
    l->keep = brw_alloc(&l->arena, (size_t)x->ndims * sizeof *l->keep);
    l->kid_use = brw_alloc(&l->arena, (size_t)x->ndims * sizeof *l->kid_use);
    l->own = brw_alloc(&l->arena, (size_t)x->njoined * sizeof *l->own);
    l->cond = brw_alloc(&l->arena, (size_t)x->njoined * sizeof *l->cond);
    if (!l->kid || !l->keep || !l->kid_use || !l->own || !l->cond) return -1;
    for (int i = 0; i < x->ndims; i++) {
        x_dim *kid = &x->dim[i];
        bool many = !kid->unique && !only_tests(kid);
        if (kid->up != me) continue;
        l->keep[l->nkids] = rows_matter && (many || is_wanted(x, kid));
        if (kid->join->kind == BRW_JOIN_LEFT && !l->keep[l->nkids]) continue;       /* it changes nothing */
        l->kid[l->nkids++] = kid;
    }
    int nw = brw_workers(x->q->nthreads), more = 0;
    for (int j = 0; j < x->njoined; j++) {
        const x_joined *c = &x->joined[j];
        if (c->table != me) continue;
        if (c->col != NONE) { l->own[l->nown++] = j; continue; }
        l->cond[l->nconds++] = j;
        more += c->cond.ncols;
    }
    d->key_use = d->filter.ncols;
    l->own_use = d->key_use + d->npairs;
    for (int k = 0; k < l->nkids; k++) { l->kid_use[k] = l->own_use; l->own_use += l->kid[k]->npairs; }
    d->nuses = l->own_use + l->nown + more;
    d->use = brw_alloc(&x->arena, (size_t)d->nuses * sizeof *d->use);
    d->used = brw_alloc(&x->arena, (size_t)d->nheaps * (size_t)d->nuses);
    l->work = brw_alloc(&l->arena, (size_t)nw * sizeof *l->work);
    l->cond_work = brw_alloc(&l->arena, (size_t)l->nconds * (size_t)nw * sizeof *l->cond_work);
    l->piece = brw_alloc(&l->arena, (size_t)d->nheaps * sizeof *l->piece);
    if (!d->use || !d->used || !l->work || !l->cond_work || !l->piece) return -1;
    for (int i = 0; i < nw; i++) if (brw_filter_work(&d->filter, &l->work[i], &l->arena)) return -1;
    memcpy(d->use, d->filter.col, (size_t)d->filter.ncols * sizeof *d->use);
    memcpy(d->use + d->key_use, d->own, (size_t)d->npairs * sizeof *d->use);
    for (int k = 0; k < l->nkids; k++) memcpy(d->use + l->kid_use[k], l->kid[k]->other, (size_t)l->kid[k]->npairs * sizeof *d->use);
    for (int i = 0; i < l->nown; i++) d->use[l->own_use + i] = x->joined[l->own[i]].col;
    for (int k = 0, at = l->own_use + l->nown; k < l->nconds; k++) {
        const brw_filter *f = &x->joined[l->cond[k]].cond;
        memcpy(d->use + at, f->col, (size_t)f->ncols * sizeof *d->use);
        at += f->ncols;
        for (int i = 0; i < nw; i++) if (brw_filter_work(f, &l->cond_work[k * nw + i], &l->arena)) return -1;
    }
    l->width = 2 * sizeof(brw_sv) + 4 * (3 + (size_t)l->nkids);          /* the key twice, the row's number and those of its key and matches */
    for (int j = 0; j < x->njoined; j++) {
        int t = x->joined[j].table;
        while (t >= 0 && t != me) t = x->dim[t].up;
        if (t == me) l->width += x->joined[j].col == NONE ? 1 : x->joined[j].type->cls == BRW_CLS_STR ? sizeof(brw_sv) : 8;
    }
    return 0;
}

/* The numbers of the join keys, and the rows of each. */
static int number_keys(loader *l)
{
    x_query *x = l->x;
    x_dim *d = l->d;
    bool str = text_key(d);
    size_t size = str ? sizeof(brw_sv) : 8, n = brw_max(d->n, 1);
    uint32_t *id = brw_alloc_raw(&l->arena, n * sizeof *id);
    uint8_t *key = brw_alloc_raw(&l->arena, n * size);
    if (!id || !key) return -1;
    for (uint32_t rg = 0; rg < d->nheaps; rg++) {
        const piece *p = &l->piece[rg];
        if (p->n == 0) continue;
        if (!p->from) memcpy(key + p->at * size, str ? (const void *)p->str : p->num, p->n * size);
        else if (str) for (uint32_t i = 0; i < p->n; i++) ((brw_sv *)(void *)key)[p->at + i] = p->str[p->from[i]];
        else for (uint32_t i = 0; i < p->n; i++) ((uint64_t *)(void *)key)[p->at + i] = p->num[p->from[i]];
    }
    if (str ? number_strs(x, d, (const brw_sv *)(void *)key, id) : number_ints(x, d, (const uint64_t *)(void *)key, id)) return -1;
    return list_rows(x, d, id);
}

/* About how many of the rows that this table is joined to have a match: as many as there are rows here that satisfy its predicates and
 * those of the tables that are joined to it, for the other side has every key about as often. */
static double share_of(const loader *l)
{
    double passed = 0, tried = 1, matched = 1;
    for (uint32_t rg = 0; rg < l->d->nheaps; rg++) {
        const piece *p = &l->piece[rg];
        passed += p->passed;
        tried += p->at;
        matched += p->nrows;
    }
    if (l->d->join->kind == BRW_JOIN_NOT_IN) tried = matched;
    double share = passed / (double)brw_max(brw_num_rows(l->f), 1) * (matched / tried);
    return l->d->join->kind > BRW_JOIN_SEMI ? 1 - share : share;
}

/* The smallest and the largest value of a column that keys or aggregates read. */
static void set_range(x_query *x, int j)
{
    x_joined *c = &x->joined[j];
    const x_dim *d = &x->dim[c->top];
    if (c->type->cls != BRW_CLS_I64 || !d->num[j]) return;
    for (uint32_t i = 0; i < d->n; i++) {
        if (d->null[j] && d->null[j][i]) continue;
        int64_t v = (int64_t)d->num[j][i];
        c->min = c->any && c->min < v ? c->min : v;
        c->max = c->any && c->max > v ? c->max : v;
        c->any = true;
    }
}

/* A bit for each number between the smallest and the largest join key, and one that is never set. */
static int set_bits(x_query *x, x_dim *d)
{
    uint64_t span = (uint64_t)d->max - (uint64_t)d->min;
    if (!d->direct && (!d->ints.id || span > MOST_BITS)) return 0;
    if (!(d->bits = brw_alloc(&x->arena, (size_t)(span / 64 + 2) * 8))) return -1;
    if (d->direct) {
        for (uint64_t i = 0; i <= span; i++) d->bits[i / 64] |= (uint64_t)(d->direct[i] != NONE) << (i % 64);
    } else {
        for (uint64_t at = 0; at <= d->ints.mask; at++) {
            uint64_t i = d->ints.key[at] - (uint64_t)d->min;
            if (d->ints.id[at] != NONE) d->bits[i / 64] |= UINT64_C(1) << (i % 64);
        }
    }
    d->dense = d->nkeys == span + 1;
    return 0;
}

/* A bit for each hash of a join key. */
static int make_maybe(x_query *x, x_dim *d)
{
    uint64_t bits = 4096;
    while (bits < (uint64_t)MAYBE_BITS * d->nkeys && bits < UINT64_C(1) << 32) bits *= 2;
    if (!(d->maybe = brw_alloc(&x->arena, bits / 8))) return -1;
    d->maybe_mask = bits - 1;
    for (uint64_t at = 0; at <= d->ints.mask; at++) {
        uint64_t h = brw_mix(d->ints.key[at]) >> 32 & d->maybe_mask;
        if (d->ints.id[at] != NONE) d->maybe[h / 64] |= UINT64_C(1) << (h % 64);
    }
    return 0;
}

static int add_filter(x_query *x, x_dim *d)
{
    d->filters = true;
    x->filters[x->nfilters++] = d;
    return set_bits(x, d);
}

/* Of a table that is joined to the facts: what it does. */
static int set_role(x_query *x, x_dim *d)
{
    bool many = !d->unique && !only_tests(d);
    bool near = d->direct || (d->ints.id && (uint64_t)d->max - (uint64_t)d->min <= MOST_BITS);
    d->walks = !only_tests(d) && (many || is_wanted(x, d));
    if (d->walks) x->walks[x->nwalks++] = d;
    if (only_tests(d) || (d->join->kind == BRW_JOIN_INNER && (!d->walks || d->n == 0 || d->share < (near ? FILTER_SHARE : FAR_SHARE)))) if (add_filter(x, d)) return -1;
    double match = d->join->kind > BRW_JOIN_SEMI ? 1 - d->share : d->share;
    return d->ints.id && !d->bits && match < MAYBE_SHARE ? make_maybe(x, d) : 0;
}

static int read_table(loader *l, bool rows_matter)
{
    x_query *x = l->x;
    x_dim *d = l->d;
    size_t nj = brw_max((size_t)x->njoined, 1);
    d->nheaps = brw_num_rgs(l->f);
    d->heap = brw_alloc(&x->arena, brw_max(d->nheaps, 1) * sizeof *d->heap);
    d->num = brw_alloc(&x->arena, nj * sizeof *d->num);
    d->str = brw_alloc(&x->arena, nj * sizeof *d->str);
    d->null = brw_alloc(&x->arena, nj * sizeof *d->null);
    d->holds = brw_alloc(&x->arena, nj * sizeof *d->holds);
    if (!d->heap || !d->num || !d->str || !d->null || !d->holds) return -1;
    if (brw_filter_compile(&d->filter, l->f, d->join->preds, d->join->npreds, &x->arena) || plan_table(l, rows_matter)) return -1;
    if (x->nrgs == 0) return 0;         /* no fact is left that could have a match */
    if (d->up < 0 && look_at_facts(l)) return -1;

    brw_parallel(x->q->nthreads, d->nheaps, find_task, l);
    if (atomic_load(&x->failed)) return brw_fail("%s", x->error);
    double share = d->up < 0 ? share_of(l) : 0;
    d->no_rows = true;
    for (uint32_t rg = 0; rg < d->nheaps; rg++) {
        piece *p = &l->piece[rg];
        p->at = d->n;
        d->n += p->n;
        d->no_rows &= p->passed == 0;
        d->null_key |= p->null_key;
    }
    if (alloc_columns(l)) return -1;
    brw_parallel(x->q->nthreads, d->nheaps, read_task, l);
    if (atomic_load(&x->failed)) return brw_fail("%s", x->error);
    if (number_keys(l)) return -1;
    d->share = share;
    return d->up < 0 ? set_role(x, d) : 0;
}

static int column_range(const brw_file *f, uint32_t col, int64_t *min, int64_t *max)
{
    bool any = false;
    for (uint32_t rg = 0; rg < brw_num_rgs(f); rg++) {
        const brw_zone *z = brw_file_zone(f, rg, col);
        if (!(z->flags & BRW_ZONE_VALID)) continue;
        int64_t mn = (int64_t)z->min, mx = (int64_t)z->max;
        *min = any && *min < mn ? *min : mn;
        *max = any && *max > mx ? *max : mx;
        any = true;
    }
    return any;
}

/* The file and the column that a table is joined to. */
static const brw_file *other_side(const x_query *x, const x_dim *d) { return d->up < 0 ? x->f : x->dim[d->up].join->file; }

static int load_table(x_query *x, x_dim *d, bool rows_matter)
{
    const brw_file *other = other_side(x, d);
    loader l = { .x = x, .d = d, .f = d->join->file, .left = brw_file_col(other, d->other[0]), .key = brw_file_col(d->join->file, d->own[0]) };
    if (l.left->cls == BRW_CLS_I64 && d->npairs == 1)
        l.bounded = d->up < 0 ? brw_x_int_range(x, d->cols[0], &l.min, &l.max) : column_range(other, d->other[0], &l.min, &l.max);
    int bad = read_table(&l, rows_matter);
    for (uint32_t rg = 0; l.piece && rg < d->nheaps; rg++) brw_arena_free(&l.piece[rg].arena);
    brw_arena_free(&l.arena);
    return bad;
}

/* ---- the join keys ---- */

static int check_types(const x_query *x, const x_dim *d, int pair)
{
    const brw_col *a = brw_file_col(other_side(x, d), d->other[pair]), *b = brw_file_col(d->join->file, d->own[pair]);
    const brw_col *no = a->cls == BRW_CLS_F64 || a->xform == BRW_XF_F32 || a->is_null ? a : b->cls == BRW_CLS_F64 || b->xform == BRW_XF_F32 || b->is_null ? b : NULL;
    if (no) return brw_fail("join: column '%s' of type '%s' cannot be a join key: these are integers, decimals, times, booleans or strings", no->name, no->format);
    if (!same_kind(a, b))
        return brw_fail("join: column '%s' of type '%s' and column '%s' of type '%s' do not go together", a->name, a->format, b->name, b->format);
    return 0;
}

/* The smallest and the largest number of a pair of columns, on both sides together. 0 and -1 when there is none. */
static void pair_range(const x_query *x, const x_dim *d, int pair, brw_i128 *min, brw_i128 *max)
{
    bool any = false;
    *min = 0;
    *max = -1;
    for (int side = 0; side < 2; side++) {
        const brw_file *f = side ? d->join->file : other_side(x, d);
        uint32_t col = side ? d->own[pair] : d->other[pair];
        brw_i128 bias = brw_file_col(f, col)->xform == BRW_XF_U64 ? (brw_i128)1 << 63 : 0;
        int64_t mn, mx;
        if (!(side || d->up >= 0 ? column_range(f, col, &mn, &mx) : brw_x_int_range(x, d->cols[pair], &mn, &mx))) continue;
        *min = any && *min < mn + bias ? *min : mn + bias;
        *max = any && *max > mx + bias ? *max : mx + bias;
        any = true;
    }
}

/* Add a pair to the key. It numbers the combinations of the values of several columns, which the zone maps bound. Example: for a store
 * in 1 to 50 and a day in 100 to 465, the key is (store - 1) * 366 + (day - 100). So the keys of two rows are equal when all of their
 * columns are. `*count` is how many numbers there are. False when there would be too many, or when the columns have strings. */
static bool pack_pair(const x_query *x, x_dim *d, int pair, uint64_t *count)
{
    const brw_col *a = brw_file_col(other_side(x, d), d->other[pair]), *b = brw_file_col(d->join->file, d->own[pair]);
    if (a->cls != BRW_CLS_I64) return false;
    brw_i128 min, max;
    pair_range(x, d, pair, &min, &max);
    unsigned __int128 span = (unsigned __int128)(max - min) + 1;
    if (span > MOST_KEYS / *count) return false;
    d->unit[pair] = *count;
    /* As nodes hold it, a uint64 is the number - 2^63. */
    d->base[0] += ((a->xform == BRW_XF_U64 ? UINT64_C(1) << 63 : 0) - (uint64_t)min) * *count;
    d->base[1] += ((b->xform == BRW_XF_U64 ? UINT64_C(1) << 63 : 0) - (uint64_t)min) * *count;
    *count *= span ? (uint64_t)span : 1;
    return true;
}

/* Whether each row of the result has a row of this table. */
static bool always_there(const x_query *x, int i)
{
    for (; i >= 0; i = x->dim[i].up) if (x->dim[i].join->kind != BRW_JOIN_INNER) return false;
    return true;
}

/* When the key is a hash, its columns are compared after the joins. */
static int check_pair(x_query *x, const x_dim *d, int pair)
{
    brw_expr *e = brw_alloc(&x->arena, 3 * sizeof *e);
    if (!e) return -1;
    e[0] = (brw_expr){ .op = BRW_X_COL, .table = d->up + 1, .col = (int32_t)d->other[pair] };
    e[1] = (brw_expr){ .op = BRW_X_COL, .table = (int32_t)(d - x->dim) + 1, .col = (int32_t)d->own[pair] };
    e[2] = (brw_expr){ .op = BRW_X_CMP, .col = BRW_OP_EQ };
    x->where[x->nchecks].expr = e;
    x->where[x->nchecks++].n = 3;
    return 0;
}

int brw_x_join_plan(x_query *x, int i)
{
    x_dim *d = &x->dim[i];
    const brw_join *j = d->join;
    if (j->nmore >= MOST_PAIRS) return brw_fail("join %d: %d pairs of columns; there can be %d", i, j->nmore + 1, MOST_PAIRS);
    if (brw_num_rows(j->file) >= UNSEEN) return brw_fail("join: a joined table has too many rows");
    if (j->nmore && j->kind == BRW_JOIN_NOT_IN) return brw_fail("join %d: a NOT_IN on several columns", i);
    size_t n = (size_t)j->nmore + 1;
    d->npairs = (int)n;
    d->other = brw_alloc(&x->arena, n * sizeof *d->other);
    d->own = brw_alloc(&x->arena, n * sizeof *d->own);
    d->cols = brw_alloc(&x->arena, n * sizeof *d->cols);
    d->unit = brw_alloc(&x->arena, n * sizeof *d->unit);
    if (!d->other || !d->own || !d->cols || !d->unit) return -1;
    for (int p = 0; p < d->npairs; p++) {
        d->other[p] = (uint32_t)(p ? j->more[2 * p - 2] : j->col);
        d->own[p] = (uint32_t)(p ? j->more[2 * p - 1] : j->key);
        if (check_types(x, d, p)) return -1;
        if (d->up < 0 && (d->cols[p] = brw_x_use_column(x, 0, (int32_t)d->other[p], "a join on")) < 0) return -1;
    }
    uint64_t count = 1;
    for (int p = 0; n > 1 && p < d->npairs && !d->hashed; p++) d->hashed = !pack_pair(x, d, p, &count);
    if (d->hashed) {
        if (!always_there(x, i))
            return brw_fail("join %d: several pairs of columns, of which one has strings or numbers that are too far apart, are possible only for an inner join that is not below a join of another kind", i);
        d->base[0] = d->base[1] = 0;
        for (int p = 0; p < d->npairs; p++) if (check_pair(x, d, p)) return -1;
    }
    for (int p = 0; d->up < 0 && p < d->npairs; p++) {
        if (d->npairs > 1) x->col[d->cols[p]].values = true;
        else x->col[d->cols[p]].codes = true;
    }
    return 0;
}

/* ---- all tables ---- */

static int top_of(const x_query *x, int i)
{
    while (x->dim[i].up >= 0) i = x->dim[i].up;
    return i;
}

/* Whether the rows of a table matter, or only whether there is one: not when it is joined to one that only tests. */
static bool rows_matter(const x_query *x, int i)
{
    for (; i >= 0; i = x->dim[i].up) if (only_tests(&x->dim[i])) return false;
    return true;
}

static int by_rows(const void *a, const void *b)
{
    const x_dim *x = *(x_dim *const *)a, *y = *(x_dim *const *)b;
    uint64_t n = brw_num_rows(x->join->file), m = brw_num_rows(y->join->file);
    return n != m ? (n > m) - (n < m) : (x > y) - (x < y);
}

/* First those that have at most one row for each fact, for the vectors stay small. */
static int by_growth(const void *a, const void *b)
{
    const x_dim *x = *(x_dim *const *)a, *y = *(x_dim *const *)b;
    return x->unique != y->unique ? y->unique - x->unique : by_share(a, b);
}

int brw_x_join_load(x_query *x)
{
    size_t n = (size_t)x->ndims;
    x_dim **top = brw_alloc(&x->arena, n * sizeof *top);
    x->filters = brw_alloc(&x->arena, n * sizeof *x->filters);
    x->walks = brw_alloc(&x->arena, n * sizeof *x->walks);
    if (!top || !x->filters || !x->walks) return -1;
    size_t ntop = 0;
    for (int i = 0; i < x->ndims; i++) {
        if (x->dim[i].up < 0) top[ntop++] = &x->dim[i];
    }
    for (int j = 0; j < x->njoined; j++) x->joined[j].top = top_of(x, x->joined[j].table);
    /* The small ones first: when they leave few facts, less is kept of the large ones. */
    qsort(top, ntop, sizeof *top, by_rows);
    for (size_t t = 0; t < ntop; t++)
        for (int i = x->ndims; i-- > 0;)                /* a table comes after the one that it is joined to */
            if (&x->dim[top_of(x, i)] == top[t] && load_table(x, &x->dim[i], rows_matter(x, i))) return -1;
    for (int j = 0; j < x->njoined; j++) set_range(x, j);
    /* When a fact may have several matches in a table, facts without any there go before others are looked up. Tables with one match at
     * most come first in the walks, and a filter would only look up the same key twice. */
    bool several = false;
    for (int i = 0; i < x->nwalks; i++) several |= !x->walks[i]->unique;
    for (int i = 0; several && x->nwalks > 1 && i < x->nwalks; i++)
        if (!x->walks[i]->unique && !x->walks[i]->filters && x->walks[i]->join->kind == BRW_JOIN_INNER && add_filter(x, x->walks[i])) return -1;
    sort_filters(x);
    if (x->nwalks) qsort(x->walks, (size_t)x->nwalks, sizeof *x->walks, by_growth);
    return 0;
}

uint64_t brw_x_join_bytes(const x_query *x)
{
    uint64_t bytes = 0;
    for (int i = 0; i < x->ndims; i++) {
        const x_dim *d = &x->dim[i];
        for (uint32_t rg = 0; d->used && rg < d->nheaps; rg++)
            for (int u = 0; u < d->nuses; u++) if (d->used[(size_t)rg * (size_t)d->nuses + (size_t)u]) bytes += brw_chunk_bytes(d->join->file, rg, d->use[u]);
    }
    return bytes;
}

void brw_x_join_free(x_query *x)
{
    for (int i = 0; x->dim && i < x->ndims; i++)
        for (uint32_t rg = 0; x->dim[i].heap && rg < x->dim[i].nheaps; rg++) brw_heap_free(&x->dim[i].heap[rg]);
}

/* ---- matching rows of facts ---- */

int brw_x_join_init(x_worker *w)
{
    const x_query *x = w->x;
    size_t n = (size_t)x->ndims, nw = (size_t)x->nwalks;
    if (x->nchecks && !(w->kept = brw_alloc_raw(&w->arena, (nw + 1) * VEC * sizeof *w->kept))) return -1;
    if (n == 0) return 0;
    w->join_map = brw_alloc(&w->arena, n * sizeof *w->join_map);
    w->join_rg = brw_alloc(&w->arena, n * sizeof *w->join_rg);
    w->dim_row = brw_alloc(&w->arena, n * sizeof *w->dim_row);
    w->level = brw_alloc_raw(&w->arena, nw * sizeof *w->level);
    w->match = brw_alloc_raw(&w->arena, brw_blocks(brw_rg_size(x->f)) * BRW_BLOCK / 8);
    if (!w->join_map || !w->join_rg || !w->dim_row || !w->level || !w->match) return -1;
    for (size_t i = 0; i < nw; i++) {
        x_level *l = &w->level[i];
        l->in.n = l->at = l->k = 0;
        l->before = brw_alloc(&w->arena, i * sizeof *l->before);
        l->others = brw_alloc_raw(&w->arena, i * sizeof *l->others);
        if (!l->before || !l->others) return -1;
    }
    return 0;
}

/* The map from the entries of a dictionary to the numbers of join keys, for this row group. NULL on error. */
static uint32_t *map_of(x_worker *w, const x_dim *d, const brw_node *nd)
{
    size_t i = (size_t)(d - w->x->dim);
    if (!w->join_map[i] && !(w->join_map[i] = brw_alloc_raw(&w->arena, BRW_MAX_DICT * sizeof **w->join_map))) return NULL;
    if (w->join_rg[i] != w->rg + 1) for (uint32_t e = 0; e < nd->u.dict.size; e++) w->join_map[i][e] = UNSEEN;
    w->join_rg[i] = w->rg + 1;
    return w->join_map[i];
}

int brw_x_join_begin(x_worker *w)
{
    for (int i = 0; i < w->x->nwalks; i++) {
        const x_dim *d = w->x->walks[i];
        const brw_chunk *c = NULL;
        for (int p = d->npairs; p-- > 0;) if (!(c = brw_x_chunk(w, d->cols[p]))) return -1;
        if (d->npairs == 1 && c->root && c->root->enc == BRW_ENC_DICT && !map_of(w, d, c->root)) return -1;
    }
    for (int i = 0; i < w->x->nchecks; i++) if (brw_x_open(w, w->x->check[i])) return -1;
    return 0;
}

/* find_keys for a join on several columns. */
static void find_packed(x_worker *w, const x_dim *d, const x_vec *v, uint32_t *id)
{
    uint64_t key[VEC];
    uint16_t null[VEC];
    for (int p = 0; p < d->npairs; p++) if (!w->chunk[d->cols[p]]->root) { memset(id, 0xff, v->n * sizeof *id); return; }
    for (size_t i = 0; i < v->n; i++) key[i] = d->base[0];
    for (int p = 0; p < d->npairs; p++) {
        int c = d->cols[p];
        if (w->chunk[c]->root->cls == BRW_CLS_STR) { hash_strs(key, brw_x_str(w, c, v), v->n); continue; }
        const uint64_t *value = brw_x_num(w, c, v), unit = d->unit[p];
        if (d->hashed) hash_nums(key, value, bias_of(w->x->f, d->other[p]), v->n);
        else for (size_t i = 0; i < v->n; i++) key[i] += unit * value[i];
    }
    find_ints(d, key, v->n, id);
    for (int p = 0; p < d->npairs; p++) {
        size_t n = brw_x_nulls(w, d->cols[p], v, null);
        for (size_t i = 0; i < n; i++) id[null[i]] = NONE;
    }
}

/* The number of the join key of each row, or NONE. The chunk is open, and the map is there for a dictionary. */
static void find_keys(x_worker *w, const x_dim *d, const x_vec *v, uint32_t *id)
{
    if (d->npairs > 1) { find_packed(w, d, v, id); return; }
    int c = d->cols[0];
    const brw_node *nd = w->chunk[c]->root;
    if (!nd) { memset(id, 0xff, v->n * sizeof *id); return; }
    if (nd->enc == BRW_ENC_DICT) {
        uint32_t *map = w->join_map[d - w->x->dim], unseen = 0;
        brw_x_codes(w, c, v, id);
        for (size_t i = 0; i < v->n; i++) unseen |= map[id[i]] == UNSEEN;
        for (size_t i = 0; unseen && i < v->n; i++) {
            uint32_t e = id[i];
            if (map[e] != UNSEEN) continue;
            if (nd->cls == BRW_CLS_STR) find_strs(d, &nd->u.dict.sv[e], 1, &map[e], NULL);
            else find_ints(d, &nd->u.dict.val[e], 1, &map[e]);
        }
        for (size_t i = 0; i < v->n; i++) id[i] = map[id[i]];
    } else if (nd->cls == BRW_CLS_STR) {
        find_strs(d, brw_x_str(w, c, v), v->n, id, NULL);
    } else {
        find_ints(d, brw_x_num(w, c, v), v->n, id);
    }
    uint16_t null[VEC];
    size_t n = brw_x_nulls(w, c, v, null);
    for (size_t i = 0; i < n; i++) id[null[i]] = NONE;
}

/* ---- as a filter ---- */

/* Whether none (0), some (1) or all (2) of the bits [from, to] are set. */
static int bits_between(const uint64_t *bits, uint64_t from, uint64_t to)
{
    bool any = false, all = true;
    for (uint64_t i = from / 64; i <= to / 64 && (all || !any); i++) {
        uint64_t in = ~UINT64_C(0);
        if (i == from / 64) in &= ~UINT64_C(0) << (from % 64);
        if (i == to / 64) in &= ~UINT64_C(0) >> (63 - to % 64);
        any |= (bits[i] & in) != 0;
        all &= (bits[i] & in) == in;
    }
    return all ? 2 : any;
}

/* What the zone map of the join column says about its values: 0 none has a match, 1 unknown, 2 every one has. */
static int zone_says(const x_worker *w, const x_dim *d, const brw_zone *z)
{
    if (d->nkeys == 0 || z->nulls == w->rows) return 0;
    if (d->npairs > 1) return 1;
    if (w->x->col[d->cols[0]].type->cls != BRW_CLS_I64 || !(z->flags & BRW_ZONE_VALID) || (w->x->q->flags & BRW_Q_NO_ZONEMAP)) return 1;
    int64_t mn = (int64_t)z->min, mx = (int64_t)z->max;
    if (mx < d->min || mn > d->max) return 0;
    if (!d->bits) return 1;
    int says = bits_between(d->bits, (uint64_t)brw_max(mn, d->min) - (uint64_t)d->min, (uint64_t)brw_min(mx, d->max) - (uint64_t)d->min);
    return says == 2 && (mn < d->min || mx > d->max) ? 1 : says;
}

/* Where so many rows of a block are left, all of it is read, and otherwise only these rows. */
#define WHOLE_BLOCK 96

/* When the join keys lie in a small part of the range of the values, a comparison with this range comes first. It reads packed data.
 * Example: the days of one year among those of seven. False when nothing is left to test. */
static bool match_range(x_worker *w, const x_dim *d, const brw_node *nd, const brw_zone *z)
{
    double all = (double)(int64_t)z->max - (double)(int64_t)z->min, some = (double)d->max - (double)d->min;
    if (some * 2 > all && !(d->dense && (d->min > (int64_t)z->min || d->max < (int64_t)z->max))) return true;
    const brw_cpred range = { .dom = BRW_DOM_I64, .kind = BRW_P_RANGE, .lo = d->min, .hi = d->max };
    brw_num_mask(nd, &range, 0, w->blocks, w->mask, w->match);
    if (d->dense) return false;
    for (size_t i = 0; i < brw_words(w->rows); i++) w->mask[i] &= w->match[i];
    return true;
}

/* Which values are join keys, with a bit for each number. Only rows of the mask count. */
static void match_ints(x_worker *w, const x_dim *d, const brw_node *nd)
{
    const uint64_t min = (uint64_t)d->min, end = (uint64_t)d->max - min + 1, *bits = d->bits;       /* bit `end` is never set */
    uint32_t idx[VEC];
    uint8_t hit[VEC];
    uint64_t *v = w->block_num;
    for (size_t b = 0; b < w->blocks; b++) {
        uint64_t *out = w->match + b * BRW_BLOCK_WORDS;
        size_t rows = brw_block_len(w->rows, b), n = bm_count(w->mask + b * BRW_BLOCK_WORDS, rows);
        memset(out, 0, BRW_BLOCK / 8);
        if (n == 0) continue;
        bool whole = n >= WHOLE_BLOCK || n == rows;
        if (whole) {
            brw_num_decode(nd, b, 1, v);
            n = rows;
        } else {
            brw_x_rows_in_block(w, b, idx);
            brw_num_gather(nd, idx, n, v);
        }
        for (size_t i = 0; i < n; i++) v[i] = v[i] - min < end ? v[i] - min : end;
        for (size_t i = 0; i < n; i++) hit[i] = bits[v[i] / 64] >> (v[i] % 64) & 1;
        if (whole) {
            memset(hit + n, 0, VEC - n);
            brw_x_pack_bytes(hit, out);
        } else {
            for (size_t i = 0; i < n; i++) out[idx[i] % BRW_BLOCK / 64] |= (uint64_t)hit[i] << (idx[i] % 64);
        }
    }
}

/* The same for any other column, one key after the other. */
static void match_keys(x_worker *w, const x_dim *d)
{
    uint32_t idx[VEC], id[VEC];
    for (size_t b = 0; b < w->blocks; b++) {
        uint64_t *out = w->match + b * BRW_BLOCK_WORDS;
        x_vec v = { .n = (uint32_t)brw_x_rows_in_block(w, b, idx), .block = (uint32_t)b };
        memset(out, 0, BRW_BLOCK / 8);
        if (v.n == 0) continue;
        v.idx = v.n == brw_block_len(w->rows, b) ? NULL : idx;
        brw_x_turn(w);
        find_keys(w, d, &v, id);
        if (!v.idx) {
            uint8_t hit[VEC] = { 0 };
            for (uint32_t i = 0; i < v.n; i++) hit[i] = id[i] != NONE;
            brw_x_pack_bytes(hit, out);
            continue;
        }
        for (uint32_t i = 0; i < v.n; i++) out[idx[i] % BRW_BLOCK / 64] |= (uint64_t)(id[i] != NONE) << (idx[i] % 64);
    }
}

/* Find which rows of the mask have a match: w->match. Rows without a key may have one there, unless the key has several columns. When only rows with a match stay, others may go from the mask here. 0 or -1. */
static int find_matches(x_worker *w, const x_dim *d, const brw_chunk *c, const brw_zone *z, bool with)
{
    if (d->npairs > 1) { match_keys(w, d); return 0; }
    const brw_node *nd = c->root;
    bool plain = w->x->q->flags & BRW_Q_NO_PUSHDOWN;
    if (nd->enc == BRW_ENC_DICT) {
        uint32_t *map = map_of(w, d, nd), size = nd->u.dict.size;
        if (!map) return -1;
        if (!plain && size <= w->left) {
            uint8_t *hit = (uint8_t *)w->block_str;         /* it has room for 16 KB: more entries go one after the other */
            _Static_assert(sizeof w->block_str >= 16 * VEC, "room for the entries");
            if (size <= sizeof w->block_str) {
                if (nd->cls == BRW_CLS_STR) for (uint32_t i = 0; i < size; i += VEC) find_strs(d, nd->u.dict.sv + i, brw_min(size - i, VEC), map + i, NULL);
                else find_ints(d, nd->u.dict.val, size, map);
                for (uint32_t i = 0; i < size; i++) hit[i] = map[i] != NONE;
                brw_codes_mask(nd->kid[0], hit, size, 0, w->blocks, w->mask, w->match);
                return 0;
            }
        }
    } else if (d->bits && !plain) {
        if (!with || !(z->flags & BRW_ZONE_VALID) || match_range(w, d, nd, z)) match_ints(w, d, nd);
        return 0;
    }
    match_keys(w, d);
    return 0;
}

static int none_left(x_worker *w)
{
    w->left = 0;
    w->all = false;
    return 0;
}

static int filter_by(x_worker *w, const x_dim *d)
{
    int kind = d->join->kind;
    bool with = kind == BRW_JOIN_INNER || kind == BRW_JOIN_SEMI;        /* rows with a match stay, or those without one */
    if (kind == BRW_JOIN_NOT_IN && d->no_rows) return 0;
    if (kind == BRW_JOIN_NOT_IN && d->null_key) return none_left(w);
    const brw_zone *z = brw_file_zone(w->x->f, w->rg, d->other[0]);
    int says = zone_says(w, d, z);
    if (says == 0 && with) return none_left(w);
    if (says == 0 && (kind == BRW_JOIN_ANTI || z->nulls == 0)) return 0;
    if (says == 2 && z->nulls == 0) return with ? 0 : none_left(w);

    const brw_chunk *c = NULL;
    for (int p = d->npairs; p-- > 0;) {
        if (!(c = brw_x_chunk(w, d->cols[p]))) return -1;
        if (!c->root) return kind == BRW_JOIN_ANTI ? 0 : none_left(w);
    }
    size_t words = brw_words(w->rows), left = 0;
    if (w->all) {
        memset(w->mask, 0, (size_t)w->blocks * BRW_BLOCK / 8);
        brw_set_bits(w->mask, 0, w->rows);
        w->all = false;
    }
    if (says == 1 && find_matches(w, d, c, z, with)) return -1;
    if (says != 1) memset(w->match, says ? 0xff : 0, (size_t)w->blocks * BRW_BLOCK / 8);
    for (size_t i = 0; i < words; i++) {
        uint64_t valid = c->valid && d->npairs == 1 ? c->valid[i] : ~UINT64_C(0), match = w->match[i];
        w->mask[i] &= with ? match & valid : kind == BRW_JOIN_ANTI ? ~(match & valid) : ~match & valid;
        left += (size_t)__builtin_popcountll(w->mask[i]);
    }
    w->left = (uint32_t)left;
    w->all = left == w->rows;
    return 0;
}

int brw_x_join_filter(x_worker *w, int from)
{
    for (int i = from; i < w->x->nfilters && w->left > 0; i++) if (filter_by(w, w->x->filters[i])) return -1;
    return 0;
}

/* ---- row by row ---- */

static inline uint32_t row_at(const x_vec *v, uint32_t i) { return v->idx ? v->idx[i] : v->block * BRW_BLOCK + i; }

/* Begin with the rows in l->in. */
static void look_up(x_worker *w, int i)
{
    x_level *l = &w->level[i];
    const x_dim *d = w->x->walks[i];
    find_keys(w, d, &l->in, l->id);
    /* After a LEFT join, row n stands for no match. */
    if (d->join->kind == BRW_JOIN_LEFT && d->unique) for (uint32_t k = 0; k < l->in.n; k++) l->id[k] = l->id[k] == NONE ? d->n : l->id[k];
    for (int j = 0; j < i; j++) l->before[j] = w->dim_row[w->x->walks[j] - w->x->dim];
    l->at = l->k = 0;
}

/* The next rows that go on from table i, of those in l->in. */
static bool match_some(x_worker *w, int i, x_vec *out)
{
    x_level *l = &w->level[i];
    const x_dim *d = w->x->walks[i];
    const uint32_t **dim_row = &w->dim_row[d - w->x->dim];
    uint32_t n = 0, at = l->at, in = l->in.n, from[VEC];
    if (at >= in) return false;
    *out = l->in;
    if (d->unique) {
        uint32_t lost = 0;
        for (uint32_t k = 0; k < in; k++) lost |= l->id[k] == NONE;
        l->at = in;
        if (!lost) {                    /* mostly every row has its match */
            *dim_row = l->id;
            for (int j = 0; j < i; j++) w->dim_row[w->x->walks[j] - w->x->dim] = l->before[j];
            return true;
        }
        for (uint32_t k = 0; k < in; k++) { from[n] = k; l->row[n] = l->id[k]; n += l->id[k] != NONE; }
    }
    for (; !d->unique && at < in && n < VEC; at++) {
        uint32_t id = l->id[at];
        if (id == NONE) {
            if (d->join->kind == BRW_JOIN_LEFT) { from[n] = at; l->row[n++] = d->n; }
            continue;
        }
        uint32_t k = d->start[id] + l->k, stop = d->start[id + 1];
        for (; k < stop && n < VEC; k++) { from[n] = at; l->row[n++] = d->list[k]; }
        l->k = k < stop ? k - d->start[id] : 0;
        if (k < stop) break;            /* more of the same row next time */
    }
    if (!d->unique) l->at = at;
    if (n == 0) return false;
    for (uint32_t k = 0; k < n; k++) l->idx[k] = row_at(&l->in, from[k]);
    for (int j = 0; j < i; j++) {
        for (uint32_t k = 0; k < n; k++) l->others[j][k] = l->before[j][from[k]];
        w->dim_row[w->x->walks[j] - w->x->dim] = l->others[j];
    }
    *dim_row = l->row;
    brw_x_turn(w);                      /* these are other rows than those whose values were read */
    out->n = n;
    out->idx = l->idx;
    return true;
}

static bool next_from(x_worker *w, int i, x_vec *out)
{
    while (!match_some(w, i, out)) {
        if (i == 0 || !next_from(w, i - 1, &w->level[i].in)) return false;
        look_up(w, i);
    }
    return true;
}

void brw_x_join_start(x_worker *w, const x_vec *v)
{
    if (w->x->nwalks == 0) { w->given = *v; return; }
    for (int i = 1; i < w->x->nwalks; i++) w->level[i].in.n = w->level[i].at = 0;
    w->level[0].in = *v;
    look_up(w, 0);
}

/* Leave out the rows of v that do not satisfy x->check[i]. */
static int check_rows(x_worker *w, int i, x_vec *v)
{
    const x_query *x = w->x;
    int c = x->check[i];
    uint32_t n = 0, from[VEC];
    if (brw_x_ready(w, c, v)) return -1;
    const uint64_t *holds = w->num[c];
    const uint8_t *flag = w->flag[c];
    for (uint32_t k = 0; k < v->n; k++) { from[n] = k; n += holds[k] && !(flag && flag[k]); }
    if (n == v->n) return 0;
    /* `from` rises, and is at k or after it. So what is read here was not written over yet. */
    for (uint32_t k = 0; k < n; k++) w->kept[k] = row_at(v, from[k]);
    for (int j = 0; j < x->nwalks; j++) {
        const uint32_t **row = &w->dim_row[x->walks[j] - x->dim];
        uint32_t *out = w->kept + (size_t)(j + 1) * VEC;
        for (uint32_t k = 0; k < n; k++) out[k] = (*row)[from[k]];
        *row = out;
    }
    v->idx = w->kept;
    v->n = n;
    brw_x_turn(w);
    return 0;
}

int brw_x_join_next(x_worker *w, x_vec *out)
{
    const x_query *x = w->x;
    for (;;) {
        if (x->nwalks > 0) {
            if (!next_from(w, x->nwalks - 1, out)) return 0;
        } else {
            *out = w->given;
            if (out->n == 0) return 0;
            w->given.n = 0;
        }
        for (int i = 0; i < x->nchecks && out->n > 0; i++) if (check_rows(w, i, out)) return -1;
        if (out->n > 0) return 1;
    }
}
