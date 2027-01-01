/* Aggregates: their state for one group or many, and what the row groups add to it. */
#include "exec.h"
#include "kernels/_lut4.h"

/* An addition waits for the one before when both are for the same group, which costs up to 3 ns a
 * row. With few groups, eight banks take turns, at 0.5 ns. With up to MOST_BANKED groups they do so
 * only if neighbours are often in the same group. */
#define BANKS 8
#define FEW 32

/* ---- state ---- */

void brw_x_state_init(const x_query *x, void **state, size_t from, size_t to)
{
    for (int s = 0; s < x->nslots; s++) {
        uint64_t *v = state[s];
        brw_sv *str = state[s];
        switch (x->slot[s].op) {
        case S_MIN: for (size_t i = from; i < to; i++) v[i] = INT64_MAX; break;
        case S_MAX: for (size_t i = from; i < to; i++) v[i] = (uint64_t)INT64_MIN; break;
        case S_MINS: case S_MAXS: for (size_t i = from; i < to; i++) str[i] = NULL_VIEW; break;
        default: memset((uint8_t *)state[s] + from * x->slot[s].size, 0, (to - from) * x->slot[s].size); break;
        }
    }
}

static inline bool better(int op, const brw_sv *v, const brw_sv *than)
{
    if (brw_x_is_null(v)) return false;
    if (brw_x_is_null(than)) return true;
    int c = brw_sv_cmp(v, than);
    return op == S_MINS ? c < 0 : c > 0;
}

void brw_x_state_merge(const x_query *x, void **dst, const uint32_t *gid, void *const *src, size_t from, size_t n)
{
    for (int s = 0; s < x->nslots; s++) {
#define EACH(T, EXPR) do { \
        T *a = dst[s]; \
        const T *b = (const T *)src[s] + from; \
        for (size_t i = 0; i < n; i++) { T *t = &a[gid[i]]; EXPR; } \
    } while (0)
        switch (x->slot[s].op) {
        case S_ROWS: case S_COUNT: case S_SUM64: EACH(uint64_t, *t += b[i]); break;
        case S_SUM128: EACH(unsigned __int128, *t += b[i]); break;
        case S_SUMF: EACH(double, *t += b[i]); break;
        case S_MIN: EACH(int64_t, *t = b[i] < *t ? b[i] : *t); break;
        case S_MAX: EACH(int64_t, *t = b[i] > *t ? b[i] : *t); break;
        default: EACH(brw_sv, if (better(x->slot[s].op, &b[i], t)) *t = b[i]); break;
        }
#undef EACH
    }
}

/* ---- all rows in one group ---- */

static double sum_f64(const uint64_t *bits, size_t n)
{
    double s[8] = { 0 }, v[8];
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        memcpy(v, bits + i, sizeof v);
        for (int k = 0; k < 8; k++) s[k] += v[k];
    }
    for (; i < n; i++) s[i % 8] += brw_bits_f64(bits[i]);
    return ((s[0] + s[1]) + (s[2] + s[3])) + ((s[4] + s[5]) + (s[6] + s[7]));
}

static brw_i128 sum_i64(const uint64_t *v, size_t n)
{
    uint64_t low = 0;
    int64_t high = 0;
    for (size_t i = 0; i < n; i++) {
        low += (uint32_t)v[i];
        high += (int64_t)v[i] >> 32;
    }
    return ((brw_i128)high * ((brw_i128)1 << 32)) + low;
}

static void add_to_one(int op, void *state, const uint64_t *v, size_t n)
{
    int64_t *m = state, best = *m;
    switch (op) {
    case S_SUM64: *(uint64_t *)state += (uint64_t)sum_i64(v, n); break;
    case S_SUM128: *(brw_i128 *)state += sum_i64(v, n); break;
    case S_SUMF: *(double *)state += sum_f64(v, n); break;
    case S_MIN: for (size_t i = 0; i < n; i++) best = (int64_t)v[i] < best ? (int64_t)v[i] : best; *m = best; break;
    default: for (size_t i = 0; i < n; i++) best = (int64_t)v[i] > best ? (int64_t)v[i] : best; *m = best; break;
    }
}

/* ---- rows of many groups ---- */

static bool use_banks(const uint32_t *gid, size_t n, uint32_t groups)
{
    if (groups > MOST_BANKED || n < 4 * (size_t)groups || n < 66) return false;
    uint32_t same = 0;
    for (size_t i = 0; i < 64; i++) same += (gid[i] == gid[i + 1]) + (gid[i] == gid[i + 2]);
    return groups <= FEW || same > 16;
}

#define BANKED(NAME, S, T, ADD) \
    static void NAME(S *state, const uint32_t *gid, const T *v, size_t n, uint32_t groups) \
    { \
        size_t i = 0; \
        if (use_banks(gid, n, groups)) { \
            S bank[BANKS][MOST_BANKED]; \
            for (int b = 0; b < BANKS; b++) memset(bank[b], 0, groups * sizeof(S)); \
            for (; i + BANKS <= n; i += BANKS) for (size_t b = 0; b < BANKS; b++) bank[b][gid[i + b]] += ADD(i + b); \
            for (int b = 0; b < BANKS; b++) for (uint32_t g = 0; g < groups; g++) state[g] += bank[b][g]; \
        } \
        for (; i < n; i++) state[gid[i]] += ADD(i); \
    }
