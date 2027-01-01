/* The first rows of a file in a given order.
 *
 * A thread that works on a row group keeps the best n rows it has seen. The worst of them is the bound: a
 * row that does not come before it cannot be in the result. The bound is a condition like any other, "x <= 17",
 * so blocks are skipped by their smallest and largest value, and the rest is compared while it is packed.
 * After each row group the threads put their rows together, and the next one starts with the best bound of
 * all. Row groups go by their zone maps, the most promising first.
 *
 * Without an order there is nothing to compare: the result is the first rows that satisfy the filter. */
#include "exec.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>

/* So many bytes of text may be in memory that no row needs any more. */
#define SPARE_TEXT ((size_t)1 << 20)

/* ---- rows with their keys ---- */

enum { NULLS_BEFORE = 0, VALUE = 1, NULLS_AFTER = 2 };

/* A row group or a block, and a number that is small when its best row comes early. */
typedef struct { uint64_t head; uint32_t cls, at; } promise;

static int by_promise(const void *a, const void *b)
{
    const promise *x = a, *y = b;
    if (x->cls != y->cls) return x->cls < y->cls ? -1 : 1;
    if (x->head != y->head) return x->head < y->head ? -1 : 1;
    return (x->at > y->at) - (x->at < y->at);
}

/* The values of one column to sort by. */
typedef struct {
    uint8_t *cls;               /* NULL when the column has no nulls */
    uint64_t *head;             /* numbers that sort as the result does; for a string its first 8 bytes */
    brw_sv *text;               /* NULL for numbers */
} keys;

typedef struct {
    uint32_t col;
    const brw_col *type;
    bool desc, nulls_first, nulls;
    uint64_t flip;
} order;

typedef struct {
    int64_t *row;
    keys *key;                  /* for each column to sort by */
    size_t n, room;             /* entry `room` is the bound */
    bool bounded;
    brw_heap text;
    size_t copied, live;        /* bytes of text: in all, and what was in use when it was last counted */
} best;

typedef struct {
    best best;
    brw_fwork filter;
    uint64_t *near, *mask;      /* rows that may come before the bound, and those that also satisfy the filter */
    keys fresh;                 /* the first key of a vector */
    const brw_chunk **chunk;    /* of the columns to sort by */
    promise *blocks;            /* of a row group */
    uint32_t rg;
    uint8_t **bound;            /* the text of the bound */
    size_t *bound_room;
    brw_heap heap;
    uint32_t idx[2 * VEC];
} worker;

/* Without an order: the rows of a row group that satisfy the filter, the first `want` at most. */
typedef struct { int64_t *row; size_t n; bool done; } part;

typedef struct {
    brw_file *f;
    brw_filter filter;
    const order *by;
    int nby;
    size_t want;
    uint32_t *rgs;
    worker *work;
    pthread_mutex_t lock;
    best best;                  /* of all threads; under the lock */
    part *part;                 /* of each row group; under the lock, as the next two */
    uint32_t done;              /* the row groups before this one are done, */
    size_t found;               /* and have so many rows */
    atomic_bool enough;
    atomic_bool few;            /* the filter leaves so few rows that a bound is not found quickly */
    atomic_bool failed;
    char error[512];            /* under the lock */
} top;

/* The number of the first row of the row group that a worker has. */
static inline size_t first_row(const top *t, const worker *w) { return (size_t)brw_rg_first(brw_file_map(t->f), w->rg); }

static inline uint64_t head_of(const brw_sv *s)
{
    uint64_t x;
    memcpy(&x, brw_sv_data(s), 8);     /* a short one has zeros behind it */
    return __builtin_bswap64(x);
}

/* Whether entry i of a comes before entry j of b. No two rows are equal here. */
static inline bool before(const top *t, const best *a, size_t i, const best *b, size_t j)
{
    for (int k = 0; k < t->nby; k++) {
        const keys *x = &a->key[k], *y = &b->key[k];
        if (x->cls && x->cls[i] != y->cls[j]) return x->cls[i] < y->cls[j];
        if (x->head[i] != y->head[j]) return x->head[i] < y->head[j];
        int c = x->text ? brw_sv_cmp(&x->text[i], &y->text[j]) : 0;
        if (c) return (c < 0) != t->by[k].desc;
    }
    return a->row[i] < b->row[j];
}

static void put(const top *t, best *to, size_t i, const best *from, size_t j)
{
    to->row[i] = from->row[j];
    for (int k = 0; k < t->nby; k++) {
        keys *x = &to->key[k];
        const keys *y = &from->key[k];
        if (x->cls) x->cls[i] = y->cls[j];
        x->head[i] = y->head[j];
        if (x->text) x->text[i] = y->text[j];
    }
}

static inline void swap(const top *t, best *b, size_t i, size_t j)
{
#define SWAP(T, v) do { T *p = (v), old = p[i]; p[i] = p[j]; p[j] = old; } while (0)
    SWAP(int64_t, b->row);
    for (int k = 0; k < t->nby; k++) {
        keys *x = &b->key[k];
        if (x->cls) SWAP(uint8_t, x->cls);
        SWAP(uint64_t, x->head);
        if (x->text) SWAP(brw_sv, x->text);
    }
#undef SWAP
}

/* Pick one of the entries [lo, hi), put it in its place, those before it on its left and the others on its
 * right. Returns the place. */
static size_t split(const top *t, best *b, size_t lo, size_t hi)
{
    /* The middle of three that no order of the data can foresee. */
    size_t n = hi - lo, x = lo + brw_mix(lo ^ hi << 20) % n, y = lo + brw_mix(hi ^ lo << 20) % n, z = lo + n / 2;
    if (before(t, b, y, b, x)) { size_t s = x; x = y; y = s; }
    if (before(t, b, z, b, y)) y = before(t, b, z, b, x) ? x : z;
    size_t last = hi - 1, to = lo;
    if (y != last) swap(t, b, y, last);
    for (size_t i = lo; i < last; i++) {
        if (!before(t, b, i, b, last)) continue;
        if (i != to) swap(t, b, i, to);
        to++;
    }
    if (to != last) swap(t, b, to, last);
    return to;
}

