/* Values that are calculated for each row: x + 1, the minute of a time, the length of a text, a CASE.
 *
 * The steps of an expression are checked once, for the whole query. The zone maps tell the smallest and the
 * largest value of each column, so they tell those of each step too. Only a step that may leave int64 is
 * watched when it runs, and mostly there is none. Then the expression becomes a column of the query, which
 * keys and aggregates read like any other.
 *
 * Example: groups by the hour of a time in microseconds are COL t, TYPE l, IDIV 3600000000, MOD 24. Its values lie
 * between 0 and 23, so a key takes 5 bits, and the groups need no hash table.
 *
 * What is only multiplied by a constant or added to one is not calculated for each row: see x_value. */
#include "exec.h"
#include "kernels/_lut4.h"

#include <stdio.h>

/* ---- planning ---- */

/* What is known about the result of a step. */
typedef struct {
    int a, b;                   /* the steps that it works on, or -1 */
    int first;                  /* the first step of its part of the expression */
    int same;                   /* the step whose value it has: itself, or another one when it does nothing */
    bool none;                  /* NULL, which can be a value of any type */
    bool is_dec;
    int scale;
    brw_i128 min, max;          /* X_I64: without the point of a decimal */
    const brw_col *type;        /* of a value that comes from a column or from TYPE, or NULL */
    int base;                   /* X_I64: the value is factor * that of step `base` + offset. -1: it is constant */
    int64_t factor, offset;
} known;

typedef struct {
    x_query *x;
    const char *what;
    x_step *step;
    known *is;
    int n;
} planner;

static bool is_arithmetic(int op) { return op >= BRW_X_ADD && op <= BRW_X_DIV; }
static bool takes_two(int op) { return is_arithmetic(op) || op == BRW_X_IF || op >= BRW_X_CMP; }

/* How CMP compares: see x_step.way. */
enum { CMP_I64, CMP_WIDE, CMP_F64, CMP_STR, CMP_NULL };

static int not_a_number(const planner *p, int i)
{
    const x_step *e = &p->step[i];
    const brw_col *type = p->is[i].type;
    if (e->op == BRW_X_COL) return brw_fail("column '%s' of type '%s' is not a number, as an expression needs", type->name, type->format);
    return brw_fail("arithmetic on a value of type '%s', which is not a number", type ? type->format : "u");
}

static bool is_number(const planner *p, int i)
{
    return p->step[i].form != X_STR && (!p->is[i].type || brw_x_is_number(p->is[i].type));
}

static int read_column(planner *p, int i, int32_t table, int32_t col)
{
    x_step *e = &p->step[i];
    known *r = &p->is[i];
    if ((e->col = brw_x_use_column(p->x, table, col, "an expression on")) < 0) return -1;
    r->type = p->x->col[e->col].type;
    r->is_dec = r->type->is_dec;
    r->scale = r->type->scale;
    r->none = r->type->is_null;
    e->form = r->type->cls == BRW_CLS_STR ? X_STR : brw_x_is_float(r->type) ? X_F64 : X_I64;
    return 0;
}

static bool same_bytes(const brw_bytes *a, const brw_bytes *b) { return a->len == b->len && (a->len == 0 || memcmp(a->p, b->p, (size_t)a->len) == 0); }

static bool same_expr(const brw_file *f, const brw_expr *a, int na, const brw_expr *b, int nb)
{
    if (a == b && na == nb) return true;
    if (na != nb) return false;
    for (int i = 0; i < na; i++) {
        const brw_expr *p = &a[i], *q = &b[i];
        if (p->op != q->op || p->col != q->col || p->table != q->table || p->i64 != q->i64 || brw_f64_bits(p->value) != brw_f64_bits(q->value)) return false;
        if (p->op == BRW_X_STR && !same_bytes(&p->str, &q->str)) return false;
        if (p->op == BRW_X_TYPE && strcmp(p->type, q->type) != 0) return false;
        if (p->op == BRW_X_IF && !brw_x_same_conditions(f, p->preds, p->npreds, q->preds, q->npreds)) return false;
    }
    return true;
}

/* Both were compiled, so they have the values that they need. */
static bool same_condition(const brw_file *f, const brw_pred *a, const brw_pred *b)
{
    if (a->op != b->op) return false;
    if (a->op == BRW_OP_TRUE) return same_expr(f, a->expr, a->nexpr, b->expr, b->nexpr);
    if (a->op >= BRW_OP_AND) return a->nvals == b->nvals;
    if (a->col != b->col) return false;
    if (a->op == BRW_OP_IS_NULL || a->op == BRW_OP_NOT_NULL) return true;
    if (a->nvals != b->nvals) return false;
    const brw_col *type = brw_file_col(f, (uint32_t)a->col);
    for (int i = 0; i < a->nvals; i++) {
        if (type->cls != BRW_CLS_STR) {
            if (brw_x_is_float(type) ? brw_f64_bits(a->f64[i]) != brw_f64_bits(b->f64[i]) : a->i64[i] != b->i64[i]) return false;
        } else if (!same_bytes(&a->str[i], &b->str[i])) {
            return false;
        }
    }
    return true;
}

bool brw_x_same_conditions(const brw_file *f, const brw_pred *a, int na, const brw_pred *b, int nb)
{
    bool same = na == nb;
    for (int i = 0; same && i < na; i++) same = same_condition(f, &a[i], &b[i]);
    return same;
}

/* Which x_cond has these conditions, or -1. */
static int add_conditions(planner *p, const brw_pred *in, int n)
{
    x_query *x = p->x;
    x_cond *c = &x->cond[x->nconds];
    *c = (x_cond){ .in = in, .n = n };
    if (brw_filter_compile(&c->filter, x->f, in, n, &x->arena)) return -1;
    for (int k = 0; k < x->nconds; k++) if (brw_x_same_conditions(x->f, in, n, x->cond[k].in, x->cond[k].n)) return k;
    c->test_col = brw_alloc(&x->arena, (size_t)c->filter.ncols * sizeof *c->test_col);
    if (!c->test_col) return -1;
    for (int t = 0; t < c->filter.ncols; t++)
        if ((c->test_col[t] = brw_x_use_column(x, 0, (int32_t)c->filter.col[t], "a condition on")) < 0) return -1;
    return x->nconds++;
}

static bool same_type(const brw_col *a, const brw_col *b) { return a == b || (a && b && strcmp(a->format, b->format) == 0); }

/* Timestamps of one unit, such as "tsu:UTC" and "tsu:Europe/Paris". The zone tells how they are shown, and not when they are. */
static bool differ_in_zone(const brw_col *a, const brw_col *b)
{
    return a && b && strncmp(a->format, "ts", 2) == 0 && strncmp(a->format, b->format, 4) == 0 && a->format[3] == ':' && a->format[4] && b->format[4];
}

/* Whether the two sides of a step can be values of one type: 0, or an error. None of them is NULL. Strings are compared byte by byte, so
 * text may be compared with binary data. */
static int check_sides(const planner *p, const known *r, const char *step, bool compared)
{
    const known *a = &p->is[r->a], *b = &p->is[r->b];
    int f = p->step[r->a].form, g = p->step[r->b].form;
    if (!compared && f == X_STR && g == X_STR && a->type && b->type && !same_type(a->type, b->type)) return brw_fail("%s: %s between text and binary data", p->what, step);
    if ((f == X_STR) != (g == X_STR)) return brw_fail("%s: %s between a string and a number", p->what, step);
    if (f != X_STR && !same_type(a->type, b->type) && !(is_number(p, r->a) && is_number(p, r->b)) && !(compared && differ_in_zone(a->type, b->type)))
        return brw_fail("%s: %s between a value of type '%s' and one of type '%s'", p->what, step, a->type ? a->type->format : "l", b->type ? b->type->format : "l");
    return 0;
}

/* The form and the type of what IF gives. */
static int plan_choice(planner *p, int i)
{
    known *r = &p->is[i];
    const known *a = &p->is[r->a], *b = &p->is[r->b];
    int f = p->step[r->a].form, g = p->step[r->b].form;
    r->none = a->none && b->none;
    r->type = a->none ? b->type : b->none || same_type(a->type, b->type) ? a->type : NULL;
    r->is_dec = a->is_dec || b->is_dec;
    p->step[i].form = (uint8_t)(a->none ? g : b->none ? f : f == X_F64 || g == X_F64 ? X_F64 : f);
    if (a->none || b->none) return 0;
    if (check_sides(p, r, "an IF", false)) return -1;
    if (f == X_STR && !r->type) r->type = a->type ? a->type : b->type;      /* a constant goes with both types */
    return 0;
}

static int plan_comparison(planner *p, int i, int op, int64_t nan_is_largest)
{
    const known *r = &p->is[i], *a = &p->is[r->a], *b = &p->is[r->b];
    x_step *e = &p->step[i];
    int f = p->step[r->a].form, g = p->step[r->b].form;
    if (op < BRW_OP_GT || op > BRW_OP_NE) return brw_fail("%s: a comparison in the unknown way %d", p->what, op);
    if (nan_is_largest != 0 && nan_is_largest != 1) return brw_fail("%s: a comparison with an unknown order of floats", p->what);
    e->col = op;
    e->i64 = nan_is_largest;
    e->way = a->none || b->none ? CMP_NULL : f == X_STR ? CMP_STR : f == X_F64 || g == X_F64 ? CMP_F64 : CMP_I64;
    return e->way == CMP_NULL ? 0 : check_sides(p, r, "a comparison", true);
}

/* AND and OR take what is 0 or something else. */
static int plan_truth(const planner *p, int i)
{
    for (int side = p->is[i].a; ; side = p->is[i].b) {
        if (p->step[side].form != X_I64 || !is_number(p, side)) return brw_fail("%s: an AND or an OR of a value that is not true or false", p->what);
        if (side == p->is[i].b) return 0;
    }
}

