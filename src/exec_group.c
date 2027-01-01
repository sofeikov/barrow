/* Group keys, the groups of a worker, and the merge of what all workers found.
 *
 * A worker numbers the groups it meets. When a table of groups grows large without saving work, it
 * is set aside as a run, cut into parts by the hash of the keys, and the worker starts again with
 * an empty one. In the end each part is merged on its own, so that this runs in parallel and in
 * the cache. */
#include "exec.h"

#define NULL_HASH UINT64_C(0x8f3a5d9c1b7e2461)

static int out_of_memory(void) { return brw_fail("out of memory for the groups of a query"); }

bool brw_x_resize(void *array, size_t n, size_t size)
{
    void *p;
    memcpy(&p, array, sizeof p);
    p = realloc(p, n * size);
    if (p) memcpy(array, &p, sizeof p);
    return p != NULL;
}

/* ---- strings ---- */

static inline uint64_t load64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

/* 16 bytes for each multiplication. Of dictionaries with long strings, most of the time goes here. */
uint64_t brw_x_hash(const brw_sv *v)
{
    const uint64_t A = UINT64_C(0xa0761d6478bd642f), B = UINT64_C(0xe7037ed1a0b428db);
    uint64_t h = v->len;
    if (v->len <= 12) {
        uint64_t part[2];
        memcpy(part, v, sizeof part);           /* the length and the bytes, zeros behind them */
        return brw_x_fold(part[0] ^ A, part[1] ^ B);
    }
    if (brw_x_is_null(v)) return NULL_HASH;
    const uint8_t *p = v->ptr;
    size_t n = v->len, i = 0;
    for (; i + 16 < n; i += 16) h = brw_x_fold(load64(p + i) ^ A, load64(p + i + 8) ^ h);
    if (n < 16) return brw_x_fold(brw_x_fold(load64(p) ^ A, load64(p + n - 8) ^ h), B);
    return brw_x_fold(brw_x_fold(load64(p + n - 16) ^ A, load64(p + n - 8) ^ h), B);
}

static int strings_grow(x_strings *s)
{
    uint32_t cap = s->cap ? 2 * s->cap : 1024;
    uint64_t size = brw_x_table_size(cap), *table = calloc(size, 8);
    if (!table || !brw_x_resize(&s->sv, cap, sizeof *s->sv) || !brw_x_resize(&s->hash, cap, 8)) { free(table); return out_of_memory(); }
    free(s->table);
    s->table = table;
    s->mask = size - 1;
    s->cap = cap;
    for (uint32_t i = 0; i < s->n; i++) {
        uint64_t at = s->hash[i] & s->mask;
        while (table[at]) at = (at + 1) & s->mask;
        table[at] = brw_x_entry(s->hash[i], i);
    }
    return 0;
}

static int add_string(x_worker *w, x_strings *s, const brw_sv *v, uint64_t h, bool fades)
{
    brw_sv kept = *v;
    if (fades && v->len > 12 && !brw_x_is_null(v)) {
        uint8_t *copy = brw_heap_get(&w->keep, v->len);
        if (!copy) return -1;
        memcpy(copy, v->ptr, v->len);
        kept.ptr = copy;
        s->copied = true;
    }
    s->sv[s->n] = kept;
    s->hash[s->n++] = h;
    return 0;
}

/* The numbers of up to VEC strings. `fades`: their bytes go away with the vector, so those of a
 * new one are copied. */
static int find_strings(x_worker *w, x_strings *s, const brw_sv *v, size_t n, bool fades, uint32_t *number)
{
    uint64_t h[VEC];
    while (s->n + n > s->cap) if (strings_grow(s)) return -1;
    for (size_t i = 0; i < n; i++) brw_x_prefetch(&v[i]);
    for (size_t i = 0; i < n; i++) { h[i] = brw_x_hash(&v[i]); __builtin_prefetch(&s->table[h[i] & s->mask]); }
    for (size_t i = 0; i < n; i++) {
        uint64_t e = s->table[h[i] & s->mask];
        if (e && e >> 32 == h[i] >> 32) brw_x_prefetch(&s->sv[(uint32_t)e - 1]);
    }
    for (size_t i = 0; i < n; i++) {
        uint64_t at = h[i] & s->mask, e;
        while ((e = s->table[at]) && (e >> 32 != h[i] >> 32 || !brw_sv_eq(&s->sv[(uint32_t)e - 1], &v[i]))) at = (at + 1) & s->mask;
        number[i] = e ? (uint32_t)e - 1 : s->n;
        if (e) continue;
        s->table[at] = brw_x_entry(h[i], s->n);
        if (add_string(w, s, &v[i], h[i], fades)) return -1;
    }
    return 0;
}

void brw_x_strings_free(x_strings *s)
{
    free(s->sv);
    free(s->hash);
    free(s->table);
    *s = (x_strings){ 0 };
}

/* Forget the strings. */
void brw_x_strings_clear(x_strings *s)
{
    if (!s->table) return;
    if (brw_x_too_wide(s->mask + 1, s->n)) { brw_x_strings_free(s); return; }
    memset(s->table, 0, (s->mask + 1) * 8);
    s->n = 0;
}

/* ---- groups ---- */

/* A single string key needs no table: its number is the group. */
static inline bool by_string(const x_query *x) { return x->nkeys == 1 && x->nstr == 1; }

static int groups_reserve(x_worker *w, size_t want)
{
    const x_query *x = w->x;
    x_groups *g = &w->g;
    if (want <= g->cap) return 0;
    size_t cap = brw_max(brw_max(2 * (size_t)g->cap, want), 1024);
    if (cap >= NONE) return brw_fail("a query with more than 4 billion groups");
    if (!by_string(x) && !brw_x_resize(&g->tok, cap * (size_t)(x->ntok + x->nstr), 8)) return out_of_memory();
    for (int s = 0; s < x->nslots; s++) if (!brw_x_resize(&g->state[s], cap, x->slot[s].size)) return out_of_memory();
    if (x->ordered && x->ndistinct) {
        if (!brw_x_resize(&g->local, cap, sizeof *g->local)) return out_of_memory();
        memset(g->local + g->cap, 0xff, (cap - g->cap) * sizeof *g->local);
    }
    g->cap = (uint32_t)cap;
    return 0;
}

static inline uint64_t hash_tokens(const uint64_t *tok, int width)
{
    uint64_t h = 0;
    for (int t = 0; t < width; t++) h = brw_x_hash_step(h, tok[t]);
    return brw_x_hash_end(h);
}

static int table_reserve(x_worker *w, size_t want)
{
    x_groups *g = &w->g;
    int width = w->x->ntok + w->x->nstr;
    if (g->table && 2 * want <= g->mask + 1) return 0;
    uint64_t size = brw_x_table_size(want), *table = calloc(size, 8);
    if (!table) return out_of_memory();
    free(g->table);
    g->table = table;
    g->mask = size - 1;
    for (uint32_t i = 0; i < g->n; i++) {
        uint64_t h = hash_tokens(g->tok + (size_t)i * (size_t)width, width), at = h & g->mask;
        while (table[at]) at = (at + 1) & g->mask;
        table[at] = brw_x_entry(h, i);
    }
    return 0;
}

static inline __attribute__((always_inline)) void probe(x_groups *g, uint64_t *const *tok, size_t n, uint32_t *gid, int width)
{
    uint64_t h[VEC], *table = g->table, mask = g->mask;
    for (size_t i = 0; i < n; i++) h[i] = 0;
    for (int t = 0; t < width; t++) for (size_t i = 0; i < n; i++) h[i] = brw_x_hash_step(h[i], tok[t][i]);
    for (size_t i = 0; i < n; i++) h[i] = brw_x_hash_end(h[i]);
    if (mask >= LARGE_TABLE) for (size_t i = 0; i < n; i++) __builtin_prefetch(&table[h[i] & mask]);
    for (size_t i = 0; i < n; i++) {
        uint64_t at = h[i] & mask;
        for (;; at = (at + 1) & mask) {
            uint64_t e = table[at];
            uint32_t k = (uint32_t)e - 1;
            if (e == 0) {
                k = g->n++;
                table[at] = brw_x_entry(h[i], k);
                for (int t = 0; t < width; t++) g->tok[(size_t)k * (size_t)width + (size_t)t] = tok[t][i];
                gid[i] = k;
                break;
            }
            if (e >> 32 != h[i] >> 32) continue;
            const uint64_t *have = g->tok + (size_t)k * (size_t)width;
            bool same = true;
            for (int t = 0; t < width; t++) same &= have[t] == tok[t][i];
            if (same) { gid[i] = k; break; }
        }
    }
}