static void sort(const top *t, best *b, size_t lo, size_t hi)
{
    while (hi - lo > 1) {
        size_t m = split(t, b, lo, hi);
        if (m - lo < hi - m) { sort(t, b, lo, m); lo = m + 1; }
        else { sort(t, b, m + 1, hi); hi = m; }
    }
}

/* Copy the text of entry i, which may lie in memory that goes away. */
static int keep_text(const top *t, best *b, size_t i)
{
    for (int k = 0; k < t->nby; k++) {
        brw_sv *s = b->key[k].text;
        if (!s || s[i].len <= 12) continue;
        uint8_t *copy = brw_heap_get(&b->text, s[i].len);
        if (!copy) return -1;
        memcpy(copy, s[i].ptr, s[i].len);
        s[i].ptr = copy;
        b->copied += s[i].len;
    }
    return 0;
}

/* Leave the first `want` entries. The last of them is the new bound. */
static int cut(const top *t, best *b)
{
    size_t lo = 0, hi = b->n, last = t->want - 1;
    if (b->n < t->want) return 0;
    while (hi - lo > 1) {
        size_t m = split(t, b, lo, hi);
        if (m == last) break;
        if (m < last) lo = m + 1; else hi = m;
    }
    b->n = t->want;
    if (b->copied > SPARE_TEXT + 2 * b->live) {
        brw_heap old = b->text;
        int bad = 0;
        b->text = (brw_heap){ 0 };
        b->copied = 0;
        for (size_t i = 0; i < b->n && !bad; i++) bad = keep_text(t, b, i);
        b->live = b->copied;
        brw_heap_free(&old);
        if (bad) return -1;
    }
    put(t, b, b->room, b, last);
    b->bounded = true;
    return 0;
}

static int best_init(const top *t, best *b, size_t room, brw_arena *a)
{
    b->room = room;
    b->row = brw_alloc_raw(a, (room + 1) * sizeof *b->row);
    b->key = brw_alloc(a, (size_t)t->nby * sizeof *b->key);
    if (!b->row || !b->key) return -1;
    for (int k = 0; k < t->nby; k++) {
        keys *x = &b->key[k];
        if (t->by[k].nulls && !(x->cls = brw_alloc_raw(a, room + 1))) return -1;
        if (t->by[k].type->cls == BRW_CLS_STR && !(x->text = brw_alloc_raw(a, (room + 1) * sizeof *x->text))) return -1;
        if (!(x->head = brw_alloc_raw(a, (room + 1) * sizeof *x->head))) return -1;
    }
    return 0;
}

/* ---- the bound as a condition ---- */

typedef struct {
    brw_fpred value;            /* what a value must satisfy */
    bool nulls;                 /* whether a null may come before the bound */
} near;

static void all_values(brw_cpred *p, bool every)
{
    p->kind = BRW_P_ALL;
    p->invert = !every;
}

/* What the first key of a row must be, so that the row may come before the bound. For the rows from number `first` on. */
static near near_bound(const top *t, const best *b, int64_t first)
{
    const order *o = &t->by[0];
    const keys *x = &b->key[0];
    size_t at = b->room;
    near r = { .value = { .col = (int32_t)o->col, .op = BRW_OP_NE } };
    brw_cpred *p = &r.value.p;
    int cls = x->cls ? x->cls[at] : VALUE;
    /* Rows that are equal go by their number. */
    bool equal = t->nby > 1 || first <= b->row[at];
    p->dom = o->type->cls == BRW_CLS_STR ? BRW_DOM_STR : o->type->cls == BRW_CLS_F64 ? BRW_DOM_F64
           : o->type->xform == BRW_XF_F32 ? BRW_DOM_F32 : BRW_DOM_I64;
    r.nulls = cls == VALUE ? o->nulls_first : equal;
    if (cls != VALUE) { all_values(p, cls == NULLS_AFTER); return r; }
    uint64_t head = (x->head[at] ^ o->flip) ^ UINT64_C(1) << 63;
    if (p->dom == BRW_DOM_I64) {
        int64_t v = (int64_t)head, end = o->desc ? INT64_MAX : INT64_MIN;
        if (!equal && v == end) { all_values(p, false); return r; }
        if (!equal) v += o->desc ? 1 : -1;
        p->kind = BRW_P_RANGE;
        p->lo = o->desc ? v : INT64_MIN;
        p->hi = o->desc ? INT64_MAX : v;
        if (p->lo == INT64_MIN && p->hi == INT64_MAX) all_values(p, true);
    } else if (p->dom == BRW_DOM_STR) {
        const brw_sv *s = &x->text[at];
        if (s->len == 0 && o->desc == equal) { all_values(p, equal); return r; }
        p->kind = BRW_P_STR;
        p->op1 = o->desc ? (equal ? BRW_OP_GE : BRW_OP_GT) : (equal ? BRW_OP_LE : BRW_OP_LT);
        p->str = s;
    } else {
        double v = brw_bits_f64(brw_x_unorder(head));
        p->kind = BRW_P_CMP;
        if (isnan(v)) {         /* nothing is larger, and only numbers are smaller */
            if (o->desc != equal) { all_values(p, equal); return r; }
            p->op1 = BRW_OP_LE;
            p->c1 = INFINITY;
            p->invert = o->desc;
        } else {                /* a NaN satisfies "not x < 5" */
            p->op1 = equal != o->desc ? BRW_OP_LE : BRW_OP_LT;
            p->c1 = v;
            p->invert = o->desc;
        }
    }
    return r;
}