/* What TYPE allows. The values of a date and a time that stand for infinity are left out. */
static int plan_type(planner *p, int i, const char *format)
{
    x_step *e = &p->step[i];
    known *r = &p->is[i];
    const known *a = &p->is[r->a];
    if (!format) return brw_fail("%s: a TYPE without a type", p->what);
    if (!(r->type = brw_x_type(p->x, format))) return -1;
    if (strcmp(format, "g") == 0) {
        e->form = X_F64;
        return is_number(p, r->a) ? 0 : not_a_number(p, r->a);
    }
    if (r->type->cls != BRW_CLS_I64 || r->type->xform != BRW_XF_NONE || r->type->is_dec || r->type->is_null)
        return brw_fail("%s: a calculated value cannot become one of type '%s'", p->what, format);
    if (p->step[r->a].form != X_I64 || a->is_dec) return brw_fail("%s: only an integer can become a value of type '%s'", p->what, format);
    int bits = 8 * r->type->width - r->type->is_signed;
    e->max = r->type->is_bool ? 1 : bits >= 63 ? INT64_MAX : (INT64_C(1) << bits) - 1;
    e->min = r->type->is_signed ? -e->max - 1 : 0;
    const char *from = a->type ? a->type->format : "";
    bool day = strcmp(format, "tdD") == 0 || strcmp(from, "tdD") == 0;
    if (day || strncmp(format, "ts", 2) == 0 || strncmp(from, "ts", 2) == 0) {
        int64_t most = (day ? INT32_MAX : INT64_MAX) - 1;
        e->max = e->max < most ? e->max : most;
        e->min = e->min > -most ? e->min : -most;
    }
    return 0;
}

/* Check one step, and find the form of its value. */
static int plan_step(planner *p, int i, const brw_expr *given)
{
    x_step *e = &p->step[i];
    known *r = &p->is[i];
    e->form = X_I64;
    switch (e->op) {
    case BRW_X_COL: return read_column(p, i, given->table, given->col);
    case BRW_X_CONST: e->form = X_F64; e->value = given->value; return 0;
    case BRW_X_DEC:
        if (given->col < 0 || given->col > BRW_MAX_SCALE) return brw_fail("a constant with %d digits behind the point; there can be 0 to %d", given->col, BRW_MAX_SCALE);
        r->scale = given->col;
        r->is_dec = r->scale > 0;
        e->i64 = given->i64;
        brw_x_decimals(&(uint64_t){ (uint64_t)e->i64 }, 1, r->scale, &e->value);
        return 0;
    case BRW_X_NULL: r->none = true; return 0;
    case BRW_X_STR:
        if (!given->str.p && given->str.len) return brw_fail("%s: a string without bytes", p->what);
        if (given->str.len >= UINT32_MAX) return brw_fail("%s: a string of 4 GB or more", p->what);
        e->form = X_STR;
        e->str = brw_sv_make(given->str.p, (size_t)given->str.len);
        if (given->str.len > 12) {      /* a stream still needs it when the caller has freed it */
            uint8_t *copy = brw_alloc_raw(&p->x->arena, (size_t)given->str.len);
            if (!copy) return -1;
            e->str = brw_sv_make(memcpy(copy, given->str.p, (size_t)given->str.len), (size_t)given->str.len);
        }
        return 0;
    case BRW_X_IDIV: case BRW_X_MOD:
        if (given->i64 <= 0) return brw_fail("%s: a division of integers by %lld; the divisor must be a positive constant", p->what, (long long)given->i64);
        if (given->col != 0 && given->col != 1) return brw_fail("%s: a division that rounds in the unknown way %d", p->what, given->col);
        e->i64 = given->i64;
        e->col = given->col;
        break;
    case BRW_X_MONTHS: case BRW_X_MONTH_START: break;
    case BRW_X_BYTES: case BRW_X_CHARS:
        if (p->step[r->a].form != X_STR && !p->is[r->a].none) return brw_fail("%s: only a string has a length", p->what);
        return 0;
    case BRW_X_IF:
        if (given->col != 0 && given->col != 1) return brw_fail("%s: an IF that chooses in the unknown way %d", p->what, given->col);
        if (given->npreds < 0 || (given->npreds > 0 && !given->preds)) return brw_fail("%s: an IF with a wrong number of conditions", p->what);
        e->i64 = given->col;
        e->joined = given->table != 0;
        e->col = e->joined ? brw_x_find_conditions(p->x, given->table, given->preds, given->npreds) : add_conditions(p, given->preds, given->npreds);
        return e->col < 0 ? -1 : plan_choice(p, i);
    case BRW_X_TYPE: return plan_type(p, i, given->type);
    case BRW_X_CMP: return plan_comparison(p, i, given->col, given->i64);
    case BRW_X_AND: case BRW_X_OR: return plan_truth(p, i);
    default:
        for (int side = r->a; ; side = r->b) {
            if (!is_number(p, side)) return not_a_number(p, side);
            if (side == r->b) break;
        }
        r->is_dec = p->is[r->a].is_dec || p->is[r->b].is_dec;
        if (e->op == BRW_X_DIV || p->step[r->a].form == X_F64 || p->step[r->b].form == X_F64) e->form = X_F64;
        return 0;
    }
    if (p->step[r->a].form != X_I64 || p->is[r->a].is_dec || !is_number(p, r->a)) return brw_fail("%s: a whole division, or a part of a date, needs an integer", p->what);
    return 0;
}

/* What a float takes part in is calculated in float64, down to the columns. */
static void spread_doubles(planner *p)
{
    for (int i = p->n; i-- > 0;) {
        x_step *e = &p->step[i];
        const known *r = &p->is[i];
        if (e->op == BRW_X_CMP && e->way == CMP_F64) {
            if (p->step[r->a].form == X_I64) p->step[r->a].to_double = true;
            if (p->step[r->b].form == X_I64) p->step[r->b].to_double = true;
            continue;
        }
        if (e->to_double && (e->op <= BRW_X_NULL || e->op == BRW_X_IF)) { e->form = X_F64; e->to_double = false; }
        if (e->form != X_F64 || !(is_arithmetic(e->op) || e->op == BRW_X_IF || e->op == BRW_X_TYPE)) continue;
        if (p->step[r->a].form == X_I64) p->step[r->a].to_double = true;
        if (r->b >= 0 && p->step[r->b].form == X_I64) p->step[r->b].to_double = true;
    }
}

/* ---- the range of the values ---- */

static brw_i128 floor_div(brw_i128 a, brw_i128 b) { return a / b - (a % b < 0); }

/* Days since 1970-01-01 to months since 1970-01, and back to the first day of a month. A year begins in March here,
 * so that the day that a leap year has more is its last one. The calendar repeats after 400 years, or 146,097 days. */
#define MOST_DAYS (INT64_C(1) << 40)
#define MOST_MONTHS (INT64_C(1) << 35)
static inline int64_t down(int64_t a, int64_t b) { return a / b - (a % b < 0); }
static inline int64_t month_of(int64_t day)
{
    int64_t z = day + 719468, era = down(z, 146097), d = z - era * 146097;
    int64_t year = (d - d / 1460 + d / 36524 - d / 146096) / 365;
    int64_t month = (5 * (d - (365 * year + year / 4 - year / 100)) + 2) / 153;       /* 0 is March */
    return (year + era * 400 - 1970) * 12 + month + 2;
}
static inline int64_t first_day(int64_t months)
{
    int64_t m = months - 2, year = down(m, 12), month = m - year * 12;                 /* since March 1970 */
    year += 1970;
    int64_t era = down(year, 400), y = year - era * 400;
    return era * 146097 + y * 365 + y / 4 - y / 100 + (153 * month + 2) / 5 - 719468;
}

/* Note when the range leaves what is allowed, and go on with what is left of it. */
static void clamp(x_step *e, known *r, int64_t low, int64_t high)
{
    if (r->min >= low && r->max <= high) return;
    e->check = true;
    r->min = r->min < low ? low : r->min > high ? high : r->min;
    r->max = r->max > high ? high : r->max < low ? low : r->max;
}

#define WAY_OUT "a float constant in it makes it float64"

/* Multiply by 10^digits. */
static int raise(x_step *e, brw_i128 *min, brw_i128 *max, int scale, int digits, int64_t *factor)
{
    *factor = 1;
    if (digits > 18) return brw_fail("an expression adds or compares numbers with %d and %d digits behind the point, which are too far apart; " WAY_OUT, scale, scale + digits);
    for (int i = 0; i < digits; i++) *factor *= 10;
    known side = { .min = *min * *factor, .max = *max * *factor };
    clamp(e, &side, INT64_MIN, INT64_MAX);
    *min = side.min;
    *max = side.max;
    return 0;
}

static void widen(known *r, brw_i128 v) { r->min = v < r->min ? v : r->min; r->max = v > r->max ? v : r->max; }

/* The two sides of an exact step. */
static int range_of_two(x_step *e, known *r, const known *a, const known *b)
{
    brw_i128 a0 = a->min, a1 = a->max, b0 = b->min, b1 = b->max;
    if (e->op == BRW_X_MUL) {
        r->scale = a->scale + b->scale;
        if (r->scale > BRW_MAX_SCALE) return brw_fail("an expression has %d digits behind the point, and there can be %d; " WAY_OUT, r->scale, BRW_MAX_SCALE);
        r->min = r->max = a0 * b0;
        widen(r, a0 * b1);
        widen(r, a1 * b0);
        widen(r, a1 * b1);
        return 0;
    }
    r->scale = a->none ? b->scale : b->none || a->scale > b->scale ? a->scale : b->scale;
    if (raise(e, &a0, &a1, a->scale, a->none ? 0 : r->scale - a->scale, &e->up_a) || raise(e, &b0, &b1, b->scale, b->none ? 0 : r->scale - b->scale, &e->up_b))
        return -1;
    if (e->op == BRW_X_ADD) { r->min = a0 + b0; r->max = a1 + b1; }
    else if (e->op == BRW_X_SUB) { r->min = a0 - b1; r->max = a1 - b0; }
    else if (a->none) { r->min = b0; r->max = b1; }
    else {                                                              /* IF */
        r->min = a0;
        r->max = a1;
        if (!b->none) { widen(r, b0); widen(r, b1); }
    }
    return 0;
}

/* Bring the two sides of a comparison of exact numbers to one scale. Where this leaves int64, 128 bits are compared. So are the numbers
 * of a uint64 column, which are an error in all other steps when they are beyond int64. */