static void find_direct(x_groups *g, const uint64_t *tok, size_t n, uint32_t *gid)
{
    uint32_t missing = 0;
    for (size_t i = 0; i < n; i++) { gid[i] = g->direct[tok[i]]; missing |= gid[i] == NONE; }
    if (!missing) return;
    for (size_t i = 0; i < n; i++) {
        uint32_t *at = &g->direct[tok[i]];
        if (*at == NONE) { g->tok[g->n] = tok[i]; *at = g->n++; }
        gid[i] = *at;
    }
}

/* Each key becomes a group, though others may have the same key. */
static void add_loose(x_groups *g, uint64_t *const *tok, size_t n, uint32_t *gid, size_t width)
{
    for (size_t t = 0; t < width; t++) for (size_t i = 0; i < n; i++) g->tok[(g->n + i) * width + t] = tok[t][i];
    for (size_t i = 0; i < n; i++) gid[i] = g->n + (uint32_t)i;
    g->n += (uint32_t)n;
}

/* The groups of n keys, given as an array for each token. Unknown keys become new groups. */
static int find_tokens(x_worker *w, uint64_t *const *tok, size_t n, uint32_t *gid)
{
    x_groups *g = &w->g;
    int width = w->x->ntok + w->x->nstr;
    uint32_t before = g->n;
    if (groups_reserve(w, (size_t)g->n + n)) return -1;
    if (w->x->direct) {
        find_direct(g, tok[0], n, gid);
    } else if (g->loose) {
        add_loose(g, tok, n, gid, (size_t)width);
    } else {
        if (table_reserve(w, (size_t)g->n + n)) return -1;
        if (width == 1) probe(g, tok, n, gid, 1);
        else if (width == 2) probe(g, tok, n, gid, 2);
        else probe(g, tok, n, gid, width);
    }
    brw_x_state_init(w->x, g->state, before, g->n);
    return 0;
}

/* Groups for the strings that are new. */
static int follow_strings(x_worker *w)
{
    x_groups *g = &w->g;
    if (g->n == w->s.n) return 0;
    if (groups_reserve(w, w->s.n)) return -1;
    brw_x_state_init(w->x, g->state, g->n, w->s.n);
    g->n = w->s.n;
    return 0;
}

/* ---- setting groups aside ---- */

uint64_t brw_x_hash_group(const x_worker *w, uint32_t g)
{
    const x_query *x = w->x;
    if (by_string(x)) return brw_x_hash_end(brw_x_hash_step(0, w->s.hash[g]));
    const uint64_t *tok = w->g.tok + (size_t)g * (size_t)(x->ntok + x->nstr);
    uint64_t h = 0;
    for (int t = 0; t < x->ntok; t++) h = brw_x_hash_step(h, tok[t]);
    for (int s = 0; s < x->nstr; s++) h = brw_x_hash_step(h, w->s.hash[tok[x->ntok + s]]);
    return brw_x_hash_end(h);
}

static x_run *new_run(x_worker *w, uint32_t n)
{
    const x_query *x = w->x;
    x_run *r = brw_alloc(&w->arena, sizeof *r);
    if (!r) return NULL;
    r->p.n = n;
    r->hash = brw_alloc_raw(&w->arena, (size_t)n * 8);
    r->p.tok = brw_alloc_raw(&w->arena, (size_t)n * (size_t)x->ntok * 8);
    r->p.str = brw_alloc_raw(&w->arena, (size_t)n * (size_t)x->nstr * sizeof(brw_sv));
    r->p.state = brw_alloc(&w->arena, (size_t)x->nslots * sizeof *r->p.state);
    if (!r->hash || !r->p.tok || !r->p.str || !r->p.state) return NULL;
    for (int s = 0; s < x->nslots; s++)
        if (!(r->p.state[s] = brw_alloc_raw(&w->arena, (size_t)n * x->slot[s].size))) return NULL;
    if (x->ndistinct == 0) return r;
    r->number = brw_alloc_raw(&w->arena, (size_t)n * sizeof *r->number);
    r->merged = brw_alloc_raw(&w->arena, (size_t)n * sizeof *r->merged);
    return r->number && r->merged ? r : NULL;
}

static void forget_maps(x_worker *w)
{
    for (int k = 0; k < w->x->nkeys; k++) {
        x_reader *r = &w->reader[k];
        if (r->map && r->size) memset(r->map, 0xff, ((size_t)r->size + 1) * sizeof *r->map);
    }
}

static void groups_clear(x_worker *w)
{
    x_groups *g = &w->g;
    if (g->direct) for (uint32_t i = 0; i < g->n; i++) g->direct[g->tok[i]] = NONE;
    if (g->table && brw_x_too_wide(g->mask + 1, g->n)) { free(g->table); g->table = NULL; }
    else if (g->table && !g->loose) memset(g->table, 0, (g->mask + 1) * 8);
    brw_x_strings_clear(&w->s);
    if (g->stay) memset(g->local, 0xff, g->n * sizeof *g->local);
    g->stay = false;
    g->n = 0;
    g->use = (x_use){ 0 };
    forget_maps(w);
}

static void copy_permuted(void *to, const void *from, const uint32_t *order, size_t n, size_t size)
{
    uint64_t *t8 = to;
    const uint64_t *f8 = from;
    brw_sv *t16 = to;
    const brw_sv *f16 = from;
    if (size == 8) for (size_t i = 0; i < n; i++) t8[i] = f8[order[i]];
    else for (size_t i = 0; i < n; i++) t16[i] = f16[order[i]];
}

/* Copy the groups of the worker to a new run, part by part. */
static int copy_groups(x_worker *w)
{
    const x_query *x = w->x;
    const x_groups *g = &w->g;
    if (brw_x_tidy(w, 0)) return -1;
    x_run *r = new_run(w, g->n);
    uint64_t *hash = malloc((size_t)g->n * 8);
    uint32_t *order = malloc((size_t)g->n * sizeof *order), next[PARTS];
    if (!r || !hash || !order) { free(hash); free(order); return out_of_memory(); }
    for (uint32_t i = 0; i < g->n; i++) { hash[i] = brw_x_hash_group(w, i); r->at[(hash[i] >> 56) + 1]++; }
    for (int p = 0; p < PARTS; p++) { next[p] = r->at[p]; r->at[p + 1] += r->at[p]; }
    for (uint32_t i = 0; i < g->n; i++) order[next[hash[i] >> 56]++] = i;
    copy_permuted(r->hash, hash, order, g->n, 8);
    size_t ntok = (size_t)x->ntok, nstr = (size_t)x->nstr, width = ntok + nstr;
    for (uint32_t i = 0; i < g->n; i++) {
        const uint64_t self = order[i], *tok = by_string(x) ? &self : g->tok + order[i] * width;
        for (size_t t = 0; t < ntok; t++) r->p.tok[i * ntok + t] = tok[t];
        for (size_t s = 0; s < nstr; s++) r->p.str[i * nstr + s] = w->s.sv[tok[ntok + s]];
    }
    for (int s = 0; s < x->nslots; s++) copy_permuted(r->p.state[s], g->state[s], order, g->n, x->slot[s].size);
    for (uint32_t i = 0; r->number && i < g->n; i++) r->number[order[i]] = i;
    free(hash);
    free(order);
    r->loose = g->loose;
    r->order = (uint64_t)w->rg << 32 | w->rg_runs++;
    r->best = w->best;
    w->best = (brw_heap){ 0 };
    w->best_bytes = w->best_stale = 0;
    r->next = w->runs;
    w->runs = r;
    return 0;
}

static int set_aside(x_worker *w)
{
    if (w->g.n == 0) return 0;
    if (copy_groups(w) || brw_x_distinct_aside(w, w->runs)) return -1;
    groups_clear(w);
    return 0;
}

/* Sums of floats are kept for each row group. With count(distinct), few groups keep their numbers, so that
 * the pairs of a group and a value can stay too: only the states begin again. A group without rows in the
 * next row group then has states without values, and to merge these changes nothing. But each run has a copy of
 * all groups, so they do not stay when most of them had no rows, as in a file that is sorted by the key. */
static int end_row_group(x_worker *w)
{
    x_groups *g = &w->g;
    bool few = 8 * (uint64_t)g->n <= w->left && !(g->stay && 2 * (uint64_t)g->nlocal < g->n);
    if (w->x->ndistinct == 0 || g->n == 0 || g->loose || !few) return set_aside(w);
    if (copy_groups(w)) return -1;
    brw_x_state_init(w->x, g->state, 0, g->n);
    memset(g->local, 0xff, g->n * sizeof *g->local);
    g->stay = true;
    g->nlocal = 0;
    g->use = (x_use){ 0 };
    return 0;
}

static int set_aside_if_large(x_worker *w)
{
    x_groups *g = &w->g;
    uint64_t n = g->stay ? g->nlocal : g->n;
    if (!brw_x_many(&g->use, n)) return 0;
    /* Pairs that go with the groups wait for their last numbers, so equal ones pile up until the end. */
    if (w->x->ndistinct && !w->x->ordered && brw_x_from_few(&g->use, n)) return 0;
    g->nloose = brw_x_all_new(&g->use, n) ? g->nloose + 1 : 0;
    if (set_aside(w)) return -1;
    g->loose = g->nloose % LOOSE_RUNS != 0;
    return 0;
}

