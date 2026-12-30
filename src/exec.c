/* Queries: check what was asked, run the row groups, then sort and write the result. */
#include "exec.h"

#include <stdio.h>

void brw_x_fail(x_query *x)
{
    pthread_mutex_lock(&x->lock);
    if (!atomic_load(&x->failed)) snprintf(x->error, sizeof x->error, "%s", brw_last_error());
    atomic_store(&x->failed, 1);
    pthread_mutex_unlock(&x->lock);
}

/* ---- columns ---- */

static int check_column(const brw_file *f, int32_t col, const char *what)
{
    if (col < 0 || (uint32_t)col >= brw_num_cols(f)) return brw_fail("%s column %d; the file has %u columns", what, col, brw_num_cols(f));
    if (brw_file_col(f, (uint32_t)col)->format[0] == 0) return brw_fail("column %d: the footer describes the column wrongly", col);
    return 0;
}

/* The index of a column of the fact table in x->col, or -1. */
static int use_column(x_query *x, int32_t col, const char *what)
{
    if (check_column(x->f, col, what)) return -1;
    for (int c = 0; c < x->ncols; c++) if (x->col[c].col == (uint32_t)col) return c;
    x_col *c = &x->col[x->ncols];
    c->col = (uint32_t)col;
    c->type = brw_file_col(x->f, (uint32_t)col);
    for (uint32_t i = 0; i < x->nrgs; i++) c->nullable |= brw_file_zone(x->f, x->rgs[i], c->col)->nulls > 0;
    return x->ncols++;
}

static bool is_number(const brw_col *c) { return c->is_dec || (c->format[1] == 0 && strchr("cCsSiIlLfgbn", c->format[0])); }
static bool is_float(const brw_col *c) { return c->cls == BRW_CLS_F64 || c->xform == BRW_XF_F32; }

bool brw_x_int_range(const x_query *x, uint32_t col, int64_t *min, int64_t *max)
{
    bool any = false;
    for (uint32_t i = 0; i < x->nrgs; i++) {
        const brw_zone *z = brw_file_zone(x->f, x->rgs[i], col);
        if (!(z->flags & BRW_ZONE_VALID)) continue;
        int64_t mn = (int64_t)z->min, mx = (int64_t)z->max;
        *min = any && *min < mn ? *min : mn;
        *max = any && *max > mx ? *max : mx;
        any = true;
    }
    return any;
}

/* ---- checking the query ---- */

static int check_shape(const brw_query *q)
{
    if (!q->file) return brw_fail("a query without a file");
    if (q->npreds < 0 || q->nkeys < 0 || q->naggs < 0 || q->ndim_preds < 0) return brw_fail("a query with a negative count");
    if ((q->npreds && !q->preds) || (q->nkeys && !q->keys) || (q->naggs && !q->aggs) || (q->ndim_preds && !q->dim_preds))
        return brw_fail("a query with a count, but without the array for it");
    if (q->nkeys + q->naggs == 0) return brw_fail("a query without output: it has no keys and no aggregates");
    if (q->order_by < -1 || q->order_by >= q->nkeys + q->naggs)
        return brw_fail("order_by is %d, and there are %d output columns", q->order_by, q->nkeys + q->naggs);
    if (q->limit < -1) return brw_fail("the limit is %lld", (long long)q->limit);
    if (q->flags & ~(uint32_t)(BRW_Q_NO_ZONEMAP | BRW_Q_NO_PUSHDOWN | BRW_Q_NO_LATE | BRW_Q_NO_DICT_GROUP))
        return brw_fail("unknown flags %#x", q->flags);
    if (!q->dim && q->ndim_preds) return brw_fail("predicates on a second table, but there is no join");
    for (int i = 0; i < q->nkeys; i++) {
        if (q->keys[i].dim && !q->dim) return brw_fail("key %d is in a second table, but there is no join", i);
        if (check_column(q->keys[i].dim ? q->dim : q->file, q->keys[i].col, "a key on")) return -1;
    }
    if (q->dim && (check_column(q->file, q->fact_col, "a join on") || check_column(q->dim, q->dim_col, "a join on"))) return -1;
    return 0;
}

/* The row groups that may have rows for the result. */
static int choose_rgs(x_query *x)
{
    uint32_t n = brw_num_rgs(x->f);
    brw_fwork work;
    x->rgs = brw_alloc_raw(&x->arena, n * sizeof *x->rgs);
    if (!x->rgs || brw_filter_work(&x->filter, &work, &x->arena)) return -1;
    for (uint32_t rg = 0; rg < n; rg++) {
        if (!(x->q->flags & BRW_Q_NO_ZONEMAP) && brw_filter_zone(&x->filter, &work, rg) == 0) continue;
        x->rgs[x->nrgs++] = rg;
        x->rows += brw_rg_rows(x->f, rg);
    }
    return 0;
}

static int add_preds(x_query *x)
{
    const brw_query *q = x->q;
    if (brw_filter_compile(&x->filter, x->f, q->preds, q->npreds, &x->arena) || choose_rgs(x)) return -1;
    x->test_col = brw_alloc(&x->arena, (size_t)x->filter.ntests * sizeof *x->test_col);
    if (!x->test_col) return -1;
    for (int i = 0; i < x->filter.ntests; i++) if ((x->test_col[i] = use_column(x, x->filter.test[i].col, "a predicate on")) < 0) return -1;
    return 0;
}

static void read_as_key(x_query *x, int c)
{
    if (x->q->flags & BRW_Q_NO_DICT_GROUP) x->col[c].values = true;
    else x->col[c].codes = true;
}

/* ---- aggregates ---- */

/* A decimal column makes an expression exact, and anything that is a float makes it float64. */
static bool is_exact(const x_query *x, const x_input *in)
{
    bool decimals = false;
    for (int i = 0; i < in->nexpr; i++) {
        const x_step *e = &in->expr[i];
        if (e->op == BRW_X_DIV || e->op == BRW_X_CONST) return false;
        if (e->op != BRW_X_COL) continue;
        if (is_float(x->col[e->col].type)) return false;
        decimals |= x->col[e->col].type->is_dec;
    }
    return decimals;
}

/* The smallest and the largest value that a part of an expression can have, without its point. */
typedef struct {
    brw_i128 min, max;
    int scale;
} range;

static void widen_range(range *r, brw_i128 v) { r->min = v < r->min ? v : r->min; r->max = v > r->max ? v : r->max; }

/* Note when the range leaves int64, and go on with what is left of it. */
static void clamp_range(x_input *in, range *r)
{
    if (r->min >= INT64_MIN && r->max <= INT64_MAX) return;
    in->checked = true;
    r->min = r->min < INT64_MIN ? INT64_MIN : r->min > INT64_MAX ? INT64_MAX : r->min;
    r->max = r->max > INT64_MAX ? INT64_MAX : r->max < INT64_MIN ? INT64_MIN : r->max;
}