static int range_of_comparison(planner *p, int i, const known *a, const known *b)
{
    x_step *e = &p->step[i];
    p->is[i].max = 1;
    if (e->op != BRW_X_CMP || e->way != CMP_I64) return 0;
    brw_i128 a0 = a->min, a1 = a->max, b0 = b->min, b1 = b->max;
    int scale = a->scale > b->scale ? a->scale : b->scale;
    if (raise(e, &a0, &a1, a->scale, scale - a->scale, &e->up_a) || raise(e, &b0, &b1, b->scale, scale - b->scale, &e->up_b)) return -1;
    for (int side = 0; side < 2; side++) {
        int k = side ? p->is[i].b : p->is[i].a;
        x_step *s = &p->step[k];        /* not that of a cast to int64, which must fail */
        if (s->op != BRW_X_COL || !s->check) continue;
        s->check = false;
        e->large |= (uint8_t)(1 << side);
    }
    if (e->check || e->large) e->way = CMP_WIDE;
    e->check = false;
    return 0;
}

/* x / d is the high part of x times a number near 2^k / d. This is exact for x in [0, 2^63) with k = 63 + log2(d), rounded up, and
 * the number has 64 bits. `low` is a multiple of d below all values, so that x - low is in this range. */
static void plan_division(x_step *e, const known *a)
{
    brw_i128 d = e->i64, low = floor_div(a->min, d) * d;
    if (e->col == 1 && a->min >= 0) e->col = 0;
    if (e->col == 1 || d == 1 || a->max - low > INT64_MAX) return;      /* `magic` stays 0 */
    int bits = 64 - __builtin_clzll((uint64_t)e->i64 - 1);
    e->magic = (uint64_t)((((unsigned __int128)1 << (63 + bits)) + (unsigned __int128)d - 1) / (unsigned __int128)d);
    e->shift = bits - 1;
    e->low = (uint64_t)low;
    e->min = (int64_t)(low / d);
}

static void range_of_division(x_step *e, known *r, const known *a)
{
    brw_i128 d = e->i64, q0 = floor_div(a->min, d), q1 = floor_div(a->max, d);
    plan_division(e, a);
    if (e->op == BRW_X_IDIV) {
        r->min = e->col ? a->min / d : q0;
        r->max = e->col ? a->max / d : q1;
    } else if (e->col) {
        r->min = a->min < 0 ? -(d - 1) : 0;
        r->max = a->max > 0 ? d - 1 : 0;
    } else {
        r->min = q0 == q1 ? a->min - q0 * d : 0;
        r->max = q0 == q1 ? a->max - q0 * d : d - 1;
    }
}

/* Whether the value is that of another step, multiplied by a constant or added to one. */
static void find_base(planner *p, int i)
{
    const x_step *e = &p->step[i];
    known *r = &p->is[i];
    r->base = i;
    r->factor = 1;
    r->offset = 0;
    if (e->op == BRW_X_DEC) { r->base = -1; r->factor = 0; r->offset = e->i64; return; }
    if (e->check || (e->op != BRW_X_ADD && e->op != BRW_X_SUB && e->op != BRW_X_MUL)) return;
    const known *a = &p->is[p->is[r->a].same], *b = &p->is[p->is[r->b].same];
    if (a->base >= 0 && b->base >= 0) return;
    brw_i128 factor, offset;
    if (e->op == BRW_X_MUL) {
        const known *k = a->base < 0 ? a : b, *v = a->base < 0 ? b : a;
        if (k->offset == 0 && v->base >= 0) return;                     /* 0 * x: nothing can be told from it */
        factor = (brw_i128)v->factor * k->offset;
        offset = (brw_i128)v->offset * k->offset;
    } else {
        int sign = e->op == BRW_X_ADD ? 1 : -1;
        factor = (brw_i128)a->factor * e->up_a + (brw_i128)b->factor * e->up_b * sign;
        offset = (brw_i128)a->offset * e->up_a + (brw_i128)b->offset * e->up_b * sign;
    }
    if (factor < -INT64_MAX || factor > INT64_MAX || offset < INT64_MIN || offset > INT64_MAX) return;
    r->base = a->base >= 0 ? a->base : b->base;
    r->factor = (int64_t)factor;
    r->offset = (int64_t)offset;
}

/* The smallest and the largest value of a step that is calculated in integers. */
static int plan_range(planner *p, int i)
{
    x_step *e = &p->step[i];
    known *r = &p->is[i];
    const known *a = r->a >= 0 ? &p->is[p->is[r->a].same] : NULL, *b = r->b >= 0 ? &p->is[p->is[r->b].same] : NULL;
    int64_t low = INT64_MIN, high = INT64_MAX, mn = 0, mx = 0;
    switch (e->op) {
    case BRW_X_COL: {
        brw_i128 bias = p->x->col[e->col].type->xform == BRW_XF_U64 ? (brw_i128)1 << 63 : 0;
        bool any = brw_x_int_range(p->x, e->col, &mn, &mx);
        r->min = any ? mn + bias : 0;
        r->max = any ? mx + bias : 0;
        break;
    }
    case BRW_X_DEC: r->min = r->max = e->i64; break;
    case BRW_X_NULL: break;
    case BRW_X_IDIV: case BRW_X_MOD: range_of_division(e, r, a); break;
    case BRW_X_MONTHS: case BRW_X_MONTH_START: {
        brw_i128 most = e->op == BRW_X_MONTHS ? MOST_DAYS : MOST_MONTHS;
        known given = { .min = a->min, .max = a->max };
        e->min = (int64_t)-most;
        e->max = (int64_t)most;
        clamp(e, &given, e->min, e->max);
        r->min = e->op == BRW_X_MONTHS ? month_of((int64_t)given.min) : first_day((int64_t)given.min);
        r->max = e->op == BRW_X_MONTHS ? month_of((int64_t)given.max) : first_day((int64_t)given.max);
        break;
    }
    case BRW_X_BYTES: case BRW_X_CHARS: r->max = UINT32_MAX; break;
    case BRW_X_TYPE:
        r->min = a->min;
        r->max = a->max;
        low = e->min;
        high = e->max;
        break;
    case BRW_X_CMP: case BRW_X_AND: case BRW_X_OR: if (range_of_comparison(p, i, a, b)) return -1; break;
    default: if (range_of_two(e, r, a, b)) return -1;
    }
    clamp(e, r, low, high);
    if (e->op != BRW_X_TYPE || e->check) { find_base(p, i); return 0; }
    r->same = p->is[r->a].same;                     /* all values fit: nothing is left to do */
    p->step[r->same].to_double |= e->to_double;
    return 0;
}

/* ---- from steps to a column of the query ---- */

static bool same_steps(const x_calc *c, const x_calc *d)
{
    if (c->n != d->n) return false;
    for (int i = 0; i < c->n; i++) {
        const x_step *p = &c->step[i], *q = &d->step[i];
        if (p->op != q->op || p->col != q->col || p->joined != q->joined || p->form != q->form || p->to_double != q->to_double || p->i64 != q->i64 || p->up_a != q->up_a
            || p->up_b != q->up_b || p->way != q->way || p->min != q->min || p->max != q->max || brw_f64_bits(p->value) != brw_f64_bits(q->value) || !brw_sv_eq(&p->str, &q->str))
            return false;
    }
    return true;
}

/* Whether a step reads a column of strings only for the lengths. */
static bool reads_length(const planner *p, int i)
{
    return (p->step[i].op == BRW_X_BYTES || p->step[i].op == BRW_X_CHARS) && p->step[p->is[i].a].op == BRW_X_COL;
}

/* The x_col for the part of the expression that ends at step `last`, or -1. */
static int add_column(planner *p, int last)
{
    x_query *x = p->x;
    int first = p->is[last].first;
    bool several = false;
    x_calc *c = brw_alloc(&x->arena, sizeof *c);
    if (!c || !(c->step = brw_alloc_raw(&x->arena, (size_t)(last - first + 1) * sizeof *c->step))) return -1;
    x_col col = { .calc = c, .type = brw_x_type(x, p->step[last].form == X_F64 || p->step[last].to_double ? "g" : p->step[last].form == X_STR ? "u" : "l") };
    if (!col.type) return -1;
    for (int i = first; i <= last; i++) {
        x_step e = p->step[i];
        if (p->is[i].same != i || (i < last && reads_length(p, i + 1))) continue;
        if (reads_length(p, i)) e.col = p->step[i - 1].col;
        if (e.op == BRW_X_COL || reads_length(p, i)) col.nullable |= x->col[e.col].nullable;
        if (e.op == BRW_X_TYPE && e.check) {
            several |= c->what && strcmp(c->what, p->is[i].type->format) != 0;
            c->what = p->is[i].type->format;
        }
        col.nullable |= e.op == BRW_X_NULL || e.check;
        c->step[c->n++] = e;
    }
    c->unary_col = -1;
    if (several) c->what = NULL;
    c->min = (int64_t)p->is[last].min;
    c->max = (int64_t)p->is[last].max;
    {
        int first_u = -1;
        bool unary = true;
        for (int i = 0; i < c->n; i++) {
            const x_step *e = &c->step[i];
            if (e->op == BRW_X_IF) { unary = false; break; }
            if (e->op == BRW_X_COL || ((e->op == BRW_X_BYTES || e->op == BRW_X_CHARS) && e->col >= 0)) {
                int u = e->col;
                if (u < 0 || x->col[u].joined != 0 || x->col[u].calc != NULL) { unary = false; break; }
                if (first_u < 0) first_u = u;
                else if (first_u != u) { unary = false; break; }
            }
        }
        if (unary && first_u >= 0) c->unary_col = first_u;
    }
    for (int k = 0; k < x->ncols; k++) if (x->col[k].calc && same_steps(x->col[k].calc, c)) return k;
    for (int i = 0; i < c->n; i++) if ((c->step[i].op == BRW_X_BYTES || c->step[i].op == BRW_X_CHARS) && c->step[i].col >= 0) c->step[i].table = x->ntables++;
    if (x->ncols == x->most_cols) return brw_fail("a query that calculates more values than were counted");
    x->col[x->ncols] = col;
    return x->ncols++;
}