/* Between row groups: look for equal keys again. The table is empty while `loose` is set. */
static int end_loose(x_worker *w)
{
    if (!w->g.loose) return 0;
    if (set_aside(w)) return -1;
    w->g.loose = false;
    return 0;
}

/* ---- keys ---- */

static inline uint64_t low_bits(unsigned n) { return n >= 64 ? ~UINT64_C(0) : (UINT64_C(1) << n) - 1; }

/* 0 and -0 are one number, and so are all NaNs. */
static inline uint64_t one_f64(uint64_t bits)
{
    if ((bits & INT64_MAX) > UINT64_C(0x7ff0000000000000)) return UINT64_C(0x7ff8000000000000);
    return bits == UINT64_C(1) << 63 ? 0 : bits;
}
static inline uint64_t one_f32(uint64_t bits)
{
    if ((bits & 0x7fffffff) > 0x7f800000) return 0x7fc00000;
    return bits == 0x80000000 ? 0 : bits;
}

void brw_x_same_numbers(const brw_col *type, const uint64_t *restrict v, size_t n, uint64_t *restrict out)
{
    if (type->cls == BRW_CLS_F64) for (size_t i = 0; i < n; i++) out[i] = one_f64(v[i]);
    else if (type->xform == BRW_XF_F32) for (size_t i = 0; i < n; i++) out[i] = one_f32(v[i]);
    else memcpy(out, v, n * 8);
}

/* Add the numbers v to their place in the tokens, which is zero. */
static void put_numbers(const x_key *k, const uint64_t *restrict v, size_t n, uint64_t *restrict tok)
{
    uint64_t base = (uint64_t)k->base, mask = low_bits(k->bits);
    unsigned shift = k->shift;
    if (k->type->cls == BRW_CLS_F64) for (size_t i = 0; i < n; i++) tok[i] |= one_f64(v[i]);
    else if (k->type->xform == BRW_XF_F32) for (size_t i = 0; i < n; i++) tok[i] |= one_f32(v[i]) << shift;
    else for (size_t i = 0; i < n; i++) tok[i] |= ((v[i] - base) & mask) << shift;
}

static inline void put_null(const x_key *k, uint64_t *const *tok, size_t i)
{
    tok[k->tok][i] &= ~(low_bits(k->bits) << k->shift);
    tok[k->null_tok][i] |= UINT64_C(1) << k->null_shift;
}

/* What entries of a dictionary stand for: numbers of strings, or groups when the key is the only
 * one and a number. */
static int look_up(x_worker *w, x_strings *s, int k, const uint32_t *code, size_t n, uint32_t *out)
{
    const x_key *key = &w->x->key[k];
    const x_reader *r = &w->reader[k];
#define IS_NULL(c) (r->src_col >= 0 ? (r->flag && (r->flag[c] & NULL_ROW) != 0) : ((c) == r->size || (r->null && r->null[c])))
    if (key->str >= 0) {
        brw_sv v[VEC];
        for (size_t i = 0; i < n; i++) v[i] = IS_NULL(code[i]) ? NULL_VIEW : r->sv[code[i]];
        return find_strings(w, s, v, n, false, out);
    }
    if (n == 0) return 0;
    for (int t = 0; t < w->x->ntok; t++) memset(w->tok[t], 0, n * 8);
    if (r->src_col >= 0) {
        const uint8_t *fl = r->flag;
        for (size_t i = 0; i < n; i++) {
            if (fl && (fl[code[i]] & NULL_ROW)) put_null(key, w->tok, i);
            else put_numbers(key, &r->val[code[i]], 1, w->tok[key->tok] + i);
        }
    } else {
        for (size_t i = 0; i < n; i++) {
            if (code[i] == r->size || (r->null && r->null[code[i]])) put_null(key, w->tok, i);
            else put_numbers(key, &r->val[code[i]], 1, w->tok[key->tok] + i);
        }
    }
#undef IS_NULL
    return find_tokens(w, w->tok, n, out);
}

/* The same for the entries of n rows, by the map of the reader. */
static int look_up_all(x_worker *w, x_strings *s, int k, const uint32_t *code, size_t n, uint32_t *out)
{
    uint32_t *map = w->reader[k].map, missing = 0, some[VEC], found[VEC];
    for (size_t i = 0; i < n; i++) { out[i] = map[code[i]]; missing |= out[i] == NONE; }
    if (!missing) return 0;
    size_t m = 0;
    for (size_t i = 0; i < n; i++) if (map[code[i]] == NONE) { some[m++] = code[i]; map[code[i]] = 0; }
    if (look_up(w, s, k, some, m, found)) return -1;
    for (size_t i = 0; i < m; i++) map[some[i]] = found[i];
    for (size_t i = 0; i < n; i++) out[i] = map[code[i]];
    return 0;
}

int brw_x_number_strings(x_worker *w, x_strings *s, int k, const x_raw *raw, size_t n, uint32_t *out)
{
    if (raw->code) return look_up_all(w, s, k, raw->code, n, out);
    return find_strings(w, s, raw->sv, n, brw_x_str_fades(w, w->x->key[k].col), out);
}

/* Set the tokens of key k. */
static int add_key(x_worker *w, int k, const x_raw *raw, size_t n)
{
    const x_key *key = &w->x->key[k];
    const x_reader *r = &w->reader[k];
    if (key->str >= 0) {
        uint32_t number[VEC];
        uint64_t *tok = w->tok[w->x->ntok + key->str];
        if (brw_x_number_strings(w, &w->s, k, raw, n, number)) return -1;
        for (size_t i = 0; i < n; i++) tok[i] = number[i];
        return 0;
    }
    uint64_t v[VEC];
    if (raw->code) for (size_t i = 0; i < n; i++) v[i] = r->val[raw->code[i]];
    put_numbers(key, raw->code ? v : raw->val, n, w->tok[key->tok]);
    for (size_t i = 0; i < raw->nnull; i++) put_null(key, w->tok, raw->null[i]);
    if (raw->code && r->null) for (size_t i = 0; i < n; i++) if (r->null[raw->code[i]]) put_null(key, w->tok, i);
    return 0;
}

static int look_up_groups(x_worker *w, const x_raw *raw, size_t n, uint32_t *gid)
{
    const x_query *x = w->x;
    w->g.use.asked += n;
    if (by_string(x)) return brw_x_number_strings(w, &w->s, 0, &raw[0], n, gid) || follow_strings(w) ? -1 : 0;
    if (x->nkeys == 1 && raw[0].code) return look_up_all(w, NULL, 0, raw[0].code, n, gid);
    for (int t = 0; t < x->ntok; t++) memset(w->tok[t], 0, n * 8);
    for (int k = 0; k < x->nkeys; k++) if (add_key(w, k, &raw[k], n)) return -1;
    return find_tokens(w, w->tok, n, gid);
}

static int find_groups(x_worker *w, const x_raw *raw, size_t n, uint32_t *gid)
{
    x_groups *g = &w->g;
    if (look_up_groups(w, raw, n, gid)) return -1;
    if (!g->stay) return 0;
    for (size_t i = 0; i < n; i++) {
        if (g->local[gid[i]] != NONE) continue;
        if (g->nlocal < MOST_BANKED) g->group[g->nlocal] = gid[i];
        g->local[gid[i]] = g->nlocal++;
    }
    return 0;
}

/* ---- reading keys ---- */

/* A map is used for strings and for a single key. */
static inline bool has_map(const x_query *x, const x_key *k) { return k->str >= 0 || (x->nkeys == 1 && k == x->key); }

int brw_x_open_keys(x_worker *w)
{
    static const uint8_t YES[1] = { 1 };
    static const uint64_t ZERO[1];
    static const brw_sv EMPTY[1];
    const x_query *x = w->x;
    for (int k = 0; k < x->nkeys + x->ndistinct; k++) {
        x_reader *r = &w->reader[k];
        if (x->key[k].joined) continue;
        if (brw_x_open(w, x->key[k].col)) return -1;
        *r = (x_reader){ .map = r->map, .src_col = -1 };
        if (x->col[x->key[k].col].calc) {
            const x_lifted *lf = &w->lifted[x->key[k].col];
            if (lf->rg_tag == w->rg + 1 && lf->size > 0) {
                r->src_col = lf->src_col;
                r->codes = w->chunk[r->src_col]->root->kid[0];
                r->size = lf->size;
                r->val = lf->val;
                r->sv = lf->str;
                r->flag = lf->flag;
                r->has_err = lf->has_err;
                r->null = NULL;
                if (r->map) memset(r->map, 0xff, ((size_t)r->size + 1) * sizeof *r->map);
            }
            continue;
        }
        const brw_node *nd = w->chunk[x->key[k].col]->root;
        if (!nd) { r->size = 1; r->null = YES; r->val = ZERO; r->sv = EMPTY; }
        else if (x->q->flags & BRW_Q_NO_DICT_GROUP) continue;
        else if (nd->enc == BRW_ENC_CONST) { r->size = 1; r->val = &nd->u.cst.bits; r->sv = &nd->u.cst.sv; }
        else if (nd->enc == BRW_ENC_DICT) { r->size = nd->u.dict.size; r->codes = nd->kid[0]; r->val = nd->u.dict.val; r->sv = nd->u.dict.sv; }
        if (r->map) memset(r->map, 0xff, ((size_t)r->size + 1) * sizeof *r->map);
    }
    return 0;
}

