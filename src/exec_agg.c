/* Aggregates: their state for one group or many, and what the row groups add to it. */
#include "exec.h"

#include <math.h>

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
        case S_MEDIAN: {
            uint64_t *a = dst[s];
            const uint64_t *b = (const uint64_t *)src[s] + from;
            /* Destination starts zeroed, so skipping b[0] == 0 leaves +0.0 intact while ignoring empty workers. */
            if (n && b[0]) a[gid[0]] = b[0];
            break;
        }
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

static int median_append(x_median *m, int worker, const uint64_t *v, size_t n)
{
    size_t len = m->len[worker], need = len + n;
    if (need > m->cap[worker]) {
        size_t ncap = m->cap[worker] ? m->cap[worker] * 2 : 1024;
        while (ncap < need) ncap *= 2;
        uint64_t *p = realloc(m->vals[worker], ncap * sizeof *p);
        if (!p) return brw_fail("out of memory for median buffer");
        m->vals[worker] = p;
        m->cap[worker] = ncap;
    }
    memcpy(m->vals[worker] + len, v, n * sizeof *v);
    m->len[worker] = need;
    return 0;
}

static int find_median_for_input(const x_query *x, int input)
{
    for (int i = 0; i < x->nmed; i++) if (x->med[i].input == input) return i;
    return -1;
}