#define ONE(i) 1
#define BITS(i) v[i]
#define DOUBLE(i) brw_bits_f64(v[i])
BANKED(count_rows, uint64_t, void, ONE)
BANKED(sum_ints, uint64_t, uint64_t, BITS)
BANKED(sum_doubles, double, uint64_t, DOUBLE)

/* The same sums as sum_doubles gives with the numbers that the groups have in this row group. */
static void sum_doubles_locally(const x_groups *g, double *state, const uint32_t *gid, const uint64_t *v, size_t n)
{
    double sum[MOST_BANKED];
    uint32_t local[VEC];
    if (!use_banks(gid, n, g->nlocal)) {
        for (size_t i = 0; i < n; i++) state[gid[i]] += brw_bits_f64(v[i]);
        return;
    }
    for (size_t i = 0; i < n; i++) local[i] = g->local[gid[i]];
    for (uint32_t k = 0; k < g->nlocal; k++) sum[k] = state[g->group[k]];
    sum_doubles(sum, local, v, n, g->nlocal);
    for (uint32_t k = 0; k < g->nlocal; k++) state[g->group[k]] = sum[k];
}

static void add_to_groups(int op, void *state, const uint32_t *gid, const uint64_t *v, size_t n, uint32_t groups)
{
    int64_t *m = state;
    brw_i128 *wide = state;
    switch (op) {
    case S_SUM64: sum_ints(state, gid, v, n, groups); break;
    case S_SUM128: for (size_t i = 0; i < n; i++) wide[gid[i]] += (int64_t)v[i]; break;
    case S_SUMF: sum_doubles(state, gid, v, n, groups); break;
    case S_MIN: for (size_t i = 0; i < n; i++) m[gid[i]] = (int64_t)v[i] < m[gid[i]] ? (int64_t)v[i] : m[gid[i]]; break;
    default: for (size_t i = 0; i < n; i++) m[gid[i]] = (int64_t)v[i] > m[gid[i]] ? (int64_t)v[i] : m[gid[i]]; break;
    }
}

static inline bool is_long(const brw_sv *v) { return v->len > 12 && !brw_x_is_null(v); }

/* Copy the strings of all states to `to`, and free all copies made before. */
static int move_best(x_worker *w, brw_heap *to)
{
    const x_query *x = w->x;
    brw_heap old = w->best;
    size_t groups = x->nkeys ? w->g.n : 1;
    int bad = 0;
    w->best = (brw_heap){ 0 };
    w->best_bytes = w->best_stale = 0;
    for (int s = 0; s < x->nslots; s++) {
        if (x->slot[s].op != S_MINS && x->slot[s].op != S_MAXS) continue;
        brw_sv *v = w->g.state[s];
        for (size_t g = 0; !bad && g < groups; g++) {
            if (!is_long(&v[g])) continue;
            w->best_bytes += v[g].len;
            bad = brw_views_keep(&v[g], 1, to);
        }
    }
    brw_heap_free(&old);
    return bad;
}

int brw_x_tidy(x_worker *w, uint64_t least)
{
    return w->best_stale > least && w->best_stale > w->best_bytes / 2 ? move_best(w, &w->best) : 0;
}

/* Views whose bytes go away with the vector are copied when they are kept. */
static int add_strings(x_worker *w, int op, brw_sv *state, const uint32_t *gid, const brw_sv *v, size_t n, bool fades)
{
    for (size_t i = 0; i < n; i++) {
        brw_sv *t = &state[gid ? gid[i] : 0];
        if (!better(op, &v[i], t)) continue;
        if (fades && is_long(t)) w->best_stale += t->len;
        *t = v[i];
        if (!fades || v[i].len <= 12) continue;
        if (brw_views_keep(t, 1, &w->best)) return -1;
        w->best_bytes += v[i].len;
        if (brw_x_tidy(w, (uint64_t)4 << 20)) return -1;
    }
    return 0;
}

/* ---- inputs ---- */

int brw_x_agg_init(x_worker *w)
{
    const x_query *x = w->x;
    w->done = brw_alloc(&w->arena, (size_t)x->nslots);
    w->need = brw_alloc(&w->arena, (size_t)x->ninputs);
    return w->done && w->need ? 0 : -1;
}

/* Which rows of v have a value in column c, and how many. NULL when all have. */
static const uint16_t *rows_that_count(x_worker *w, int c, const x_vec *v, uint16_t *out, size_t *n)
{
    uint8_t room[VEC];
    const uint8_t *hole = room;
    if (w->x->col[c].calc) {
        hole = w->flag[c];
    } else {
        uint16_t null[VEC];
        if (!w->x->col[c].joined && !w->chunk[c]->root) { *n = 0; return out; }
        size_t holes = brw_x_nulls(w, c, v, null);
        if (holes == 0) hole = NULL;
        else memset(room, 0, v->n);
        for (size_t i = 0; i < holes; i++) room[null[i]] = 1;
    }
    size_t m = 0;
    for (size_t i = 0; hole && i < v->n; i++) { out[m] = (uint16_t)i; m += !hole[i]; }     /* no branch: the holes may be anywhere */
    *n = hole ? m : v->n;
    return *n == v->n ? NULL : out;
}

/* ---- a vector ---- */