static bool zone_may(const top *t, const near *r, uint32_t rg)
{
    return brw_zone_test(t->f, rg, &r->value) || (r->nulls && brw_file_zone(t->f, rg, t->by[0].col)->nulls);
}

/* The rows of these blocks whose first key may come before the bound. `out` is for the whole row group. */
static void near_rows(const brw_chunk *c, const near *r, size_t b0, size_t nb, uint64_t *out)
{
    size_t from = b0 * BRW_BLOCK_WORDS, to = brw_min((b0 + nb) * BRW_BLOCK_WORDS, brw_words(c->n));
    memset(out + from, 0, nb * BRW_BLOCK_WORDS * 8);
    if (c->root) brw_chunk_mask(c, &r->value, b0, nb, NULL, out + from);
    if (!r->nulls) return;
    if (!c->root) brw_set_bits(out, b0 * BRW_BLOCK, brw_min((b0 + nb) * BRW_BLOCK, c->n));
    if (c->valid) for (size_t i = from; i < to; i++) out[i] |= ~c->valid[i];
    if (to == brw_words(c->n)) out[to - 1] &= bm_tail_mask(c->n);
}

/* ---- the rows of a row group ---- */

/* Rows of a row group: `idx`, or all of `block` when that is NULL. */
typedef struct { const uint32_t *idx; size_t n, block; } vec;

static inline size_t row_of(const vec *v, size_t i) { return v->idx ? v->idx[i] : v->block * BRW_BLOCK + i; }

static void load(const top *t, worker *w, int k, const vec *v, uint8_t *cls, uint64_t *head, brw_sv *text)
{
    const order *o = &t->by[k];
    const brw_chunk *c = w->chunk[k];
    const brw_node *nd = c->root;
    uint8_t null = o->nulls_first ? NULLS_BEFORE : NULLS_AFTER;
    if (!nd) {
        memset(cls, null, v->n);
        memset(head, 0, v->n * sizeof *head);
        if (text) memset(text, 0, v->n * sizeof *text);
        return;
    }
    if (text) {
        if (v->idx) brw_str_gather(nd, v->idx, v->n, text, &w->heap);
        else brw_str_decode(nd, v->block, 1, text, &w->heap);
        for (size_t i = 0; i < v->n; i++) head[i] = head_of(&text[i]) ^ o->flip;
    } else {
        uint64_t flip = o->flip ^ UINT64_C(1) << 63;
        if (v->idx) brw_num_gather(nd, v->idx, v->n, head);
        else brw_num_decode(nd, v->block, 1, head);
        if (o->type->xform == BRW_XF_F32) for (size_t i = 0; i < v->n; i++) head[i] = brw_f64_bits((double)brw_bits_f32(head[i]));
        if (o->type->xform == BRW_XF_F32 || nd->cls == BRW_CLS_F64)
            for (size_t i = 0; i < v->n; i++) head[i] = brw_x_order(head[i] == UINT64_C(1) << 63 ? 0 : head[i]);      /* -0 equals 0 */
        for (size_t i = 0; i < v->n; i++) head[i] ^= flip;
    }
    if (!cls) return;
    memset(cls, VALUE, v->n);
    for (size_t i = 0; c->valid && i < v->n; i++) {
        size_t r = row_of(v, i);
        if (c->valid[r / 64] >> (r % 64) & 1) continue;
        cls[i] = null;
        head[i] = 0;
        if (text) memset(&text[i], 0, sizeof *text);
    }
}

/* Offer the rows of v to the best ones. */
static int offer(const top *t, worker *w, const vec *v)
{
    best *b = &w->best;
    uint32_t idx[VEC];
    size_t m = 0, first = first_row(t, w), n = b->n;
    const keys *x = &w->fresh;
    keys *to = &b->key[0];
    load(t, w, 0, v, x->cls, x->head, x->text);
    uint64_t worst = b->bounded ? to->head[b->room] : ~UINT64_C(0);
    int cls = b->bounded && x->cls ? to->cls[b->room] : NULLS_AFTER;
    for (size_t i = 0; i < v->n; i++) {         /* without a branch: the outcome is hard to foresee */
        to->head[n + m] = x->head[i];
        idx[m] = (uint32_t)i;
        m += x->cls ? x->cls[i] < cls || (x->cls[i] == cls && x->head[i] <= worst) : x->head[i] <= worst;
    }
    if (m == 0) return 0;
    for (size_t i = 0; x->cls && i < m; i++) to->cls[n + i] = x->cls[idx[i]];
    for (size_t i = 0; x->text && i < m; i++) to->text[n + i] = x->text[idx[i]];
    for (size_t i = 0; i < m; i++) idx[i] = (uint32_t)row_of(v, idx[i]);
    for (size_t i = 0; i < m; i++) b->row[n + i] = (int64_t)(first + idx[i]);
    for (int k = 1; k < t->nby; k++)
        load(t, w, k, &(vec){ .idx = idx, .n = m }, b->key[k].cls ? b->key[k].cls + n : NULL, b->key[k].head + n, b->key[k].text ? b->key[k].text + n : NULL);
    for (size_t i = n; i < n + m; i++) {
        if (b->bounded && !before(t, b, i, b, b->room)) continue;
        if (i != b->n) put(t, b, b->n, b, i);
        if (keep_text(t, b, b->n)) return -1;
        b->n++;
    }
    if (w->heap.cur) brw_heap_free(&w->heap);
    return b->n >= 2 * t->want ? cut(t, b) : 0;
}