#define WAY_OUT "a float constant in it makes it float64"

/* Multiply by 10^digits. */
static int raise_range(x_input *in, range *r, int digits, int64_t *factor)
{
    *factor = 1;
    if (digits > 18) return brw_fail("an expression adds numbers with %d and %d digits behind the point, which are too far apart; " WAY_OUT, r->scale, r->scale + digits);
    for (int i = 0; i < digits; i++) *factor *= 10;
    r->min *= *factor;
    r->max *= *factor;
    r->scale += digits;
    clamp_range(in, r);
    return 0;
}

/* Find the scale of each step of an exact expression, and whether every value on the way fits into int64. */
static int plan_exact(const x_query *x, x_input *in)
{
    range s[BRW_X_MAX_DEPTH];
    int top = 0;
    in->form = X_I64;
    in->is_dec = true;
    for (int i = 0; i < in->nexpr; i++) {
        x_step *e = &in->expr[i];
        if (e->op == BRW_X_DEC) { s[top++] = (range){ e->i64, e->i64, e->col }; continue; }
        if (e->op == BRW_X_COL) {
            const brw_col *type = x->col[e->col].type;
            brw_i128 bias = type->xform == BRW_XF_U64 ? (brw_i128)1 << 63 : 0;
            int64_t mn = 0, mx = 0;
            brw_x_int_range(x, x->col[e->col].col, &mn, &mx);
            s[top] = (range){ mn + bias, mx + bias, type->scale };
            clamp_range(in, &s[top++]);
            continue;
        }
        range *a = &s[top - 2], *b = &s[top - 1], r;
        if (e->op == BRW_X_MUL) {
            r = (range){ a->min * b->min, a->min * b->min, a->scale + b->scale };
            widen_range(&r, a->min * b->max);
            widen_range(&r, a->max * b->min);
            widen_range(&r, a->max * b->max);
            if (r.scale > BRW_MAX_SCALE) return brw_fail("an expression has %d digits behind the point, and there can be %d; " WAY_OUT, r.scale, BRW_MAX_SCALE);
        } else {
            int scale = a->scale > b->scale ? a->scale : b->scale;
            if (raise_range(in, a, scale - a->scale, &e->up_a) || raise_range(in, b, scale - b->scale, &e->up_b)) return -1;
            r = e->op == BRW_X_ADD ? (range){ a->min + b->min, a->max + b->max, a->scale } : (range){ a->min - b->max, a->max - b->min, a->scale };
        }
        clamp_range(in, &r);
        *a = r;
        top--;
    }
    in->min = (int64_t)s[0].min;
    in->max = (int64_t)s[0].max;
    in->scale = (uint8_t)s[0].scale;
    return 0;
}

/* Check an expression, and copy it with its columns as indexes in x->col. */
static int add_expression(x_query *x, const brw_agg *a, x_input *in)
{
    int depth = 0;
    in->expr = brw_alloc_raw(&x->arena, (size_t)a->nexpr * sizeof *in->expr);
    if (!in->expr) return -1;
    in->nexpr = a->nexpr;
    in->form = X_F64;
    for (int i = 0; i < a->nexpr; i++) {
        const brw_expr *given = &a->expr[i];
        x_step *e = &in->expr[i];
        *e = (x_step){ .op = given->op, .up_a = 1, .up_b = 1 };
        if (e->op < BRW_X_COL || e->op > BRW_X_DEC) return brw_fail("an expression with the unknown operation %d", e->op);
        bool joins = e->op >= BRW_X_ADD && e->op <= BRW_X_DIV;
        if (joins && depth < 2) return brw_fail("an expression with too few operands at step %d", i);
        depth += joins ? -1 : 1;
        if (depth > BRW_X_MAX_DEPTH) return brw_fail("an expression that keeps more than %d values at once", BRW_X_MAX_DEPTH);
        x->depth = (int)brw_max((size_t)x->depth, (size_t)depth);
        if (e->op == BRW_X_CONST) e->value = given->value;
        if (e->op == BRW_X_DEC) {
            if (given->col < 0 || given->col > BRW_MAX_SCALE) return brw_fail("a constant with %d digits behind the point; there can be 0 to %d", given->col, BRW_MAX_SCALE);
            e->col = given->col;
            e->i64 = given->i64;
            brw_x_decimals(&(uint64_t){ (uint64_t)e->i64 }, 1, e->col, &e->value);
        }
        if (e->op != BRW_X_COL) continue;
        if ((e->col = use_column(x, given->col, "an expression on")) < 0) return -1;
        const x_col *c = &x->col[e->col];
        in->nullable |= c->nullable;
        if (!is_number(c->type)) return brw_fail("column '%s' of type '%s' is not a number, as an expression needs", c->type->name, c->type->format);
    }
    if (depth != 1) return brw_fail("an expression that leaves %d values and not one", depth);
    return is_exact(x, in) ? plan_exact(x, in) : 0;
}

static bool same_input(const x_input *a, const x_input *b)
{
    if (a->col != b->col || a->nexpr != b->nexpr) return false;
    for (int i = 0; i < a->nexpr; i++) {
        const x_step *p = &a->expr[i], *q = &b->expr[i];
        if (p->op != q->op || p->col != q->col || p->i64 != q->i64 || brw_f64_bits(p->value) != brw_f64_bits(q->value)) return false;
    }
    return true;
}

/* The index of what the aggregate reads in x->input, or -1. */
static int add_input(x_query *x, int i)
{
    static const char *const NAME[] = { "COUNT(*)", "COUNT", "SUM", "MIN", "MAX", "AVG" };
    const brw_agg *a = &x->q->aggs[i];
    x_input in = { .col = -1 };
    if (a->expr) {
        if (a->nexpr <= 0) return brw_fail("aggregate %d: an expression without steps", i);
        if (add_expression(x, a, &in)) return -1;
    } else {
        if ((in.col = use_column(x, a->col, "an aggregate on")) < 0) return -1;
        const x_col *c = &x->col[in.col];
        in.nullable = c->nullable;
        in.form = c->type->cls == BRW_CLS_STR ? X_STR : is_float(c->type) ? X_F64 : X_I64;
        in.is_dec = c->type->is_dec;
        in.scale = c->type->scale;
        if (in.form == X_I64) brw_x_int_range(x, c->col, &in.min, &in.max);
        if ((a->kind == BRW_AGG_SUM || a->kind == BRW_AGG_AVG) && !is_number(c->type))
            return brw_fail("%s of column '%s' of type '%s', which is not a number", NAME[a->kind], c->type->name, c->type->format);
    }
    for (int k = 0; k < x->ninputs; k++) if (same_input(&x->input[k], &in)) return k;
    x->input[x->ninputs] = in;
    return x->ninputs++;
}