static int update_strings(x_worker *w, const x_input *in, const x_vec *v, const uint32_t *gid, const uint16_t *some, size_t n)
{
    const brw_sv *s = brw_x_str(w, in->col, v);
    brw_sv dense[VEC];
    if (some) {
        for (size_t i = 0; i < n; i++) dense[i] = s[some[i]];
        s = dense;
    }
    bool fades = brw_x_str_fades(w, in->col);
    for (int k = in->slot; k < in->slot + in->slots; k++) {
        int op = w->x->slot[k].op;
        if (op != S_COUNT && !w->done[k] && add_strings(w, op, w->g.state[k], gid, s, n, fades)) return -1;
    }
    return 0;
}

static void update_numbers(x_worker *w, const x_input *in, const x_vec *v, const uint32_t *gid, const uint16_t *some, size_t n)
{
    const x_query *x = w->x;
    uint64_t dense[VEC], key[VEC];
    const uint64_t *u = brw_x_num(w, in->col, v);
    if (x->col[in->col].type->xform == BRW_XF_F32) {
        for (size_t i = 0; i < v->n; i++) dense[i] = brw_f64_bits(brw_bits_f32(u[i]));
        u = dense;
    }
    if (some) {
        for (size_t i = 0; i < n; i++) dense[i] = u[some[i]];     /* `some` rises, so this works in place */
        u = dense;
    }
    bool have_key = false;
    for (int k = in->slot; k < in->slot + in->slots; k++) {
        int op = x->slot[k].op;
        const uint64_t *from = u;
        if (op == S_COUNT || w->done[k]) continue;
        if (in->form == X_F64 && op != S_SUMF) {
            for (size_t i = 0; !have_key && i < n; i++) key[i] = brw_x_order(u[i]);
            have_key = true;
            from = key;
        }
        if (gid && op == S_SUMF && w->g.stay) sum_doubles_locally(&w->g, w->g.state[k], gid, from, n);
        else if (gid) add_to_groups(op, w->g.state[k], gid, from, n, w->g.n);
        else add_to_one(op, w->g.state[k], from, n);
    }
}

static void add_counts(x_worker *w, int slot, const uint32_t *gid, size_t n)
{
    if (gid) count_rows(w->g.state[slot], gid, NULL, n, w->g.n);
    else *(uint64_t *)w->g.state[slot] += n;
}

int brw_x_update(x_worker *w, const x_vec *v, const uint32_t *gid)
{
    const x_query *x = w->x;
    if (x->count_rows && !w->done[0]) add_counts(w, 0, gid, v->n);
    for (int i = 0; i < x->ninputs; i++) {
        const x_input *in = &x->input[i];
        uint16_t at[VEC];
        uint32_t groups[VEC];
        size_t n = v->n;
        if (w->need[i] == NEED_NOTHING) continue;
        if (brw_x_ready(w, in->col, v)) return -1;
        const uint16_t *some = in->nullable ? rows_that_count(w, in->col, v, at, &n) : NULL;
        const uint32_t *g = gid;
        if (some && gid) {
            for (size_t k = 0; k < n; k++) groups[k] = gid[some[k]];
            g = groups;
        }
        if (n == 0) continue;
        for (int k = in->slot; k < in->slot + in->slots; k++)
            if (x->slot[k].op == S_COUNT && !w->done[k]) add_counts(w, k, g, n);
        if (w->need[i] == NEED_COUNT) continue;
        if (in->form != X_STR) update_numbers(w, in, v, g, some, n);
        else if (update_strings(w, in, v, g, some, n)) return -1;
    }
    return x->ndistinct ? brw_x_distinct(w, v, gid) : 0;
}

/* Open what the slots that are not done read. */
int brw_x_agg_open(x_worker *w, bool *any)
{
    const x_query *x = w->x;
    *any = false;
    for (int i = 0; i < x->ninputs; i++) {
        const x_input *in = &x->input[i];
        w->need[i] = NEED_NOTHING;
        for (int k = in->slot; k < in->slot + in->slots; k++)
            if (!w->done[k]) w->need[i] = x->slot[k].op != S_COUNT || w->need[i] == NEED_VALUES ? NEED_VALUES : NEED_COUNT;
        if (w->need[i] == NEED_NOTHING) continue;
        *any = true;
        if (brw_x_open(w, in->col)) return -1;
    }
    return 0;
}

/* ---- a row group without keys ---- */

static uint64_t zone_bound(const x_input *in, const brw_zone *z, bool max)
{
    if (in->form == X_I64) return max ? z->max : z->min;
    if (max ? z->flags & BRW_ZONE_NAN : !(z->flags & BRW_ZONE_VALID)) return brw_x_order(UINT64_C(0x7ff8000000000000));
    return brw_x_order(max ? z->max : z->min);
}