int brw_x_read_key(x_worker *w, int k, const x_vec *v, x_raw *raw)
{
    const x_key *key = &w->x->key[k];
    const x_reader *r = &w->reader[k];
    *raw = (x_raw){ 0 };
    if (key->joined) { raw->code = w->dim_row[w->x->joined[key->joined - 1].top]; return 0; }
    if (r->src_col >= 0) {
        brw_x_codes(w, r->src_col, v, w->code[k]);
        const uint64_t *valid = w->chunk[r->src_col]->valid;
        if (valid) {
            if (v->idx) {
                for (size_t i = 0; i < v->n; i++)
                    if (~valid[v->idx[i] / 64] >> (v->idx[i] % 64) & 1) w->code[k][i] = r->size;
            } else {
                for (size_t i = 0; i < brw_words(v->n); i++) {
                    uint64_t holes = ~valid[(size_t)v->block * BRW_BLOCK_WORDS + i];
                    if (i == v->n / 64) holes &= bm_tail_mask(v->n);
                    for (; holes; holes &= holes - 1)
                        w->code[k][i * 64 + (size_t)__builtin_ctzll(holes)] = r->size;
                }
            }
        }
        if (r->has_err) {
            uint8_t bad = 0;
            for (size_t i = 0; i < v->n; i++) {
                uint8_t f = r->flag[w->code[k][i]];
                bad |= f & NULL_ROW ? 0 : f;
            }
            if (bad) return brw_x_report_flag(w->x->col[key->col].calc, bad);
        }
        raw->code = w->code[k];
        raw->null = w->null[k];
        if (r->flag) {
            size_t nnull = 0;
            for (size_t i = 0; i < v->n; i++) {
                w->null[k][nnull] = (uint16_t)i;
                nnull += (r->flag[w->code[k][i]] & NULL_ROW) != 0;
            }
            raw->nnull = nnull;
        }
        return 0;
    }
    if (brw_x_ready(w, key->col, v)) return -1;
    raw->null = w->null[k];
    raw->nnull = r->null ? 0 : brw_x_nulls(w, key->col, v, w->null[k]);
    if (r->size) {
        raw->code = w->code[k];
        if (r->codes) brw_x_codes(w, key->col, v, w->code[k]);
        else memset(w->code[k], 0, v->n * sizeof *w->code[k]);
        if (has_map(w->x, key)) for (size_t i = 0; i < raw->nnull; i++) w->code[k][w->null[k][i]] = r->size;
    } else if (key->str >= 0) {
        brw_sv *s = brw_x_str(w, key->col, v);
        for (size_t i = 0; i < raw->nnull; i++) s[w->null[k][i]] = NULL_VIEW;
        raw->sv = s;
    } else {
        raw->val = brw_x_num(w, key->col, v);
    }
    return 0;
}

static int group_vector(x_worker *w, const x_vec *v)
{
    if (set_aside_if_large(w)) return -1;
    for (int k = 0; k < w->x->nkeys; k++) if (brw_x_read_key(w, k, v, &w->raw[k])) return -1;
    return find_groups(w, w->raw, v->n, w->gid) || brw_x_update(w, v, w->gid) ? -1 : 0;
}

/* ---- runs of rows with equal keys ----
 *
 * When every key is stored in runs, a group is looked up once for each run of rows in which no key
 * changes. */

typedef struct {
    const uint32_t *end;
    const uint64_t *val;        /* codes, where there is a dictionary */
    uint32_t at;
} runs;

/* A SPARSE node as runs. */
static uint32_t runs_of_sparse(const brw_node *nd, uint32_t *end, uint64_t *val)
{
    uint32_t n = 0, at = 0;
    for (uint32_t e = 0; e < nd->u.sparse.count; e++) {
        uint32_t pos = nd->u.sparse.pos[e];
        if (pos > at) { end[n] = pos; val[n++] = nd->u.sparse.fill; }
        end[n] = at = pos + 1;
        val[n++] = nd->u.sparse.val[e];
    }
    if (at < nd->n) { end[n] = nd->n; val[n++] = nd->u.sparse.fill; }
    return n;
}

/* The runs of key k. False when it has none, or more than `limit`. */
static bool runs_of(x_worker *w, int k, size_t limit, runs *out, size_t *count)
{
    static const uint64_t ZERO[1];
    if (w->x->col[w->x->key[k].col].calc) return false;
    const brw_chunk *c = w->chunk[w->x->key[k].col];
    const x_reader *r = &w->reader[k];
    const brw_node *nd = r->size ? r->codes : c->root;
    *out = (runs){ &w->rows, ZERO, 0 };
    *count = 1;
    if (c->valid) return false;
    if (!nd) return true;
    if (nd->enc == BRW_ENC_CONST) { out->val = &nd->u.cst.bits; return true; }
    if (nd->enc == BRW_ENC_RLE && nd->u.rle.runs <= limit) {
        *out = (runs){ nd->u.rle.end, nd->u.rle.val, 0 };
        *count = nd->u.rle.runs;
        return true;
    }
    if (nd->enc != BRW_ENC_SPARSE || 2 * (size_t)nd->u.sparse.count + 1 > limit) return false;
    *count = runs_of_sparse(nd, w->run_end[k], w->run_val[k]);
    *out = (runs){ w->run_end[k], w->run_val[k], 0 };
    return true;
}

/* How many of the rows before `row` pass. */
static inline uint32_t rank_of(const x_worker *w, uint32_t row)
{
    uint64_t below = row % 64 ? w->mask[row / 64] << (64 - row % 64) : 0;
    return w->rank_at[row / 64] + (uint32_t)__builtin_popcountll(below);
}

static int segments_init(x_worker *w)
{
    const x_query *x = w->x;
    size_t rows = brw_rg_size(x->f), n = rows / 2 + 2;
    w->rank_at = brw_alloc_raw(&w->arena, (rows / 64 + 1) * sizeof *w->rank_at);
    w->seg_rows = brw_alloc_raw(&w->arena, n * sizeof *w->seg_rows);
    w->seg_gid = brw_alloc_raw(&w->arena, n * sizeof *w->seg_gid);
    if (!w->rank_at || !w->seg_rows || !w->seg_gid) return -1;
    for (int k = 0; k < x->nkeys; k++) {
        w->seg_val[k] = brw_alloc_raw(&w->arena, n * 8);
        w->run_val[k] = brw_alloc_raw(&w->arena, n * 8);
        w->run_end[k] = brw_alloc_raw(&w->arena, n * sizeof **w->run_end);
        if (!w->seg_val[k] || !w->run_val[k] || !w->run_end[k]) return -1;
    }
    return 0;
}

/* Cut the row group where any key changes, and keep the segments with rows that pass. */
static uint32_t cut(x_worker *w, runs *r)
{
    int nkeys = w->x->nkeys;
    uint32_t n = 0, before = 0;
    if (!w->all) {
        uint32_t sum = 0;
        for (size_t i = 0; i < brw_words(w->rows); i++) { w->rank_at[i] = sum; sum += (uint32_t)__builtin_popcountll(w->mask[i]); }
        w->rank_at[brw_words(w->rows)] = sum;
    }
    for (uint32_t at = 0; at < w->rows;) {
        uint32_t end = w->rows;
        for (int k = 0; k < nkeys; k++) end = r[k].end[r[k].at] < end ? r[k].end[r[k].at] : end;
        for (int k = 0; k < nkeys; k++) {
            w->seg_val[k][n] = r[k].val[r[k].at];
            r[k].at += r[k].end[r[k].at] == end;
        }
        uint32_t passed = w->all ? end : rank_of(w, end);
        w->seg_rows[n] = passed - before;
        n += passed > before;
        before = passed;
        at = end;
    }
    return n;
}

