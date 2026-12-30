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
    w->stack = brw_alloc_raw(&w->arena, 2 * (size_t)x->depth * VEC * sizeof *w->stack);
    w->as_double = brw_alloc(&w->arena, (size_t)x->ncols * sizeof *w->as_double);
    w->as_double_seen = brw_alloc(&w->arena, (size_t)x->ncols * sizeof *w->as_double_seen);
    w->done = brw_alloc(&w->arena, (size_t)x->nslots);
    w->need = brw_alloc(&w->arena, (size_t)x->ninputs);
    return w->stack && w->as_double && w->as_double_seen && w->done && w->need ? 0 : -1;
}

/* Each decimal becomes the nearest double. Up to 2^53 and 10^22, both numbers have an exact one, so that only the division
 * rounds. Beyond that, integers are divided, and the lowest bit says whether something is left over. 10^n is 5^n * 2^n,
 * and a double takes the power of two exactly. */
void brw_x_decimals(const uint64_t *v, size_t n, int scale, double *restrict out)
{
    const double divisor = brw_pow10[scale];
    uint64_t large = scale > 22;
    for (size_t i = 0; i < n; i++) {
        out[i] = (double)(int64_t)v[i] / divisor;
        large |= (v[i] + (UINT64_C(1) << 53)) >> 54;
    }
    if (!large) return;
    unsigned __int128 unit = 1;                             /* at most 5^38, which has 89 bits */
    for (int i = 0; i < scale; i++) unit *= 5;
    const int more = scale > 27 ? 38 : 0;                   /* 5^27 has 63 bits. With 64 + more, the quotient has 55 bits or more */
    const double two = (double)((unsigned __int128)1 << 64) * (double)(UINT64_C(1) << more) * (double)(UINT64_C(1) << scale);
    for (size_t i = 0; i < n; i++) {
        if (scale <= 22 && !((v[i] + (UINT64_C(1) << 53)) >> 54)) continue;
        bool minus = (int64_t)v[i] < 0;
        uint64_t size = minus ? -v[i] : v[i];
        int up = size ? __builtin_clzll(size) : 0;          /* so that the first bit of x is set */
        unsigned __int128 x = (unsigned __int128)(size << up) << 64, q = x / unit, left = x % unit;
        if (more) {
            left <<= more;
            q = q << more | left / unit;
            left %= unit;
        }
        double d = (double)(q | (left != 0)) / two / (double)(UINT64_C(1) << up);
        out[i] = minus ? -d : d;
    }
}

static void to_doubles(const brw_col *type, const uint64_t *v, size_t n, double *out)
{
    if (type->xform == BRW_XF_F32) for (size_t i = 0; i < n; i++) out[i] = brw_bits_f32(v[i]);
    else if (type->xform == BRW_XF_U64) for (size_t i = 0; i < n; i++) out[i] = (double)(v[i] ^ UINT64_C(1) << 63);
    else if (type->scale > 0) brw_x_decimals(v, n, type->scale, out);
    else for (size_t i = 0; i < n; i++) out[i] = (double)(int64_t)v[i];
}

/* A numeric column as doubles. Many expressions may use it, so it is converted once. NULL on error. */
static const double *column_doubles(x_worker *w, int c, const x_vec *v)
{
    const brw_col *type = w->x->col[c].type;
    const uint64_t *num = brw_x_num(w, c, v);
    if (type->cls == BRW_CLS_F64) return (const double *)num;
    if (!w->as_double[c] && !(w->as_double[c] = brw_alloc_raw(&w->arena, VEC * sizeof(double)))) return NULL;
    if (w->as_double_seen[c] != w->now) to_doubles(type, num, v->n, w->as_double[c]);
    w->as_double_seen[c] = w->now;
    return w->as_double[c];
}

/* An operand on the stack: a constant, or VEC doubles. */
typedef struct {
    const double *v;           /* NULL for a constant */
    double c;
} operand;

#define EACH(EXPR) for (size_t i = 0; i < n; i++) out[i] = EXPR; break
#define OP(SIGN) \
    if (!x) { EACH(a->c SIGN y[i]); } \
    if (!y) { EACH(x[i] SIGN b->c); } \
    EACH(x[i] SIGN y[i])
static void combine(int op, const operand *a, const operand *b, double *restrict out, size_t n)
{
    const double *x = a->v, *y = b->v;
    switch (op) {
    case BRW_X_ADD: OP(+);
    case BRW_X_SUB: OP(-);
    case BRW_X_MUL: OP(*);
    default: OP(/);
    }
}