/* Settle a slot from the footer or from packed data, for a row group whose rows all pass. */
static int whole_column(x_worker *w, const x_input *in, int s)
{
    const x_query *x = w->x;
    const brw_zone *z = brw_file_zone(x->f, w->rg, x->col[in->col].col);
    bool zones = !(x->q->flags & BRW_Q_NO_ZONEMAP);
    int op = x->slot[s].op;
    void *state = w->g.state[s];
    w->done[s] = true;
    if (op == S_COUNT) { *(uint64_t *)state = w->rows - z->nulls; return 0; }
    if (z->nulls == w->rows) return 0;
    if ((op == S_MIN || op == S_MAX) && zones) { *(uint64_t *)state = zone_bound(in, z, op == S_MAX); return 0; }
    w->done[s] = false;
    if (z->nulls > 0 || op == S_SUMF || op == S_MIN || op == S_MAX) return 0;
    const brw_chunk *c = brw_x_chunk(w, in->col);
    if (!c) return -1;
    if (op == S_SUM64 || op == S_SUM128) {
        brw_i128 sum = brw_num_sum(c->root, 0, w->blocks);
        memcpy(state, &sum, x->slot[s].size);        /* the low bytes come first */
        w->done[s] = true;
    } else if (zones && c->root->enc == BRW_ENC_DICT) {
        int64_t mn, mx;
        brw_num_bounds(c->root->kid[0], 0, w->blocks, &mn, &mx);
        *(brw_sv *)state = c->root->u.dict.sv[op == S_MINS ? mn : mx];
        w->done[s] = true;
    }
    return 0;
}

/* The rows that pass and are not null, from the two masks. */
static int count_valid(x_worker *w, const x_input *in, int s)
{
    const brw_chunk *c = brw_x_chunk(w, in->col);
    if (!c) return -1;
    size_t n = c->root ? w->left : 0;
    if (c->valid) {
        n = 0;
        for (size_t i = 0; i < brw_words(w->rows); i++) n += (size_t)__builtin_popcountll(w->mask[i] & c->valid[i]);
    }
    *(uint64_t *)w->g.state[s] = n;
    w->done[s] = true;
    return 0;
}

static int shortcuts(x_worker *w)
{
    const x_query *x = w->x;
    *(uint64_t *)w->g.state[0] = w->left;
    w->done[0] = true;
    for (int i = 0; i < x->ninputs; i++) {
        const x_input *in = &x->input[i];
        for (int s = in->slot; !x->col[in->col].calc && s < in->slot + in->slots; s++) {
            if (w->all && whole_column(w, in, s)) return -1;
            if (!w->all && x->slot[s].op == S_COUNT && count_valid(w, in, s)) return -1;
        }
    }
    return 0;
}

/* Add the state of the worker to its total, and start anew. No other thread has this total now: sums of
 * floats have one for each row group, but there only one thread adds. */
static int give_state(x_worker *w)
{
    const x_query *x = w->x;
    const uint32_t group = x->ordered ? (uint32_t)w->task : (uint32_t)w->number;
    if (w->best_bytes) {
        if (move_best(w, &w->keep)) return -1;
        w->best_bytes = 0;
    }
    brw_x_state_merge(x, x->total, &group, w->g.state, 0, 1);
    brw_x_state_init(x, w->g.state, 0, 1);
    return 0;
}

static int begin_scalar(x_worker *w)
{
    brw_x_state_init(w->x, w->g.state, 0, 1);
    if (w->x->ndistinct && (brw_x_open_keys(w) || brw_x_distinct_begin(w))) return -1;
    return brw_x_join_begin(w);
}

static int add_rows(x_worker *w)
{
    x_vec v, part;
    bool join = brw_x_is_staged(w->x);
    int more;
    while (brw_x_next(w, &v)) {
        if (!join) { if (brw_x_update(w, &v, NULL)) return -1; continue; }
        brw_x_join_start(w, &v);
        while ((more = brw_x_join_next(w, &part)) > 0) if (brw_x_update(w, &part, NULL)) return -1;
        if (more < 0) return -1;
    }
    return give_state(w);
}

/* ---- 1D histogram-deferred dictionary aggregation ---- */

#define HIST_MAX_DICT 8192

typedef struct {
    int input;
    int col;
    int src_col;
    uint32_t D;
    bool lifted;
    bool is_f32;
    bool has_err;
    bool str_fades;
    bool exact_sum_only;
    const uint64_t *val;
    const brw_sv *sv;
    const uint8_t *flag;
    const brw_node *codes;
    const uint64_t *valid;
} dict_src;

static bool dict_src_for(const x_worker *w, int input, dict_src *out)
{
    const x_query *x = w->x;
    const x_input *in = &x->input[input];
    const x_col *xc = &x->col[in->col];
    if (xc->joined) return false;
    bool lifted = xc->calc != NULL;
    int src_col = in->col;
    const x_lifted *lf = NULL;
    if (lifted) {
        lf = &w->lifted[in->col];
        if (lf->rg_tag != w->rg + 1 || lf->size == 0) return false;
        src_col = lf->src_col;
    }
    const brw_chunk *sc = w->chunk[src_col];
    if (!sc || !sc->root || sc->root->enc != BRW_ENC_DICT) return false;
    const brw_node *nd = sc->root;
    bool exact_sum_only = in->form == X_I64 && !(lifted && lf->flag != NULL) && !(lifted && lf->has_err);
    for (int s = in->slot; exact_sum_only && s < in->slot + in->slots; s++) {
        if (w->done[s]) continue;
        uint8_t op = x->slot[s].op;
        if (op != S_SUM64 && op != S_SUM128 && op != S_COUNT) exact_sum_only = false;
    }
    *out = (dict_src){
        .input = input,
        .col = in->col,
        .src_col = src_col,
        .D = lifted ? lf->size : nd->u.dict.size,
        .lifted = lifted,
        .is_f32 = !lifted && xc->type->xform == BRW_XF_F32,
        .has_err = lifted && lf->has_err,
        .str_fades = brw_x_str_fades(w, src_col),
        .exact_sum_only = exact_sum_only,
        .val = lifted ? lf->val : nd->u.dict.val,
        .sv = lifted ? lf->str : nd->u.dict.sv,
        .flag = lifted ? lf->flag : NULL,
        .codes = nd->kid[0],
        .valid = sc->valid,
    };
    return true;
}