/* Whether no sum of the input's values can leave int64, however the rows are divided. */
static bool sum_fits(const x_query *x, const x_input *in)
{
    unsigned __int128 most = in->min < 0 ? -(unsigned __int128)in->min : 0;
    if (in->max > 0 && (unsigned __int128)in->max > most) most = (unsigned __int128)in->max;
    unsigned __int128 rows = (unsigned __int128)x->rows * (x->join_col >= 0 ? brw_max(x->dim.most, 1) : 1);
    return most == 0 || rows <= INT64_MAX / most;
}

/* The slot of input `in` that the operation needs; the slots of an input follow one another. */
static int add_slot(x_query *x, int input, int op)
{
    static const uint8_t SIZE[] = { [S_SUM128] = 16, [S_MINS] = 16, [S_MAXS] = 16 };
    x_input *in = &x->input[input];
    for (int s = in->slot; s < in->slot + in->slots; s++) if (x->slot[s].op == op) return s;
    x->slot[x->nslots] = (x_slot){ (uint8_t)op, (size_t)op < sizeof SIZE && SIZE[op] ? 16 : 8, input };
    in->slots++;
    x->ordered |= op == S_SUMF;
    return x->nslots++;
}

static int value_op(const x_query *x, const x_input *in, int kind)
{
    if (kind == BRW_AGG_MIN) return in->form == X_STR ? S_MINS : S_MIN;
    if (kind == BRW_AGG_MAX) return in->form == X_STR ? S_MAXS : S_MAX;
    bool biased = in->col >= 0 && x->col[in->col].type->xform == BRW_XF_U64;
    return in->form == X_F64 ? S_SUMF : sum_fits(x, in) && !biased ? S_SUM64 : S_SUM128;
}

/* The slots of one aggregate. An aggregate of a column without nulls needs no count of its own:
 * a group has a row. Without keys there may be none. */
static void add_slots(x_query *x, int i, int input)
{
    x_agg *a = &x->agg[i];
    const x_input *in = &x->input[input];
    int rows = in->nullable ? -2 : 0;               /* -2: a slot of its own */
    if (a->kind == BRW_AGG_COUNT) { a->value = rows ? add_slot(x, input, S_COUNT) : 0; return; }
    a->biased = in->col >= 0 && x->col[in->col].type->xform == BRW_XF_U64 && in->form == X_I64;
    a->value = add_slot(x, input, value_op(x, in, a->kind));
    a->count = rows ? add_slot(x, input, S_COUNT) : x->count_rows ? 0 : -1;
}

static bool needs_rows(const x_query *x, int i, const x_input *in)
{
    int kind = x->agg[i].kind;
    if (x->nkeys == 0 || kind == BRW_AGG_COUNT_STAR) return true;
    if (in->nullable) return false;
    bool u64 = in->col >= 0 && x->col[in->col].type->xform == BRW_XF_U64;
    return kind == BRW_AGG_COUNT || kind == BRW_AGG_AVG || (kind == BRW_AGG_SUM && u64);
}

/* decimal(38, scale), or NULL */
static const brw_col *decimal_type(x_query *x, int scale)
{
    struct { brw_col type; char format[8]; } *t = brw_alloc(&x->arena, sizeof *t);
    if (!t) return NULL;
    snprintf(t->format, sizeof t->format, "d:38,%d", scale);
    return brw_col_parse(t->format, &t->type) ? NULL : &t->type;
}

/* The type of an aggregate of values. `own` are int64 and float64. */
static const brw_col *agg_type(x_query *x, const x_input *in, int kind, const brw_col *own)
{
    if (kind == BRW_AGG_AVG) return &own[1];
    if (kind != BRW_AGG_SUM && in->col >= 0) return x->col[in->col].type;
    return in->is_dec ? decimal_type(x, in->scale) : &own[in->form == X_F64];
}

/* Which of the columns whose different values are counted the aggregate reads, or -1. */
static int add_distinct(x_query *x, int i)
{
    const brw_agg *a = &x->q->aggs[i];
    if (a->expr) return brw_fail("aggregate %d: the different values of a column can be counted, but not those of an expression", i);
    int c = use_column(x, a->col, "an aggregate on");
    if (c < 0) return -1;
    x_key *key = &x->key[x->nkeys];
    for (int d = 0; d < x->ndistinct; d++) if (key[d].col == c) return d;
    const x_col *col = &x->col[c];
    key[x->ndistinct] = (x_key){ .col = c, .type = col->type, .nullable = col->nullable, .str = col->type->cls == BRW_CLS_STR ? 0 : -1, .bits = 64 };
    read_as_key(x, c);
    return x->ndistinct++;
}

static int add_aggs(x_query *x)
{
    static const char *const TYPE[] = { "l", "g" };
    const brw_query *q = x->q;
    size_t n = (size_t)q->naggs;
    brw_col *own = brw_alloc(&x->arena, 2 * sizeof *own);
    int *input = brw_alloc(&x->arena, n * sizeof *input);
    x->input = brw_alloc(&x->arena, n * sizeof *x->input);
    x->agg = brw_alloc(&x->arena, n * sizeof *x->agg);
    x->slot = brw_alloc(&x->arena, (1 + 2 * n) * sizeof *x->slot);
    if (!own || !input || !x->input || !x->agg || !x->slot || brw_col_parse(TYPE[0], &own[0]) || brw_col_parse(TYPE[1], &own[1])) return -1;
    x->naggs = q->naggs;
    x->count_rows = q->nkeys == 0;
    for (int i = 0; i < q->naggs; i++) {
        int kind = x->agg[i].kind = q->aggs[i].kind;
        if (kind < BRW_AGG_COUNT_STAR || kind > BRW_AGG_COUNT_DISTINCT) return brw_fail("aggregate %d: unknown kind %d", i, kind);
        if (kind == BRW_AGG_COUNT_DISTINCT) {
            if ((input[i] = add_distinct(x, i)) < 0) return -1;
            x->agg[i].type = &own[0];
            continue;
        }
        if (kind != BRW_AGG_COUNT_STAR && (input[i] = add_input(x, i)) < 0) return -1;
        x->count_rows |= needs_rows(x, i, &x->input[input[i]]);
        const x_input *in = &x->input[input[i]];
        x->agg[i].count = -1;
        x->agg[i].type = kind == BRW_AGG_COUNT || kind == BRW_AGG_COUNT_STAR ? &own[0] : agg_type(x, in, kind, own);
        x->agg[i].wide = kind == BRW_AGG_SUM && in->is_dec;
        if (!x->agg[i].type) return -1;
    }
    if (x->count_rows) x->slot[x->nslots++] = (x_slot){ S_ROWS, 8, -1 };
    for (int k = 0; k < x->ninputs; k++) {
        x_input *in = &x->input[k];
        in->slot = x->nslots;
        for (int i = 0; i < q->naggs; i++)
            if (x->agg[i].kind != BRW_AGG_COUNT_STAR && x->agg[i].kind != BRW_AGG_COUNT_DISTINCT && input[i] == k) add_slots(x, i, k);
        bool read = in->slots > 0;
        if (in->col >= 0) x->col[in->col].values |= read;
        for (int i = 0; i < in->nexpr; i++) if (in->expr[i].op == BRW_X_COL) x->col[in->expr[i].col].values |= read;
    }
    for (int d = 0; d < x->ndistinct; d++) x->slot[x->nslots + d] = (x_slot){ S_DISTINCT, 8, -1 };
    for (int i = 0; i < q->naggs; i++) if (x->agg[i].kind == BRW_AGG_COUNT_DISTINCT) x->agg[i].value = x->nslots + input[i];
    return 0;
}