static double combine_constants(int op, double a, double b)
{
    return op == BRW_X_ADD ? a + b : op == BRW_X_SUB ? a - b : op == BRW_X_MUL ? a * b : a / b;
}

/* The same for exact expressions. The numbers are int64, and unsigned here, so that a value that nothing depends on
 * may overflow. */
typedef struct {
    const uint64_t *v;
    uint64_t c;
} operand64;

/* At most one of the two is a constant. */
static void combine64(const x_step *e, const operand64 *a, const operand64 *b, uint64_t *restrict out, size_t n)
{
    const uint64_t *x = a->v, *y = b->v;
    uint64_t up_a = (uint64_t)e->up_a, up_b = (uint64_t)e->up_b;
    if ((x && up_a != 1) || (y && up_b != 1)) {
        uint64_t sign = e->op == BRW_X_ADD ? 1 : ~UINT64_C(0);
        for (size_t i = 0; i < n; i++) out[i] = (x ? x[i] : a->c) * up_a + (y ? y[i] : b->c) * up_b * sign;
        return;
    }
    operand64 k = { NULL, x ? b->c * up_b : a->c * up_a };
    if (!x) a = &k;
    if (!y) b = &k;
    switch (e->op) {
    case BRW_X_ADD: OP(+);
    case BRW_X_SUB: OP(-);
    default: OP(*);
    }
}
#undef OP
#undef EACH

/* The same, and mark the rows that need more than int64. */
static void combine_checked(const x_step *e, const operand64 *a, const operand64 *b, uint64_t *restrict out, uint8_t *restrict bad, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        int64_t p = (int64_t)(a->v ? a->v[i] : a->c), q = (int64_t)(b->v ? b->v[i] : b->c), r;
        int over = __builtin_mul_overflow(p, e->up_a, &p);
        over |= __builtin_mul_overflow(q, e->up_b, &q);
        over |= e->op == BRW_X_ADD ? __builtin_add_overflow(p, q, &r) : e->op == BRW_X_SUB ? __builtin_sub_overflow(p, q, &r)
                                                                                           : __builtin_mul_overflow(p, q, &r);
        out[i] = (uint64_t)r;
        bad[i] |= (uint8_t)over;
    }
}

/* The values of an exact expression, which has a column. `bad` marks the rows that need more than int64. It is not
 * used when there can be none. */
static const uint64_t *eval_exact(x_worker *w, const x_input *in, const x_vec *v, uint8_t *bad)
{
    operand64 stack[BRW_X_MAX_DEPTH];
    int top = 0;
    if (in->checked) memset(bad, 0, v->n);
    for (int k = 0; k < in->nexpr; k++) {
        const x_step *e = &in->expr[k];
        if (e->op == BRW_X_DEC) { stack[top++] = (operand64){ NULL, (uint64_t)e->i64 }; continue; }
        if (e->op == BRW_X_COL) {
            const uint64_t *u = brw_x_num(w, e->col, v);
            if (w->x->col[e->col].type->xform == BRW_XF_U64) {
                uint64_t *out = (uint64_t *)w->stack + 2 * (size_t)top * VEC;
                for (size_t i = 0; i < v->n; i++) out[i] = u[i] ^ UINT64_C(1) << 63;
                for (size_t i = 0; in->checked && i < v->n; i++) bad[i] |= out[i] >> 63;
                u = out;
            }
            stack[top++].v = u;
            continue;
        }
        operand64 *a = &stack[top - 2], *b = &stack[top - 1];
        uint64_t *out = (uint64_t *)w->stack + 2 * (size_t)(top - 2) * VEC;
        if (a->v == out) out += VEC;
        top--;
        if (!in->checked && !a->v && !b->v) {
            const uint64_t c = a->c;                /* as a column of one row */
            combine64(e, &(operand64){ &c, 0 }, b, &a->c, 1);
            continue;
        }
        if (in->checked) combine_checked(e, a, b, out, bad, v->n);
        else combine64(e, a, b, out, v->n);
        a->v = out;
    }
    return stack[0].v;
}

/* The values of an expression, whose columns have a root in this row group. NULL on error. */
static const uint64_t *eval(x_worker *w, const x_input *in, const x_vec *v)
{
    operand stack[BRW_X_MAX_DEPTH];
    int top = 0;
    for (int k = 0; k < in->nexpr; k++) {
        const x_step *e = &in->expr[k];
        if (e->op == BRW_X_CONST || e->op == BRW_X_DEC) { stack[top++] = (operand){ NULL, e->value }; continue; }
        if (e->op == BRW_X_COL) {
            stack[top].v = column_doubles(w, e->col, v);
            if (!stack[top++].v) return NULL;
            continue;
        }
        operand *a = &stack[top - 2], *b = &stack[top - 1];
        /* Never over an operand, so that the loops can be vectorized. */
        double *out = w->stack + 2 * (size_t)(top - 2) * VEC;
        if (a->v == out) out += VEC;
        if (!a->v && !b->v) a->c = combine_constants(e->op, a->c, b->c);
        else { combine(e->op, a, b, out, v->n); a->v = out; }
        top--;
    }
    if (stack[0].v) return (const uint64_t *)stack[0].v;
    for (size_t i = 0; i < v->n; i++) w->stack[i] = stack[0].c;
    return (const uint64_t *)w->stack;
}