static int hist_prepare(x_worker *w, size_t nbuf, const size_t *lens)
{
    if (nbuf > w->hist_n) {
        uint32_t **buf = realloc(w->hist_buf, nbuf * sizeof *buf);
        if (!buf) return brw_fail("out of memory for dictionary histograms");
        w->hist_buf = buf;
        size_t *cap = realloc(w->hist_cap, nbuf * sizeof *cap);
        if (!cap) return brw_fail("out of memory for dictionary histogram sizes");
        w->hist_cap = cap;
        for (size_t i = w->hist_n; i < nbuf; i++) { w->hist_buf[i] = NULL; w->hist_cap[i] = 0; }
        w->hist_n = nbuf;
    }
    for (size_t i = 0; i < nbuf; i++) {
        if (w->hist_cap[i] < lens[i]) {
            size_t cap = brw_max(lens[i], w->hist_cap[i] * 2);
            uint32_t *p = realloc(w->hist_buf[i], cap * sizeof *p);
            if (!p) return brw_fail("out of memory for dictionary histogram");
            w->hist_buf[i] = p;
            w->hist_cap[i] = cap;
        }
        memset(w->hist_buf[i], 0, lens[i] * sizeof(uint32_t));
    }
    return 0;
}

static uint32_t popcount_words(const uint64_t *mask, size_t nw)
{
    uint32_t sum = 0;
    for (size_t k = 0; k < nw; k++) sum += (uint32_t)__builtin_popcountll(mask[k]);
    return sum;
}

static uint32_t popcount_range(const uint64_t *mask, size_t lo, size_t hi)
{
    if (lo >= hi) return 0;
    size_t w0 = lo / 64, w1 = (hi - 1) / 64;
    uint64_t m0 = ~UINT64_C(0) << (lo % 64);
    uint64_t m1 = hi % 64 ? (UINT64_C(1) << (hi % 64)) - 1 : ~UINT64_C(0);
    if (w0 == w1) return (uint32_t)__builtin_popcountll(mask[w0] & m0 & m1);
    uint32_t sum = (uint32_t)__builtin_popcountll(mask[w0] & m0);
    for (size_t k = w0 + 1; k < w1; k++) sum += (uint32_t)__builtin_popcountll(mask[k]);
    return sum + (uint32_t)__builtin_popcountll(mask[w1] & m1);
}