/* Find the groups by segments, and set w->segs, or 0 when the keys are not stored that way. */
static int find_segments(x_worker *w, runs *r)
{
    const x_query *x = w->x;
    size_t limit = brw_min(w->left, w->rows) / 2, total = 0, count;
    w->segs = 0;
    if (brw_x_is_staged(x) || w->is_full || (x->q->flags & BRW_Q_NO_DICT_GROUP)) return 0;
    if (!w->rank_at && segments_init(w)) return -1;
    for (int k = 0; k < x->nkeys; k++) {
        if (!runs_of(w, k, limit, &r[k], &count)) return 0;
        total += count;
    }
    if (total > limit) return 0;
    w->segs = cut(w, r);
    for (size_t at = 0; at < w->segs; at += VEC) {
        size_t n = brw_min(VEC, w->segs - at);
        for (int k = 0; k < x->nkeys; k++) {
            const uint64_t *val = w->seg_val[k] + at;
            w->raw[k] = (x_raw){ .val = val };
            if (w->reader[k].size == 0) continue;
            for (size_t i = 0; i < n; i++) w->code[k][i] = (uint32_t)val[i];
            w->raw[k].code = w->code[k];
        }
        if (find_groups(w, w->raw, n, w->seg_gid + at)) return -1;
    }
    w->seg_at = 0;
    w->seg_left = w->segs ? w->seg_rows[0] : 0;
    return 0;
}

/* The groups of the next n rows that pass. */
static void expand(x_worker *w, size_t n, uint32_t *gid)
{
    while (n > 0) {
        if (w->seg_left == 0) w->seg_left = w->seg_rows[++w->seg_at];
        size_t k = brw_min(n, w->seg_left);
        uint32_t g = w->seg_gid[w->seg_at];
        for (size_t i = 0; i < k; i++) gid[i] = g;
        gid += k;
        n -= k;
        w->seg_left -= (uint32_t)k;
    }
}

static int group_segments(x_worker *w, bool any)
{
    x_vec v;
    if (w->x->count_rows) {
        uint64_t *rows = w->g.state[0];
        for (uint32_t s = 0; s < w->segs; s++) rows[w->seg_gid[s]] += w->seg_rows[s];
        w->done[0] = true;
    }
    if (!any) return 0;
    for (brw_x_start(w); brw_x_next(w, &v);) {
        expand(w, v.n, w->gid);
        if (brw_x_update(w, &v, w->gid)) return -1;
    }
    return 0;
}

/* ---- a row group ---- */

int brw_x_group_init(x_worker *w)
{
    const x_query *x = w->x;
    size_t nk = (size_t)x->nkeys, read = nk + (size_t)x->ndistinct, width = (size_t)(x->ntok + x->nstr);
    w->reader = brw_alloc(&w->arena, read * sizeof *w->reader);
    w->raw = brw_alloc(&w->arena, read * sizeof *w->raw);
    w->code = brw_alloc(&w->arena, read * sizeof *w->code);
    w->null = brw_alloc(&w->arena, read * sizeof *w->null);
    w->tok = brw_alloc(&w->arena, width * sizeof *w->tok);
    w->runs_of = brw_alloc(&w->arena, nk * sizeof(runs));
    w->seg_val = brw_alloc(&w->arena, nk * sizeof *w->seg_val);
    w->run_val = brw_alloc(&w->arena, nk * sizeof *w->run_val);
    w->run_end = brw_alloc(&w->arena, nk * sizeof *w->run_end);
    w->g.state = brw_alloc(&w->arena, brw_max((size_t)x->nslots, 1) * sizeof *w->g.state);
    if (!w->reader || !w->raw || !w->code || !w->null || !w->tok || !w->runs_of || !w->seg_val || !w->run_val || !w->run_end || !w->g.state)
        return -1;
    for (size_t t = 0; t < width; t++) if (!(w->tok[t] = brw_alloc_raw(&w->arena, VEC * 8))) return -1;
    for (int k = 0; k < x->nkeys + x->ndistinct; k++) {
        const x_key *key = &x->key[k];
        x_reader *r = &w->reader[k];
        const x_dim *dim = key->joined ? &x->dim[x->joined[key->joined - 1].top] : NULL;
        size_t entries = dim ? (size_t)dim->n + 1 : BRW_MAX_DICT;
        r->src_col = -1;
        w->code[k] = brw_alloc_raw(&w->arena, VEC * sizeof **w->code);
        w->null[k] = brw_alloc_raw(&w->arena, VEC * sizeof **w->null);
        if (!w->code[k] || !w->null[k]) return -1;
        if (has_map(x, key) && !(r->map = brw_alloc_raw(&w->arena, (entries + 1) * sizeof *r->map))) return -1;
        if (!dim) continue;
        r->size = (uint32_t)entries;
        r->val = dim->num[key->joined - 1];
        r->sv = dim->str[key->joined - 1];
        r->null = dim->null[key->joined - 1];
        if (r->map) memset(r->map, 0xff, (entries + 1) * sizeof *r->map);        /* its codes mean the same in every row group */
    }
    if (nk == 0) return groups_reserve(w, 1);
    forget_maps(w);
    if (!x->direct) return 0;
    size_t size = (size_t)1 << x->tok_bits;
    if (!(w->g.direct = brw_alloc_raw(&w->arena, size * sizeof *w->g.direct))) return -1;
    memset(w->g.direct, 0xff, size * sizeof *w->g.direct);
    return 0;
}

void brw_x_group_free(x_worker *w)
{
    for (int s = 0; w->g.state && s < w->x->nslots; s++) free(w->g.state[s]);
    for (x_run *r = w->runs; r; r = r->next) brw_heap_free(&r->best);
    free(w->g.tok);
    free(w->g.local);
    free(w->g.table);
    brw_x_strings_free(&w->s);
}

static int begin_groups(x_worker *w)
{
    w->rg_runs = 0;
    w->g.nloose = 0;            /* what happens in a row group depends on nothing before it */
    if (end_loose(w) || brw_x_open_keys(w) || set_aside_if_large(w) || brw_x_distinct_begin(w)) return -1;
    return brw_x_join_begin(w);
}

static int group_rows(x_worker *w)
{
    x_vec v, part;
    bool join = brw_x_is_staged(w->x);
    int more;
    while (brw_x_next(w, &v)) {
        if (!join) { if (group_vector(w, &v)) return -1; continue; }
        brw_x_join_start(w, &v);
        while ((more = brw_x_join_next(w, &part)) > 0) if (group_vector(w, &part)) return -1;
        if (more < 0) return -1;
    }
    return 0;
}

/* ---- 2D GROUP BY contingency matrix ---- */

#define MAT_MAX_CELLS 16384
#define MAT_MAX_BYTES 65536

typedef struct {
    int input;                  /* -1 for key 0 */
    int col;
    int src_col;
    uint32_t D;
    uint32_t Dp;
    bool lifted;
    bool is_f32;
    bool has_err;
    bool str_fades;
    const uint64_t *val;
    const brw_sv *sv;
    const uint8_t *flag;
    const brw_node *codes;
    const uint64_t *valid;
} gdict_src;

static bool gdict_src_for(const x_worker *w, int input, int col, gdict_src *out)
{
    const x_col *xc = &w->x->col[col];
    if (xc->joined) return false;
    bool lifted = xc->calc != NULL;
    int src_col = col;
    const x_lifted *lf = NULL;
    if (lifted) {
        lf = &w->lifted[col];
        if (lf->rg_tag != w->rg + 1 || lf->size == 0) return false;
        src_col = lf->src_col;
    }
    const brw_chunk *sc = w->chunk[src_col];
    if (!sc || !sc->root || sc->root->enc != BRW_ENC_DICT) return false;
    const brw_node *nd = sc->root;
    uint32_t D = lifted ? lf->size : nd->u.dict.size;
    *out = (gdict_src){
        .input = input,
        .col = col,
        .src_col = src_col,
        .D = D,
        .Dp = D + 1,
        .lifted = lifted,
        .is_f32 = !lifted && xc->type->xform == BRW_XF_F32,
        .has_err = lifted && lf->has_err,
        .str_fades = brw_x_str_fades(w, src_col),
        .val = lifted ? lf->val : nd->u.dict.val,
        .sv = lifted ? lf->str : nd->u.dict.sv,
        .flag = lifted ? lf->flag : NULL,
        .codes = nd->kid[0],
        .valid = sc->valid,
    };
    return true;
}

static int ghist_prepare(x_worker *w, size_t nbuf, const size_t *lens)
{
    if (nbuf > w->hist_n) {
        uint32_t **buf = realloc(w->hist_buf, nbuf * sizeof *buf);
        if (!buf) return brw_fail("out of memory for 2D group histograms");
        w->hist_buf = buf;
        size_t *cap = realloc(w->hist_cap, nbuf * sizeof *cap);
        if (!cap) return brw_fail("out of memory for 2D group histogram sizes");
        w->hist_cap = cap;
        for (size_t i = w->hist_n; i < nbuf; i++) { w->hist_buf[i] = NULL; w->hist_cap[i] = 0; }
        w->hist_n = nbuf;
    }
    for (size_t i = 0; i < nbuf; i++) {
        if (w->hist_cap[i] < lens[i]) {
            size_t cap = brw_max(lens[i], w->hist_cap[i] * 2);
            uint32_t *p = realloc(w->hist_buf[i], cap * sizeof *p);
            if (!p) return brw_fail("out of memory for 2D group histogram");
            w->hist_buf[i] = p;
            w->hist_cap[i] = cap;
        }
        memset(w->hist_buf[i], 0, lens[i] * sizeof(uint32_t));
    }
    return 0;
}