/* The type of the value of step i. */
static const brw_col *type_of(const planner *p, int i)
{
    const x_step *e = &p->step[i];
    const known *r = &p->is[i];
    if (e->form == X_F64 || e->to_double) return brw_x_type(p->x, r->type && r->type->xform == BRW_XF_F32 ? "f" : "g");
    if (r->type && r->type->xform != BRW_XF_U64) return r->type;
    if (e->form == X_STR) return brw_x_type(p->x, "u");
    return r->is_dec ? brw_x_decimal(p->x, r->scale) : brw_x_type(p->x, "l");
}

static int read_steps(planner *p, const brw_expr *in)
{
    int stack[BRW_X_MAX_DEPTH + 1], depth = 0;
    for (int i = 0; i < p->n; i++) {
        x_step *e = &p->step[i];
        known *r = &p->is[i];
        *e = (x_step){ .op = in[i].op, .col = -1, .up_a = 1, .up_b = 1 };
        *r = (known){ .a = -1, .b = -1, .first = i, .same = i };
        if (e->op < BRW_X_COL || e->op > BRW_X_OR) return brw_fail("an expression with the unknown operation %d", e->op);
        int takes = takes_two(e->op) ? 2 : e->op <= BRW_X_NULL || e->op == BRW_X_STR ? 0 : 1;
        if (depth < takes) return brw_fail("an expression with too few operands at step %d", i);
        if (takes == 2) r->b = stack[--depth];
        if (takes > 0) { r->a = stack[--depth]; r->first = p->is[r->a].first; }
        stack[depth++] = i;
        if (depth > BRW_X_MAX_DEPTH) return brw_fail("an expression that keeps more than %d values at once", BRW_X_MAX_DEPTH);
        p->x->depth = (int)brw_max((size_t)p->x->depth, (size_t)depth);
        if (plan_step(p, i, &in[i])) return -1;
    }
    return depth == 1 ? 0 : brw_fail("an expression that leaves %d values and not one", depth);
}

int brw_x_calc(x_query *x, const brw_expr *e, int n, const char *what, x_value *out)
{
    planner p = { .x = x, .what = what, .n = n };
    if (n <= 0) return brw_fail("%s: an expression without steps", what);
    p.step = brw_alloc_raw(&x->arena, (size_t)n * sizeof *p.step);
    p.is = brw_alloc_raw(&x->arena, (size_t)n * sizeof *p.is);
    if (!p.step || !p.is || read_steps(&p, e)) return -1;
    spread_doubles(&p);
    for (int i = 0; i < n; i++) if (p.step[i].form == X_I64 && plan_range(&p, i)) return -1;
    for (int i = 0; i < n; i++) if (p.step[i].op == BRW_X_TYPE && p.step[i].form == X_F64) p.is[i].same = p.is[p.is[i].a].same;       /* "g" */
    int last = n - 1, base = p.is[last].same;
    *out = (x_value){ .factor = 1, .type = type_of(&p, last) };
    if (!out->type) return -1;
    if (p.step[base].form == X_I64 && !p.step[base].to_double && p.is[base].base >= 0) {
        out->factor = p.is[base].factor;
        out->offset = p.is[base].offset;
        base = p.is[base].base;
    }
    const x_step *s = &p.step[base];
    bool plain = s->op == BRW_X_COL && !s->to_double && (s->form == X_STR || (s->form == X_I64 && x->col[s->col].type->xform == BRW_XF_NONE));
    out->col = plain ? s->col : add_column(&p, base);
    return out->col < 0 ? -1 : 0;
}

void brw_x_use_values(x_query *x, int c)
{
    const x_calc *k = x->col[c].calc;
    x->col[c].values = true;
    for (int i = 0; k && i < k->n; i++)
        if (k->step[i].op == BRW_X_COL || ((k->step[i].op == BRW_X_BYTES || k->step[i].op == BRW_X_CHARS) && k->step[i].col >= 0))
            x->col[k->step[i].col].values = true;
}

/* ---- a worker ---- */

int brw_x_calc_init(x_worker *w)
{
    const x_query *x = w->x;
    size_t nc = (size_t)x->ncols, conds = (size_t)x->nconds, tables = (size_t)x->ntables, rows = brw_blocks(brw_rg_size(x->f)) * BRW_BLOCK;
    w->stack = brw_alloc_raw(&w->arena, 2 * (size_t)x->depth * VEC * sizeof *w->stack);
    w->stack_flag = brw_alloc_raw(&w->arena, (size_t)x->depth * VEC);
    w->flag = brw_alloc(&w->arena, nc * sizeof *w->flag);
    w->flag_room = brw_alloc(&w->arena, nc * sizeof *w->flag_room);
    w->as_double = brw_alloc(&w->arena, nc * sizeof *w->as_double);
    w->as_double_seen = brw_alloc(&w->arena, nc * sizeof *w->as_double_seen);
    w->choice = brw_alloc(&w->arena, conds * sizeof *w->choice);
    w->choice_room = brw_alloc(&w->arena, conds * sizeof *w->choice_room);
    w->cond_work = brw_alloc(&w->arena, conds * sizeof *w->cond_work);
    w->cond_rg = brw_alloc(&w->arena, conds * sizeof *w->cond_rg);
    w->length = brw_alloc(&w->arena, tables * sizeof *w->length);
    w->length_room = brw_alloc(&w->arena, tables * sizeof *w->length_room);
    w->length_rg = brw_alloc(&w->arena, tables * sizeof *w->length_rg);
    w->lifted = brw_alloc(&w->arena, nc * sizeof *w->lifted);
    w->lifted_room = brw_alloc(&w->arena, nc * sizeof *w->lifted_room);
    if (!w->stack || !w->stack_flag || !w->flag || !w->flag_room || !w->as_double || !w->as_double_seen || !w->choice || !w->choice_room || !w->cond_work
        || !w->cond_rg || !w->length || !w->length_room || !w->length_rg || !w->lifted || !w->lifted_room)
        return -1;
    for (int c = 0; c < x->ncols; c++) if (x->col[c].calc && !(w->flag_room[c] = brw_alloc_raw(&w->arena, VEC))) return -1;
    for (size_t k = 0; k < conds; k++)
        if (!(w->choice_room[k] = brw_alloc_raw(&w->arena, rows / 8)) || brw_filter_work(&x->cond[k].filter, &w->cond_work[k], &w->arena)) return -1;
    return 0;
}

void brw_x_calc_help(x_worker *h, const x_worker *w)
{
    if (w->x->nconds) memcpy(h->choice, w->choice, (size_t)w->x->nconds * sizeof *h->choice);
    if (w->x->nconds) memcpy(h->cond_rg, w->cond_rg, (size_t)w->x->nconds * sizeof *h->cond_rg);
    if (w->x->ntables) memcpy(h->length, w->length, (size_t)w->x->ntables * sizeof *h->length);
    if (w->x->ntables) memcpy(h->length_rg, w->length_rg, (size_t)w->x->ntables * sizeof *h->length_rg);
    if (w->x->ncols) memcpy(h->lifted, w->lifted, (size_t)w->x->ncols * sizeof *h->lifted);
}

typedef struct {
    x_worker *w;
    const x_cond *cond;
} choosing;

static int test_choice(void *ctx, int test, const uint64_t *sel, uint64_t *out)
{
    const choosing *c = ctx;
    return brw_x_test_rows(c->w, &c->cond->filter, c->cond->test_col, test, sel, out);
}

/* Which of the rows that pass satisfy the conditions of an IF. */
static int choose(x_worker *w, int k)
{
    const x_query *x = w->x;
    choosing c = { w, &x->cond[k] };
    uint32_t left;
    if (w->cond_rg[k] == w->rg + 1) return 0;
    if (brw_filter_rows(&c.cond->filter, &w->cond_work[k], w->rg, !(x->q->flags & BRW_Q_NO_ZONEMAP), test_choice, &c, w->all ? NULL : w->mask,
                        w->choice_room[k], &left))
        return -1;
    w->choice[k] = (x_choice){ .mask = w->choice_room[k], .all = left == w->left, .none = left == 0 };
    w->cond_rg[k] = w->rg + 1;
    return 0;
}

static uint32_t code_points(const brw_sv *v)
{
    const uint8_t *p = brw_sv_data(v);
    uint32_t n = 0;
    for (uint32_t i = 0; i < v->len; i++) n += (p[i] & 0xc0) != 0x80;
    return n;
}

/* The length of each entry of a dictionary, when that is less work than the length of each row. */
static int measure(x_worker *w, const x_step *e)
{
    const brw_node *nd = w->chunk[e->col] ? w->chunk[e->col]->root : NULL;      /* NULL for a column of a joined table */
    uint32_t **room = &w->length_room[e->table];
    if (w->length_rg[e->table] == w->rg + 1) return 0;
    w->length_rg[e->table] = w->rg + 1;
    w->length[e->table] = NULL;
    if (w->is_full || !nd || nd->enc != BRW_ENC_DICT || nd->u.dict.size > w->left) return 0;
    if (!*room && !(*room = brw_alloc_raw(&w->arena, BRW_MAX_DICT * sizeof **room))) return -1;
    for (uint32_t i = 0; i < nd->u.dict.size; i++) (*room)[i] = e->op == BRW_X_BYTES ? nd->u.dict.sv[i].len : code_points(&nd->u.dict.sv[i]);
    w->length[e->table] = *room;
    return 0;
}

static int lift_calc(x_worker *w, int c);

int brw_x_open(x_worker *w, int c)
{
    const x_calc *k = w->x->col[c].calc;
    if (w->x->col[c].joined) return 0;
    if (!k) return brw_x_chunk(w, c) ? 0 : -1;
    if (k->unary_col >= 0 && !(w->x->q && (w->x->q->flags & BRW_Q_NO_DICT_HIST)) && !w->is_full) {
        if (w->lifted[c].rg_tag == w->rg + 1) return 0;
        if (brw_x_open(w, k->unary_col)) return -1;
        const brw_chunk *src = w->chunk[k->unary_col];
        if (src && src->root && src->root->enc == BRW_ENC_DICT && src->root->u.dict.size <= w->left) return lift_calc(w, c);
        w->lifted[c] = (x_lifted){ .rg_tag = w->rg + 1, .src_col = -1 };
    } else if (k->unary_col >= 0) {
        w->lifted[c] = (x_lifted){ 0 };
    }
    for (int i = 0; i < k->n; i++) {
        const x_step *e = &k->step[i];
        bool length = (e->op == BRW_X_BYTES || e->op == BRW_X_CHARS) && e->col >= 0;
        if ((e->op == BRW_X_COL || length) && brw_x_open(w, e->col)) return -1;
        if ((length && measure(w, e)) || (e->op == BRW_X_IF && !e->joined && choose(w, e->col))) return -1;
    }
    return 0;
}

