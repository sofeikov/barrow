/* The join: the rows of the dimension table by their key, and the pairs that rows of facts form
 * with them. */
#include "exec.h"

#define UNSEEN (NONE - 1)       /* in x_worker.join_map: an entry that was not looked up yet */

/* ---- reading the dimension table ---- */

typedef struct {
    uint64_t *num;
    brw_sv *str;
    uint8_t *null;              /* NULL when there are none */
} column;

static const brw_chunk *dim_chunk(x_query *x, uint32_t rg, uint32_t col)
{
    const brw_chunk *c = brw_file_chunk(x->q->dim, rg, col);
    if (c && x->dim_used[col] == 0) x->dim_bytes += brw_chunk_bytes(x->q->dim, rg, col);
    if (rg + 1 == brw_num_rgs(x->q->dim)) x->dim_used[col] = 1;      /* every use reads all row groups in order */
    return c;
}

static int read_column(x_query *x, uint32_t col, column *out)
{
    brw_file *f = x->q->dim;
    const brw_col *type = brw_file_col(f, col);
    bool str = type->cls == BRW_CLS_STR;
    size_t rows = brw_max(brw_blocks(brw_num_rows(f)) * BRW_BLOCK, 1);
    memset(out, 0, sizeof *out);
    if (str) out->str = brw_alloc(&x->arena, rows * sizeof *out->str);
    else out->num = brw_alloc(&x->arena, rows * 8);
    if (!out->str && !out->num) return -1;
    for (uint32_t rg = 0; rg < brw_num_rgs(f); rg++) {
        const brw_chunk *c = dim_chunk(x, rg, col);
        size_t first = (size_t)rg * brw_rg_size(f);
        if (!c) return -1;
        if (c->root && str) brw_str_decode(c->root, 0, brw_blocks(c->n), out->str + first, &x->heap);
        if (c->root && !str) brw_num_decode(c->root, 0, brw_blocks(c->n), out->num + first);
        if (c->nulls == 0) continue;
        if (!out->null && !(out->null = brw_alloc(&x->arena, rows))) return -1;
        for (size_t i = 0; i < c->n; i++) out->null[first + i] = !c->root || !(c->valid[i / 64] >> (i % 64) & 1);
    }
    return 0;
}

/* The rows that satisfy the predicates and have a key. */
static int find_rows(x_query *x, const column *key, uint32_t *rows, uint32_t *n)
{
    const brw_query *q = x->q;
    brw_file *f = q->dim;
    size_t words = brw_blocks(brw_rg_size(f)) * BRW_BLOCK_WORDS;
    uint64_t *mask = brw_alloc_raw(&x->arena, words * 8), *more = brw_alloc_raw(&x->arena, words * 8);
    brw_fpred *p = brw_alloc(&x->arena, (size_t)q->ndim_preds * sizeof *p);
    if (!mask || !more || !p) return -1;
    for (int i = 0; i < q->ndim_preds; i++) if (brw_pred_compile(f, &q->dim_preds[i], &p[i], &x->arena)) return -1;
    *n = 0;
    for (uint32_t rg = 0; rg < brw_num_rgs(f); rg++) {
        size_t count = brw_rg_rows(f, rg), first = (size_t)rg * brw_rg_size(f);
        memset(mask, 0, words * 8);
        brw_set_bits(mask, 0, count);
        for (int i = 0; i < q->ndim_preds; i++) {
            const brw_chunk *c = dim_chunk(x, rg, (uint32_t)p[i].col);
            if (!c) return -1;
            brw_chunk_mask(c, &p[i], 0, brw_blocks(count), mask, more);
            bm_binop(mask, more, mask, count, BM_OP_AND);
        }
        for (size_t i = 0; i < count; i++)
            if ((mask[i / 64] >> (i % 64) & 1) && !(key->null && key->null[first + i])) rows[(*n)++] = (uint32_t)(first + i);
    }
    return 0;
}

/* Keep the rows listed, which rise. */
static void compact(column *c, const uint32_t *rows, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        if (c->num) c->num[i] = c->num[rows[i]];
        if (c->str) c->str[i] = c->str[rows[i]];
        if (c->null) c->null[i] = c->null[rows[i]];
    }
}

/* ---- numbers for the keys ---- */