static void gdecode_codes(const gdict_src *ds, size_t b, uint32_t rows, uint16_t *out)
{
    brw_num_decode_narrow(ds->codes, b, 1, 2, out);
    if (!ds->valid) return;
    const uint64_t *valid = ds->valid + b * BRW_BLOCK_WORDS;
    size_t nw = brw_words(rows);
    for (size_t k = 0; k < nw; k++) {
        uint64_t holes = ~valid[k];
        if (k + 1 == nw) holes &= bm_tail_mask(rows);
        for (; holes; holes &= holes - 1) out[k * 64 + (size_t)__builtin_ctzll(holes)] = (uint16_t)ds->D;
    }
}

typedef struct {
    const x_worker *owner;
    const gdict_src *key_ds;
    const gdict_src *in_ds;
    const size_t *lens;
    size_t nact, nmat, step;
    uint8_t *used;
} mat_job;

static void mat_piece(void *ctx, size_t piece, int worker)
{
    const mat_job *j = ctx;
    x_query *x = j->owner->x;
    if (atomic_load_explicit(&x->failed, memory_order_relaxed)) return;
    x_worker *h = brw_x_helper(j->owner, worker, NULL);
    if (!h) { brw_x_fail(x); return; }
    if (h->hist_task != j->owner->task + 1) {
        if (ghist_prepare(h, j->nmat, j->lens)) { brw_x_fail(x); return; }
        h->hist_task = j->owner->task + 1;
    }
    if (!j->used[worker]) j->used[worker] = 1;
    size_t b0 = piece * j->step, b1 = brw_min(b0 + j->step, h->blocks);
    uint16_t gk[VEC], vc[VEC];
    for (size_t b = b0; b < b1; b++) {
        uint32_t rows = (uint32_t)brw_block_len(h->rows, b);
        size_t nw = brw_words(rows);
        const uint64_t *sel = h->all ? NULL : h->mask + b * BRW_BLOCK_WORDS;
        if (sel && brw_block_empty(sel)) continue;
        gdecode_codes(j->key_ds, b, rows, gk);
        if (j->nact == 0) {
            uint32_t *restrict rc = h->hist_buf[0];
            if (!sel) {
                for (uint32_t r = 0; r < rows; r++) rc[gk[r]]++;
            } else {
                for (size_t k = 0; k < nw; k++)
                    for (uint64_t m = sel[k]; m; m &= m - 1) rc[gk[k * 64 + (size_t)__builtin_ctzll(m)]]++;
            }
            continue;
        }
        for (size_t a = 0; a < j->nact; a++) {
            const gdict_src *ds = &j->in_ds[a];
            uint32_t *restrict H = h->hist_buf[a], Dp = ds->Dp;
            gdecode_codes(ds, b, rows, vc);
            if (!sel) {
                for (uint32_t r = 0; r < rows; r++) H[(uint32_t)gk[r] * Dp + vc[r]]++;
            } else {
                for (size_t k = 0; k < nw; k++)
                    for (uint64_t m = sel[k]; m; m &= m - 1) {
                        size_t r = k * 64 + (size_t)__builtin_ctzll(m);
                        H[(uint32_t)gk[r] * Dp + vc[r]]++;
                    }
            }
        }
    }
}

static inline bool gbetter(int op, const brw_sv *v, const brw_sv *than)
{
    if (brw_x_is_null(v)) return false;
    if (brw_x_is_null(than)) return true;
    int c = brw_sv_cmp(v, than);
    return op == S_MINS ? c < 0 : c > 0;
}

static int reduce_mat_entry(x_worker *w, const gdict_src *ds, uint32_t gid, uint32_t c, uint64_t cnt, brw_i128 *s64, int *best_c)
{
    const x_query *x = w->x;
    const x_input *in = &x->input[ds->input];
    if (ds->has_err && ds->flag[c] && !(ds->flag[c] & NULL_ROW)) return brw_x_report_flag(x->col[ds->col].calc, ds->flag[c]);
    if (ds->flag && (ds->flag[c] & NULL_ROW)) return 0;
    bool count_only = w->need[ds->input] == NEED_COUNT;
    for (int s = in->slot; s < in->slot + in->slots; s++) {
        if (w->done[s]) continue;
        uint8_t op = x->slot[s].op;
        if (op == S_COUNT) { ((uint64_t *)w->g.state[s])[gid] += cnt; continue; }
        if (count_only) continue;
        switch (op) {
        case S_SUM64: *s64 += (brw_i128)(int64_t)ds->val[c] * (brw_i128)cnt; break;
        case S_SUM128: ((brw_i128 *)w->g.state[s])[gid] += (brw_i128)(int64_t)ds->val[c] * (brw_i128)cnt; break;
        case S_SUMF: {
            double d = ds->is_f32 ? (double)brw_bits_f32(ds->val[c]) : brw_bits_f64(ds->val[c]);
            ((double *)w->g.state[s])[gid] += (double)cnt * d;
            break;
        }
        case S_MIN: {
            int64_t v = in->form == X_F64 || ds->is_f32
                ? (int64_t)brw_x_order(ds->is_f32 ? brw_f64_bits((double)brw_bits_f32(ds->val[c])) : ds->val[c])
                : (int64_t)ds->val[c];
            int64_t *t = &((int64_t *)w->g.state[s])[gid];
            if (v < *t) *t = v;
            break;
        }
        case S_MAX: {
            int64_t v = in->form == X_F64 || ds->is_f32
                ? (int64_t)brw_x_order(ds->is_f32 ? brw_f64_bits((double)brw_bits_f32(ds->val[c])) : ds->val[c])
                : (int64_t)ds->val[c];
            int64_t *t = &((int64_t *)w->g.state[s])[gid];
            if (v > *t) *t = v;
            break;
        }
        case S_MINS: case S_MAXS: {
            brw_sv *t = &((brw_sv *)w->g.state[s])[gid];
            if (gbetter(op, &ds->sv[c], t)) { *t = ds->sv[c]; best_c[s - in->slot] = (int)c; }
            break;
        }
        default: break;
        }
    }
    return 0;
}

static int reduce_mat_row(x_worker *w, const gdict_src *ds, uint32_t gid, const uint32_t *row)
{
    const x_query *x = w->x;
    const x_input *in = &x->input[ds->input];
    brw_i128 s64 = 0;
    int best_c[8];
    int nslots = in->slots;
    int *best = nslots <= 8 ? best_c : malloc((size_t)nslots * sizeof *best);
    if (!best) return brw_fail("out of memory");
    for (int k = 0; k < nslots; k++) best[k] = -1;
    int rc = 0;
    for (uint32_t c = 0; c < ds->D; c++) {
        if (row[c] == 0) continue;
        if ((rc = reduce_mat_entry(w, ds, gid, c, row[c], &s64, best))) break;
    }
    if (!rc && ds->lifted && row[ds->D] > 0) rc = reduce_mat_entry(w, ds, gid, ds->D, row[ds->D], &s64, best);
    if (!rc) {
        for (int s = in->slot; s < in->slot + in->slots; s++) {
            if (w->done[s]) continue;
            uint8_t op = x->slot[s].op;
            if (op == S_SUM64) ((uint64_t *)w->g.state[s])[gid] += (uint64_t)s64;
            else if ((op == S_MINS || op == S_MAXS) && best[s - in->slot] >= 0 && ds->str_fades) {
                brw_sv *t = &((brw_sv *)w->g.state[s])[gid];
                if (t->len > 12 && !brw_x_is_null(t)) {
                    if (brw_views_keep(t, 1, &w->best)) { rc = -1; break; }
                    w->best_bytes += t->len;
                    if (brw_x_tidy(w, (uint64_t)4 << 20)) { rc = -1; break; }
                }
            }
        }
    }
    if (best != best_c) free(best);
    return rc;
}