/* ---- keys ---- */

/* The smallest and the largest value of a key column of the dimension table. */
static bool dim_range(const x_query *x, int k, int64_t *min, int64_t *max)
{
    bool any = false;
    for (uint32_t i = 0; i < x->dim.n; i++) {
        if (x->dim.null[k] && x->dim.null[k][i]) continue;
        int64_t v = (int64_t)x->dim.num[k][i];
        *min = any && *min < v ? *min : v;
        *max = any && *max > v ? *max : v;
        any = true;
    }
    return any;
}

/* Find room for a field of `bits` in the tokens, of which `used` tells how full they are. */
static void place_field(x_query *x, uint8_t *used, unsigned bits, int *tok, uint8_t *shift)
{
    int t = 0;
    while (t < x->ntok && used[t] + bits > 64) t++;
    if (t == x->ntok) x->ntok++;
    *tok = t;
    *shift = bits ? used[t] : 0;
    used[t] = (uint8_t)(used[t] + bits);
}

static int add_keys(x_query *x)
{
    const brw_query *q = x->q;
    uint8_t *used = brw_alloc(&x->arena, 2 * (size_t)x->nkeys);
    if (!used) return -1;
    for (int k = 0; k < x->nkeys; k++) {
        x_key *key = &x->key[k];
        key->dim = q->keys[k].dim != 0;
        key->str = -1;
        key->col = key->dim ? -1 : use_column(x, q->keys[k].col, "a key on");
        key->type = brw_file_col(key->dim ? q->dim : q->file, (uint32_t)q->keys[k].col);
        key->nullable = key->dim ? x->dim.null[k] != NULL : x->col[key->col].nullable;
        if (!key->dim) read_as_key(x, key->col);
        if (key->type->cls == BRW_CLS_STR) { key->str = x->nstr++; continue; }
        int64_t mn = 0, mx = 0;
        if (is_float(key->type)) key->bits = key->type->cls == BRW_CLS_F64 ? 64 : 32;
        else if (key->dim ? dim_range(x, k, &mn, &mx) : brw_x_int_range(x, x->col[key->col].col, &mn, &mx)) {
            uint64_t span = (uint64_t)mx - (uint64_t)mn;
            key->base = mn;
            key->bits = (uint8_t)(span ? 64 - __builtin_clzll(span) : 0);
        }
        place_field(x, used, key->bits, &key->tok, &key->shift);
        if (key->nullable) place_field(x, used, 1, &key->null_tok, &key->null_shift);
    }
    x->tok_bits = x->nkeys ? used[0] : 0;
    x->direct = x->ntok == 1 && x->nstr == 0 && x->tok_bits <= 16 && !(q->flags & BRW_Q_NO_DICT_GROUP);
    return 0;
}

static int compile(x_query *x)
{
    const brw_query *q = x->q;
    size_t most = (size_t)q->npreds + (size_t)q->nkeys + (size_t)q->naggs + 1;
    x->nkeys = q->nkeys;
    x->join_col = -1;
    for (int i = 0; i < q->naggs; i++) if (q->aggs[i].expr && q->aggs[i].nexpr > 0) most += (size_t)q->aggs[i].nexpr;
    x->col = brw_alloc(&x->arena, most * sizeof *x->col);
    x->key = brw_alloc(&x->arena, ((size_t)q->nkeys + (size_t)q->naggs) * sizeof *x->key);
    if (!x->col || !x->key || add_preds(x)) return -1;
    if (q->dim) {
        if ((x->join_col = use_column(x, q->fact_col, "a join on")) < 0 || brw_x_dim_load(x)) return -1;
        x->col[x->join_col].codes = true;
    }
    return add_aggs(x) || add_keys(x) ? -1 : 0;
}

/* ---- values of the result ---- */

/* A sum of integers. False when it does not fit into int64. */
static bool int_sum(const x_query *x, const x_agg *a, const x_part *p, size_t g, brw_i128 *sum)
{
    const void *state = p->state[a->value];
    *sum = x->slot[a->value].op == S_SUM64 ? ((const int64_t *)state)[g] : ((const brw_i128 *)state)[g];
    if (a->biased) *sum += (brw_i128)((const uint64_t *)p->state[a->count])[g] << 63;
    return *sum >= INT64_MIN && *sum <= INT64_MAX;
}

static bool key_cell(const x_query *x, const x_key *k, const x_part *p, size_t g, uint64_t *v, brw_sv *s)
{
    if (k->str >= 0) {
        *s = p->str[g * (size_t)x->nstr + (size_t)k->str];
        return !brw_x_is_null(s);
    }
    const uint64_t *tok = p->tok + g * (size_t)x->ntok;
    uint64_t field = tok[k->tok] >> k->shift;
    *v = (k->bits < 64 ? field & ((UINT64_C(1) << k->bits) - 1) : field) + (uint64_t)k->base;
    return !(k->nullable && (tok[k->null_tok] >> k->null_shift & 1));
}

static uint64_t float_to_node(const brw_col *type, double v)
{
    float f = (float)v;
    uint32_t bits;
    if (type->xform != BRW_XF_F32) return brw_f64_bits(v);
    memcpy(&bits, &f, 4);
    return bits;
}

static bool is_count(int op) { return op == S_ROWS || op == S_COUNT || op == S_DISTINCT; }

static bool agg_cell(const x_query *x, const x_agg *a, const x_part *p, size_t g, uint64_t v[2], brw_sv *s)
{
    const void *state = p->state[a->value];
    int op = x->slot[a->value].op;
    brw_i128 sum;
    if (op == S_MINS || op == S_MAXS) { *s = ((const brw_sv *)state)[g]; return !brw_x_is_null(s); }
    if (is_count(op)) { *v = ((const uint64_t *)state)[g]; return true; }
    uint64_t count = a->count >= 0 ? ((const uint64_t *)p->state[a->count])[g] : 1;
    if (count == 0) return false;
    if (op == S_SUMF) {
        double d = ((const double *)state)[g];
        *v = brw_f64_bits(a->kind == BRW_AGG_AVG ? d / (double)count : d);
    } else if (op == S_SUM64 || op == S_SUM128) {
        int_sum(x, a, p, g, &sum);
        const x_input *in = &x->input[x->slot[a->value].input];
        if (a->kind == BRW_AGG_AVG) { *v = brw_f64_bits((double)sum / ((double)count * brw_pow10[in->scale])); return true; }
        *v = (uint64_t)sum;
        if (a->wide) v[1] = (uint64_t)(sum >> 64);
    } else {
        *v = ((const uint64_t *)state)[g];
        if (is_float(a->type)) *v = float_to_node(a->type, brw_bits_f64(brw_x_unorder(*v)));
    }
    return true;
}