/* ---- decimals and other numbers as doubles ---- */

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

/* ---- the steps ---- */

/* A value on the stack: a constant, or one for each row. */
typedef struct {
    const void *v;              /* NULL for a constant */
    uint64_t c;                 /* the constant, when it is no string: an int64, or the bits of a double */
    const brw_sv *str;          /* or the string */
    const uint8_t *flag;        /* NULL when no row has a flag */
} operand;

/* Where the operands of a step are, and where its result goes. A result never lies over an operand, so that the loops can be
 * vectorized. */
typedef struct {
    x_worker *w;
    const x_vec *v;
    size_t n;
    uint64_t *room;             /* two vectors */
    uint8_t *flag;
    void *out;                  /* of the last step, or NULL */
} place;

static uint64_t *room_for(const place *p, const operand *a)
{
    return p->out ? p->out : a && a->v == p->room ? p->room + VEC : p->room;
}

#define EACH(EXPR) for (size_t i = 0; i < n; i++) out[i] = EXPR; break
#define OP(SIGN) \
    if (!x) { EACH(a->c SIGN y[i]); } \
    if (!y) { EACH(x[i] SIGN b->c); } \
    EACH(x[i] SIGN y[i])

/* The same as an operand, with constants in the type of the values. */
typedef struct { const double *v; double c; } operand_f64;
typedef struct { const uint64_t *v; uint64_t c; } operand_i64;

static void combine_f64(int op, const operand_f64 *a, const operand_f64 *b, double *restrict out, size_t n)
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

/* The same for exact values. They are unsigned here, so that a value that nothing depends on may overflow. At most one of the
 * two is a constant. */