static uint64_t table_size(size_t n)
{
    uint64_t size = 16;
    while (size < 2 * n) size *= 2;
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
static inline uint64_t str_slot(const x_dim *d, const brw_sv *k)
{
    uint64_t at = brw_sv_hash(k) & d->strs.mask;
    while (d->strs.id[at] != NONE && !brw_sv_eq(&d->strs.key[at], k)) at = (at + 1) & d->strs.mask;
    return at;
}

static uint32_t find_int(const x_dim *d, int64_t k)
{
    if (k < d->min || k > d->max) return NONE;
    if (d->direct) return d->direct[(uint64_t)k - (uint64_t)d->min];
    return d->ints.id[int_slot(d, (uint64_t)k)];
}
static uint32_t find_str(const x_dim *d, const brw_sv *k) { return d->n ? d->strs.id[str_slot(d, k)] : NONE; }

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
    d->strs.key = brw_alloc_raw(&x->arena, size * sizeof *d->strs.key);
    d->strs.id = new_ids(x, size);
    if (!d->strs.key || !d->strs.id) return -1;
    for (uint32_t i = 0; i < d->n; i++) {
        uint64_t at = str_slot(d, &key[i]);
        d->strs.key[at] = key[i];
        if (d->strs.id[at] == NONE) d->strs.id[at] = (*nkeys)++;
        id[i] = d->strs.id[at];
    }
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
    if (a->cls == BRW_CLS_STR) return true;
    bool ta = a->format[0] == 't', tb = b->format[0] == 't';
    return ta || tb ? strncmp(a->format, b->format, 3) == 0 : a->is_bool == b->is_bool;
}

/* Bring uint64 keys to the form that the fact column has, and drop those that it cannot hold. */
static void convert_keys(uint64_t *key, uint32_t *rows, uint32_t *n, bool from_u64, bool to_u64)
{
    if (from_u64 == to_u64) return;
    uint32_t m = 0;
    for (uint32_t i = 0; i < *n; i++) {
        uint64_t k = key[rows[i]];
        bool fits = from_u64 ? k >> 63 : !(k >> 63);        /* below 2^63 either way */
        if (!fits) continue;
        key[rows[i]] = k ^ UINT64_C(1) << 63;
        rows[m++] = rows[i];
    }
    *n = m;
}

int brw_x_dim_load(x_query *x)
{
    const brw_query *q = x->q;
    x_dim *d = &x->dim;
    const brw_col *fact = brw_file_col(x->f, (uint32_t)q->fact_col), *dim = brw_file_col(q->dim, (uint32_t)q->dim_col);
    if (!same_kind(fact, dim))
        return brw_fail("join: column '%s' of type '%s' and column '%s' of type '%s' do not go together", fact->name,
                        fact->format, dim->name, dim->format);
    if (brw_num_rows(q->dim) >= UNSEEN) return brw_fail("join: the second table has too many rows");
    column key;
    x->dim_used = brw_alloc(&x->arena, brw_num_cols(q->dim));
    if (!x->dim_used) return -1;
    uint32_t nkeys = 0, *rows = brw_alloc_raw(&x->arena, brw_max(brw_num_rows(q->dim), 1) * sizeof *rows);
    if (!rows || read_column(x, (uint32_t)q->dim_col, &key) || find_rows(x, &key, rows, &d->n)) return -1;
    if (key.num) convert_keys(key.num, rows, &d->n, dim->xform == BRW_XF_U64, fact->xform == BRW_XF_U64);
    d->num = brw_alloc(&x->arena, (size_t)x->nkeys * sizeof *d->num);
    d->str = brw_alloc(&x->arena, (size_t)x->nkeys * sizeof *d->str);
    d->null = brw_alloc(&x->arena, (size_t)x->nkeys * sizeof *d->null);
    if (!d->num || !d->str || !d->null) return -1;
    for (int k = 0; k < x->nkeys; k++) {
        column c;
        if (!q->keys[k].dim) continue;
        if (read_column(x, (uint32_t)q->keys[k].col, &c)) return -1;
        compact(&c, rows, d->n);
        d->num[k] = c.num;
        d->str[k] = c.str;
        d->null[k] = c.null;
    }
    compact(&key, rows, d->n);
    uint32_t *id = brw_alloc_raw(&x->arena, brw_max(d->n, 1) * sizeof *id);
    if (!id || (key.str ? number_strs(x, key.str, id, &nkeys) : number_ints(x, key.num, id, &nkeys))) return -1;
    return list_rows(x, id, nkeys);
}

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
            if (map[e] == UNSEEN) map[e] = nd->cls == BRW_CLS_STR ? find_str(d, &nd->u.dict.sv[e]) : find_int(d, (int64_t)nd->u.dict.val[e]);
        }
        for (size_t i = 0; i < v->n; i++) id[i] = map[id[i]];
    } else if (nd->cls == BRW_CLS_STR) {
        const brw_sv *s = brw_x_str(w, c, v);
        for (size_t i = 0; i < v->n; i++) id[i] = find_str(d, &s[i]);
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