/* Whether the values of output column `o` have 128 bits. */
static bool is_wide(const x_query *x, int o) { return o >= x->nkeys && x->agg[o - x->nkeys].wide; }

/* The value of output column `o` for group g: a number as nodes hold it, or a view. v[1] is the high half of a
 * number of 128 bits, and is not set for others. False: null. */
static bool cell(const x_query *x, int o, const x_part *p, size_t g, uint64_t v[2], brw_sv *s)
{
    return o < x->nkeys ? key_cell(x, &x->key[o], p, g, v, s) : agg_cell(x, &x->agg[o - x->nkeys], p, g, v, s);
}

static const brw_col *output_type(const x_query *x, int o) { return o < x->nkeys ? x->key[o].type : x->agg[o - x->nkeys].type; }

static int check_sums(const x_query *x, const x_part *p)
{
    for (int i = 0; i < x->naggs; i++) {
        const x_agg *a = &x->agg[i];
        brw_i128 sum;
        if (a->kind != BRW_AGG_SUM || a->wide || x->slot[a->value].op != S_SUM128) continue;
        for (size_t g = 0; g < p->n; g++)
            if (!int_sum(x, a, p, g, &sum))
                return brw_fail("the sum of column '%s' does not fit into int64", x->col[x->input[x->slot[a->value].input].col].type->name);
    }
    return 0;
}

/* ---- the order of the result ---- */

/* A group, with what mostly decides its place: numbers that sort like `order_by` and like the
 * first key, each with nulls last. */
typedef struct {
    uint64_t key[2];
    uint32_t task, g;
    uint8_t null[2];
} ref;

/* The groups that a task of the merge found worth keeping. */
typedef struct {
    x_part p;
    ref *ref;
    brw_arena arena;
} found;

typedef struct {
    x_query *x;
    bool sorted;
    bool rounded;               /* the keys of `order_by` are only 64 bits of a longer value */
    size_t ntasks, n;
    found *task;
    ref *order;                 /* the rows of the result */
    uint64_t **num, **valid;    /* its columns. Numbers of 128 bits take two places each */
    brw_sv **str;
} result;

static brw_i128 to_i128(const uint64_t v[2]) { return (brw_i128)((unsigned __int128)v[1] << 64 | v[0]); }

/* A number of 128 bits as an int64 that sorts like it. All that are too large become the largest, or the smallest. */
static uint64_t clamp_i128(const uint64_t v[2])
{
    brw_i128 w = to_i128(v);
    return (uint64_t)(w > INT64_MAX ? INT64_MAX : w < INT64_MIN ? INT64_MIN : (int64_t)w);
}

/* A number that sorts like the value. For strings, it is equal when their first 8 bytes are. */
static uint64_t sort_key(const brw_col *type, uint64_t v, const brw_sv *s)
{
    if (type->cls == BRW_CLS_STR) {
        uint64_t head = 0;
        memcpy(&head, brw_sv_data(s), brw_min(s->len, 8));
        return __builtin_bswap64(head);
    }
    if (type->xform == BRW_XF_F32) v = brw_f64_bits(brw_bits_f32(v));
    if (is_float(type)) v = brw_x_order(v == UINT64_C(1) << 63 ? 0 : v);     /* -0 equals 0 */
    return v ^ UINT64_C(1) << 63;
}

/* By output column o, with nulls last. */
static int compare_cells(const result *r, int o, const ref *a, const ref *b)
{
    const x_query *x = r->x;
    const brw_col *type = output_type(x, o);
    uint64_t v[2] = { 0 }, u[2] = { 0 };
    brw_sv s, t;
    bool has = cell(x, o, &r->task[a->task].p, a->g, v, &s), had = cell(x, o, &r->task[b->task].p, b->g, u, &t);
    if (!has || !had) return had - has;
    if (type->cls == BRW_CLS_STR) return brw_sv_cmp(&s, &t);
    if (is_wide(x, o)) return (to_i128(v) > to_i128(u)) - (to_i128(v) < to_i128(u));
    uint64_t p = sort_key(type, v[0], NULL), q = sort_key(type, u[0], NULL);
    return (p > q) - (p < q);
}

/* Whether a comes before b. Groups that are equal in `order_by` go by their keys, so that the
 * result does not depend on the threads. */
static bool before(const result *r, const ref *a, const ref *b)
{
    const x_query *x = r->x;
    int o = x->q->order_by, c;
    if (a->null[0] != b->null[0]) return b->null[0];
    if (a->key[0] != b->key[0]) return a->key[0] < b->key[0];
    if (r->rounded && !a->null[0] && (c = compare_cells(r, o, a, b)) != 0)
        return x->q->descending ? c > 0 : c < 0;
    if (a->null[1] != b->null[1]) return b->null[1];
    if (a->key[1] != b->key[1]) return a->key[1] < b->key[1];
    for (int k = 0; k < x->nkeys; k++) if (k != o && (c = compare_cells(r, k, a, b)) != 0) return c < 0;
    return false;
}

/* Set key[i] and null[i] of the groups from .. from + n by output column o. */
static void set_order(const result *r, size_t task, int i, int o, size_t from, size_t n, uint64_t flip, ref *e)
{
    const x_query *x = r->x;
    const x_part *p = &r->task[task].p;
    const brw_col *type = output_type(x, o);
    uint64_t v[2] = { 0 };
    brw_sv s;
    int slot = o < x->nkeys ? -1 : x->agg[o - x->nkeys].value;
    if (slot >= 0 && is_count(x->slot[slot].op)) {
        const uint64_t *count = (const uint64_t *)p->state[slot] + from;
        for (size_t g = 0; g < n; g++) { e[g].key[i] = count[g] ^ flip; e[g].null[i] = 0; }
        return;
    }
    bool wide = is_wide(x, o);
    for (size_t g = 0; g < n; g++) {
        e[g].null[i] = !cell(x, o, p, from + g, v, &s);
        e[g].key[i] = e[g].null[i] ? 0 : sort_key(type, wide ? clamp_i128(v) : v[0], &s) ^ flip;
    }
}