/* Offer the rows of `mask`, or all when it is NULL. */
static int walk(const top *t, worker *w, const uint64_t *mask)
{
    size_t rows = brw_rg_rows(t->f, w->rg), n = 0;
    for (size_t b = 0; b < brw_blocks(rows); b++) {
        size_t len = brw_block_len(rows, b), k = mask ? bm_count(mask + b * BRW_BLOCK_WORDS, len) : len;
        if (k == 0) continue;
        if (n && (k == len || n + k > VEC)) {
            if (offer(t, w, &(vec){ .idx = w->idx, .n = n })) return -1;
            n = 0;
        }
        if (k == len) {
            if (offer(t, w, &(vec){ .n = len, .block = b })) return -1;
            continue;
        }
        int64_t at[VEC];
        bm_nonzero(mask + b * BRW_BLOCK_WORDS, at, len, k);
        for (size_t i = 0; i < k; i++) w->idx[n + i] = (uint32_t)(b * BRW_BLOCK) + (uint32_t)at[i];
        n += k;
    }
    return n ? offer(t, w, &(vec){ .idx = w->idx, .n = n }) : 0;
}

static int test_rows(void *ctx, int test, const uint64_t *sel, uint64_t *out)
{
    const top *t = ((void **)ctx)[0];
    const worker *w = ((void **)ctx)[1];
    return brw_test_file(&t->filter, test, t->f, w->rg, sel, out);
}

/* Take the bound of all threads. Its text is copied, since the others go on. */
static int take_bound(top *t, worker *w)
{
    best *b = &w->best;
    int bad = 0;
    pthread_mutex_lock(&t->lock);
    b->bounded = t->best.bounded;
    if (b->bounded) put(t, b, b->room, &t->best, t->best.room);
    for (int k = 0; b->bounded && k < t->nby && !bad; k++) {
        brw_sv *s = b->key[k].text ? &b->key[k].text[b->room] : NULL;
        if (!s || s->len <= 12) continue;
        if (s->len > w->bound_room[k]) {
            free(w->bound[k]);
            w->bound_room[k] = 2 * (size_t)s->len;
            w->bound[k] = malloc(w->bound_room[k]);
            if (!w->bound[k]) { w->bound_room[k] = 0; bad = -1; break; }
        }
        memcpy(w->bound[k], s->ptr, s->len);
        s->ptr = w->bound[k];
    }
    pthread_mutex_unlock(&t->lock);
    return bad ? brw_fail("out of memory") : 0;
}

/* Put the best rows of a thread to those of all. */
static int hand_in(top *t, const best *b)
{
    best *all = &t->best;
    int bad = 0;
    pthread_mutex_lock(&t->lock);
    for (size_t i = 0; i < b->n && !bad; i++) {
        if (all->bounded && !before(t, b, i, all, all->room)) continue;
        put(t, all, all->n, b, i);
        bad = keep_text(t, all, all->n++);
        if (!bad && all->n == all->room) bad = cut(t, all);
    }
    /* A large result is not cut for every row, since that reads all of it. */
    if (!bad && all->n >= t->want + (all->bounded ? 1 + t->want / 8 : 0)) bad = cut(t, all);
    if (bad) { all->n = 0; all->bounded = false; }      /* the text of some is gone, and other threads still come here */
    pthread_mutex_unlock(&t->lock);
    return bad;
}

/* Whether a condition on this column can be tested while it is packed. */
static bool quick(const brw_chunk *c) { return !c->root || c->root->cls != BRW_CLS_STR || c->root->enc == BRW_ENC_DICT || c->root->enc == BRW_ENC_CONST; }

/* The rows of `sel`, or all when it is NULL, that satisfy the filter: *out, as for `sel`, and how many. */
static int filter_rows(top *t, worker *w, const uint64_t *sel, const uint64_t **out, uint32_t *left)
{
    *out = sel;
    *left = brw_rg_rows(t->f, w->rg);
    if (brw_filter_none(&t->filter)) return 0;
    if (brw_filter_rows(&t->filter, &w->filter, w->rg, true, test_rows, (void *[]){ t, w }, sel, w->mask, left)) return -1;
    *out = *left == brw_rg_rows(t->f, w->rg) ? NULL : w->mask;
    return 0;
}

static int offer_all(top *t, worker *w, const uint64_t *sel)
{
    if (w->fresh.text && w->chunk[0]->root) brw_str_ahead(w->chunk[0]->root, 0, brw_blocks(brw_rg_rows(t->f, w->rg)), sel);
    return walk(t, w, sel);
}

static int offer_rows(top *t, worker *w, const uint64_t *sel)
{
    uint32_t left;
    if (filter_rows(t, w, sel, &sel, &left)) return -1;
    return left ? offer_all(t, w, sel) : 0;
}

/* Put the blocks first that may have the best rows. The bounds of numbers and codes tell. Without them, `some` blocks
 * are taken from the first to the last: when the column rises or falls, one of these is good. */
static void choose_blocks(const top *t, worker *w, size_t nb, size_t some)
{
    const order *o = &t->by[0];
    const brw_node *nd = w->chunk[0]->root;
    const bool single = o->type->xform == BRW_XF_F32, real = single || o->type->cls == BRW_CLS_F64;
    promise *p = w->blocks;
    if (nd && nd->cls == BRW_CLS_STR) nd = nd->enc == BRW_ENC_DICT ? nd->kid[0] : NULL;     /* codes sort as the texts do */
    for (size_t b = 0; nd && b < nb; b++) {
        uint64_t end[4];
        int n = brw_num_ends(nd, b, end);
        if (!n) nd = NULL;
        p[b] = (promise){ .head = UINT64_MAX, .at = (uint32_t)b };
        for (int i = 0; i < n; i++) {
            uint64_t v = single ? brw_f64_bits((double)brw_bits_f32(end[i])) : end[i];
            if (real) v = brw_x_order(v == UINT64_C(1) << 63 ? 0 : v);
            p[b].head = brw_min(p[b].head, v ^ UINT64_C(1) << 63 ^ o->flip);
        }
    }
    if (nd) qsort(p, nb, sizeof *p, by_promise);
    else for (size_t i = 0; i < some; i++) p[i].at = (uint32_t)(i * (nb - 1) / (some - 1));
}

