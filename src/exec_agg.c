/* Aggregates: their state for one group or many, and what the row groups add to it. */
#include "exec.h"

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

int brw_x_scalar(x_worker *w)
{
    bool any, join = brw_x_is_staged(w->x);
    memset(w->done, 0, (size_t)w->x->nslots);
    if (begin_scalar(w) || (!join && shortcuts(w)) || brw_x_agg_open(w, &any)) return -1;
    if (give_state(w)) return -1;       /* what is settled without a walk */
    return any || join || w->x->ndistinct ? brw_x_walk(w, begin_scalar, add_rows) : 0;
}