/* With only the first of the two numbers. */
static void make_refs(const result *r, size_t task, size_t from, size_t n, ref *e)
{
    const brw_query *q = r->x->q;
    for (size_t g = 0; g < n; g++) e[g] = (ref){ .task = (uint32_t)task, .g = (uint32_t)(from + g) };
    if (q->order_by >= 0) set_order(r, task, 0, q->order_by, from, n, q->descending ? ~UINT64_C(0) : 0, e);
}

static void add_second(const result *r, size_t task, ref *e, size_t n)
{
    if (r->x->nkeys > 0 && r->x->q->order_by != 0) set_order(r, task, 1, 0, e->g, n, 0, e);
}

/* Move v[i] down to its place in a heap whose first element is the last in order, or the first. */
static void sift(const result *r, ref *v, size_t n, size_t i, bool last_on_top)
{
#define ABOVE(a, b) (last_on_top ? before(r, &v[b], &v[a]) : before(r, &v[a], &v[b]))
    for (size_t c; (c = 2 * i + 1) < n; i = c) {
        if (c + 1 < n && ABOVE(c + 1, c)) c++;
        if (!ABOVE(c, i)) return;
        ref t = v[i];
        v[i] = v[c];
        v[c] = t;
    }
#undef ABOVE
}

/* The first `want` of the n groups of a task, in any order. */
static void select_first(const result *r, size_t task, size_t n, size_t want, ref *out)
{
    ref some[256];
    if (want == 0) return;
    make_refs(r, task, 0, want, out);
    if (r->sorted) add_second(r, task, out, want);
    if (want == n) return;
    for (size_t i = want / 2; i-- > 0;) sift(r, out, want, i, true);
    for (size_t from = want, m; from < n; from += m) {
        m = brw_min(256, n - from);
        make_refs(r, task, from, m, some);
        for (size_t g = 0; g < m; g++) {
            ref *e = &some[g];
            if (e->null[0] > out->null[0] || (e->null[0] == out->null[0] && e->key[0] > out->key[0])) continue;
            add_second(r, task, e, 1);              /* of few, as it may read a string */
            if (!before(r, e, out)) continue;
            out[0] = *e;
            sift(r, out, want, 0, true);
        }
    }
}

static void merge_sort(const result *r, ref *v, ref *tmp, size_t n)
{
    if (n < 2) return;
    size_t h = n / 2, i = 0, j = h;
    merge_sort(r, v, tmp, h);
    merge_sort(r, v + h, tmp, n - h);
    if (!before(r, &v[h], &v[h - 1])) return;
    memcpy(tmp, v, h * sizeof *v);
    for (size_t k = 0; i < h; k++) v[k] = j < n && before(r, &v[j], &tmp[i]) ? v[j++] : tmp[i++];
}

/* Copy the groups that f->ref lists out of p, whose memory is used again. */
static int copy_groups(const x_query *x, const x_part *p, size_t n, found *f)
{
    size_t ntok = (size_t)x->ntok, nstr = (size_t)x->nstr;
    int nslots = x->nslots + x->ndistinct;
    x_part c = { .n = (uint32_t)n };
    c.tok = brw_alloc_raw(&f->arena, n * ntok * 8);
    c.str = brw_alloc_raw(&f->arena, n * nstr * sizeof *c.str);
    c.state = brw_alloc_raw(&f->arena, (size_t)nslots * sizeof *c.state);
    if (!c.tok || !c.str || !c.state) return -1;
    for (size_t i = 0; i < n; i++) {
        if (ntok) memcpy(c.tok + i * ntok, p->tok + f->ref[i].g * ntok, ntok * 8);
        if (nstr) memcpy(c.str + i * nstr, p->str + f->ref[i].g * nstr, nstr * sizeof *c.str);
    }
    for (int s = 0; s < nslots; s++) {
        size_t size = x->slot[s].size;
        if (!(c.state[s] = brw_alloc_raw(&f->arena, n * size))) return -1;
        for (size_t i = 0; i < n; i++) memcpy((uint8_t *)c.state[s] + i * size, (const uint8_t *)p->state[s] + f->ref[i].g * size, size);
    }
    for (size_t i = 0; i < n; i++) f->ref[i].g = (uint32_t)i;
    f->p = c;
    return 0;
}

/* Keep what may be in the result of the groups that a task merged. */
static int keep_groups(x_query *x, size_t task, const x_part *p, void *ctx)
{
    result *r = ctx;
    found *f = &r->task[task];
    int64_t limit = x->q->limit;
    size_t want = limit >= 0 && limit < p->n ? (size_t)limit : p->n;
    if (check_sums(x, p)) return -1;
    if (want == 0) return 0;
    ref *tmp = NULL;
    if (!(f->ref = brw_alloc_raw(&f->arena, want * sizeof *f->ref))) return -1;
    if (r->sorted && !(tmp = brw_alloc_raw(&f->arena, want * sizeof *tmp))) return -1;
    f->p = *p;
    select_first(r, task, p->n, want, f->ref);
    if (r->sorted) merge_sort(r, f->ref, tmp, want);
    return copy_groups(x, p, want, f);
}

static int begin_result(x_query *x, size_t ntasks, void *ctx)
{
    result *r = ctx;
    r->ntasks = ntasks;
    r->sorted = x->q->order_by >= 0 || x->q->limit >= 0;
    r->task = brw_alloc(&x->arena, ntasks * sizeof *r->task);
    return r->task ? 0 : -1;
}

/* Without `order_by` and `limit`, a result with so many groups or fewer goes by its keys. */
#define SORTED_GROUPS 16384

/* Sort the groups of a task, all of which were kept, by their keys. */
static void sort_task(void *ctx, size_t task, int worker)
{
    const result *r = ctx;
    found *f = &r->task[task];
    size_t n = f->p.n;
    ref *tmp = brw_alloc_raw(&f->arena, n * sizeof *tmp);
    if (!tmp) { brw_x_fail(r->x); return; }
    if (n) add_second(r, task, f->ref, n);
    merge_sort(r, f->ref, tmp, n);
}

/* Put the groups of all tasks in order. */
static int order_groups(result *r)
{
    x_query *x = r->x;
    int64_t limit = x->q->limit;
    size_t total = 0, m = 0, *at = brw_alloc(&x->arena, r->ntasks * sizeof *at);
    ref *head = brw_alloc_raw(&x->arena, r->ntasks * sizeof *head);
    for (size_t t = 0; t < r->ntasks; t++) total += r->task[t].p.n;
    r->n = limit >= 0 && (size_t)limit < total ? (size_t)limit : total;
    r->order = brw_alloc_raw(&x->arena, r->n * sizeof *r->order);
    if (!at || !head || !r->order) return -1;
    if (!r->sorted && total <= SORTED_GROUPS) {         /* only now it is known how many there are */
        brw_parallel(x->nthreads, r->ntasks, sort_task, r);
        if (atomic_load(&x->failed)) return -1;
        r->sorted = true;
    }
    if (!r->sorted) {
        for (size_t t = 0; t < r->ntasks; t++) {
            if (r->task[t].p.n) memcpy(r->order + m, r->task[t].ref, r->task[t].p.n * sizeof *r->order);
            m += r->task[t].p.n;
        }
        return 0;
    }
    for (size_t t = 0; t < r->ntasks; t++) if (r->task[t].p.n) head[m++] = r->task[t].ref[0];
    for (size_t i = m / 2; i-- > 0;) sift(r, head, m, i, false);
    for (size_t i = 0; i < r->n; i++) {
        r->order[i] = head[0];
        uint32_t t = head[0].task;
        if (++at[t] < r->task[t].p.n) head[0] = r->task[t].ref[at[t]];
        else head[0] = head[--m];
        sift(r, head, m, 0, false);
    }
    return 0;
}