static void tally_block(const dict_src *ds, size_t b, uint32_t rows, bool all, const uint64_t *mask, uint32_t *hist, brw_i128 *direct_sum,
                        uint64_t *direct_cnt)
{
    const brw_node *codes = ds->codes;
    const uint64_t *valid = ds->valid ? ds->valid + b * BRW_BLOCK_WORDS : NULL;
    if (all && !valid) {
        if (ds->exact_sum_only && codes->enc == BRW_ENC_BITPACK) {
            const bp_col *bp = &codes->u.bp;
            if (bp->modes[b] == BP_MODE_FOR && bp->patch_ends[b + 1] == bp->patch_ends[b] && bp->widths[b] >= 1 && bp->widths[b] <= 4) {
                uint64_t base = (uint64_t)bp->bases[b];
                unsigned wbits = bp->widths[b];
                size_t span = base < ds->D ? brw_min((size_t)1 << wbits, (size_t)ds->D - (size_t)base) : 0;
                if (span > 0) {
                    int64_t mn = (int64_t)ds->val[base], mx = mn;
                    for (size_t r = 1; r < span; r++) {
                        int64_t v = (int64_t)ds->val[base + r];
                        if (v < mn) mn = v;
                        if (v > mx) mx = v;
                    }
                    if ((uint64_t)mx - (uint64_t)mn <= 255) {
                        uint8_t lut[16] = { 0 };
                        for (size_t r = 0; r < span; r++) lut[r] = (uint8_t)(ds->val[base + r] - (uint64_t)mn);
                        uint64_t off_sum = lut4_bp256_sum_u8_masked(bp->payload + bp->offsets[b], wbits, bp256_groups(rows), lut, NULL, rows);
                        *direct_sum += (brw_i128)mn * (brw_i128)rows + (brw_i128)off_sum;
                        *direct_cnt += rows;
                        return;
                    }
                }
            }
        }
        if (codes->enc == BRW_ENC_CONST) {
            hist[codes->u.cst.bits] += rows;
        } else if (codes->enc == BRW_ENC_RLE) {
            size_t bstart = b * BRW_BLOCK, bend = bstart + rows, pos = bstart;
            for (uint32_t r = codes->u.rle.first[b]; pos < bend; r++) {
                size_t re = brw_min(codes->u.rle.end[r], bend);
                hist[codes->u.rle.val[r]] += (uint32_t)(re - pos);
                pos = re;
            }
        } else if (codes->enc == BRW_ENC_SPARSE) {
            uint32_t e0 = codes->u.sparse.first[b], e1 = codes->u.sparse.first[b + 1];
            for (uint32_t e = e0; e < e1; e++) hist[codes->u.sparse.val[e]]++;
            hist[codes->u.sparse.fill] += rows - (e1 - e0);
        } else if (ds->D <= 256) {
            uint8_t c8[VEC];
            brw_num_decode_narrow(codes, b, 1, 1, c8);
            dict_hist_u8(c8, rows, hist, ds->D);
        } else {
            uint16_t c16[VEC];
            brw_num_decode_narrow(codes, b, 1, 2, c16);
            dict_hist_u16(c16, rows, hist, ds->D);
        }
        return;
    }
    size_t nw = brw_words(rows);
    const uint64_t *sel = all ? NULL : mask + b * BRW_BLOCK_WORDS;
    if (sel && brw_block_empty(sel)) return;
    uint64_t keep[BRW_BLOCK_WORDS];
    if (valid) {
        uint64_t nulls = 0;
        for (size_t k = 0; k < nw; k++) {
            uint64_t s = sel ? sel[k] : (k + 1 == nw ? bm_tail_mask(rows) : ~UINT64_C(0));
            uint64_t v = valid[k];
            keep[k] = s & v;
            nulls += (uint64_t)__builtin_popcountll(s & ~v);
        }
        for (size_t k = nw; k < BRW_BLOCK_WORDS; k++) keep[k] = 0;
        hist[ds->D] += (uint32_t)nulls;
        if (brw_block_empty(keep)) return;
    } else if (sel) {
        memcpy(keep, sel, nw * 8);
        for (size_t k = nw; k < BRW_BLOCK_WORDS; k++) keep[k] = 0;
    } else {
        for (size_t k = 0; k < nw; k++) keep[k] = k + 1 == nw ? bm_tail_mask(rows) : ~UINT64_C(0);
        for (size_t k = nw; k < BRW_BLOCK_WORDS; k++) keep[k] = 0;
    }
    if (ds->exact_sum_only && codes->enc == BRW_ENC_BITPACK) {
        const bp_col *bp = &codes->u.bp;
        if (bp->modes[b] == BP_MODE_FOR && bp->patch_ends[b + 1] == bp->patch_ends[b] && bp->widths[b] >= 1 && bp->widths[b] <= 4) {
            uint64_t base = (uint64_t)bp->bases[b];
            unsigned wbits = bp->widths[b];
            size_t span = base < ds->D ? brw_min((size_t)1 << wbits, (size_t)ds->D - (size_t)base) : 0;
            if (span > 0) {
                int64_t mn = (int64_t)ds->val[base], mx = mn;
                for (size_t r = 1; r < span; r++) {
                    int64_t v = (int64_t)ds->val[base + r];
                    if (v < mn) mn = v;
                    if (v > mx) mx = v;
                }
                if ((uint64_t)mx - (uint64_t)mn <= 255) {
                    uint8_t lut[16] = { 0 };
                    for (size_t r = 0; r < span; r++) lut[r] = (uint8_t)(ds->val[base + r] - (uint64_t)mn);
                    uint64_t kept = popcount_words(keep, nw);
                    uint64_t off_sum = lut4_bp256_sum_u8_masked(bp->payload + bp->offsets[b], wbits, bp256_groups(rows), lut, keep, rows);
                    *direct_sum += (brw_i128)mn * (brw_i128)kept + (brw_i128)off_sum;
                    *direct_cnt += kept;
                    return;
                }
            }
        }
    }
    if (codes->enc == BRW_ENC_CONST) {
        hist[codes->u.cst.bits] += popcount_words(keep, nw);
    } else if (codes->enc == BRW_ENC_RLE) {
        size_t bstart = b * BRW_BLOCK, bend = bstart + rows, pos = bstart;
        for (uint32_t r = codes->u.rle.first[b]; pos < bend; r++) {
            size_t re = brw_min(codes->u.rle.end[r], bend);
            hist[codes->u.rle.val[r]] += popcount_range(keep, pos - bstart, re - bstart);
            pos = re;
        }
    } else if (codes->enc == BRW_ENC_SPARSE) {
        size_t bstart = b * BRW_BLOCK;
        uint32_t e0 = codes->u.sparse.first[b], e1 = codes->u.sparse.first[b + 1], exc = 0;
        uint32_t kept = popcount_words(keep, nw);
        for (uint32_t e = e0; e < e1; e++) {
            size_t rel = codes->u.sparse.pos[e] - bstart;
            if ((keep[rel / 64] >> (rel % 64)) & 1) { hist[codes->u.sparse.val[e]]++; exc++; }
        }
        hist[codes->u.sparse.fill] += kept - exc;
    } else if (ds->D <= 256) {
        uint8_t c8[VEC];
        brw_num_decode_narrow(codes, b, 1, 1, c8);
        dict_hist_u8_masked(c8, keep, rows, hist, ds->D);
    } else {
        uint16_t c16[VEC];
        brw_num_decode_narrow(codes, b, 1, 2, c16);
        dict_hist_u16_masked(c16, keep, rows, hist, ds->D);
    }
}

typedef struct {
    const x_worker *owner;
    const dict_src *ds;
    const size_t *lens;
    size_t nact, step;
    uint8_t *used;
    brw_i128 *direct_sum;
    uint64_t *direct_cnt;
} hist_job;