static bool plan_mat_group(const x_worker *w, gdict_src *key_ds, gdict_src *in_ds, size_t *lens, size_t *nact, size_t *nmat)
{
    const x_query *x = w->x;
    if (x->nkeys != 1 || x->ndistinct != 0 || brw_x_is_staged(x) || w->is_full || (x->q->flags & BRW_Q_NO_DICT_HIST)) return false;
    if (!gdict_src_for(w, -1, x->key[0].col, key_ds)) return false;
    if (w->reader[0].size != key_ds->D) return false;
    uint64_t Gp = key_ds->Dp;
    size_t na = 0, total_elems = 0;
    uint64_t max_dp = 1;
    for (int i = 0; i < x->ninputs; i++) {
        if (w->need[i] == NEED_NOTHING) continue;
        gdict_src d;
        if (!gdict_src_for(w, i, x->input[i].col, &d)) return false;
        uint64_t cells = Gp * (uint64_t)d.Dp;
        if (cells > MAT_MAX_CELLS) return false;
        total_elems += (size_t)cells;
        if (d.Dp > max_dp) max_dp = d.Dp;
        in_ds[na] = d;
        lens[na++] = (size_t)cells;
    }
    if (na == 0) {
        if (!x->count_rows || Gp > MAT_MAX_CELLS) return false;
        lens[0] = (size_t)Gp;
        total_elems = (size_t)Gp;
    }
    if (total_elems * sizeof(uint32_t) > MAT_MAX_BYTES) return false;
    if (w->left < 2 * Gp * max_dp) return false;
    *nact = na;
    *nmat = na > 0 ? na : 1;
    return true;
}

static int mat_group(x_worker *w, const gdict_src *key_ds, const gdict_src *in_ds, const size_t *lens, size_t nact, size_t nmat)
{
    x_query *x = w->x;
    size_t nw = (size_t)x->nworkers;
    uint8_t used_stk[64];
    uint8_t *used = nw <= 64 ? used_stk : calloc(nw, 1);
    if (!used) return brw_fail("out of memory");
    memset(used, 0, nw);
    mat_job job = { .owner = w, .key_ds = key_ds, .in_ds = in_ds, .lens = lens, .nact = nact, .nmat = nmat, .step = brw_piece, .used = used };
    size_t npieces = ((size_t)w->blocks + job.step - 1) / job.step;
    if (npieces == 1 || w->left < 8 * VEC) {
        job.step = w->blocks;
        mat_piece(&job, 0, w->number);
    } else {
        brw_share_late(npieces, false, mat_piece, &job);
    }
    int rc = atomic_load(&x->failed) ? -1 : 0;
    if (!rc && !used[w->number]) rc = ghist_prepare(w, nmat, lens);
    if (!rc) {
        for (size_t k = 0; k < nw; k++) {
            if (!used[k] || k == (size_t)w->number) continue;
            const x_worker *h = x->worker[k];
            for (size_t m = 0; m < nmat; m++) {
                uint32_t *dst = w->hist_buf[m];
                const uint32_t *src = h->hist_buf[m];
                for (size_t c = 0; c < lens[m]; c++) dst[c] += src[c];
            }
        }
    }
    if (used != used_stk) free(used);
    if (rc) return -1;
    if (!x->ordered) {
        w->g.use.asked += w->left;
        if (set_aside_if_large(w)) return -1;
    }
    for (uint32_t g = 0; g <= key_ds->D; g++) {
        uint64_t row_cnt = 0;
        if (nact > 0) {
            const uint32_t *row0 = w->hist_buf[0] + (size_t)g * in_ds[0].Dp;
            for (uint32_t c = 0; c <= in_ds[0].D; c++) row_cnt += row0[c];
        } else {
            row_cnt = w->hist_buf[0][g];
        }
        if (row_cnt == 0) continue;
        if (key_ds->lifted && key_ds->has_err && key_ds->flag[g] && !(key_ds->flag[g] & NULL_ROW))
            return brw_x_report_flag(x->col[x->key[0].col].calc, key_ds->flag[g]);
        uint32_t code = g, gid;
        if (look_up(w, &w->s, 0, &code, 1, &gid)) return -1;
        if (by_string(x) && follow_strings(w)) return -1;
        if (x->count_rows && !w->done[0]) ((uint64_t *)w->g.state[0])[gid] += row_cnt;
        for (size_t a = 0; a < nact; a++) {
            const uint32_t *row = w->hist_buf[a] + (size_t)g * in_ds[a].Dp;
            if (reduce_mat_row(w, &in_ds[a], gid, row)) return -1;
        }
    }
    return x->ordered ? set_aside(w) : 0;
}

int brw_x_group(x_worker *w)
{
    const x_query *x = w->x;
    bool any;
    memset(w->done, 0, (size_t)x->nslots);
    if (begin_groups(w) || brw_x_agg_open(w, &any)) return -1;
    if (w->left > 0 && x->nkeys == 1 && x->ndistinct == 0) {
        size_t ninputs = (size_t)x->ninputs, nact = 0, nmat = 0;
        gdict_src key_ds, in_stk[16];
        size_t len_stk[16];
        gdict_src *in_ds = ninputs <= 16 ? in_stk : malloc(brw_max(ninputs, 1) * sizeof *in_ds);
        size_t *lens = ninputs <= 16 ? len_stk : malloc(brw_max(ninputs, 1) * sizeof *lens);
        bool ok = in_ds && lens && plan_mat_group(w, &key_ds, in_ds, lens, &nact, &nmat);
        int rc = 0;
        if (ok) rc = mat_group(w, &key_ds, in_ds, lens, nact, nmat);
        if (in_ds != in_stk) free(in_ds);
        if (lens != len_stk) free(lens);
        if (ok) return rc;
    }
    if (find_segments(w, w->runs_of)) return -1;
    any |= x->ndistinct > 0;
    if (w->segs ? group_segments(w, any) : brw_x_walk(w, begin_groups, group_rows)) return -1;
    return x->ordered ? end_row_group(w) : 0;
}

/* ---- the merge ---- */

/* Memory that a worker uses for one task after the other. */
typedef struct {
    x_part p;
    uint64_t *hash, *table;
    size_t cap, table_cap;
    void **slice;               /* states of a single run */
    x_part held;                /* with count(distinct): the merged groups */
} scratch;

typedef struct {
    x_query *x;
    x_run **run;
    size_t nruns, ntasks;
    scratch *mem;               /* of each worker, or with count(distinct) of each task */
    uint32_t *base;             /* with count(distinct): the number of the first group of each task */
    uint64_t **count;           /* and the counts of all groups for each of them */
    int (*take)(x_query *, size_t, const x_part *, void *);
    void *ctx;
} merge;

static int scratch_reserve(const x_query *x, scratch *m, size_t n)
{
    uint64_t size = brw_x_table_size(n);
    if (n > m->cap) {
        size_t cap = n + n / 4;
        bool ok = brw_x_resize(&m->hash, cap, 8) && brw_x_resize(&m->p.tok, cap * (size_t)x->ntok + 1, 8)
               && brw_x_resize(&m->p.str, cap * (size_t)x->nstr + 1, sizeof(brw_sv));
        for (int s = 0; ok && s < x->nslots; s++) ok = brw_x_resize(&m->p.state[s], cap, x->slot[s].size);
        if (!ok) return out_of_memory();
        m->cap = cap;
    }
    if (size > m->table_cap) {
        if (!brw_x_resize(&m->table, size, 8)) return out_of_memory();
        m->table_cap = size;
    }
    memset(m->table, 0, size * 8);
    m->p.n = 0;
    return 0;
}

static inline bool same_keys(const x_query *x, const x_part *a, size_t i, const x_part *b, size_t j)
{
    size_t ntok = (size_t)x->ntok, nstr = (size_t)x->nstr;
    bool same = true;
    for (size_t t = 0; t < ntok; t++) same &= a->tok[i * ntok + t] == b->tok[j * ntok + t];
    for (size_t s = 0; same && s < nstr; s++) same = brw_sv_eq(&a->str[i * nstr + s], &b->str[j * nstr + s]);
    return same;
}

/* Those that will be compared: of groups that are probably there. */
static void prefetch_strings(const x_query *x, const scratch *m, uint64_t mask, const x_run *r, size_t from, size_t n)
{
    size_t nstr = (size_t)x->nstr;
    for (size_t i = from; i < from + n; i++) {
        uint64_t e = m->table[r->hash[i] & mask];
        if (e == 0 || e >> 32 != r->hash[i] >> 32) continue;
        for (size_t s = 0; s < nstr; s++) { brw_x_prefetch(&r->p.str[i * nstr + s]); brw_x_prefetch(&m->p.str[((uint32_t)e - 1) * nstr + s]); }
    }
}