/* ---- writing the result ---- */

#define PIECE 16384             /* rows of one column that a thread writes at a time; whole words of `valid` */

static void fill_piece(void *ctx, size_t task, int worker)
{
    result *r = ctx;
    size_t pieces = r->n / PIECE + 1, o = task / pieces, from = task % pieces * PIECE;
    uint64_t *valid = r->valid[o], v[2] = { 0 };
    bool wide = is_wide(r->x, (int)o);
    brw_sv s;
    for (size_t i = from; i < brw_min(r->n, from + PIECE); i++) {
        const ref *e = &r->order[i];
        bool has = cell(r->x, (int)o, &r->task[e->task].p, e->g, v, &s);
        if (r->str[o]) r->str[o][i] = has ? s : (brw_sv){ 0 };
        else if (!wide) r->num[o][i] = has ? v[0] : 0;
        else for (int k = 0; k < 2; k++) r->num[o][2 * i + (size_t)k] = has ? v[k] : 0;
        valid[i / 64] |= (uint64_t)has << (i % 64);
    }
}

static int fill_columns(result *r, size_t ncols)
{
    x_query *x = r->x;
    r->num = brw_alloc(&x->arena, ncols * sizeof *r->num);
    r->str = brw_alloc(&x->arena, ncols * sizeof *r->str);
    r->valid = brw_alloc(&x->arena, ncols * sizeof *r->valid);
    if (!r->num || !r->str || !r->valid) return -1;
    for (size_t o = 0; o < ncols; o++) {
        bool str = output_type(x, (int)o)->cls == BRW_CLS_STR;
        void *room = brw_alloc_raw(&x->arena, brw_max(r->n, 1) * (str || is_wide(x, (int)o) ? 16 : 8));
        r->valid[o] = brw_alloc(&x->arena, (brw_words(r->n) + 1) * 8);
        if (!room || !r->valid[o]) return -1;
        if (str) r->str[o] = room; else r->num[o] = room;
    }
    brw_parallel(r->n > 4096 ? x->nthreads : 1, ncols * (r->n / PIECE + 1), fill_piece, r);
    return 0;
}

static int write_schema(const x_query *x, struct ArrowSchema *out)
{
    size_t n = (size_t)(x->nkeys + x->naggs);
    brw_arena a = { 0 };
    const brw_col **type = brw_alloc(&a, n * sizeof *type);
    char (*name)[16] = brw_alloc(&a, n * sizeof *name);
    const char **names = brw_alloc(&a, n * sizeof *names);
    int bad = -1;
    if (type && name && names) {
        for (int i = 0; i < (int)n; i++) {
            type[i] = output_type(x, i);
            snprintf(name[i], sizeof *name, "%c%d", i < x->nkeys ? 'k' : 'a', i < x->nkeys ? i : i - x->nkeys);
            names[i] = name[i];
        }
        bad = brw_out_schema(type, names, (int)n, NULL, out);
    }
    brw_arena_free(&a);
    return bad;
}

static int write_result(result *r, struct ArrowArray *out, struct ArrowSchema *schema)
{
    x_query *x = r->x;
    size_t ncols = (size_t)(x->nkeys + x->naggs);
    struct ArrowArray *kids = brw_alloc(&x->arena, ncols * sizeof *kids);
    if (!kids || order_groups(r) || fill_columns(r, ncols)) return -1;
    brw_own *own = brw_own_new();
    if (!own) return -1;
    int bad = 0;
    for (size_t o = 0; !bad && o < ncols; o++) {
        const brw_col *type = output_type(x, (int)o);
        bad = r->str[o] ? brw_out_str(own, type, r->str[o], r->valid[o], r->n, BRW_STR_UTF8, x->nthreads, &kids[o])
            : is_wide(x, (int)o) ? brw_out_i128(own, r->num[o], r->valid[o], r->n, &kids[o])
                                 : brw_out_num(own, type, r->num[o], r->valid[o], r->n, &kids[o]);
    }
    if (bad || brw_out_struct(own, kids, (int)ncols, r->n, out)) { brw_own_free(own); return -1; }
    if (write_schema(x, schema) == 0) return 0;
    out->release(out);
    return -1;
}

static int alloc_totals(x_query *x)
{
    x->ntotals = x->ordered ? x->nrgs : (size_t)x->nworkers;
    x->total = brw_alloc(&x->arena, (size_t)x->nslots * sizeof *x->total);
    if (!x->total) return -1;
    for (int s = 0; s < x->nslots; s++)
        if (!(x->total[s] = brw_alloc_raw(&x->arena, x->ntotals * x->slot[s].size))) return -1;
    brw_x_state_init(x, x->total, 0, x->ntotals);
    return 0;
}

/* Without keys: add up the totals, one after the other. */
static int merge_scalars(x_query *x, result *r)
{
    x_part p = { .n = 1, .state = brw_alloc(&x->arena, (size_t)(x->nslots + x->ndistinct) * sizeof(void *)) };
    uint32_t *first = brw_alloc(&x->arena, x->ntotals * sizeof *first);
    if (!p.state || !first || begin_result(x, 1, r)) return -1;
    for (int s = 0; s < x->nslots; s++) if (!(p.state[s] = brw_alloc_raw(&x->arena, x->slot[s].size))) return -1;
    brw_x_state_init(x, p.state, 0, 1);
    brw_x_state_merge(x, p.state, first, x->total, 0, x->ntotals);
    if (x->ndistinct && brw_x_distinct_count(x, 1, (uint64_t **)(p.state + x->nslots))) return -1;
    return keep_groups(x, 0, &p, r);
}

/* ---- running it ---- */

static void free_worker(x_worker *w)
{
    brw_x_group_free(w);
    brw_x_distinct_free(w);
    brw_heap_free(&w->heap);
    brw_heap_free(&w->keep);
    brw_heap_free(&w->best);
    brw_arena_free(&w->arena);
    free(w);
}