static void hist_piece(void *ctx, size_t piece, int worker)
{
    const hist_job *j = ctx;
    x_query *x = j->owner->x;
    if (atomic_load_explicit(&x->failed, memory_order_relaxed)) return;
    x_worker *h = brw_x_helper(j->owner, worker, NULL);
    if (!h) { brw_x_fail(x); return; }
    if (h->hist_task != j->owner->task + 1) {
        if (hist_prepare(h, j->nact, j->lens)) { brw_x_fail(x); return; }
        h->hist_task = j->owner->task + 1;
    }
    if (!j->used[worker]) j->used[worker] = 1;
    size_t b0 = piece * j->step, b1 = brw_min(b0 + j->step, h->blocks);
    size_t base = (size_t)worker * j->nact;
    for (size_t a = 0; a < j->nact; a++) {
        const dict_src *ds = &j->ds[a];
        uint32_t *hist = h->hist_buf[a];
        brw_i128 dsum = 0;
        uint64_t dcnt = 0;
        for (size_t b = b0; b < b1; b++) tally_block(ds, b, (uint32_t)brw_block_len(h->rows, b), h->all, h->mask, hist, &dsum, &dcnt);
        if (dsum) j->direct_sum[base + a] += dsum;
        if (dcnt) j->direct_cnt[base + a] += dcnt;
    }
}

static int reduce_dict_entry(x_worker *w, const dict_src *ds, uint32_t c, uint64_t cnt, brw_i128 *s64, int *best_c)
{
    const x_query *x = w->x;
    const x_input *in = &x->input[ds->input];
    if (ds->has_err && ds->flag[c] && !(ds->flag[c] & NULL_ROW)) return brw_x_report_flag(x->col[ds->col].calc, ds->flag[c]);
    if (ds->flag && (ds->flag[c] & NULL_ROW)) return 0;
    bool count_only = w->need[ds->input] == NEED_COUNT;
    for (int s = in->slot; s < in->slot + in->slots; s++) {
        if (w->done[s]) continue;
        uint8_t op = x->slot[s].op;
        void *state = w->g.state[s];
        if (op == S_COUNT) { *(uint64_t *)state += cnt; continue; }
        if (count_only) continue;
        switch (op) {
        case S_SUM64: *s64 += (brw_i128)(int64_t)ds->val[c] * (brw_i128)cnt; break;
        case S_SUM128: *(brw_i128 *)state += (brw_i128)(int64_t)ds->val[c] * (brw_i128)cnt; break;
        case S_SUMF: {
            double d = ds->is_f32 ? (double)brw_bits_f32(ds->val[c]) : brw_bits_f64(ds->val[c]);
            *(double *)state += (double)cnt * d;
            break;
        }
        case S_MIN: {
            int64_t v = in->form == X_F64 || ds->is_f32
                ? (int64_t)brw_x_order(ds->is_f32 ? brw_f64_bits((double)brw_bits_f32(ds->val[c])) : ds->val[c])
                : (int64_t)ds->val[c];
            if (v < *(int64_t *)state) *(int64_t *)state = v;
            break;
        }
        case S_MAX: {
            int64_t v = in->form == X_F64 || ds->is_f32
                ? (int64_t)brw_x_order(ds->is_f32 ? brw_f64_bits((double)brw_bits_f32(ds->val[c])) : ds->val[c])
                : (int64_t)ds->val[c];
            if (v > *(int64_t *)state) *(int64_t *)state = v;
            break;
        }
        case S_MINS: case S_MAXS: {
            brw_sv *t = (brw_sv *)state;
            if (better(op, &ds->sv[c], t)) { *t = ds->sv[c]; best_c[s - in->slot] = (int)c; }
            break;
        }
        default: break;
        }
    }
    return 0;
}

static int reduce_dict_hist(x_worker *w, const dict_src *ds, const uint32_t *hist, brw_i128 direct_sum, uint64_t direct_cnt)
{
    const x_query *x = w->x;
    const x_input *in = &x->input[ds->input];
    brw_i128 s64 = direct_sum;
    int best_c[8];
    int nslots = in->slots;
    int *best = nslots <= 8 ? best_c : malloc((size_t)nslots * sizeof *best);
    if (!best) return brw_fail("out of memory");
    for (int k = 0; k < nslots; k++) best[k] = -1;
    int rc = 0;
    for (uint32_t c = 0; c < ds->D; c++) {
        if (hist[c] == 0) continue;
        if ((rc = reduce_dict_entry(w, ds, c, hist[c], &s64, best))) break;
    }
    if (!rc && ds->lifted && hist[ds->D] > 0) rc = reduce_dict_entry(w, ds, ds->D, hist[ds->D], &s64, best);
    if (!rc) {
        for (int s = in->slot; s < in->slot + in->slots; s++) {
            if (w->done[s]) continue;
            uint8_t op = x->slot[s].op;
            void *state = w->g.state[s];
            if (op == S_COUNT) *(uint64_t *)state += direct_cnt;
            else if (op == S_SUM64) *(uint64_t *)state += (uint64_t)s64;
            else if (op == S_SUM128) *(brw_i128 *)state += direct_sum;
            else if ((op == S_MINS || op == S_MAXS) && best[s - in->slot] >= 0 && ds->str_fades) {
                brw_sv *t = (brw_sv *)state;
                if (t->len > 12 && !brw_x_is_null(t)) {
                    if (brw_views_keep(t, 1, &w->best)) { rc = -1; break; }
                    w->best_bytes += t->len;
                }
            }
        }
    }
    if (best != best_c) free(best);
    return rc;
}