static void combine_i64(const x_step *e, const operand_i64 *a, const operand_i64 *b, uint64_t *restrict out, size_t n)
{
    const uint64_t *x = a->v, *y = b->v;
    uint64_t up_a = (uint64_t)e->up_a, up_b = (uint64_t)e->up_b;
    if ((x && up_a != 1) || (y && up_b != 1)) {
        uint64_t sign = e->op == BRW_X_ADD ? 1 : ~UINT64_C(0);
        for (size_t i = 0; i < n; i++) out[i] = (x ? x[i] : a->c) * up_a + (y ? y[i] : b->c) * up_b * sign;
        return;
    }
    operand_i64 k = { NULL, x ? b->c * up_b : a->c * up_a };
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
static void combine_checked(const x_step *e, const operand *a, const operand *b, uint64_t *restrict out, uint8_t *flag, size_t n)
{
    const uint64_t *x = a->v, *y = b->v;
    for (size_t i = 0; i < n; i++) {
        int64_t p = (int64_t)(x ? x[i] : a->c), q = (int64_t)(y ? y[i] : b->c), r;
        int over = __builtin_mul_overflow(p, e->up_a, &p);
        over |= __builtin_mul_overflow(q, e->up_b, &q);
        over |= e->op == BRW_X_ADD ? __builtin_add_overflow(p, q, &r) : e->op == BRW_X_SUB ? __builtin_sub_overflow(p, q, &r)
                                                                                           : __builtin_mul_overflow(p, q, &r);
        out[i] = (uint64_t)r;
        flag[i] = flag[i] ? flag[i] : over ? BAD_ROW : 0;
    }
}

/* The flags of either side, in the room of the result: that of the second side will be used again. */
static const uint8_t *join_flags(const place *p, const operand *a, const operand *b)
{
    if (!b->flag) return a->flag;
    if (!a->flag) memcpy(p->flag, b->flag, p->n);
    else for (size_t i = 0; i < p->n; i++) p->flag[i] = a->flag[i] | b->flag[i];
    return p->flag;
}

/* Flags that can be written. */
static uint8_t *own_flags(const place *p, const uint8_t *flag)
{
    if (!flag) memset(p->flag, 0, p->n);
    else if (flag != p->flag) memcpy(p->flag, flag, p->n);
    return p->flag;
}

static operand arithmetic(const place *p, const x_step *e, const operand *a, const operand *b)
{
    operand r = { .flag = join_flags(p, a, b) };
    uint64_t *out = room_for(p, a);
    if (e->form == X_F64) {
        operand_f64 x = { a->v, brw_bits_f64(a->c) }, y = { b->v, brw_bits_f64(b->c) };
        if (!a->v && !b->v) { r.c = brw_f64_bits(combine_constants(e->op, x.c, y.c)); return r; }
        combine_f64(e->op, &x, &y, (double *)out, p->n);
    } else if (e->check) {
        combine_checked(e, a, b, out, own_flags(p, r.flag), p->n);
        r.flag = p->flag;
    } else if (!a->v && !b->v) {
        const uint64_t c = a->c;                    /* as a column of one row */
        combine_i64(e, &(operand_i64){ &c, 0 }, &(operand_i64){ NULL, b->c }, &r.c, 1);
        return r;
    } else {
        combine_i64(e, &(operand_i64){ a->v, a->c }, &(operand_i64){ b->v, b->c }, out, p->n);
    }
    r.v = out;
    return r;
}

/* The high half of the product of 128 bits. */
static inline uint64_t high_half(uint64_t a, uint64_t b) { return (uint64_t)((unsigned __int128)a * b >> 64); }

static void divide(const x_step *e, const uint64_t *restrict v, size_t n, uint64_t *restrict out)
{
    uint64_t low = e->low, magic = e->magic, d = (uint64_t)e->i64, from = (uint64_t)e->min;
    int shift = e->shift;
    int64_t by = e->i64;
    bool rest = e->op == BRW_X_MOD;
    if (magic && !rest) for (size_t i = 0; i < n; i++) out[i] = from + (high_half(v[i] - low, magic) >> shift);
    else if (magic) for (size_t i = 0; i < n; i++) out[i] = v[i] - low - (high_half(v[i] - low, magic) >> shift) * d;
    else if (e->col) for (size_t i = 0; i < n; i++) out[i] = (uint64_t)(rest ? (int64_t)v[i] % by : (int64_t)v[i] / by);
    else for (size_t i = 0; i < n; i++) out[i] = (uint64_t)down((int64_t)v[i], by) * (rest ? ~d + 1 : 1) + (rest ? v[i] : 0);
}

/* The same as month_of and first_day, for years that are less than 40,000 away from 1970. Then 32 bits are enough, and the compiler
 * makes vectors of it. All is moved by 115 times 400 years, so that nothing is negative. */
#define NEAR_DAYS 24            /* bits: the days are in [-2^24, 2^24) */
#define NEAR_MONTHS 19
static void near_months(const uint64_t *restrict v, size_t n, uint64_t *restrict out)
{
    for (size_t i = 0; i < n; i++) {
        uint32_t day = (uint32_t)v[i] + 719468 + 115 * 146097, century = (4 * day + 3) / 146097;
        uint32_t left = 4 * (day - 146097 * century / 4) + 3, year = left / 1461;               /* 1461 days are 4 years */
        uint32_t month = (5 * (left % 1461 / 4) + 2) / 153;                                    /* 0 is March */
        out[i] = (uint64_t)((int64_t)((100 * century + year) * 12 + month + 2) - (115 * 400 + 1970) * 12);
    }
}
static void near_first_days(const uint64_t *restrict v, size_t n, uint64_t *restrict out)
{
    for (size_t i = 0; i < n; i++) {
        uint32_t m = (uint32_t)v[i] + (115 * 400 + 1970) * 12 - 2, year = m / 12, month = m % 12, century = year / 100;
        out[i] = (uint64_t)((int64_t)(year * 365 + year / 4 - century + century / 4 + (153 * month + 2) / 5) - (719468 + 115 * 146097));
    }
}

static bool are_near(const uint64_t *v, size_t n, int bits)
{
    uint64_t far = 0;
    for (size_t i = 0; i < n; i++) far |= (v[i] + (UINT64_C(1) << bits)) >> (bits + 1);
    return !far;
}

/* A step with one integer before it. */
static operand of_integer(const place *p, const x_step *e, const operand *a)
{
    operand r = { .flag = a->flag };
    size_t n = a->v ? p->n : 1;
    const uint64_t *v = a->v ? a->v : &a->c;
    uint64_t *out = a->v ? room_for(p, a) : &r.c;
    if (e->check) {
        uint8_t *flag = own_flags(p, a->flag), bad = e->op == BRW_X_TYPE ? BAD_TYPE : BAD_DATE;
        for (size_t i = 0; i < p->n; i++) {
            int64_t x = (int64_t)(a->v ? v[i] : a->c);
            flag[i] = flag[i] ? flag[i] : x < e->min || x > e->max ? bad : 0;
        }
        r.flag = flag;
    }
    if (e->op == BRW_X_TYPE) { r.v = a->v; r.c = a->c; return r; }
    if (e->op == BRW_X_IDIV || e->op == BRW_X_MOD) {
        divide(e, v, n, out);
    } else if (are_near(v, n, e->op == BRW_X_MONTHS ? NEAR_DAYS : NEAR_MONTHS)) {
        if (e->op == BRW_X_MONTHS) near_months(v, n, out);
        else near_first_days(v, n, out);
    } else {
        for (size_t i = 0; i < n; i++) {
            int64_t x = (int64_t)v[i];
            x = x < e->min ? e->min : x > e->max ? e->max : x;
            out[i] = (uint64_t)(e->op == BRW_X_MONTHS ? month_of(x) : first_day(x));
        }
    }
    if (a->v) r.v = out;
    return r;
}

static operand of_string(const place *p, const x_step *e, const operand *a)
{
    operand r = { .flag = a->flag };
    const brw_sv *s = a->v ? a->v : a->str;
    if (!s) return r;                               /* NULL */
    uint64_t *out = a->v ? p->out ? p->out : p->room : &r.c;
    bool bytes = e->op == BRW_X_BYTES;
    size_t n = a->v ? p->n : 1;
    /* A nested IF may have put the strings into this room. The length of string i goes to the first half of its place or before it. */
    for (size_t i = 0; i < n; i++) {
        brw_sv t = s[i];
        out[i] = bytes ? t.len : a->flag && a->flag[i] ? 0 : code_points(&t);
    }
    if (a->v) r.v = out;
    return r;
}

/* The column of a step. False when all of its values are null in this row group: then r is a constant with flags. */
static bool has_values(const place *p, int c, operand *r)
{
    x_worker *w = p->w;
    if (!w->x->col[c].joined && !w->chunk[c]->root) {
        memset(p->flag, NULL_ROW, p->n);
        r->flag = p->flag;
        return false;
    }
    uint16_t null[VEC];
    size_t holes = w->x->col[c].nullable ? brw_x_nulls(w, c, p->v, null) : 0;
    if (holes == 0) return true;
    memset(p->flag, 0, p->n);
    for (size_t i = 0; i < holes; i++) p->flag[null[i]] = NULL_ROW;
    r->flag = p->flag;
    return true;
}

static int read_values(const place *p, const x_step *e, operand *r)
{
    x_worker *w = p->w;
    if (!has_values(p, e->col, r)) return 0;
    if (e->form == X_STR) { r->v = brw_x_str(w, e->col, p->v); return 0; }
    if (e->form == X_F64) return (r->v = column_doubles(w, e->col, p->v)) ? 0 : -1;
    const uint64_t *u = brw_x_num(w, e->col, p->v);
    r->v = u;
    if (w->x->col[e->col].type->xform != BRW_XF_U64) return 0;
    uint64_t *out = room_for(p, NULL);
    for (size_t i = 0; i < p->n; i++) out[i] = u[i] ^ UINT64_C(1) << 63;
    r->v = out;
    if (!e->check) return 0;
    uint8_t *flag = own_flags(p, r->flag);
    for (size_t i = 0; i < p->n; i++) flag[i] |= (uint8_t)(out[i] >> 63 ? BAD_ROW : 0);
    r->flag = flag;
    return 0;
}

/* The lengths of the strings of a column. */
static void read_lengths(const place *p, const x_step *e, operand *r)
{
    x_worker *w = p->w;
    const uint32_t *length = w->length[e->table];
    if (!has_values(p, e->col, r)) return;
    uint64_t *out = room_for(p, NULL);
    r->v = out;
    if (length) {
        uint32_t code[VEC];
        brw_x_codes(w, e->col, p->v, code);
        for (size_t i = 0; i < p->n; i++) out[i] = length[code[i]];
        return;
    }
    const brw_sv *s = brw_x_str(w, e->col, p->v);
    if (e->op == BRW_X_BYTES) for (size_t i = 0; i < p->n; i++) out[i] = s[i].len;
    else for (size_t i = 0; i < p->n; i++) out[i] = r->flag && r->flag[i] ? 0 : code_points(&s[i]);
}

/* The value that IF chooses for every row, brought to its scale. */
static operand only_one(const place *p, const x_step *e, const operand *a, int64_t up, bool second)
{
    operand r = *a;
    if (a->flag && second) r.flag = own_flags(p, a->flag);
    if (e->form == X_STR) {
        if (!a->v || !second) return r;
        brw_sv *out = p->out ? p->out : (brw_sv *)p->room;
        memcpy(out, a->v, p->n * sizeof *out);
        r.v = out;
        return r;
    }
    if (e->form == X_I64 && e->check) {             /* the other value may be the one that is too large */
        uint8_t *flag = own_flags(p, r.flag);
        for (size_t i = 0; i < p->n; i++) {
            int64_t x = (int64_t)(a->v ? ((const uint64_t *)a->v)[i] : a->c), y;
            int over = __builtin_mul_overflow(x, up, &y);
            flag[i] = flag[i] ? flag[i] : over ? BAD_ROW : 0;
        }
        r.flag = flag;
    }
    if (e->form == X_F64) up = 1;
    if (!a->v) { r.c = a->c * (uint64_t)up; return r; }
    if (up == 1 && !second) return r;
    uint64_t *out = room_for(p, second ? NULL : a);
    const uint64_t *v = a->v;
    for (size_t i = 0; i < p->n; i++) out[i] = v[i] * (uint64_t)up;
    r.v = out;
    return r;
}

/* One of two values for each row, without a branch: the conditions may be true for any rows. */
static void pick(const uint8_t *restrict first, const operand_i64 *a, uint64_t up_a, const operand_i64 *b, uint64_t up_b, uint64_t *restrict out, size_t n)
{
    const uint64_t *x = a->v, *y = b->v;
    uint64_t c = a->c * up_a, d = b->c * up_b;
#define PICK(A, B) for (size_t i = 0; i < n; i++) { uint64_t m = -(uint64_t)first[i], s = A, t = B; out[i] = (s & m) | (t & ~m); }
    if (x && y) PICK(x[i] * up_a, y[i] * up_b)
    else if (x) PICK(x[i] * up_a, d)
    else if (y) PICK(c, y[i] * up_b)
    else PICK(c, d)
#undef PICK
}

static operand choose_values(const place *p, const x_step *e, const operand *a, const operand *b)
{
    const x_vec *v = p->v;
    size_t n = p->n;
    uint8_t other = e->i64 != 0;                    /* then b is for the rows that satisfy the conditions */
    const x_choice *c = e->joined ? NULL : &p->w->choice[e->col];
    if (c && (other ? c->none : c->all)) return only_one(p, e, a, e->up_a, false);
    if (c && (other ? c->all : c->none)) return only_one(p, e, b, e->up_b, true);
    uint8_t first[VEC];
    if (e->joined) {
        int table = p->w->x->joined[e->col].top;
        const uint8_t *holds = p->w->x->dim[table].holds[e->col];
        const uint32_t *row = p->w->dim_row[table];
        for (size_t i = 0; i < n; i++) first[i] = holds[row[i]] ^ other;
    } else if (v->idx) for (size_t i = 0; i < n; i++) first[i] = (c->mask[v->idx[i] / 64] >> (v->idx[i] % 64) & 1) ^ other;
    else for (size_t i = 0; i < n; i++) first[i] = (c->mask[(size_t)v->block * BRW_BLOCK_WORDS + i / 64] >> (i % 64) & 1) ^ other;
    operand r = { 0 };
    if (a->flag || b->flag || (e->form == X_I64 && e->check)) {
        static const uint8_t NO_FLAG[VEC];
        const uint8_t *f = a->flag ? a->flag : NO_FLAG, *g = b->flag ? b->flag : NO_FLAG;
        for (size_t i = 0; i < n; i++) { uint8_t m = (uint8_t)-first[i]; p->flag[i] = (uint8_t)((f[i] & m) | (g[i] & ~m)); }
        r.flag = p->flag;
    }
    if (e->form == X_STR) {
        static const brw_sv EMPTY;
        const brw_sv *x = a->v ? a->v : a->str ? a->str : &EMPTY, *y = b->v ? b->v : b->str ? b->str : &EMPTY;
        size_t dx = a->v ? 1 : 0, dy = b->v ? 1 : 0;
        brw_sv *out = p->out ? p->out : (brw_sv *)p->room;          /* `x` may be here too */
        for (size_t i = 0; i < n; i++) { const brw_sv *s = first[i] ? x + i * dx : y + i * dy; out[i] = *s; }
        r.v = out;
        return r;
    }
    bool exact = e->form == X_I64;
    uint64_t *out = room_for(p, a);
    if (exact && e->check) {
        const uint64_t *x = a->v, *y = b->v;
        for (size_t i = 0; i < n; i++) {
            int64_t t = (int64_t)(first[i] ? x ? x[i] : a->c : y ? y[i] : b->c);
            int over = __builtin_mul_overflow(t, first[i] ? e->up_a : e->up_b, &t);
            p->flag[i] = p->flag[i] ? p->flag[i] : over ? BAD_ROW : 0;
        }
    }
    pick(first, &(operand_i64){ a->v, a->c }, exact ? (uint64_t)e->up_a : 1, &(operand_i64){ b->v, b->c }, exact ? (uint64_t)e->up_b : 1, out, n);
    r.v = out;
    return r;
}

/* An operand of int64 or of doubles, as operand_i64. At most one of the two is a constant. */
#define EACH(EXPR) for (size_t i = 0; i < n; i++) out[i] = EXPR; break
#define BY(SIGN) \
    if (!x) { EACH(a->c SIGN y[i]); } \
    if (!y) { EACH(x[i] SIGN b->c); } \
    EACH(x[i] SIGN y[i])
#define COMPARE(NAME, TYPE) \
    typedef struct { const TYPE *v; TYPE c; } side_##NAME; \
    static void compare_##NAME(int op, const side_##NAME *a, const side_##NAME *b, uint64_t *restrict out, size_t n) \
    { \
        const TYPE *x = a->v, *y = b->v; \
        switch (op) { \
        case BRW_OP_GT: BY(>); \
        case BRW_OP_GE: BY(>=); \
        case BRW_OP_LT: BY(<); \
        case BRW_OP_LE: BY(<=); \
        case BRW_OP_EQ: BY(==); \
        default: BY(!=); \
        } \
    }
COMPARE(i64, int64_t)
COMPARE(f64, double)
#undef COMPARE
#undef BY
#undef EACH

/* Whether a comparison holds for a value that is below (-1), equal to (0) or above (1) the other one. */
static inline uint64_t is_so(int op, int sign)
{
    static const uint8_t SIGNS[] = { [BRW_OP_GT] = 4, [BRW_OP_GE] = 6, [BRW_OP_LT] = 1, [BRW_OP_LE] = 3, [BRW_OP_EQ] = 2, [BRW_OP_NE] = 5 };
    return SIGNS[op] >> (sign + 1) & 1;
}

/* NaN is larger than every other number here, and equal to itself. */
static void compare_ordered(int op, const side_f64 *a, const side_f64 *b, uint64_t *restrict out, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        double x = a->v ? a->v[i] : a->c, y = b->v ? b->v[i] : b->c;
        bool no_x = x != x, no_y = y != y;
        out[i] = is_so(op, ((x > y) | (no_x & !no_y)) - ((x < y) | (no_y & !no_x)));
    }
}