/* Whether the filter must decompress text for each row that it tests. Otherwise it is quicker than what follows, and
 * a text in a dictionary is looked for once for each call, whatever the number of rows. Returns -1 on error. */
static int slow_filter(const top *t, const worker *w)
{
    int slow = 0;
    for (int i = 0; i < t->filter.ncols && !slow; i++) {
        uint32_t col = t->filter.col[i];
        if (brw_file_col(t->f, col)->cls != BRW_CLS_STR) continue;
        const brw_chunk *c = brw_file_chunk(t->f, w->rg, col);
        if (!c) return -1;
        slow = !quick(c);
        brw_chunk_done(c);
    }
    return slow;
}

/* Offer the rows of a row group when there is no bound yet. To find one, a few blocks come first. The others are then
 * compared with it. This does not pay when the filter leaves few rows. A quick filter tells that before. */
static int without_bound(top *t, worker *w)
{
    best *b = &w->best;
    const uint32_t rows = brw_rg_rows(t->f, w->rg);
    const int64_t first = (int64_t)first_row(t, w);
    const size_t nb = brw_blocks(rows), nw = nb * BRW_BLOCK_WORDS;
    const uint64_t *sel = NULL;
    uint32_t left = rows;
    int slow = 0;
    if (nb < 32 || !quick(w->chunk[0])) return offer_rows(t, w, NULL);
    if (!brw_filter_none(&t->filter) && (slow = slow_filter(t, w)) < 0) return -1;
    if (!slow && filter_rows(t, w, NULL, &sel, &left)) return -1;
    if (left == 0) return 0;
    size_t some = brw_max(8, 4 * t->want * nb / left);
    if (left < rows / 16 || nb < 4 * some || (slow && atomic_load_explicit(&t->few, memory_order_relaxed)))
        return slow ? offer_rows(t, w, NULL) : offer_all(t, w, sel);

    choose_blocks(t, w, nb, some);
    memset(w->near, 0, nw * 8);
    for (size_t i = 0; i < some; i++) {
        size_t at = w->blocks[i].at, from = at * BRW_BLOCK;
        brw_set_bits(w->near, from, from + brw_block_len(rows, at));
    }
    for (size_t i = 0; sel && i < nw; i++) w->near[i] &= sel[i];
    if ((slow ? offer_rows : offer_all)(t, w, w->near) || cut(t, b)) return -1;
    if (b->bounded) {
        /* Behind the row of the bound, equal values are too late. */
        size_t mid = t->nby > 1 ? nb : (size_t)(b->row[b->room] - first) / BRW_BLOCK + 1;
        near before = near_bound(t, b, first), after = near_bound(t, b, first + (int64_t)(mid * BRW_BLOCK));
        near_rows(w->chunk[0], &before, 0, mid, w->near);
        if (mid < nb) near_rows(w->chunk[0], &after, mid, nb - mid, w->near);
    } else {
        brw_set_bits(w->near, 0, rows);
        atomic_store_explicit(&t->few, true, memory_order_relaxed);
    }
    for (size_t i = 0; i < some; i++) memset(w->near + (size_t)w->blocks[i].at * BRW_BLOCK_WORDS, 0, BRW_BLOCK_WORDS * 8);
    for (size_t i = 0; sel && i < nw; i++) w->near[i] &= sel[i];
    if (!bm_any(w->near, rows)) return 0;
    return (slow ? offer_rows : offer_all)(t, w, w->near);
}