static int hist_scalar(x_worker *w, const dict_src *ds, const size_t *lens, size_t nact)
{
    x_query *x = w->x;
    size_t nw = (size_t)x->nworkers;
    uint8_t used_stk[64];
    brw_i128 dsum_stk[64];
    uint64_t dcnt_stk[64];
    uint8_t *used = nw <= 64 ? used_stk : calloc(nw, 1);
    brw_i128 *dsum = nw * nact <= 64 ? dsum_stk : calloc(nw * nact, sizeof *dsum);
    uint64_t *dcnt = nw * nact <= 64 ? dcnt_stk : calloc(nw * nact, sizeof *dcnt);
    if (!used || !dsum || !dcnt) {
        if (used != used_stk) free(used);
        if (dsum != dsum_stk) free(dsum);
        if (dcnt != dcnt_stk) free(dcnt);
        return brw_fail("out of memory");
    }
    memset(used, 0, nw);
    memset(dsum, 0, nw * nact * sizeof *dsum);
    memset(dcnt, 0, nw * nact * sizeof *dcnt);
    hist_job job = { .owner = w, .ds = ds, .lens = lens, .nact = nact, .step = brw_piece, .used = used, .direct_sum = dsum, .direct_cnt = dcnt };
    size_t npieces = ((size_t)w->blocks + job.step - 1) / job.step;
    if (npieces == 1 || w->left < 8 * VEC) {
        job.step = w->blocks;
        hist_piece(&job, 0, w->number);
    } else {
        brw_share_late(npieces, false, hist_piece, &job);
    }
    int rc = atomic_load(&x->failed) ? -1 : 0;
    if (!rc && !used[w->number]) rc = hist_prepare(w, nact, lens);
    if (!rc) {
        for (size_t k = 0; k < nw; k++) {
            if (!used[k] || k == (size_t)w->number) continue;
            const x_worker *h = x->worker[k];
            for (size_t a = 0; a < nact; a++) {
                uint32_t *dst = w->hist_buf[a];
                const uint32_t *src = h->hist_buf[a];
                for (size_t c = 0; c < lens[a]; c++) dst[c] += src[c];
            }
        }
        for (size_t a = 0; a < nact; a++) {
            brw_i128 total_dsum = 0;
            uint64_t total_dcnt = 0;
            for (size_t k = 0; k < nw; k++) {
                if (!used[k]) continue;
                total_dsum += dsum[k * nact + a];
                total_dcnt += dcnt[k * nact + a];
            }
            if ((rc = reduce_dict_hist(w, &ds[a], w->hist_buf[a], total_dsum, total_dcnt))) break;
        }
    }
    if (used != used_stk) free(used);
    if (dsum != dsum_stk) free(dsum);
    if (dcnt != dcnt_stk) free(dcnt);
    return rc ? -1 : give_state(w);
}

static bool plan_hist_scalar(const x_worker *w, dict_src *ds, size_t *lens, size_t *nact)
{
    const x_query *x = w->x;
    if (x->nkeys != 0 || x->ndistinct != 0 || brw_x_is_staged(x) || w->is_full || (x->q->flags & BRW_Q_NO_DICT_HIST)) return false;
    size_t n = 0;
    for (int i = 0; i < x->ninputs; i++) {
        if (w->need[i] == NEED_NOTHING) continue;
        dict_src d;
        if (!dict_src_for(w, i, &d)) return false;
        bool small = d.D <= HIST_MAX_DICT && w->left >= 2 * (uint64_t)d.D;
        bool run_enc = false;
        if (d.codes->enc == BRW_ENC_RLE)
            run_enc = d.D <= HIST_MAX_DICT && (uint64_t)d.codes->u.rle.runs * 8 <= w->rows;
        else if (d.codes->enc == BRW_ENC_SPARSE)
            run_enc = d.D <= HIST_MAX_DICT && (uint64_t)d.codes->u.sparse.count * 8 <= w->rows;
        if (!small && !run_enc) return false;
        ds[n] = d;
        lens[n++] = (size_t)d.D + 1;
    }
    *nact = n;
    return n > 0;
}

int brw_x_scalar(x_worker *w)
{
    bool any, join = brw_x_is_staged(w->x);
    memset(w->done, 0, (size_t)w->x->nslots);
    if (begin_scalar(w) || (!join && shortcuts(w)) || brw_x_agg_open(w, &any)) return -1;
    if (give_state(w)) return -1;       /* what is settled without a walk */
    if (any && w->left > 0 && !join && w->x->ndistinct == 0) {
        size_t ninputs = (size_t)w->x->ninputs, nact = 0;
        dict_src ds_stk[16];
        size_t len_stk[16];
        dict_src *ds = ninputs <= 16 ? ds_stk : malloc(ninputs * sizeof *ds);
        size_t *lens = ninputs <= 16 ? len_stk : malloc(ninputs * sizeof *lens);
        bool ok = ds && lens && plan_hist_scalar(w, ds, lens, &nact);
        int rc = 0;
        if (ok) rc = hist_scalar(w, ds, lens, nact);
        if (ds != ds_stk) free(ds);
        if (lens != len_stk) free(lens);
        if (ok) return rc;
    }
    return any || join || w->x->ndistinct ? brw_x_walk(w, begin_scalar, add_rows) : 0;
}