static x_worker *new_worker(x_query *x, int number)
{
    x_worker *w = calloc(1, sizeof *w);
    if (!w) { brw_fail("out of memory"); return NULL; }
    w->x = x;
    w->number = number;
    if (brw_x_scan_init(w) == 0 && brw_x_agg_init(w) == 0 && brw_x_group_init(w) == 0 && brw_x_distinct_init(w) == 0) return w;
    free_worker(w);
    return NULL;
}

/* The worker with this number, ready for pieces of the row group that `w` has. NULL on error. */
static x_worker *helper(const x_worker *w, int number, int (*begin)(x_worker *))
{
    x_query *x = w->x;
    x_worker *h = x->worker[number];
    if (h && h->task == w->task) return h;          /* w itself, or it has helped here before */
    if (!h && !(h = x->worker[number] = new_worker(x, number))) return NULL;
    h->task = w->task;
    h->rg = w->rg;
    h->rows = w->rows;
    h->blocks = w->blocks;
    h->all = w->all;
    h->sparse = w->sparse;
    h->list = w->list;
    if (!w->all) memcpy(h->mask, w->mask, (size_t)w->blocks * BRW_BLOCK / 8);
    memcpy(h->chunk, w->chunk, (size_t)x->ncols * sizeof *h->chunk);
    memcpy(h->done, w->done, (size_t)x->nslots * sizeof *h->done);
    memcpy(h->need, w->need, (size_t)x->ninputs * sizeof *h->need);
    return begin(h) ? NULL : h;
}

typedef struct {
    const x_worker *w;
    int (*begin)(x_worker *), (*walk)(x_worker *);
    size_t end, step;           /* as w->end */
} walk_job;

static void walk_piece(void *ctx, size_t piece, int worker)
{
    const walk_job *j = ctx;
    x_query *x = j->w->x;
    if (atomic_load_explicit(&x->failed, memory_order_relaxed)) return;
    x_worker *w = helper(j->w, worker, j->begin);
    if (!w) { brw_x_fail(x); return; }
    w->at = piece * j->step;
    w->end = brw_min(w->at + j->step, j->end);
    if (j->walk(w)) brw_x_fail(x);
}

int brw_x_walk(x_worker *w, int (*begin)(x_worker *), int (*walk)(x_worker *))
{
    brw_x_start(w);
    /* Sums of floats would depend on the pieces, and columns that are decoded as a whole are not copied. */
    if (w->x->ordered || w->is_full) return walk(w);
    /* A row that is read alone takes longer than one of a whole block. */
    walk_job j = { w, begin, walk, w->end, w->sparse ? brw_piece * VEC / 8 : brw_piece };
    /* Each thread has groups of its own, and most keys may be in every piece. */
    brw_share_late((j.end + j.step - 1) / j.step, w->x->nkeys + w->x->ndistinct > 0, walk_piece, &j);
    return atomic_load(&w->x->failed) ? -1 : 0;
}

static int by_bytes(const void *a, const void *b)
{
    const x_turn *x = a, *y = b;
    return x->bytes != y->bytes ? (x->bytes < y->bytes) - (x->bytes > y->bytes) : (x->task > y->task) - (x->task < y->task);
}

/* The largest row groups first: one that starts last would keep all other threads waiting. */
static int order_tasks(x_query *x)
{
    if (x->nworkers == 1 || x->nrgs <= (uint32_t)x->nworkers) return 0;
    x->turn = brw_alloc(&x->arena, x->nrgs * sizeof *x->turn);
    if (!x->turn) return -1;
    for (uint32_t t = 0; t < x->nrgs; t++) {
        x->turn[t].task = t;
        for (int c = 0; c < x->ncols; c++) x->turn[t].bytes += brw_chunk_bytes(x->f, x->rgs[t], x->col[c].col);
    }
    qsort(x->turn, x->nrgs, sizeof *x->turn, by_bytes);
    return 0;
}

static void run_task(void *ctx, size_t task, int worker)
{
    x_query *x = ctx;
    if (x->turn) task = x->turn[task].task;
    if (atomic_load_explicit(&x->failed, memory_order_relaxed)) return;
    x_worker *w = x->worker[worker];
    if (!w && !(w = x->worker[worker] = new_worker(x, worker))) { brw_x_fail(x); return; }
    w->task = task;
    w->rg = x->rgs[task];
    if (brw_x_filter(w) || (w->left > 0 && (x->nkeys ? brw_x_group(w) : brw_x_scalar(w))) || brw_x_check(w)) brw_x_fail(x);
    brw_x_done(w);
}

static int run(x_query *x, struct ArrowArray *out, struct ArrowSchema *schema)
{
    int o = x->q->order_by;
    result r = { .x = x, .rounded = o >= 0 && (output_type(x, o)->cls == BRW_CLS_STR || is_wide(x, o)) };
    x->nthreads = x->q->nthreads;
    x->nworkers = brw_workers(x->nthreads);
    x->worker = brw_alloc(&x->arena, (size_t)x->nworkers * sizeof *x->worker);
    if (!x->worker || (!x->nkeys && alloc_totals(x)) || order_tasks(x)) return -1;
    brw_parallel(x->nthreads, x->nrgs, run_task, x);
    int bad = atomic_load(&x->failed) ? -1 : 0;
    if (!bad) bad = x->nkeys ? brw_x_merge(x, begin_result, keep_groups, &r) : merge_scalars(x, &r);
    if (!bad) bad = write_result(&r, out, schema);
    if (atomic_load(&x->failed)) brw_fail("%s", x->error);
    for (size_t t = 0; r.task && t < r.ntasks; t++) brw_arena_free(&r.task[t].arena);
    return bad;
}

static void fill_stats(const x_query *x, brw_query_stats *stats)
{
    *stats = (brw_query_stats){ .rows_scanned = x->rows, .rgs_total = brw_num_rgs(x->f), .bytes_touched = x->dim_bytes };
    stats->rgs_pruned = stats->rgs_total - x->nrgs;
    for (int i = 0; i < x->nworkers; i++) {
        if (!x->worker[i]) continue;
        stats->rows_passed += x->worker[i]->passed;
        stats->bytes_touched += x->worker[i]->bytes;
    }
}

int brw_query_run(const brw_query *q, struct ArrowArray *out, struct ArrowSchema *out_schema, brw_query_stats *stats)
{
    out->release = NULL;
    out_schema->release = NULL;
    if (check_shape(q)) return -1;
    x_query *x = calloc(1, sizeof *x);
    if (!x) return brw_fail("out of memory");
    x->q = q;
    x->f = q->file;
    pthread_mutex_init(&x->lock, NULL);
    int bad = compile(x) || run(x, out, out_schema) ? -1 : 0;
    if (!bad && stats) fill_stats(x, stats);
    for (int i = 0; x->worker && i < x->nworkers; i++) if (x->worker[i]) free_worker(x->worker[i]);
    pthread_mutex_destroy(&x->lock);
    brw_x_dim_free(x);
    brw_arena_free(&x->arena);
    free(x);
    return bad;
}