static void compare_strings(const x_step *e, const operand *a, const operand *b, const uint8_t *flag, uint64_t *out, size_t n)
{
    static const brw_sv EMPTY;                      /* of a null */
    const brw_sv *x = a->v ? a->v : a->str ? a->str : &EMPTY, *y = b->v ? b->v : b->str ? b->str : &EMPTY;
    size_t dx = a->v ? 1 : 0, dy = b->v ? 1 : 0;
    bool equal = e->col == BRW_OP_EQ || e->col == BRW_OP_NE;
    for (size_t i = 0; i < n; i++) {
        const brw_sv s = x[i * dx], t = y[i * dy];  /* the result may go where `x` is: see of_string */
        int sign = flag && flag[i] ? 0 : equal ? !brw_sv_eq(&s, &t) : brw_sv_cmp(&s, &t);
        out[i] = is_so(e->col, (sign > 0) - (sign < 0));
    }
}

/* Bring one side of an exact comparison to the scale of the other one. */
static side_i64 to_scale(const operand *a, int64_t up, int64_t *room, size_t n)
{
    side_i64 r = { a->v, (int64_t)(a->c * (uint64_t)up) };
    const uint64_t *v = a->v;
    if (!v || up == 1) return r;
    for (size_t i = 0; i < n; i++) room[i] = (int64_t)(v[i] * (uint64_t)up);
    r.v = room;
    return r;
}

static operand compare(const place *p, const x_step *e, const operand *a, const operand *b)
{
    operand r = { .flag = join_flags(p, a, b) };
    bool constant = !a->v && !b->v;
    size_t n = constant ? 1 : p->n;
    uint64_t *out = constant ? &r.c : e->way != CMP_STR ? room_for(p, a) : p->out ? p->out : p->room;
    switch (e->way) {
    case CMP_I64: {
        int64_t room[VEC];                          /* one side at most has another scale */
        side_i64 x = to_scale(a, e->up_a, room, n), y = to_scale(b, e->up_b, room, n);
        if (constant) x.v = &x.c;
        compare_i64(e->col, &x, &y, out, n);
        break;
    }
    case CMP_F64: {
        side_f64 x = { a->v, brw_bits_f64(a->c) }, y = { b->v, brw_bits_f64(b->c) };
        if (constant) x.v = &x.c;
        (e->i64 ? compare_ordered : compare_f64)(e->col, &x, &y, out, n);
        break;
    }
    case CMP_WIDE: {
        const int64_t *x = a->v, *y = b->v;
        for (size_t i = 0; i < n; i++) {
            int64_t u = x ? x[i] : (int64_t)a->c, v = y ? y[i] : (int64_t)b->c;
            brw_i128 s = (e->large & 1 ? (brw_i128)(uint64_t)u : u) * e->up_a, t = (e->large & 2 ? (brw_i128)(uint64_t)v : v) * e->up_b;
            out[i] = is_so(e->col, (s > t) - (s < t));
        }
        break;
    }
    case CMP_STR: compare_strings(e, a, b, r.flag, out, n); break;
    default: memset(out, 0, n * sizeof *out);       /* all are null */
    }
    if (!constant) r.v = out;
    return r;
}

/* AND and OR. What is wrong with one side does not count where the other one settles it. */
static operand both(const place *p, const x_step *e, const operand *a, const operand *b)
{
    operand r = { 0 };
    bool any = e->op == BRW_X_OR;                   /* a side with this value settles it */
    const uint64_t *x = a->v, *y = b->v;
    uint64_t *out = room_for(p, a);
    r.v = out;
    if (!a->flag && !b->flag) {
        if (any) for (size_t i = 0; i < p->n; i++) out[i] = ((x ? x[i] : a->c) != 0) | ((y ? y[i] : b->c) != 0);
        else for (size_t i = 0; i < p->n; i++) out[i] = ((x ? x[i] : a->c) != 0) & ((y ? y[i] : b->c) != 0);
        return r;
    }
    for (size_t i = 0; i < p->n; i++) {
        uint8_t f = a->flag ? a->flag[i] : 0, g = b->flag ? b->flag[i] : 0;
        bool s = !f && (x ? x[i] : a->c) != 0, t = !g && (y ? y[i] : b->c) != 0;
        if (f & NULL_ROW) f = 0;
        if (g & NULL_ROW) g = 0;
        bool settled = (!f && s == any) || (!g && t == any);
        out[i] = settled == any;
        p->flag[i] = settled ? 0 : f ? f : g;
    }
    r.flag = p->flag;
    return r;
}

/* Integers that a double is made of. */
static void as_doubles(const place *p, operand *a)
{
    if (!a->v) { a->c = brw_f64_bits((double)(int64_t)a->c); return; }
    const int64_t *v = a->v;
    double *out = (double *)(p->out ? p->out : p->room);
    for (size_t i = 0; i < p->n; i++) out[i] = (double)v[i];        /* in place, or from a room next to it */
    a->v = out;
}

/* Put the value of the last step where the x_col is read. */
static void deliver(x_worker *w, int c, const operand *a, size_t n)
{
    uint64_t *num = w->num[c];
    brw_sv *str = w->str[c];
    if (str) {
        static const brw_sv EMPTY;
        const brw_sv *s = a->v;
        if (s == str) return;
        for (size_t i = 0; i < n; i++) str[i] = s ? s[i] : a->str ? *a->str : EMPTY;
    } else if (!a->v) {
        for (size_t i = 0; i < n; i++) num[i] = a->c;
    } else if (a->v != num) {
        memcpy(num, a->v, n * 8);
    }
}

int brw_x_report_flag(const x_calc *k, uint8_t bad)
{
    if (bad & BAD_ROW) return brw_fail("a calculated value needs more than int64 in some row, which is 18 digits; " WAY_OUT);
    if (bad & BAD_DATE) return brw_fail("a calculated value needs the calendar of a year that is more than 3 billion years away, in some row");
    if (!k->what) return brw_fail("a calculated value does not fit into the type of one of its steps in some row");
    return brw_fail("a calculated value does not fit into the type '%s' in some row", k->what);
}

int brw_x_check_flags(const x_calc *k, const uint8_t *flag, size_t n)
{
    uint8_t bad = 0;
    for (size_t i = 0; i < n; i++) bad |= flag[i] & NULL_ROW ? 0 : flag[i];
    return bad ? brw_x_report_flag(k, bad) : 0;
}

static int lifted_room_reserve(brw_arena *a, x_lifted_room *room, size_t want, bool out_str)
{
    if (room->cap >= want) return 0;
    size_t cap = brw_min(brw_max(want, brw_max(room->cap * 2, (size_t)64)), (size_t)BRW_MAX_DICT + 1);
    uint8_t *flag = brw_alloc_raw(a, cap);
    if (!flag) return brw_fail("out of memory for lifted dictionary flags");
    room->flag = flag;
    if (out_str) {
        brw_sv *str = brw_alloc_raw(a, cap * sizeof *str);
        if (!str) return brw_fail("out of memory for lifted dictionary strings");
        room->str = str;
    } else {
        uint64_t *val = brw_alloc_raw(a, cap * sizeof *val);
        if (!val) return brw_fail("out of memory for lifted dictionary values");
        room->val = val;
    }
    room->cap = cap;
    return 0;
}

static void lift_read_col(const place *p, const x_step *e, const brw_col *src_type, const brw_node *nd, size_t off, size_t real_n, bool has_sentinel,
                          operand *r)
{
    if (has_sentinel) {
        memset(p->flag, 0, real_n);
        p->flag[real_n] = NULL_ROW;
        r->flag = p->flag;
    }
    if (e->form == X_STR) {
        if (!has_sentinel) { r->v = nd->u.dict.sv + off; return; }
        brw_sv *out = p->out ? (brw_sv *)p->out : (brw_sv *)p->room;
        if (real_n) memcpy(out, nd->u.dict.sv + off, real_n * sizeof *out);
        out[real_n] = (brw_sv){ 0 };
        r->v = out;
        return;
    }
    if (e->form == X_F64) {
        if (src_type->cls == BRW_CLS_F64) {
            if (!has_sentinel) { r->v = nd->u.dict.val + off; return; }
            uint64_t *out = room_for(p, NULL);
            if (real_n) memcpy(out, nd->u.dict.val + off, real_n * 8);
            out[real_n] = 0;
            r->v = out;
            return;
        }
        double *out = (double *)room_for(p, NULL);
        if (real_n) to_doubles(src_type, nd->u.dict.val + off, real_n, out);
        if (has_sentinel) out[real_n] = 0.0;
        r->v = out;
        return;
    }
    if (src_type->xform != BRW_XF_U64) {
        if (!has_sentinel) { r->v = nd->u.dict.val + off; return; }
        uint64_t *out = room_for(p, NULL);
        if (real_n) memcpy(out, nd->u.dict.val + off, real_n * 8);
        out[real_n] = 0;
        r->v = out;
        return;
    }
    uint64_t *out = room_for(p, NULL);
    for (size_t j = 0; j < real_n; j++) out[j] = nd->u.dict.val[off + j] ^ (UINT64_C(1) << 63);
    if (has_sentinel) out[real_n] = 0;
    r->v = out;
    if (!e->check) return;
    uint8_t *flag = own_flags(p, r->flag);
    for (size_t j = 0; j < real_n; j++) flag[j] |= (uint8_t)(out[j] >> 63 ? BAD_ROW : 0);
    r->flag = flag;
}