/* Which rows of v are not null in any column of the input, and how many. NULL when all are. */
static const uint16_t *rows_that_count(x_worker *w, const x_input *in, const x_vec *v, uint16_t *out, size_t *n)
{
    uint16_t null[VEC];
    uint8_t hole[VEC];
    bool any = false;
    *n = v->n;
    for (int k = 0; k < (in->col >= 0 ? 1 : in->nexpr); k++) {
        if (in->col < 0 && in->expr[k].op != BRW_X_COL) continue;
        int c = in->col >= 0 ? in->col : in->expr[k].col;
        if (!w->chunk[c]->root) { *n = 0; return out; }
        size_t holes = brw_x_nulls(w, c, v, null);
        if (holes == 0) continue;
        if (!any) memset(hole, 0, v->n);
        any = true;
        for (size_t i = 0; i < holes; i++) hole[null[i]] = 1;
    }
    if (!any) return NULL;
    size_t m = 0;
    for (size_t i = 0; i < v->n; i++) { out[m] = (uint16_t)i; m += !hole[i]; }
    *n = m;
    return out;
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

static int update_numbers(x_worker *w, const x_input *in, const x_vec *v, const uint32_t *gid, const uint16_t *some, size_t n)
{
    const x_query *x = w->x;
    uint64_t dense[VEC], key[VEC];
    uint8_t bad[VEC], any = 0;
    const uint64_t *u = in->col >= 0 ? brw_x_num(w, in->col, v) : in->form == X_I64 ? eval_exact(w, in, v, bad) : eval(w, in, v);
    if (!u) return -1;
    for (size_t i = 0; in->checked && i < n; i++) any |= bad[some ? some[i] : i];
    if (any) return brw_fail("an expression with decimals needs more than 18 digits in some row; a float constant in it makes it float64");
    if (in->col >= 0 && x->col[in->col].type->xform == BRW_XF_F32) {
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
        const uint16_t *some = in->nullable ? rows_that_count(w, in, v, at, &n) : NULL;
        const uint32_t *g = gid;
        if (some && gid) {
            for (size_t k = 0; k < n; k++) groups[k] = gid[some[k]];
            g = groups;
        }
        if (n == 0) continue;
        for (int k = in->slot; k < in->slot + in->slots; k++)
            if (x->slot[k].op == S_COUNT && !w->done[k]) add_counts(w, k, g, n);
        if (w->need[i] == NEED_COUNT) continue;
        if (in->form == X_STR ? update_strings(w, in, v, g, some, n) : update_numbers(w, in, v, g, some, n)) return -1;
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
        if (in->col >= 0 && !brw_x_chunk(w, in->col)) return -1;
        for (int k = 0; k < in->nexpr; k++) if (in->expr[k].op == BRW_X_COL && !brw_x_chunk(w, in->expr[k].col)) return -1;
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
        for (int s = in->slot; in->col >= 0 && s < in->slot + in->slots; s++) {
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
    return w->x->join_col >= 0 ? brw_x_join_begin(w) : 0;
}

static int add_rows(x_worker *w)
{
    x_vec v, part;
    const uint32_t *dim_row;
    bool join = w->x->join_col >= 0;
    while (brw_x_next(w, &v)) {
        if (!join) { if (brw_x_update(w, &v, NULL)) return -1; continue; }
        brw_x_join_start(w, &v);
        while (brw_x_join_next(w, &v, &part, &dim_row)) if (brw_x_update(w, &part, NULL)) return -1;
    }
    return give_state(w);
}

int brw_x_scalar(x_worker *w)
{
    bool any, join = w->x->join_col >= 0;
    memset(w->done, 0, (size_t)w->x->nslots);
    if (begin_scalar(w) || (!join && shortcuts(w)) || brw_x_agg_open(w, &any)) return -1;
    if (give_state(w)) return -1;       /* what is settled without a walk */
    return any || join || w->x->ndistinct ? brw_x_walk(w, begin_scalar, add_rows) : 0;
}