static int vp_topk_rg(top *t, worker *w, const vp_col *vp, int64_t sbase, uint64_t sfactor,
                      const uint64_t *sel, uint32_t left)
{
    const order *o = &t->by[0];
    const brw_chunk *c = w->chunk[0];
    const uint32_t rows = brw_rg_rows(t->f, w->rg);
    const size_t nb = brw_blocks(rows);
    const int64_t first = (int64_t)first_row(t, w);
    const uint64_t *valid = c->valid;

    if (left <= t->want) return offer_all(t, w, sel);

    /* Offer null rows matching sel when NULLS FIRST. */
    if (o->nulls_first && valid) {
        size_t n = 0;
        for (size_t b = 0; b < nb; b++) {
            size_t len = brw_block_len(rows, b), nw = brw_words(len);
            for (size_t wi = 0; wi < nw; wi++) {
                uint64_t s = sel ? sel[b * BRW_BLOCK_WORDS + wi] : (wi + 1 < nw ? ~UINT64_C(0) : vp_tail_mask(len));
                uint64_t nulls = s & ~valid[b * BRW_BLOCK_WORDS + wi];
                for (; nulls; nulls &= nulls - 1u) {
                    w->idx[n++] = (uint32_t)(b * BRW_BLOCK + wi * 64 + (size_t)__builtin_ctzll(nulls));
                    if (n == VEC) {
                        if (offer(t, w, &(vec){ .idx = w->idx, .n = n })) return -1;
                        if (w->best.n >= t->want && cut(t, &w->best)) return -1;
                        n = 0;
                    }
                }
            }
        }
        if (n && offer(t, w, &(vec){ .idx = w->idx, .n = n })) return -1;
        if (w->best.n >= t->want && cut(t, &w->best)) return -1;
        if (w->best.bounded && w->best.key[0].cls && w->best.key[0].cls[w->best.room] == NULLS_BEFORE) return 0;
    }

    promise *p = w->blocks;
    for (size_t b = 0; b < nb; b++) {
        int64_t ext = o->desc ? vp->maxs[b] : vp->mins[b];
        if (sfactor > 1) ext = (int64_t)((uint64_t)sbase + (uint64_t)ext * sfactor);
        p[b] = (promise){ .head = ((uint64_t)ext ^ (UINT64_C(1) << 63)) ^ o->flip, .at = (uint32_t)b };
    }
    qsort(p, nb, sizeof *p, by_promise);

    size_t done = 0;
    for (size_t i = 0; i < nb && !w->best.bounded; i++) {
        size_t b = p[i].at;
        size_t len = brw_block_len(rows, b), nw = brw_words(len);
        done = i + 1;
        uint64_t bsel[BRW_BLOCK_WORDS], win[BRW_BLOCK_WORDS];
        uint64_t any = 0;
        for (size_t wi = 0; wi < nw; wi++) {
            uint64_t s = sel ? sel[b * BRW_BLOCK_WORDS + wi] : (wi + 1 < nw ? ~UINT64_C(0) : vp_tail_mask(len));
            if (valid) s &= valid[b * BRW_BLOCK_WORDS + wi];
            bsel[wi] = s;
            any |= s;
        }
        if (!any) continue;
        int64_t kth = 0;
        size_t nwin = vp_select_topk_block(vp, b, bsel, t->want, o->desc, t->nby > 1, win, &kth);
        if (nwin == 0) continue;
        size_t n = 0;
        for (size_t wi = 0; wi < nw; wi++) {
            for (uint64_t m = win[wi]; m; m &= m - 1u) {
                w->idx[n++] = (uint32_t)(b * BRW_BLOCK + wi * 64 + (size_t)__builtin_ctzll(m));
                if (n == VEC) {
                    if (offer(t, w, &(vec){ .idx = w->idx, .n = n })) return -1;
                    n = 0;
                }
            }
        }
        if (n && offer(t, w, &(vec){ .idx = w->idx, .n = n })) return -1;
        if (w->best.n >= t->want && cut(t, &w->best)) return -1;
    }

    if (w->best.bounded && done < nb) {
        best *bst = &w->best;
        size_t nw_rg = nb * BRW_BLOCK_WORDS;
        size_t mid = t->nby > 1 ? nb : (size_t)(bst->row[bst->room] - first) / BRW_BLOCK + 1;
        near before = near_bound(t, bst, first), after = near_bound(t, bst, first + (int64_t)(mid * BRW_BLOCK));
        near_rows(w->chunk[0], &before, 0, mid, w->near);
        if (mid < nb) near_rows(w->chunk[0], &after, mid, nb - mid, w->near);
        for (size_t j = 0; j < done; j++) memset(w->near + (size_t)p[j].at * BRW_BLOCK_WORDS, 0, BRW_BLOCK_WORDS * 8);
        for (size_t j = 0; sel && j < nw_rg; j++) w->near[j] &= sel[j];
        /* Null rows were already offered above when nulls_first. */
        for (size_t j = 0; valid && o->nulls_first && j < nw_rg; j++) w->near[j] &= valid[j];
        if (bm_any(w->near, rows) && offer_all(t, w, w->near)) return -1;
        return 0;
    }

    if (!o->nulls_first && valid && w->best.n < t->want) {
        size_t n = 0;
        for (size_t b = 0; b < nb; b++) {
            size_t len = brw_block_len(rows, b), nw = brw_words(len);
            for (size_t wi = 0; wi < nw; wi++) {
                uint64_t s = sel ? sel[b * BRW_BLOCK_WORDS + wi] : (wi + 1 < nw ? ~UINT64_C(0) : vp_tail_mask(len));
                uint64_t nulls = s & ~valid[b * BRW_BLOCK_WORDS + wi];
                for (; nulls; nulls &= nulls - 1u) {
                    w->idx[n++] = (uint32_t)(b * BRW_BLOCK + wi * 64 + (size_t)__builtin_ctzll(nulls));
                    if (n == VEC) {
                        if (offer(t, w, &(vec){ .idx = w->idx, .n = n })) return -1;
                        n = 0;
                    }
                }
            }
        }
        if (n && offer(t, w, &(vec){ .idx = w->idx, .n = n })) return -1;
    }
    return 0;
}

static int group(top *t, worker *w)
{
    best *b = &w->best;
    const uint64_t *sel = NULL;
    uint32_t rows = brw_rg_rows(t->f, w->rg);
    near bound = { .nulls = true };
    if (take_bound(t, w)) return -1;
    if (b->bounded) {
        bound = near_bound(t, b, (int64_t)first_row(t, w));
        if (!zone_may(t, &bound, w->rg)) return 0;
    }
    if (!brw_filter_none(&t->filter) && brw_filter_zone(&t->filter, &w->filter, w->rg) == 0) return 0;
    for (int k = 0; k < t->nby; k++) if (!(w->chunk[k] = brw_file_chunk(t->f, w->rg, t->by[k].col))) return -1;
    const vp_col *vp = NULL;
    int64_t sbase = 0;
    uint64_t sfactor = 1;
    if (!b->bounded && t->by[0].type->cls == BRW_CLS_I64 && t->by[0].type->xform != BRW_XF_F32
        && w->chunk[0]->root && brw_node_is_bitplane(w->chunk[0]->root, &vp, &sbase, &sfactor)) {
        uint32_t left = rows;
        if (filter_rows(t, w, NULL, &sel, &left)) return -1;
        if (left == 0) return 0;
        if (vp_topk_rg(t, w, vp, sbase, sfactor, sel, left)) return -1;
        return b->n > t->want && cut(t, b) ? -1 : hand_in(t, b);
    }
    if (!b->bounded) {
        if (without_bound(t, w)) return -1;
    } else {
        bool every = bound.nulls && bound.value.p.kind == BRW_P_ALL && !bound.value.p.invert;
        if (!every && quick(w->chunk[0])) {
            near_rows(w->chunk[0], &bound, 0, brw_blocks(rows), w->near);
            sel = w->near;
        }
        if ((!sel || bm_any(sel, rows)) && offer_rows(t, w, sel)) return -1;
    }
    return b->n > t->want && cut(t, b) ? -1 : hand_in(t, b);
}