static void lift_read_lengths(const place *p, const x_step *e, const brw_node *nd, size_t off, size_t real_n, bool has_sentinel, operand *r)
{
    if (has_sentinel) {
        memset(p->flag, 0, real_n);
        p->flag[real_n] = NULL_ROW;
        r->flag = p->flag;
    }
    uint64_t *out = room_for(p, NULL);
    if (e->op == BRW_X_BYTES) {
        for (size_t j = 0; j < real_n; j++) out[j] = nd->u.dict.sv[off + j].len;
    } else {
        for (size_t j = 0; j < real_n; j++) out[j] = code_points(&nd->u.dict.sv[off + j]);
    }
    if (has_sentinel) out[real_n] = 0;
    r->v = out;
}

static int lift_calc(x_worker *w, int c)
{
    const x_calc *k = w->x->col[c].calc;
    int u = k->unary_col;
    const brw_col *src_type = w->x->col[u].type;
    const brw_node *nd = w->chunk[u]->root;
    uint32_t D = nd->u.dict.size;
    size_t total = (size_t)D + 1;
    bool out_str = w->x->col[c].type->cls == BRW_CLS_STR;
    x_lifted_room *room = &w->lifted_room[c];
    if (lifted_room_reserve(&w->arena, room, total, out_str)) return -1;
    bool any_flag = false, any_err = false;
    for (size_t off = 0; off < total; off += VEC) {
        size_t n = brw_min(VEC, total - off);
        bool has_sentinel = off + n == total;
        size_t real_n = has_sentinel ? n - 1 : n;
        operand stack[BRW_X_MAX_DEPTH];
        int top = 0;
        void *out = out_str ? (void *)(room->str + off) : (void *)(room->val + off);
        for (int i = 0; i < k->n; i++) {
            const x_step *e = &k->step[i];
            bool two = takes_two(e->op), length = (e->op == BRW_X_BYTES || e->op == BRW_X_CHARS) && e->col >= 0;
            if (two) top--;
            else if (e->op <= BRW_X_NULL || e->op == BRW_X_STR || length) top++;
            size_t at = (size_t)top - 1;
            operand *a = &stack[at], r = { 0 };
            place p = { w, NULL, n, w->stack + 2 * at * VEC, w->stack_flag + at * VEC, i == k->n - 1 ? out : NULL };
            switch (e->op) {
            case BRW_X_COL: lift_read_col(&p, e, src_type, nd, off, real_n, has_sentinel, &r); break;
            case BRW_X_CONST: r.c = brw_f64_bits(e->value); break;
            case BRW_X_DEC: r.c = e->form == X_F64 ? brw_f64_bits(e->value) : (uint64_t)e->i64; break;
            case BRW_X_NULL: memset(p.flag, NULL_ROW, n); r.flag = p.flag; break;
            case BRW_X_STR: r.str = &e->str; break;
            case BRW_X_CMP: r = compare(&p, e, a, a + 1); break;
            case BRW_X_AND: case BRW_X_OR: r = both(&p, e, a, a + 1); break;
            case BRW_X_BYTES: case BRW_X_CHARS:
                if (length) lift_read_lengths(&p, e, nd, off, real_n, has_sentinel, &r);
                else r = of_string(&p, e, a);
                break;
            case BRW_X_IDIV: case BRW_X_MOD: case BRW_X_MONTHS: case BRW_X_MONTH_START: case BRW_X_TYPE: r = of_integer(&p, e, a); break;
            default: r = arithmetic(&p, e, a, a + 1); break;
            }
            if (e->to_double) as_doubles(&p, &r);
            *a = r;
        }
        if (out_str) {
            static const brw_sv EMPTY;
            brw_sv *dst = room->str + off;
            const brw_sv *s = stack->v;
            if (s != dst) for (size_t j = 0; j < n; j++) dst[j] = s ? s[j] : stack->str ? *stack->str : EMPTY;
        } else {
            uint64_t *dst = room->val + off;
            if (!stack->v) for (size_t j = 0; j < n; j++) dst[j] = stack->c;
            else if (stack->v != dst) memcpy(dst, stack->v, n * 8);
        }
        if (stack->flag) {
            memcpy(room->flag + off, stack->flag, n);
            for (size_t j = 0; j < n; j++) {
                uint8_t f = stack->flag[j];
                if (!f) continue;
                any_flag = true;
                if (!(f & NULL_ROW)) any_err = true;
            }
        } else {
            memset(room->flag + off, 0, n);
        }
    }
    w->lifted[c] = (x_lifted){
        .rg_tag = w->rg + 1,
        .size = D,
        .src_col = u,
        .has_flag = any_flag,
        .has_err = any_err,
        .val = out_str ? NULL : room->val,
        .str = out_str ? room->str : NULL,
        .flag = any_flag ? room->flag : NULL,
    };
    return 0;
}

static bool block_all_valid(const uint64_t *valid, uint32_t block, size_t n)
{
    if (!valid) return true;
    const uint64_t *words = valid + (size_t)block * BRW_BLOCK_WORDS;
    size_t nw = brw_words(n);
    for (size_t i = 0; i < nw; i++) {
        uint64_t full = i + 1 == nw ? bm_tail_mask(n) : ~UINT64_C(0);
        if ((words[i] & full) != full) return false;
    }
    return true;
}

static int ready_lifted(x_worker *w, int c, const x_calc *k, const x_lifted *lf, const x_vec *v)
{
    int u = lf->src_col;
    uint32_t D = lf->size;
    size_t n = v->n;
    const brw_chunk *sc = w->chunk[u];
    if (!w->str[c] && !lf->has_flag && !v->sparse && !v->idx && !w->is_full && sc->root->kid[0]->enc == BRW_ENC_BITPACK && block_all_valid(sc->valid, v->block, n)) {
        const bp_col *bp = &sc->root->kid[0]->u.bp;
        if (bp->modes[v->block] == BP_MODE_FOR && bp->patch_ends[v->block + 1] == bp->patch_ends[v->block] && bp->widths[v->block] >= 1 && bp->widths[v->block] <= 4) {
            uint64_t base = (uint64_t)bp->bases[v->block];
            if (base < D) {
                uint64_t lut[16] = { 0 };
                size_t avail = brw_min(16, (size_t)D - (size_t)base);
                memcpy(lut, lf->val + base, avail * sizeof *lut);
                lut4_bp256_eval_u64(bp->payload + bp->offsets[v->block], bp->widths[v->block], bp256_groups(n), lut, w->num[c], n);
                w->flag[c] = NULL;
                w->seen[c] = w->now;
                return 0;
            }
        }
    }
    uint32_t code[VEC];
    brw_x_codes(w, u, v, code);
    if (sc->valid) {
        uint16_t null[VEC];
        size_t holes = brw_x_nulls(w, u, v, null);
        for (size_t i = 0; i < holes; i++) code[null[i]] = D;
    }
    if (w->str[c]) {
        brw_sv *out = w->str[c];
        for (size_t i = 0; i < n; i++) out[i] = lf->str[code[i]];
    } else {
        uint64_t *out = w->num[c];
        for (size_t i = 0; i < n; i++) out[i] = lf->val[code[i]];
    }
    if (!lf->has_flag) {
        w->flag[c] = NULL;
    } else {
        uint8_t *dst = w->flag_room[c];
        const uint8_t *fl = lf->flag;
        if (lf->has_err) {
            uint8_t bad = 0;
            for (size_t i = 0; i < n; i++) {
                uint8_t f = fl[code[i]];
                dst[i] = f;
                bad |= f & NULL_ROW ? 0 : f;
            }
            if (bad) return brw_x_report_flag(k, bad);
        } else {
            for (size_t i = 0; i < n; i++) dst[i] = fl[code[i]];
        }
        w->flag[c] = dst;
    }
    w->seen[c] = w->now;
    return 0;
}

int brw_x_ready(x_worker *w, int c, const x_vec *v)
{
    const x_calc *k = w->x->col[c].calc;
    if (!k || w->seen[c] == w->now) return 0;
    if (w->lifted[c].rg_tag == w->rg + 1 && w->lifted[c].size > 0) return ready_lifted(w, c, k, &w->lifted[c], v);
    operand stack[BRW_X_MAX_DEPTH];
    int top = 0;
    void *out = w->str[c] ? (void *)w->str[c] : w->num[c];
    for (int i = 0; i < k->n; i++) {
        const x_step *e = &k->step[i];
        bool two = takes_two(e->op), length = (e->op == BRW_X_BYTES || e->op == BRW_X_CHARS) && e->col >= 0;
        if (two) top--;
        else if (e->op <= BRW_X_NULL || e->op == BRW_X_STR || length) top++;
        size_t at = (size_t)top - 1;
        operand *a = &stack[at], r = { 0 };
        place p = { w, v, v->n, w->stack + 2 * at * VEC, w->stack_flag + at * VEC, i == k->n - 1 ? out : NULL };
        switch (e->op) {
        case BRW_X_COL: if (read_values(&p, e, &r)) return -1; break;
        case BRW_X_CONST: r.c = brw_f64_bits(e->value); break;
        case BRW_X_DEC: r.c = e->form == X_F64 ? brw_f64_bits(e->value) : (uint64_t)e->i64; break;
        case BRW_X_NULL: memset(p.flag, NULL_ROW, p.n); r.flag = p.flag; break;
        case BRW_X_STR: r.str = &e->str; break;
        case BRW_X_IF: r = choose_values(&p, e, a, a + 1); break;
        case BRW_X_CMP: r = compare(&p, e, a, a + 1); break;
        case BRW_X_AND: case BRW_X_OR: r = both(&p, e, a, a + 1); break;
        case BRW_X_BYTES: case BRW_X_CHARS:
            if (length) read_lengths(&p, e, &r);
            else r = of_string(&p, e, a);
            break;
        case BRW_X_IDIV: case BRW_X_MOD: case BRW_X_MONTHS: case BRW_X_MONTH_START: case BRW_X_TYPE: r = of_integer(&p, e, a); break;
        default: r = arithmetic(&p, e, a, a + 1); break;
        }
        if (e->to_double) as_doubles(&p, &r);
        *a = r;
    }
    if (stack->flag && brw_x_check_flags(k, stack->flag, v->n)) return -1;
    deliver(w, c, stack, v->n);
    w->flag[c] = NULL;
    if (stack->flag) w->flag[c] = memcpy(w->flag_room[c], stack->flag, v->n);
    w->seen[c] = w->now;
    return 0;
}