/* Where groups [from, from + n) of a run are in the merged part; new ones are added. */
static void place(const x_query *x, scratch *m, uint64_t mask, const x_run *r, size_t from, size_t n, uint32_t *gid)
{
    size_t ntok = (size_t)x->ntok, nstr = (size_t)x->nstr;
    if (mask >= LARGE_TABLE) for (size_t i = 0; i < n; i++) __builtin_prefetch(&m->table[r->hash[from + i] & mask]);
    if (nstr > 0) prefetch_strings(x, m, mask, r, from, n);
    for (size_t i = 0; i < n; i++) {
        uint64_t h = r->hash[from + i], at = h & mask;
        for (;; at = (at + 1) & mask) {
            uint64_t e = m->table[at];
            uint32_t k = (uint32_t)e - 1;
            if (e == 0) {
                k = m->p.n++;
                m->table[at] = brw_x_entry(h, k);
                m->hash[k] = h;
                for (size_t t = 0; t < ntok; t++) m->p.tok[k * ntok + t] = r->p.tok[(from + i) * ntok + t];
                for (size_t s = 0; s < nstr; s++) m->p.str[k * nstr + s] = r->p.str[(from + i) * nstr + s];
                gid[i] = k;
                break;
            }
            if (e >> 32 == h >> 32 && m->hash[k] == h && same_keys(x, &m->p, k, &r->p, from + i)) { gid[i] = k; break; }
        }
    }
}

static void scratch_free(const x_query *x, scratch *m)
{
    for (int s = 0; m->p.state && s < x->nslots; s++) free(m->p.state[s]);
    free(m->p.tok);
    free(m->p.str);
    free(m->hash);
    free(m->table);
    *m = (scratch){ 0 };
}

/* The groups of a task are merged. With count(distinct) they wait until the values are counted. */
static int give(merge *j, size_t task, scratch *m, const x_part *p)
{
    if (j->x->ndistinct == 0) return j->take(j->x, task, p, j->ctx);
    if (p->state != m->slice) memcpy(m->slice, p->state, (size_t)j->x->nslots * sizeof *m->slice);
    m->held = *p;
    m->held.state = m->slice;
    free(m->hash);              /* every task has some at the same time */
    free(m->table);
    m->hash = m->table = NULL;
    m->cap = m->table_cap = 0;
    return 0;
}

static inline size_t first_part(const merge *j, size_t task) { return task * PARTS / j->ntasks; }

static int merge_parts(merge *j, size_t task, scratch *m)
{
    x_query *x = j->x;
    size_t p0 = first_part(j, task), p1 = first_part(j, task + 1), total = 0, filled = 0;
    const x_run *last = NULL;
    for (size_t r = 0; r < j->nruns; r++) {
        size_t n = j->run[r]->at[p1] - j->run[r]->at[p0];
        total += n;
        if (n) { filled++; last = j->run[r]; }
    }
    if (total == 0) return 0;
    if (filled == 1 && !last->loose) {  /* nothing to merge */
        size_t at = last->at[p0];
        x_part one = { (uint32_t)total, last->p.tok + at * (size_t)x->ntok, last->p.str + at * (size_t)x->nstr, m->slice };
        for (int s = 0; s < x->nslots; s++) m->slice[s] = (uint8_t *)last->p.state[s] + at * x->slot[s].size;
        for (uint32_t i = 0; last->merged && i < one.n; i++) last->merged[at + i] = i;
        return give(j, task, m, &one);
    }
    if (total >= NONE) return brw_fail("a query with more than 4 billion groups");
    if (scratch_reserve(x, m, total)) return -1;
    uint64_t mask = brw_x_table_size(total) - 1;
    for (size_t r = 0; r < j->nruns; r++) {
        const x_run *run = j->run[r];
        for (size_t at = run->at[p0], end = run->at[p1], n; at < end; at += n) {
            uint32_t gid[VEC], before = m->p.n;
            n = brw_min(VEC, end - at);
            place(x, m, mask, run, at, n, gid);
            if (run->merged) memcpy(run->merged + at, gid, n * sizeof *gid);
            brw_x_state_init(x, m->p.state, before, m->p.n);
            brw_x_state_merge(x, m->p.state, gid, run->p.state, at, n);
        }
    }
    return give(j, task, m, &m->p);
}

static void merge_task(void *ctx, size_t task, int worker)
{
    merge *j = ctx;
    if (atomic_load_explicit(&j->x->failed, memory_order_relaxed)) return;
    if (merge_parts(j, task, &j->mem[j->x->ndistinct ? task : (size_t)worker])) brw_x_fail(j->x);
}

/* Set the last number of each group of a run. */
static void number_groups(void *ctx, size_t run, int worker)
{
    const merge *j = ctx;
    x_run *r = j->run[run];
    for (size_t t = 0; t < j->ntasks; t++)
        for (uint32_t i = r->at[first_part(j, t)]; i < r->at[first_part(j, t + 1)]; i++) r->merged[i] += j->base[t];
    for (uint32_t i = 0; i < r->p.n; i++) r->number[i] = r->merged[r->number[i]];
}

static void take_held(void *ctx, size_t task, int worker)
{
    const merge *j = ctx;
    x_query *x = j->x;
    scratch *m = &j->mem[task];
    if (m->held.n == 0 || atomic_load_explicit(&x->failed, memory_order_relaxed)) return;
    for (int d = 0; d < x->ndistinct; d++) m->slice[x->nslots + d] = j->count[d] + j->base[task];
    if (j->take(x, task, &m->held, j->ctx)) brw_x_fail(x);
    scratch_free(x, m);
}

/* All groups are merged: count the values of each, and hand the groups on. */
static int count_distinct(merge *j)
{
    x_query *x = j->x;
    size_t n = 0;
    j->base = brw_alloc_raw(&x->arena, j->ntasks * sizeof *j->base);
    j->count = brw_alloc(&x->arena, (size_t)x->ndistinct * sizeof *j->count);
    if (!j->base || !j->count) return -1;
    for (size_t t = 0; t < j->ntasks; t++) { j->base[t] = (uint32_t)n; n += j->mem[t].held.n; }
    if (n >= NONE) return brw_fail("a query with more than 4 billion groups");
    brw_parallel(n >= FEW_GROUPS ? x->nthreads : 1, j->nruns, number_groups, j);
    if (brw_x_distinct_count(x, (uint32_t)n, j->count)) return -1;
    brw_parallel(x->nthreads, j->ntasks, take_held, j);
    return 0;
}

static int by_order(const void *a, const void *b)
{
    uint64_t x = (*(x_run *const *)a)->order, y = (*(x_run *const *)b)->order;
    return (x > y) - (x < y);
}

static void end_worker(void *ctx, size_t i, int worker)
{
    x_query *x = ctx;
    if (x->worker[i] && set_aside(x->worker[i])) brw_x_fail(x);
}

/* The runs of all workers, in the order of the rows they come from. */
static int collect_runs(merge *j, size_t *groups)
{
    x_query *x = j->x;
    size_t n = 0;
    *groups = 0;
    for (int i = 0; i < x->nworkers; i++) if (x->worker[i]) n += x->worker[i]->g.n + brw_x_distinct_pairs(x->worker[i]);
    brw_parallel(n >= FEW_GROUPS ? x->nthreads : 1, (size_t)x->nworkers, end_worker, x);
    if (atomic_load(&x->failed)) return -1;
    n = 0;
    for (int i = 0; i < x->nworkers; i++) for (x_run *r = x->worker[i] ? x->worker[i]->runs : NULL; r; r = r->next) n++;
    if (!(j->run = brw_alloc_raw(&x->arena, n * sizeof *j->run))) return -1;
    for (int i = 0; i < x->nworkers; i++)
        for (x_run *r = x->worker[i] ? x->worker[i]->runs : NULL; r; r = r->next) { j->run[j->nruns++] = r; *groups += r->p.n; }
    qsort(j->run, n, sizeof *j->run, by_order);
    return 0;
}

int brw_x_merge(x_query *x, int (*begin)(x_query *, size_t, void *), int (*take)(x_query *, size_t, const x_part *, void *), void *ctx)
{
    merge j = { .x = x, .ntasks = 1, .take = take, .ctx = ctx };
    size_t groups;
    if (collect_runs(&j, &groups)) return -1;
    if (groups >= FEW_GROUPS) while (j.ntasks < PARTS && groups / j.ntasks > FEW_GROUPS / 2) j.ntasks *= 2;
    size_t nmem = x->ndistinct ? j.ntasks : (size_t)x->nworkers, nslots = (size_t)(x->nslots + x->ndistinct);
    j.mem = brw_alloc(&x->arena, nmem * sizeof *j.mem);
    if (!j.mem || begin(x, j.ntasks, ctx)) return -1;
    for (size_t i = 0; i < nmem; i++) {
        j.mem[i].p.state = brw_alloc(&x->arena, (nslots + 1) * sizeof(void *));
        j.mem[i].slice = brw_alloc(&x->arena, (nslots + 1) * sizeof(void *));
        if (!j.mem[i].p.state || !j.mem[i].slice) return -1;
    }
    brw_parallel(x->nthreads, j.ntasks, merge_task, &j);
    bool bad = atomic_load(&x->failed) || (x->ndistinct && count_distinct(&j));
    for (size_t i = 0; i < nmem; i++) scratch_free(x, &j.mem[i]);
    return bad || atomic_load(&x->failed) ? -1 : 0;
}