static int update_numbers(x_worker *w, const x_input *in, const x_vec *v, const uint32_t *gid, const uint16_t *some, size_t n)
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
            for (size_t i = 0; !have_key && i < n; i++) {
                uint64_t b = u[i] == (UINT64_C(1) << 63) ? 0 : u[i];
                key[i] = brw_x_order(b);
            }
            have_key = true;
            from = key;
        }
        if (op == S_MEDIAN) {
            int mi = find_median_for_input(x, (int)(in - x->input));
            if (mi >= 0 && median_append(&x->med[mi], w->number, from, n)) return -1;
            continue;
        }
        if (gid && op == S_SUMF && w->g.stay) sum_doubles_locally(&w->g, w->g.state[k], gid, from, n);
        else if (gid) add_to_groups(op, w->g.state[k], gid, from, n, w->g.n);
        else add_to_one(op, w->g.state[k], from, n);
    }
    return 0;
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
        if (in->form != X_STR) { if (update_numbers(w, in, v, g, some, n)) return -1; }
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
    if (z->nulls > 0 || op == S_SUMF || op == S_MIN || op == S_MAX || op == S_MEDIAN) return 0;
    const brw_chunk *c = brw_x_chunk(w, in->col);
    if (!c) return -1;
    if (op == S_SUM64 || op == S_SUM128) {
        brw_i128 sum = brw_num_sum(c->root, 0, w->blocks);
        memcpy(state, &sum, x->slot[s].size);        /* the low bytes come first */
        w->done[s] = true;
    } else if (zones && (op == S_MINS || op == S_MAXS) && c->root->enc == BRW_ENC_DICT) {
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

/* Match an exact I64 expression reducing to (fa * col_a + oa) * (fb * col_b + ob). */
typedef struct { int col; int64_t f, o; } aff_val;

static bool fit_i64(brw_i128 v, int64_t *out)
{
    if (v < INT64_MIN || v > INT64_MAX) return false;
    *out = (int64_t)v;
    return true;
}

static bool match_bitplane_mul(const x_query *x, const x_calc *calc,
                               int *col_a, int64_t *fa, int64_t *oa,
                               int *col_b, int64_t *fb, int64_t *ob, bool *same_col)
{
    if (!calc || calc->n < 3 || calc->step[calc->n - 1].op != BRW_X_MUL) return false;
    aff_val stk[BRW_X_MAX_DEPTH + 1];
    int top = 0;
    for (int i = 0; i < calc->n; i++) {
        const x_step *s = &calc->step[i];
        if (s->op == BRW_X_COL) {
            const x_col *c = &x->col[s->col];
            if (c->joined || c->calc || brw_x_is_float(c->type) || c->type->xform == BRW_XF_U64 || c->type->xform == BRW_XF_F32)
                return false;
            if (top > BRW_X_MAX_DEPTH) return false;
            stk[top++] = (aff_val){ .col = s->col, .f = 1, .o = 0 };
        } else if (s->op == BRW_X_DEC) {
            if (top > BRW_X_MAX_DEPTH) return false;
            stk[top++] = (aff_val){ .col = -1, .f = 0, .o = s->i64 };
        } else if (s->op == BRW_X_ADD || s->op == BRW_X_SUB) {
            if (s->check || s->form != X_I64 || top < 2) return false;
            aff_val b = stk[--top], a = stk[--top];
            if (a.col >= 0 && b.col >= 0) return false;
            int64_t sgn = s->op == BRW_X_ADD ? 1 : -1;
            aff_val r = { .col = a.col >= 0 ? a.col : b.col };
            brw_i128 f = (brw_i128)a.f * s->up_a + (brw_i128)b.f * s->up_b * sgn;
            brw_i128 o = (brw_i128)a.o * s->up_a + (brw_i128)b.o * s->up_b * sgn;
            if (!fit_i64(f, &r.f) || !fit_i64(o, &r.o)) return false;
            stk[top++] = r;
        } else if (s->op == BRW_X_MUL) {
            if (s->check || s->form != X_I64 || top < 2) return false;
            aff_val b = stk[--top], a = stk[--top];
            if (i == calc->n - 1) {
                if (top != 0 || a.col < 0 || b.col < 0) return false;
                *col_a = a.col; *fa = a.f; *oa = a.o;
                *col_b = b.col; *fb = b.f; *ob = b.o;
                *same_col = (a.col == b.col);
                return true;
            }
            if (a.col >= 0 && b.col >= 0) return false;
            aff_val v = a.col >= 0 ? a : b, k = a.col >= 0 ? b : a;
            aff_val r = { .col = v.col };
            if (!fit_i64((brw_i128)v.f * k.o, &r.f) || !fit_i64((brw_i128)v.o * k.o, &r.o)) return false;
            stk[top++] = r;
        } else {
            return false;
        }
    }
    return false;
}

static void mark_sibling_count(x_worker *w, const x_input *in, uint64_t cnt)
{
    for (int cs = in->slot; cs < in->slot + in->slots; cs++) {
        if (w->x->slot[cs].op == S_COUNT) {
            *(uint64_t *)w->g.state[cs] = cnt;
            w->done[cs] = true;
        }
    }
}

static int bitplane_input_shortcut(x_worker *w, const x_input *in, bool *handled)
{
    const x_query *x = w->x;
    *handled = false;
    if (x->q->flags & BRW_Q_NO_BITPLANE) return 0;
    if (in->form != X_I64) return 0;
    int sum_slot = -1;
    for (int s = in->slot; s < in->slot + in->slots; s++) {
        if (!w->done[s] && (x->slot[s].op == S_SUM64 || x->slot[s].op == S_SUM128)) { sum_slot = s; break; }
    }
    if (sum_slot < 0) return 0;
    if (!x->col[in->col].calc && !x->col[in->col].joined) {
        const brw_chunk *c = brw_x_chunk(w, in->col);
        if (!c) return -1;
        if (!c->root || !brw_node_is_bitplane(c->root, NULL, NULL, NULL)) return 0;
        uint64_t cnt = 0;
        brw_i128 sum = brw_bitplane_sum_masked(c->root, w->all ? NULL : w->mask, c->valid, 0, w->blocks, &cnt);
        memcpy(w->g.state[sum_slot], &sum, x->slot[sum_slot].size);
        w->done[sum_slot] = true;
        mark_sibling_count(w, in, cnt);
        *handled = true;
        return 0;
    }
    int col_a, col_b;
    int64_t fa, oa, fb, ob;
    bool same_col = false;
    if (!match_bitplane_mul(x, x->col[in->col].calc, &col_a, &fa, &oa, &col_b, &fb, &ob, &same_col)) return 0;
    const brw_chunk *ca = brw_x_chunk(w, col_a);
    const brw_chunk *cb = same_col ? ca : brw_x_chunk(w, col_b);
    if (!ca || !cb) return -1;
    if (!ca->root || !cb->root) {
        memset(w->g.state[sum_slot], 0, x->slot[sum_slot].size);
        w->done[sum_slot] = true;
        mark_sibling_count(w, in, 0);
        *handled = true;
        return 0;
    }
    bool bp_a = brw_node_is_bitplane(ca->root, NULL, NULL, NULL);
    bool bp_b = brw_node_is_bitplane(cb->root, NULL, NULL, NULL);
    bool ok_a = bp_a || ca->root->enc == BRW_ENC_CONST;
    bool ok_b = bp_b || cb->root->enc == BRW_ENC_CONST;
    if (!ok_a || !ok_b || (!bp_a && !bp_b)) return 0;
    uint64_t cnt = 0;
    brw_i128 sum = brw_bitplane_dot_masked(ca->root, ca->valid, fa, oa,
                                           cb->root, cb->valid, fb, ob,
                                           same_col, w->all ? NULL : w->mask, 0, w->blocks, &cnt);
    memcpy(w->g.state[sum_slot], &sum, x->slot[sum_slot].size);
    w->done[sum_slot] = true;
    mark_sibling_count(w, in, cnt);
    *handled = true;
    return 0;
}

static int median_save_rg(x_worker *w, int mi)
{
    const x_query *x = w->x;
    x_median *m = &x->med[mi];
    const x_input *in = &x->input[m->input];
    const brw_chunk *c = brw_x_chunk(w, in->col);
    if (!c) return -1;
    uint64_t cnt = 0;
    if (c->root) {
        if (w->all && !c->valid) cnt = w->rows;
        else if (w->all) cnt = w->rows - brw_file_zone(x->f, w->rg, x->col[in->col].col)->nulls;
        else if (!c->valid) cnt = w->left;
        else {
            size_t nw = brw_words(w->rows);
            for (size_t i = 0; i < nw; i++) cnt += (uint64_t)__builtin_popcountll(w->mask[i] & c->valid[i]);
        }
    }
    m->cnt[w->task] = cnt;
    if (!w->all && cnt > 0) {
        size_t bytes = (size_t)w->blocks * BRW_BLOCK_WORDS * 8;
        uint64_t *copy = malloc(bytes);
        if (!copy) return brw_fail("out of memory for median mask");
        memcpy(copy, w->mask, bytes);
        m->mask[w->task] = copy;
    }
    w->done[m->slot] = true;
    mark_sibling_count(w, in, cnt);
    return 0;
}

static int shortcuts(x_worker *w)
{
    const x_query *x = w->x;
    *(uint64_t *)w->g.state[0] = w->left;
    w->done[0] = true;
    for (int i = 0; i < x->ninputs; i++) {
        const x_input *in = &x->input[i];
        int mi = find_median_for_input(x, i);
        if (mi >= 0 && x->med[mi].fast && median_save_rg(w, mi)) return -1;
        for (int s = in->slot; !x->col[in->col].calc && s < in->slot + in->slots; s++) {
            if (w->done[s]) continue;
            if (w->all && whole_column(w, in, s)) return -1;
            if (!w->all && x->slot[s].op == S_COUNT && count_valid(w, in, s)) return -1;
        }
        bool handled = false;
        if (bitplane_input_shortcut(w, in, &handled)) return -1;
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

/* ---- exact MEDIAN (parallel value-space binary search + quickselect fallback) ---- */

int brw_x_median_init(x_query *x)
{
    for (int i = 0; i < x->nmed; i++) {
        x_median *m = &x->med[i];
        if (m->fast) {
            m->mask = brw_alloc(&x->arena, brw_max(x->nrgs, 1) * sizeof *m->mask);
            m->cnt = brw_alloc(&x->arena, brw_max(x->nrgs, 1) * sizeof *m->cnt);
            if (!m->mask || !m->cnt) return -1;
        } else {
            m->vals = brw_alloc(&x->arena, (size_t)x->nworkers * sizeof *m->vals);
            m->len = brw_alloc(&x->arena, (size_t)x->nworkers * sizeof *m->len);
            m->cap = brw_alloc(&x->arena, (size_t)x->nworkers * sizeof *m->cap);
            if (!m->vals || !m->len || !m->cap) return -1;
        }
    }
    return 0;
}

void brw_x_median_free(x_query *x)
{
    for (int i = 0; i < x->nmed; i++) {
        x_median *m = &x->med[i];
        for (uint32_t t = 0; m->mask && t < x->nrgs; t++) free(m->mask[t]);
        for (int w = 0; m->vals && w < x->nworkers; w++) free(m->vals[w]);
    }
}

static brw_i128 med_floor_div(brw_i128 a, brw_i128 b)
{
    brw_i128 q = a / b, r = a % b;
    return (r != 0 && (r < 0) != (b < 0)) ? q - 1 : q;
}

typedef struct {
    const brw_chunk *c;
    const vp_col *vp;
    int64_t sbase;
    uint64_t sfactor;
    bool is_vp;
    uint32_t rg, rows, blocks;
    uint64_t *cand;     /* blocks * 16 words */
    uint64_t *tmp_le;   /* blocks * 16 words */
    uint64_t *blk_cnt;  /* per-block surviving count */
    int64_t *blk_min, *blk_max;
    uint64_t rg_le;
} med_rg;

typedef struct {
    med_rg *rgs;
    int64_t mid, lo, hi;
    bool go_left;
    atomic_int min_found;
    pthread_mutex_t min_lock;
    int64_t min_gt;
} med_ctx;

static void med_count_task(void *ctx, size_t task, int worker)
{
    med_ctx *mc = ctx;
    med_rg *r = &mc->rgs[task];
    uint64_t sum = 0;
    int64_t mid = mc->mid;
    for (size_t b = 0; b < r->blocks; b++) {
        uint64_t bc = r->blk_cnt[b];
        if (bc == 0) continue;
        if (r->blk_max[b] <= mid) { sum += bc; continue; }
        if (r->blk_min[b] > mid) continue;
        size_t count = brw_block_len(r->rows, b), nw = brw_words(count);
        uint64_t *cand = r->cand + b * BRW_BLOCK_WORDS;
        uint64_t *le = r->tmp_le + b * BRW_BLOCK_WORDS;
        if (r->is_vp) {
            int64_t q_thr, q_lo, q_hi;
            if (r->sfactor == 1) {
                q_thr = mid; q_lo = mc->lo; q_hi = mc->hi;
            } else {
                brw_i128 f = (brw_i128)r->sfactor;
                brw_i128 t = med_floor_div((brw_i128)mid - (brw_i128)r->sbase, f);
                if (t < INT64_MIN) { memset(le, 0, nw * 8); continue; }
                q_thr = t > INT64_MAX ? INT64_MAX : (int64_t)t;
                brw_i128 l = med_floor_div((brw_i128)mc->lo - (brw_i128)r->sbase, f);
                brw_i128 h = med_floor_div((brw_i128)mc->hi - (brw_i128)r->sbase, f);
                q_lo = l < INT64_MIN ? INT64_MIN : l > INT64_MAX ? INT64_MAX : (int64_t)l;
                q_hi = h < INT64_MIN ? INT64_MIN : h > INT64_MAX ? INT64_MAX : (int64_t)h;
            }
            sum += vp_count_le_block(r->vp, b, q_thr, q_lo, q_hi, cand, le);
        } else {
            brw_cpred p = { .dom = BRW_DOM_I64, .kind = BRW_P_RANGE, .lo = INT64_MIN, .hi = mid };
            brw_num_mask(r->c->root, &p, b, 1, cand, le);
            for (size_t i = 0; i < nw; i++) {
                le[i] &= cand[i];
                sum += (uint64_t)__builtin_popcountll(le[i]);
            }
        }
    }
    r->rg_le = sum;
}

static void med_commit_task(void *ctx, size_t task, int worker)
{
    med_ctx *mc = ctx;
    med_rg *r = &mc->rgs[task];
    int64_t mid = mc->mid;
    bool left = mc->go_left;
    for (size_t b = 0; b < r->blocks; b++) {
        uint64_t bc = r->blk_cnt[b];
        if (bc == 0) continue;
        if (r->blk_max[b] <= mid) {
            if (!left) r->blk_cnt[b] = 0;
            continue;
        }
        if (r->blk_min[b] > mid) {
            if (left) r->blk_cnt[b] = 0;
            continue;
        }
        size_t nw = brw_words(brw_block_len(r->rows, b));
        uint64_t *cand = r->cand + b * BRW_BLOCK_WORDS;
        const uint64_t *le = r->tmp_le + b * BRW_BLOCK_WORDS;
        uint64_t ncnt = 0;
        for (size_t i = 0; i < nw; i++) {
            uint64_t w = left ? le[i] : (cand[i] & ~le[i]);
            cand[i] = w;
            ncnt += (uint64_t)__builtin_popcountll(w);
        }
        r->blk_cnt[b] = ncnt;
    }
}

static void med_mingt_task(void *ctx, size_t task, int worker)
{
    med_ctx *mc = ctx;
    med_rg *r = &mc->rgs[task];
    int64_t thr = mc->mid, local = 0;
    bool found = false;
    for (size_t b = 0; b < r->blocks; b++) {
        if (r->blk_cnt[b] == 0 || r->blk_max[b] <= thr) continue;
        if (found && r->blk_min[b] >= local) continue;
        const uint64_t *cand = r->cand + b * BRW_BLOCK_WORDS;
        if (r->is_vp) {
            int64_t q_thr;
            if (r->sfactor == 1) {
                q_thr = thr;
            } else {
                brw_i128 t = med_floor_div((brw_i128)thr - (brw_i128)r->sbase, (brw_i128)r->sfactor);
                q_thr = t < INT64_MIN ? INT64_MIN : t > INT64_MAX ? INT64_MAX : (int64_t)t;
            }
            int64_t q_min = 0;
            bool ok = false;
            if (r->sfactor == 1 || (brw_i128)thr >= (brw_i128)r->sbase + (brw_i128)r->sfactor * (brw_i128)r->vp->mins[b]) {
                ok = vp_min_gt_block(r->vp, b, q_thr, cand, &q_min);
            } else {
                uint64_t eq[BRW_BLOCK_WORDS];
                vp_range_block(r->vp, b, r->vp->mins[b], r->vp->mins[b], eq);
                size_t nw = brw_words(brw_block_len(r->rows, b));
                for (size_t i = 0; i < nw; i++) if (cand[i] & eq[i]) { q_min = r->vp->mins[b]; ok = true; break; }
                if (!ok) ok = vp_min_gt_block(r->vp, b, r->vp->mins[b], cand, &q_min);
            }
            if (ok) {
                int64_t val = r->sfactor == 1 ? q_min : (int64_t)((uint64_t)r->sbase + (uint64_t)q_min * r->sfactor);
                if (val > thr && (!found || val < local)) { local = val; found = true; }
            }
        } else {
            uint64_t v[BRW_BLOCK];
            brw_num_decode(r->c->root, b, 1, v);
            size_t nw = brw_words(brw_block_len(r->rows, b));
            for (size_t i = 0; i < nw; i++) {
                for (uint64_t m = cand[i]; m; m &= m - 1u) {
                    int64_t val = (int64_t)v[i * 64 + (size_t)__builtin_ctzll(m)];
                    if (val > thr && (!found || val < local)) { local = val; found = true; }
                }
            }
        }
    }
    if (found) {
        pthread_mutex_lock(&mc->min_lock);
        if (!atomic_load(&mc->min_found) || local < mc->min_gt) {
            mc->min_gt = local;
            atomic_store(&mc->min_found, 1);
        }
        pthread_mutex_unlock(&mc->min_lock);
    }
}

static double finish_int_median(const x_agg *a, int64_t v1, int64_t v2)
{
    if (a->biased) {
        uint64_t u1 = (uint64_t)v1 ^ (UINT64_C(1) << 63);
        uint64_t u2 = (uint64_t)v2 ^ (UINT64_C(1) << 63);
        return ((double)u1 + (double)u2) * 0.5;
    }
    return ((double)v1 + (double)v2) * 0.5;
}

static int finish_median_fast(x_query *x, x_median *m)
{
    uint64_t total_n = 0;
    uint32_t active = 0;
    int64_t lo = INT64_MAX, hi = INT64_MIN;
    const x_input *in = &x->input[m->input];
    uint32_t col_idx = x->col[in->col].col;
    for (uint32_t t = 0; t < x->nrgs; t++) {
        if (m->cnt[t] == 0) continue;
        total_n += m->cnt[t];
        active++;
        const brw_zone *z = brw_file_zone(x->f, x->rgs[t], col_idx);
        if (!(x->q->flags & BRW_Q_NO_ZONEMAP) && (z->flags & BRW_ZONE_VALID)) {
            if ((int64_t)z->min < lo) lo = (int64_t)z->min;
            if ((int64_t)z->max > hi) hi = (int64_t)z->max;
        } else {
            lo = INT64_MIN; hi = INT64_MAX;
        }
    }
    if (total_n == 0) return 0;

    med_rg *rgs = calloc(active, sizeof *rgs);
    if (!rgs) return brw_fail("out of memory for median");
    uint32_t idx = 0;
    int bad = 0;
    for (uint32_t t = 0; t < x->nrgs && !bad; t++) {
        if (m->cnt[t] == 0) continue;
        med_rg *r = &rgs[idx++];
        r->rg = x->rgs[t];
        r->rows = brw_rg_rows(x->f, r->rg);
        r->blocks = (uint32_t)brw_blocks(r->rows);
        r->c = brw_file_chunk(x->f, r->rg, col_idx);
        if (!r->c || !r->c->root) { bad = -1; break; }
        r->is_vp = brw_node_is_bitplane(r->c->root, &r->vp, &r->sbase, &r->sfactor);
        size_t wbytes = (size_t)r->blocks * BRW_BLOCK_WORDS * 8;
        r->cand = malloc(wbytes);
        r->tmp_le = malloc(wbytes);
        r->blk_cnt = calloc(r->blocks, 8);
        r->blk_min = malloc(r->blocks * 8);
        r->blk_max = malloc(r->blocks * 8);
        if (!r->cand || !r->tmp_le || !r->blk_cnt || !r->blk_min || !r->blk_max) { bad = brw_fail("out of memory"); break; }
        for (size_t b = 0; b < r->blocks; b++) {
            size_t cnt = brw_block_len(r->rows, b), nw = brw_words(cnt);
            uint64_t tail = vp_tail_mask(cnt);
            uint64_t *cb = r->cand + b * BRW_BLOCK_WORDS;
            uint64_t bc = 0;
            for (size_t i = 0; i < nw; i++) {
                uint64_t w = i + 1 < nw ? ~UINT64_C(0) : tail;
                if (m->mask[t]) w &= m->mask[t][b * BRW_BLOCK_WORDS + i];
                if (r->c->valid) w &= r->c->valid[b * BRW_BLOCK_WORDS + i];
                cb[i] = w;
                bc += (uint64_t)__builtin_popcountll(w);
            }
            r->blk_cnt[b] = bc;
            if (bc > 0) brw_num_bounds(r->c->root, b, 1, &r->blk_min[b], &r->blk_max[b]);
        }
    }

    if (!bad) {
        uint64_t r1 = (total_n - 1) / 2, r2 = total_n / 2;
        uint64_t dropped_left = 0, total_le_hi = total_n;
        med_ctx mc = { .rgs = rgs, .lo = lo, .hi = hi };
        pthread_mutex_init(&mc.min_lock, NULL);
        while (mc.lo < mc.hi) {
            mc.mid = mc.lo + (int64_t)(((uint64_t)mc.hi - (uint64_t)mc.lo) / 2);
            brw_parallel(x->nthreads, active, med_count_task, &mc);
            uint64_t total_le = 0;
            for (uint32_t i = 0; i < active; i++) total_le += rgs[i].rg_le;
            mc.go_left = dropped_left + total_le > r1;
            brw_parallel(x->nthreads, active, med_commit_task, &mc);
            if (mc.go_left) { mc.hi = mc.mid; total_le_hi = dropped_left + total_le; }
            else { dropped_left += total_le; mc.lo = mc.mid + 1; }
        }
        int64_t v1 = mc.lo, v2 = v1;
        if (r1 != r2 && total_le_hi <= r2) {
            /* Restore cand masks from filter mask & validity for min > v1 scan. */
            for (uint32_t t = 0, ai = 0; t < x->nrgs; t++) {
                if (m->cnt[t] == 0) continue;
                med_rg *r = &rgs[ai++];
                for (size_t b = 0; b < r->blocks; b++) {
                    size_t cnt = brw_block_len(r->rows, b), nw = brw_words(cnt);
                    uint64_t tail = vp_tail_mask(cnt);
                    uint64_t *cb = r->cand + b * BRW_BLOCK_WORDS;
                    uint64_t bc = 0;
                    for (size_t i = 0; i < nw; i++) {
                        uint64_t w = i + 1 < nw ? ~UINT64_C(0) : tail;
                        if (m->mask[t]) w &= m->mask[t][b * BRW_BLOCK_WORDS + i];
                        if (r->c->valid) w &= r->c->valid[b * BRW_BLOCK_WORDS + i];
                        cb[i] = w;
                        bc += (uint64_t)__builtin_popcountll(w);
                    }
                    r->blk_cnt[b] = bc;
                }
            }
            mc.mid = v1;
            atomic_store(&mc.min_found, 0);
            brw_parallel(x->nthreads, active, med_mingt_task, &mc);
            if (atomic_load(&mc.min_found)) v2 = mc.min_gt;
        }
        pthread_mutex_destroy(&mc.min_lock);
        double med = finish_int_median(&x->agg[m->agg], v1, v2);
        ((uint64_t *)x->total[m->slot])[0] = brw_f64_bits(med);
    }

    for (uint32_t i = 0; i < idx; i++) {
        if (rgs[i].c) {
            if (!bad && brw_chunk_check(x->f, rgs[i].rg, col_idx, rgs[i].c)) bad = -1;
            brw_chunk_done(rgs[i].c);
        }
        free(rgs[i].cand); free(rgs[i].tmp_le); free(rgs[i].blk_cnt);
        free(rgs[i].blk_min); free(rgs[i].blk_max);
    }
    free(rgs);
    return bad;
}

static inline bool med_lt(uint64_t a, uint64_t b, bool is_f64)
{
    return is_f64 ? (a < b) : ((int64_t)a < (int64_t)b);
}

static uint64_t quickselect_u64(uint64_t *a, size_t n, size_t k, bool is_f64)
{
    size_t lo = 0, hi = n;
    while (hi - lo > 1) {
        size_t mid = lo + (hi - lo) / 2;
        uint64_t x = a[lo], y = a[mid], z = a[hi - 1];
        uint64_t pivot = med_lt(x, y, is_f64)
            ? (med_lt(y, z, is_f64) ? y : med_lt(x, z, is_f64) ? z : x)
            : (med_lt(x, z, is_f64) ? x : med_lt(y, z, is_f64) ? z : y);
        /* 3-way Dutch National Flag partition: [lo, lt) < pivot, [lt, gt] == pivot, (gt, hi) > pivot. */
        size_t lt = lo, i = lo, gt = hi - 1;
        while (i <= gt) {
            if (med_lt(a[i], pivot, is_f64)) {
                uint64_t t = a[lt]; a[lt] = a[i]; a[i] = t;
                lt++; i++;
            } else if (med_lt(pivot, a[i], is_f64)) {
                uint64_t t = a[i]; a[i] = a[gt]; a[gt] = t;
                if (gt == 0) break;
                gt--;
            } else {
                i++;
            }
        }
        if (k < lt) hi = lt;
        else if (k > gt) lo = gt + 1;
        else return pivot;
    }
    return a[lo];
}

static int finish_median_fallback(x_query *x, x_median *m)
{
    size_t total = 0;
    for (int w = 0; w < x->nworkers; w++) total += m->len[w];
    if (total == 0) return 0;
    uint64_t *all = malloc(total * sizeof *all);
    if (!all) return brw_fail("out of memory for median");
    size_t pos = 0;
    for (int w = 0; w < x->nworkers; w++) {
        if (m->len[w]) memcpy(all + pos, m->vals[w], m->len[w] * sizeof *all);
        pos += m->len[w];
    }
    bool is_f64 = x->input[m->input].form == X_F64;
    size_t r1 = (total - 1) / 2, r2 = total / 2;
    uint64_t k1 = quickselect_u64(all, total, r1, is_f64);
    uint64_t k2 = r1 == r2 ? k1 : quickselect_u64(all + r1 + 1, total - r1 - 1, 0, is_f64);
    double med;
    if (is_f64) {
        double d1 = brw_bits_f64(brw_x_unorder(k1));
        double d2 = brw_bits_f64(brw_x_unorder(k2));
        med = (isnan(d1) || isnan(d2)) ? NAN : (k1 == k2 ? d1 : (d1 + d2) * 0.5);
    } else {
        med = finish_int_median(&x->agg[m->agg], (int64_t)k1, (int64_t)k2);
    }
    ((uint64_t *)x->total[m->slot])[0] = brw_f64_bits(med);
    free(all);
    return 0;
}

int brw_x_median_finish(x_query *x)
{
    for (int i = 0; i < x->nmed; i++) {
        x_median *m = &x->med[i];
        if (m->fast ? finish_median_fast(x, m) : finish_median_fallback(x, m)) return -1;
    }
    return 0;
}