/* The same without an order. */
static int first_rows(top *t, worker *w)
{
    uint32_t rows = brw_rg_rows(t->f, w->rg), left = 0;
    part p = { .done = true };
    if (atomic_load_explicit(&t->enough, memory_order_relaxed)) return 0;
    if (brw_filter_zone(&t->filter, &w->filter, w->rg) != 0
        && brw_filter_rows(&t->filter, &w->filter, w->rg, true, test_rows, (void *[]){ t, w }, NULL, w->mask, &left)) return -1;
    if (left > 0) {
        size_t most = brw_min(left, t->want), first = first_row(t, w);
        int64_t block[BRW_BLOCK];
        if (!(p.row = malloc(most * sizeof *p.row))) return brw_fail("out of memory");
        for (size_t b = 0; p.n < most; b++) {
            const uint64_t *mask = w->mask + b * BRW_BLOCK_WORDS;
            size_t len = brw_block_len(rows, b), k = left == rows ? len : bm_count(mask, len), some = brw_min(k, most - p.n);
            int64_t *to = some == k ? p.row + p.n : block;      /* bm_nonzero writes all of them */
            if (left == rows) for (size_t i = 0; i < len; i++) to[i] = (int64_t)i;
            else bm_nonzero(mask, to, len, k);
            for (size_t i = 0; i < some; i++) to[i] += (int64_t)(first + b * BRW_BLOCK);
            if (some < k) memcpy(p.row + p.n, block, some * sizeof *block);
            p.n += some;
        }
    }
    pthread_mutex_lock(&t->lock);
    t->part[w->rg] = p;
    while (t->done < brw_num_rgs(t->f) && t->part[t->done].done) t->found += t->part[t->done++].n;
    if (t->found >= t->want) atomic_store_explicit(&t->enough, true, memory_order_relaxed);
    pthread_mutex_unlock(&t->lock);
    return 0;
}

static void one_group(top *t, size_t task, int worker_id)
{
    worker *w = &t->work[worker_id];
    if (atomic_load_explicit(&t->failed, memory_order_relaxed)) return;
    w->rg = t->rgs[task];
    int bad = t->nby > 0 ? group(t, w) : first_rows(t, w);
    for (int k = 0; k < t->nby; k++) {      /* damaged text may also have left out rows */
        if (!bad && w->chunk[k]) bad = brw_chunk_check(t->f, w->rg, t->by[k].col, w->chunk[k]);
        brw_chunk_done(w->chunk[k]);
        w->chunk[k] = NULL;
    }
    w->best.n = w->best.copied = w->best.live = 0;
    if (w->best.text.cur) brw_heap_free(&w->best.text);
    if (w->heap.cur) brw_heap_free(&w->heap);
    if (!bad) return;
    pthread_mutex_lock(&t->lock);
    if (!atomic_exchange(&t->failed, true)) brw_copy_text(t->error, sizeof t->error, brw_last_error());
    pthread_mutex_unlock(&t->lock);
}

static void next_group(void *ctx, size_t task, int worker) { one_group(ctx, task + 1, worker); }

/* The first row group mostly finds a bound that leaves little to do in the others. So nobody starts on
 * them before, and other threads only join when it pays. */
static void all_groups(void *ctx, size_t task, int worker)
{
    top *t = ctx;
    one_group(t, 0, worker);
    brw_share_late(brw_num_rgs(t->f) - 1, false, next_group, t);
}

/* ---- the query ---- */

static int choose_order(top *t, const brw_order *in, int32_t n, brw_arena *a)
{
    if (n < 0) return brw_fail("%d columns to sort by", n);
    order *by = brw_alloc(a, brw_max((size_t)n, 1) * sizeof *by);
    if (!by) return -1;
    for (int32_t i = 0; i < n; i++) {
        if (in[i].col < 0 || (uint32_t)in[i].col >= brw_num_cols(t->f))
            return brw_fail("the order is by column %d; the file has %u columns", in[i].col, brw_num_cols(t->f));
        if (in[i].flags & ~(BRW_ORDER_DESC | BRW_ORDER_NULLS_FIRST)) return brw_fail("unknown flags %d in the order", in[i].flags);
        order o = { .col = (uint32_t)in[i].col, .type = brw_file_col(t->f, (uint32_t)in[i].col) };
        if (o.type->format[0] == 0) return brw_fail("column %u: the footer describes the column wrongly", o.col);
        o.desc = in[i].flags & BRW_ORDER_DESC;
        o.nulls_first = in[i].flags & BRW_ORDER_NULLS_FIRST;
        o.flip = o.desc ? ~UINT64_C(0) : 0;
        for (uint32_t rg = 0; rg < brw_num_rgs(t->f); rg++) o.nulls |= brw_file_zone(t->f, rg, o.col)->nulls > 0;
        by[i] = o;
    }
    t->by = by;
    t->nby = n;
    return 0;
}

static int order_groups(top *t, brw_arena *a)
{
    uint32_t n = brw_num_rgs(t->f);
    promise *p = brw_alloc_raw(a, n * sizeof *p);
    t->rgs = brw_alloc_raw(a, n * sizeof *t->rgs);
    if (!p || !t->rgs) return -1;
    for (uint32_t rg = 0; rg < n; rg++) {
        p[rg] = (promise){ .cls = VALUE, .at = rg };
        if (t->nby == 0) continue;
        const order *o = &t->by[0];
        const brw_zone *z = brw_file_zone(t->f, rg, o->col);
        uint64_t v = o->desc ? z->max : z->min;
        bool number = o->type->cls != BRW_CLS_STR, real = o->type->cls == BRW_CLS_F64 || o->type->xform == BRW_XF_F32;
        if (o->nulls_first && z->nulls) p[rg].cls = NULLS_BEFORE;
        else if (!(z->flags & BRW_ZONE_VALID) || (o->desc && z->flags & BRW_ZONE_NAN)) p[rg].cls = z->nulls == brw_rg_rows(t->f, rg) ? NULLS_AFTER : VALUE;
        else p[rg].head = (real ? brw_x_order(v) : v) ^ (number ? UINT64_C(1) << 63 : 0) ^ o->flip;
    }
    if (t->nby > 0) qsort(p, n, sizeof *p, by_promise);
    for (uint32_t i = 0; i < n; i++) t->rgs[i] = p[i].at;
    return 0;
}

static int worker_init(const top *t, worker *w, brw_arena *a)
{
    size_t words = brw_blocks(brw_rg_size(t->f)) * BRW_BLOCK_WORDS, nby = (size_t)t->nby;
    w->mask = brw_alloc_raw(a, words * 8);
    if (!w->mask || brw_filter_work(&t->filter, &w->filter, a)) return -1;
    if (nby == 0) return 0;
    w->near = brw_alloc_raw(a, words * 8);
    w->chunk = brw_alloc(a, nby * sizeof *w->chunk);
    w->blocks = brw_alloc_raw(a, brw_blocks(brw_rg_size(t->f)) * sizeof *w->blocks);
    w->bound = brw_alloc(a, nby * sizeof *w->bound);
    w->bound_room = brw_alloc(a, nby * sizeof *w->bound_room);
    if (!w->near || !w->chunk || !w->blocks || !w->bound || !w->bound_room) return -1;
    if (best_init(t, &w->best, brw_min(2 * t->want, brw_rg_size(t->f)) + VEC, a)) return -1;
    if (t->by[0].nulls && !(w->fresh.cls = brw_alloc_raw(a, VEC))) return -1;
    if (t->by[0].type->cls == BRW_CLS_STR && !(w->fresh.text = brw_alloc_raw(a, VEC * sizeof *w->fresh.text))) return -1;
    return (w->fresh.head = brw_alloc_raw(a, VEC * sizeof *w->fresh.head)) ? 0 : -1;
}

static int64_t run(top *t, const brw_pred *preds, int32_t npreds, const brw_order *by, int32_t nby, int nthreads, int64_t *rows, brw_arena *a)
{
    int nworkers = brw_workers(nthreads);
    if (npreds < 0) return brw_fail("%d predicates", npreds);
    if (brw_filter_compile(&t->filter, t->f, preds, npreds, a) || choose_order(t, by, nby, a)) return -1;
    if (nby == 0 && brw_filter_none(&t->filter)) for (size_t i = 0; i < t->want; i++) rows[i] = (int64_t)i;
    if (t->want == 0 || (nby == 0 && brw_filter_none(&t->filter))) return (int64_t)t->want;
    t->work = brw_alloc(a, (size_t)nworkers * sizeof *t->work);
    if (!t->work || order_groups(t, a)) return -1;
    if (nby > 0 ? best_init(t, &t->best, brw_min(2 * t->want, brw_num_rows(t->f)), a) : !(t->part = brw_alloc(a, brw_num_rgs(t->f) * sizeof *t->part))) return -1;
    for (int i = 0; i < nworkers; i++) if (worker_init(t, &t->work[i], a)) return -1;
    brw_parallel(nthreads, 1, all_groups, t);
    for (int i = 0; i < nworkers; i++)
        for (int k = 0; k < t->nby; k++) free(t->work[i].bound[k]);
    if (atomic_load(&t->failed)) return brw_fail("%s", t->error);
    if (nby == 0) {
        size_t n = 0;
        for (uint32_t rg = 0; rg < t->done && n < t->want; rg++) {
            size_t k = brw_min(t->part[rg].n, t->want - n);
            if (k) memcpy(rows + n, t->part[rg].row, k * sizeof *rows);
            n += k;
        }
        return (int64_t)n;
    }
    if (t->best.n > t->want && cut(t, &t->best)) return -1;
    sort(t, &t->best, 0, t->best.n);
    if (t->best.n) memcpy(rows, t->best.row, t->best.n * sizeof *rows);
    return (int64_t)t->best.n;
}

static int64_t search(brw_file *f, const brw_pred *preds, int32_t npreds, const brw_order *by, int32_t nby, int64_t n, int nthreads, int64_t *rows)
{
    if (n < 0) return brw_fail("the first %lld rows", (long long)n);
    brw_arena a = { NULL };
    top t = { .f = f, .want = brw_min((size_t)n, brw_num_rows(f)) };
    pthread_mutex_init(&t.lock, NULL);
    int64_t found = run(&t, preds, npreds, by, nby, nthreads, rows, &a);
    for (uint32_t rg = 0; t.part && rg < brw_num_rgs(f); rg++) free(t.part[rg].row);
    if (t.best.text.cur) brw_heap_free(&t.best.text);
    pthread_mutex_destroy(&t.lock);
    brw_arena_free(&a);
    return found;
}

int64_t brw_top(brw_file *f, const brw_pred *preds, int32_t npreds, const brw_order *by, int32_t nby, int64_t n, int nthreads, int64_t *rows)
{
    int64_t found = search(f, preds, npreds, by, nby, n, nthreads, rows);
    /* Several threads may also read a damaged chunk that the result does not need. One thread does not. */
    return found < 0 && nthreads != 1 ? search(f, preds, npreds, by, nby, n, 1, rows) : found;
}
