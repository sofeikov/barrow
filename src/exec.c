/* Queries: check what was asked, run the row groups, then sort and write the result. */
#include "exec.h"

#include <stdio.h>

void brw_x_fail(x_query *x)
{
    pthread_mutex_lock(&x->lock);
    if (!atomic_load(&x->failed)) brw_copy_text(x->error, sizeof x->error, brw_last_error());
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

/* The place of a column of a joined table in x->joined, or -1. */
static int find_joined(const x_query *x, int32_t table, int32_t col)
{
    for (int j = 0; j < x->njoined; j++) if (x->joined[j].table == table - 1 && x->joined[j].col == (uint32_t)col) return j;
    return -1;
}

int brw_x_use_column(x_query *x, int32_t table, int32_t col, const char *what)
{
    int j = table ? find_joined(x, table, col) : -1;            /* add_joined has checked them all */
    if (!table && check_column(x->f, col, what)) return -1;
    for (int c = 0; c < x->ncols; c++) if (!x->col[c].calc && x->col[c].joined == j + 1 && x->col[c].col == (uint32_t)col) return c;
    if (x->ncols == x->most_cols) return brw_fail("a query that reads more columns than were counted");
    x_col *c = &x->col[x->ncols];
    c->col = (uint32_t)col;
    c->joined = j + 1;
    if (table) {
        c->type = x->joined[j].type;
        c->nullable = x->dim[x->joined[j].top].null[j] != NULL;
        return x->ncols++;
    }
    c->type = brw_file_col(x->f, (uint32_t)col);
    for (uint32_t i = 0; i < x->nrgs; i++) c->nullable |= brw_file_zone(x->f, x->rgs[i], c->col)->nulls > 0;
    return x->ncols++;
}

bool brw_x_int_range(const x_query *x, int c, int64_t *min, int64_t *max)
{
    bool any = false;
    const x_calc *calc = x->col[c].calc;
    if (calc) { *min = calc->min; *max = calc->max; return true; }
    if (x->col[c].joined) {
        const x_joined *j = &x->joined[x->col[c].joined - 1];
        *min = j->min;
        *max = j->max;
        return j->any;
    }
    for (uint32_t i = 0; i < x->nrgs; i++) {
        const brw_zone *z = brw_file_zone(x->f, x->rgs[i], x->col[c].col);
        if (!(z->flags & BRW_ZONE_VALID)) continue;
        int64_t mn = (int64_t)z->min, mx = (int64_t)z->max;
        *min = any && *min < mn ? *min : mn;
        *max = any && *max > mx ? *max : mx;
        any = true;
    }
    return any;
}

const brw_col *brw_x_type(x_query *x, const char *format)
{
    brw_col *t = brw_alloc(&x->arena, sizeof *t);
    size_t n = strlen(format) + 1;
    char *copy = brw_alloc_raw(&x->arena, n);           /* the one of the caller may go before the query does */
    return t && copy && brw_col_parse(memcpy(copy, format, n), t) == 0 ? t : NULL;
}

const brw_col *brw_x_decimal(x_query *x, int scale)
{
    char *format = brw_alloc(&x->arena, 8);
    if (!format) return NULL;
    snprintf(format, 8, "d:38,%d", scale);
    return brw_x_type(x, format);
}

/* ---- checking the query ---- */

static int check_shape(const brw_query *q)
{
    if (!q->file) return brw_fail("a query without a file");
    if (q->npreds < 0 || q->nkeys < 0 || q->naggs < 0 || q->njoins < 0 || q->norder < 0 || q->nwhere < 0) return brw_fail("a query with a negative count");
    if ((q->npreds && !q->preds) || (q->nkeys && !q->keys) || (q->naggs && !q->aggs) || (q->njoins && !q->joins) || (q->norder && !q->order) || (q->nwhere && !q->where))
        return brw_fail("a query with a count, but without the array for it");
    if (q->nkeys + q->naggs == 0) return brw_fail("a query without output: it has no keys and no aggregates");
    for (int i = 0; i < q->norder; i++) {
        if (q->order[i].col < 0 || q->order[i].col >= q->nkeys + q->naggs)
            return brw_fail("an order by column %d of the result, which has %d", q->order[i].col, q->nkeys + q->naggs);
        if (q->order[i].flags & ~(BRW_ORDER_DESC | BRW_ORDER_NULLS_FIRST)) return brw_fail("unknown flags %d in the order", q->order[i].flags);
    }
    if (q->limit < -1) return brw_fail("the limit is %lld", (long long)q->limit);
    if (q->flags & ~(uint32_t)(BRW_Q_NO_ZONEMAP | BRW_Q_NO_PUSHDOWN | BRW_Q_NO_LATE | BRW_Q_NO_DICT_GROUP | BRW_Q_NO_BITPLANE))
        return brw_fail("unknown flags %#x", q->flags);
    for (int i = 0; i < q->njoins; i++) {
        const brw_join *j = &q->joins[i];
        if (!j->file) return brw_fail("join %d: there is no file", i);
        if (j->kind < BRW_JOIN_INNER || j->kind > BRW_JOIN_NOT_IN) return brw_fail("join %d: unknown kind %d", i, j->kind);
        if (j->table < 0 || j->table > i) return brw_fail("join %d is joined to table %d, which must be 0 or one of the joins before it, counted from 1", i, j->table);
        if (j->npreds < 0 || (j->npreds && !j->preds)) return brw_fail("join %d: a wrong number of conditions", i);
        if (j->nmore < 0 || (j->nmore && !j->more)) return brw_fail("join %d: a wrong number of pairs of columns", i);
        for (int k = -1; k < j->nmore; k++) {
            int32_t col = k < 0 ? j->col : j->more[2 * k], key = k < 0 ? j->key : j->more[2 * k + 1];
            if (check_column(j->table ? q->joins[j->table - 1].file : q->file, col, "a join on") || check_column(j->file, key, "a join on")) return -1;
        }
    }
    return 0;
}

/* ---- columns of joined tables ---- */

static int check_table(const x_query *x, int32_t table, const char *what)
{
    const brw_query *q = x->q;
    if (table < 0 || table > q->njoins) return brw_fail("%s a column of table %d; the query has %d joins", what, table, q->njoins);
    for (int32_t t = table; t; t = q->joins[t - 1].table)
        if (q->joins[t - 1].kind >= BRW_JOIN_SEMI) return brw_fail("%s a column of table %d, whose join only tells which rows stay", what, table);
    return 0;
}

static int add_joined(x_query *x, int32_t table, int32_t col, const char *what)
{
    const brw_query *q = x->q;
    if (table == 0) return 0;
    if (check_table(x, table, what) || check_column(q->joins[table - 1].file, col, what)) return -1;
    if (find_joined(x, table, col) >= 0) return 0;
    x->joined[x->njoined++] = (x_joined){ .table = table - 1, .col = (uint32_t)col, .type = brw_file_col(q->joins[table - 1].file, (uint32_t)col) };
    return 0;
}

int brw_x_find_conditions(const x_query *x, int32_t table, const brw_pred *in, int n)
{
    for (int j = 0; j < x->njoined; j++)
        if (x->joined[j].table == table - 1 && x->joined[j].col == NONE && brw_x_same_conditions(x->q->joins[table - 1].file, in, n, x->joined[j].in, x->joined[j].nin)) return j;
    return -1;
}

static int add_conditions_on(x_query *x, int32_t table, const brw_pred *in, int n)
{
    if (table == 0 || n < 0 || (n > 0 && !in)) return 0;        /* brw_x_calc says what is wrong */
    if (check_table(x, table, "conditions on")) return -1;
    x_joined *c = &x->joined[x->njoined];
    *c = (x_joined){ .table = table - 1, .col = NONE, .type = brw_x_type(x, "b"), .in = in, .nin = n };
    if (!c->type || brw_filter_compile(&c->cond, x->q->joins[table - 1].file, in, n, &x->arena)) return -1;
    if (brw_filter_nulls(&c->cond) < 0) return brw_fail("conditions on table %d: an IF in a comparison is not possible on a joined table", table);
    x->njoined += brw_x_find_conditions(x, table, in, n) < 0;
    return 0;
}

static int add_joined_of(x_query *x, const brw_expr *e, int n)
{
    for (int i = 0; e && i < n; i++) {
        if (e[i].op == BRW_X_COL && add_joined(x, e[i].table, e[i].col, "an expression on")) return -1;
        if (e[i].op == BRW_X_IF && add_conditions_on(x, e[i].table, e[i].preds, e[i].npreds)) return -1;
    }
    return 0;
}

/* The part of an expression that ends at step `last` begins there. Its steps were not checked yet: -1 when they are wrong. */
static int first_step(const brw_expr *e, int last)
{
    int open = 1, i = last + 1;             /* values that are still to come */
    while (open > 0 && --i >= 0) {
        int op = e[i].op;
        bool two = (op >= BRW_X_ADD && op <= BRW_X_DIV) || op == BRW_X_IF || op >= BRW_X_CMP, none = op <= BRW_X_CONST || op == BRW_X_DEC || op == BRW_X_NULL || op == BRW_X_STR;
        open += two ? 1 : none ? -1 : 0;
    }
    return i;
}

/* The parts of an AND are tested one after the other: each leaves fewer rows for the next. */
static int split_where(x_query *x, const brw_expr *e, int n)
{
    while (e[n - 1].op == BRW_X_AND) {
        int b = first_step(e, n - 2);
        if (b <= 0) return brw_fail("where: an expression with too few operands");
        x->where[x->nchecks].expr = e + b;
        x->where[x->nchecks++].n = n - 1 - b;
        n = b;
        if (first_step(e, n - 1) != 0) return brw_fail("where: an expression that leaves more than one value");
    }
    x->where[x->nchecks].expr = e;
    x->where[x->nchecks++].n = n;
    return 0;
}

/* What is left to test after the joins. */
static int add_checks(x_query *x)
{
    x->check = brw_alloc(&x->arena, (size_t)x->nchecks * sizeof *x->check);
    if (!x->check) return -1;
    for (int i = 0; i < x->nchecks; i++) {
        int op = x->where[i].expr[x->where[i].n - 1].op;
        x_value v;
        if (op != BRW_X_CMP && op != BRW_X_AND && op != BRW_X_OR && op != BRW_X_IF) return brw_fail("where: an expression that does not end with a comparison, an AND, an OR or an IF");
        if (brw_x_calc(x, x->where[i].expr, x->where[i].n, "where", &v)) return -1;
        const x_calc *c = x->col[v.col].calc;
        if (!c || x->col[v.col].type->cls != BRW_CLS_I64 || c->min < 0 || c->max > 1) return brw_fail("where: an IF between values that are not 1 and 0");
        x->check[i] = v.col;
        brw_x_use_values(x, v.col);
    }
    return 0;
}

/* The tables that are joined are read before keys and aggregates are planned, so this tells which of their columns these need. */
static int add_joins(x_query *x, size_t most)
{
    const brw_query *q = x->q;
    size_t checks = (size_t)q->nwhere;
    x->ndims = q->njoins;
    for (int i = 0; i < x->ndims; i++) checks += q->joins[i].nmore ? (size_t)q->joins[i].nmore + 1 : 0;
    x->dim = brw_alloc(&x->arena, (size_t)x->ndims * sizeof *x->dim);
    x->joined = brw_alloc(&x->arena, most * sizeof *x->joined);
    x->where = brw_alloc(&x->arena, checks * sizeof *x->where);
    if (!x->dim || !x->joined || !x->where) return -1;
    for (int i = 0; i < x->ndims; i++) {
        x->dim[i].join = &q->joins[i];
        x->dim[i].up = q->joins[i].table - 1;
        if (brw_x_join_plan(x, i)) return -1;
    }
    if (q->nwhere && split_where(x, q->where, q->nwhere)) return -1;
    for (int i = 0; i < x->nchecks; i++) if (add_joined_of(x, x->where[i].expr, x->where[i].n)) return -1;
    for (int i = 0; i < q->nkeys; i++) {
        const brw_key *k = &q->keys[i];
        if (k->expr ? add_joined_of(x, k->expr, k->nexpr) : add_joined(x, k->table, k->col, "a key on")) return -1;
    }
    for (int i = 0; i < q->naggs; i++) {
        const brw_agg *a = &q->aggs[i];
        if (a->kind == BRW_AGG_COUNT_STAR) continue;
        if (a->expr ? add_joined_of(x, a->expr, a->nexpr) : add_joined(x, a->table, a->col, "an aggregate on")) return -1;
    }
    return x->ndims ? brw_x_join_load(x) : 0;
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
    x->test_col = brw_alloc(&x->arena, (size_t)x->filter.ncols * sizeof *x->test_col);
    if (!x->test_col) return -1;
    for (int i = 0; i < x->filter.ncols; i++) if ((x->test_col[i] = brw_x_use_column(x, 0, (int32_t)x->filter.col[i], "a predicate on")) < 0) return -1;
    return 0;
}

static void read_as_key(x_query *x, int c)
{
    if (x->col[c].calc) brw_x_use_values(x, c);
    else if (x->q->flags & BRW_Q_NO_DICT_GROUP) x->col[c].values = true;
    else x->col[c].codes = true;
}

/* ---- aggregates ---- */

/* The value that an aggregate or a key reads. */
static int read_value(x_query *x, int32_t table, int32_t col, const brw_expr *e, int n, const char *kind, int i, x_value *out)
{
    char what[32];
    snprintf(what, sizeof what, "%s %d", kind, i);
    if (e) return brw_x_calc(x, e, n, what, out);
    snprintf(what, sizeof what, "%s on", kind);
    int c = brw_x_use_column(x, table, col, what);
    if (c < 0) return -1;
    *out = (x_value){ .col = c, .factor = 1, .type = x->col[c].type };
    return 0;
}

/* The index of what the aggregate reads in x->input, or -1. */
static int add_input(x_query *x, int i)
{
    static const char *const NAME[] = { "COUNT(*)", "COUNT", "SUM", "MIN", "MAX", "AVG" };
    const brw_agg *a = &x->q->aggs[i];
    x_agg *out = &x->agg[i];
    x_value v;
    if (read_value(x, a->table, a->col, a->expr, a->nexpr, "aggregate", i, &v)) return -1;
    if ((a->kind == BRW_AGG_SUM || a->kind == BRW_AGG_AVG || a->kind == BRW_AGG_MEDIAN) && !brw_x_is_number(v.type)) {
        const char *nm = a->kind == BRW_AGG_MEDIAN ? "MEDIAN" : NAME[a->kind];
        if (a->expr) return brw_fail("%s of a calculated value of type '%s', which is not a number", nm, v.type->format);
        return brw_fail("%s of column '%s' of type '%s', which is not a number", nm, v.type->name, v.type->format);
    }
    out->type = v.type;
    out->factor = v.factor;
    out->offset = v.offset;
    out->scale = v.type->scale;
    const x_col *c = &x->col[v.col];
    for (int k = 0; k < x->ninputs; k++) if (x->input[k].col == v.col) return k;
    x_input *in = &x->input[x->ninputs];
    *in = (x_input){ .col = v.col, .nullable = c->nullable, .form = c->type->cls == BRW_CLS_STR ? X_STR : brw_x_is_float(c->type) ? X_F64 : X_I64 };
    if (in->form == X_I64) brw_x_int_range(x, v.col, &in->min, &in->max);
    return x->ninputs++;
}

/* Whether no sum of the input's values can leave int64, however the rows are divided. */
static bool sum_fits(const x_query *x, const x_input *in)
{
    unsigned __int128 most = in->min < 0 ? -(unsigned __int128)in->min : 0;
    if (in->max > 0 && (unsigned __int128)in->max > most) most = (unsigned __int128)in->max;
    unsigned __int128 rows = x->rows;
    for (int i = 0; i < x->nwalks && rows <= INT64_MAX; i++) rows *= x->walks[i]->most;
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

static bool is_biased(const x_query *x, const x_input *in) { return x->col[in->col].type->xform == BRW_XF_U64; }

/* `minus`: the output is larger when the value is smaller. */
static int value_op(const x_query *x, const x_input *in, int kind, bool minus)
{
    if (kind == BRW_AGG_MEDIAN) return S_MEDIAN;
    if (kind == BRW_AGG_MIN || kind == BRW_AGG_MAX) return ((kind == BRW_AGG_MIN) != minus ? S_MIN : S_MAX) + (in->form == X_STR ? S_MINS - S_MIN : 0);
    return in->form == X_F64 ? S_SUMF : sum_fits(x, in) && !is_biased(x, in) ? S_SUM64 : S_SUM128;
}

/* The slots of one aggregate. An aggregate of a column without nulls needs no count of its own:
 * a group has a row. Without keys there may be none. */
static void add_slots(x_query *x, int i, int input)
{
    x_agg *a = &x->agg[i];
    const x_input *in = &x->input[input];
    int rows = in->nullable ? -2 : 0;               /* -2: a slot of its own */
    if (a->kind == BRW_AGG_COUNT) { a->value = rows ? add_slot(x, input, S_COUNT) : 0; return; }
    a->biased = is_biased(x, in);
    a->value = add_slot(x, input, value_op(x, in, a->kind, a->factor < 0));
    a->count = rows ? add_slot(x, input, S_COUNT) : x->count_rows ? 0 : -1;
}

static bool needs_rows(const x_query *x, int i, const x_input *in)
{
    const x_agg *a = &x->agg[i];
    if (x->nkeys == 0 || a->kind == BRW_AGG_COUNT_STAR) return true;
    if (in->nullable) return false;
    return a->kind == BRW_AGG_COUNT || a->kind == BRW_AGG_AVG || (a->kind == BRW_AGG_SUM && (is_biased(x, in) || a->offset != 0));
}

/* The type of the output, of an aggregate of values of the type `v`. */
static const brw_col *agg_type(x_query *x, const brw_col *v, int kind)
{
    if (kind == BRW_AGG_MIN || kind == BRW_AGG_MAX) return v;
    if (kind == BRW_AGG_SUM && v->is_dec) return brw_x_decimal(x, v->scale);
    return brw_x_type(x, kind == BRW_AGG_AVG || kind == BRW_AGG_MEDIAN || (kind == BRW_AGG_SUM && brw_x_is_float(v)) ? "g" : "l");
}

/* Which of the columns whose different values are counted the aggregate reads, or -1. */
static int add_distinct(x_query *x, int i)
{
    const brw_agg *a = &x->q->aggs[i];
    x_value v;
    if (read_value(x, a->table, a->col, a->expr, a->nexpr, "aggregate", i, &v)) return -1;
    x_key *key = &x->key[x->nkeys];
    for (int d = 0; d < x->ndistinct; d++) if (key[d].col == v.col) return d;       /* as many as of x + 1 */
    const x_col *col = &x->col[v.col];
    key[x->ndistinct] = (x_key){ .col = v.col, .joined = col->joined, .type = col->type, .nullable = col->nullable, .str = col->type->cls == BRW_CLS_STR ? 0 : -1, .bits = 64 };
    read_as_key(x, v.col);
    return x->ndistinct++;
}

static int add_aggs(x_query *x)
{
    const brw_query *q = x->q;
    size_t n = (size_t)q->naggs;
    int *input = brw_alloc(&x->arena, n * sizeof *input);
    x->input = brw_alloc(&x->arena, n * sizeof *x->input);
    x->agg = brw_alloc(&x->arena, n * sizeof *x->agg);
    x->med = brw_alloc(&x->arena, n * sizeof *x->med);
    x->slot = brw_alloc(&x->arena, (1 + 2 * n) * sizeof *x->slot);
    if (!input || !x->input || !x->agg || !x->med || !x->slot) return -1;
    x->naggs = q->naggs;
    x->count_rows = q->nkeys == 0;
    for (int i = 0; i < q->naggs; i++) {
        int kind = x->agg[i].kind = q->aggs[i].kind;
        if (kind < BRW_AGG_COUNT_STAR || kind > BRW_AGG_MEDIAN) return brw_fail("aggregate %d: unknown kind %d", i, kind);
        if (kind == BRW_AGG_MEDIAN && q->nkeys > 0) return brw_fail("MEDIAN with GROUP BY is not supported");
        if (kind == BRW_AGG_COUNT_DISTINCT) {
            if ((input[i] = add_distinct(x, i)) < 0 || !(x->agg[i].type = brw_x_type(x, "l"))) return -1;
            continue;
        }
        if (kind != BRW_AGG_COUNT_STAR && (input[i] = add_input(x, i)) < 0) return -1;
        x->count_rows |= needs_rows(x, i, &x->input[input[i]]);
        x->agg[i].count = -1;
        x->agg[i].type = agg_type(x, x->agg[i].type, kind);
        if (!x->agg[i].type) return -1;
        x->agg[i].wide = kind == BRW_AGG_SUM && x->agg[i].type->is_dec;
    }
    if (x->count_rows) x->slot[x->nslots++] = (x_slot){ S_ROWS, 8, -1 };
    for (int k = 0; k < x->ninputs; k++) {
        x_input *in = &x->input[k];
        in->slot = x->nslots;
        for (int i = 0; i < q->naggs; i++) {
            if (x->agg[i].kind != BRW_AGG_COUNT_STAR && x->agg[i].kind != BRW_AGG_COUNT_DISTINCT && input[i] == k) {
                add_slots(x, i, k);
                if (x->agg[i].kind == BRW_AGG_MEDIAN) {
                    int slot = x->agg[i].value;
                    bool have = false;
                    for (int mi = 0; mi < x->nmed; mi++) if (x->med[mi].slot == slot) { have = true; break; }
                    if (!have) {
                        const x_col *col = &x->col[in->col];
                        bool fast = !brw_x_is_staged(x) && !col->calc && !col->joined
                                 && !brw_x_is_float(col->type) && !(q->flags & BRW_Q_NO_BITPLANE);
                        x->med[x->nmed++] = (x_median){ .input = k, .slot = slot, .agg = i, .fast = fast };
                    }
                }
            }
        }
        if (in->slots > 0) brw_x_use_values(x, in->col);
    }
    for (int d = 0; d < x->ndistinct; d++) x->slot[x->nslots + d] = (x_slot){ S_DISTINCT, 8, -1 };
    for (int i = 0; i < q->naggs; i++) if (x->agg[i].kind == BRW_AGG_COUNT_DISTINCT) x->agg[i].value = x->nslots + input[i];
    return 0;
}

/* ---- keys ---- */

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
        x_value v;
        if (read_value(x, q->keys[k].table, q->keys[k].col, q->keys[k].expr, q->keys[k].nexpr, "key", k, &v)) return -1;
        key->str = -1;
        key->col = v.col;
        key->joined = x->col[v.col].joined;
        key->type = x->col[v.col].type;
        key->out = v.type;
        key->factor = v.factor;
        key->offset = v.offset;
        key->nullable = x->col[v.col].nullable;
        read_as_key(x, v.col);
        if (key->type->cls == BRW_CLS_STR) { key->str = x->nstr++; continue; }
        int64_t mn = 0, mx = 0;
        if (brw_x_is_float(key->type)) key->bits = key->type->cls == BRW_CLS_F64 ? 64 : 32;
        else if (brw_x_int_range(x, key->col, &mn, &mx)) {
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

/* The columns that conditions read, at most. */
static size_t count_preds(const brw_pred *p, int n)
{
    size_t cols = 0;
    int conds = 0;                  /* they are tested elsewhere */
    for (int i = 0; p && i < n; i++) {
        cols++;
        if (p[i].op == BRW_OP_TRUE) brw_x_count_steps(p[i].expr, p[i].nexpr, &cols, &conds);
    }
    return cols;
}

void brw_x_count_steps(const brw_expr *e, int n, size_t *cols, int *conds)
{
    for (int i = 0; e && i < n; i++) {
        bool choice = e[i].op == BRW_X_IF;
        *cols += 1 + (choice ? count_preds(e[i].preds, e[i].npreds) : 0);
        *conds += choice;
    }
}

static int compile(x_query *x)
{
    const brw_query *q = x->q;
    size_t most = count_preds(q->preds, q->npreds) + (size_t)q->nkeys + (size_t)q->naggs + 1;
    x->nkeys = q->nkeys;
    int conds = 0;
    for (int i = 0; i < q->naggs; i++) brw_x_count_steps(q->aggs[i].expr, q->aggs[i].nexpr, &most, &conds);
    for (int i = 0; i < q->nkeys; i++) brw_x_count_steps(q->keys[i].expr, q->keys[i].nexpr, &most, &conds);
    brw_x_count_steps(q->where, q->nwhere, &most, &conds);
    /* A pair of a join on several has two columns, and the comparison of these. */
    for (int i = 0; i < q->njoins; i++) most += 1 + (q->joins[i].nmore ? 3 * ((size_t)q->joins[i].nmore + 1) : 0);
    x->col = brw_alloc(&x->arena, most * sizeof *x->col);
    x->most_cols = (int)most;
    x->cond = brw_alloc(&x->arena, (size_t)conds * sizeof *x->cond);
    x->key = brw_alloc(&x->arena, ((size_t)q->nkeys + (size_t)q->naggs) * sizeof *x->key);
    if (!x->col || !x->cond || !x->key) return -1;
    return add_preds(x) || add_joins(x, most) || add_checks(x) || add_aggs(x) || add_keys(x) ? -1 : 0;
}

/* ---- values of the result ---- */

/* A sum of integers. Each value fits into int64, so the sum needs fewer than 128 bits. False when it does not fit into int64. */
static bool int_sum(const x_query *x, const x_agg *a, const x_part *p, size_t g, brw_i128 *sum)
{
    const void *state = p->state[a->value];
    *sum = x->slot[a->value].op == S_SUM64 ? ((const int64_t *)state)[g] : ((const brw_i128 *)state)[g];
    if (a->biased) *sum += (brw_i128)((const uint64_t *)p->state[a->count])[g] << 63;
    if (a->factor != 1) *sum *= a->factor;
    if (a->offset) *sum += (brw_i128)a->offset * ((const int64_t *)p->state[a->count])[g];
    return *sum >= INT64_MIN && *sum <= INT64_MAX;
}

static uint64_t float_to_node(const brw_col *type, double v)
{
    float f = (float)v;
    uint32_t bits;
    if (type->xform != BRW_XF_F32) return brw_f64_bits(v);
    memcpy(&bits, &f, 4);
    return bits;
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
    if (k->type->cls == BRW_CLS_F64) *v = float_to_node(k->out, brw_bits_f64(*v));
    else *v = *v * (uint64_t)k->factor + (uint64_t)k->offset;
    return !(k->nullable && (tok[k->null_tok] >> k->null_shift & 1));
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
    if (op == S_MEDIAN) {
        double m = brw_bits_f64(((const uint64_t *)state)[g]);
        const x_input *in = &x->input[x->slot[a->value].input];
        if (in->form == X_I64) m = (m * (double)a->factor + (double)a->offset) / brw_pow10[a->scale];
        *v = brw_f64_bits(m);
        return true;
    }
    if (op == S_SUMF) {
        double d = ((const double *)state)[g];
        *v = brw_f64_bits(a->kind == BRW_AGG_AVG ? d / (double)count : d);
    } else if (op == S_SUM64 || op == S_SUM128) {
        int_sum(x, a, p, g, &sum);
        if (a->kind == BRW_AGG_AVG) { *v = brw_f64_bits((double)sum / ((double)count * brw_pow10[a->scale])); return true; }
        *v = (uint64_t)sum;
        if (a->wide) v[1] = (uint64_t)(sum >> 64);
    } else {
        *v = ((const uint64_t *)state)[g];
        if (brw_x_is_float(a->type)) *v = float_to_node(a->type, brw_bits_f64(brw_x_unorder(*v)));
        else *v = *v * (uint64_t)a->factor + (uint64_t)a->offset;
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

static const brw_col *output_type(const x_query *x, int o) { return o < x->nkeys ? x->key[o].out : x->agg[o - x->nkeys].type; }

static int check_sums(const x_query *x, const x_part *p)
{
    for (int i = 0; i < x->naggs; i++) {
        const x_agg *a = &x->agg[i];
        brw_i128 sum;
        if (a->kind != BRW_AGG_SUM || a->wide || x->slot[a->value].op == S_SUMF) continue;
        if (x->slot[a->value].op == S_SUM64 && a->factor == 1 && a->offset == 0) continue;
        const char *name = x->q->aggs[i].expr ? NULL : x->col[x->input[x->slot[a->value].input].col].type->name;
        for (size_t g = 0; g < p->n; g++) {
            if (int_sum(x, a, p, g, &sum)) continue;
            return name ? brw_fail("the sum of column '%s' does not fit into int64", name) : brw_fail("the sum of a calculated value does not fit into int64");
        }
    }
    return 0;
}

/* ---- the order of the result ---- */

#define MOST_BEST 16384         /* with a larger limit, the tasks share no bound */

/* An output column that decides about the order. */
typedef struct {
    int col;
    bool desc, nulls_first;
    bool rounded;               /* `ref` has only 64 bits of a longer value */
} x_order;

/* A group, with what mostly decides its place: numbers that sort like the first two columns of the order, the smallest first. */
typedef struct {
    uint64_t key[2];
    uint32_t task, g;
    uint8_t side[2];            /* 1 for the values after which the nulls come, or for the nulls: those with 0 come first */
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
    x_order *by;                /* those of the query, and then the other keys, so that the result does not depend on the threads */
    int nby;
    size_t ntasks, n;
    /* The best `limit` places by key[0] of all groups that the tasks found so far, with the last one on top. When there are so many,
     * no group whose place is behind `bound` can be in the result. Many groups may have the same count, and this saves most
     * comparisons of their keys. */
    uint64_t *best;
    size_t nbest;
    _Atomic uint64_t bound;
    pthread_mutex_t lock;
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
    if (brw_x_is_float(type)) v = brw_x_order(v == UINT64_C(1) << 63 ? 0 : v);     /* -0 equals 0 */
    return v ^ UINT64_C(1) << 63;
}

/* By r->by[i]. */
static int compare_cells(const result *r, int i, const ref *a, const ref *b)
{
    const x_query *x = r->x;
    int o = r->by[i].col, c;
    const brw_col *type = output_type(x, o);
    uint64_t v[2] = { 0 }, u[2] = { 0 };
    brw_sv s, t;
    bool has = cell(x, o, &r->task[a->task].p, a->g, v, &s), had = cell(x, o, &r->task[b->task].p, b->g, u, &t);
    if (!has || !had) return r->by[i].nulls_first ? has - had : had - has;
    if (type->cls == BRW_CLS_STR) {
        c = brw_sv_cmp(&s, &t);
    } else if (is_wide(x, o)) {
        c = (to_i128(v) > to_i128(u)) - (to_i128(v) < to_i128(u));
    } else {
        uint64_t p = sort_key(type, v[0], NULL), q = sort_key(type, u[0], NULL);
        c = (p > q) - (p < q);
    }
    return r->by[i].desc ? -c : c;
}

/* Whether a comes before b. */
static bool before(const result *r, const ref *a, const ref *b)
{
    int c;
    /* These two are written out: a loop over them made the sort of a million groups a third slower. */
    if (a->side[0] != b->side[0]) return b->side[0];
    if (a->key[0] != b->key[0]) return a->key[0] < b->key[0];
    if (r->by[0].rounded && (c = compare_cells(r, 0, a, b)) != 0) return c < 0;
    if (a->side[1] != b->side[1]) return b->side[1];
    if (a->key[1] != b->key[1]) return a->key[1] < b->key[1];
    if (r->by[1].rounded && (c = compare_cells(r, 1, a, b)) != 0) return c < 0;
    for (int i = 2; i < r->nby; i++) if ((c = compare_cells(r, i, a, b)) != 0) return c < 0;
    return false;
}

/* Set key[i] and side[i] of the groups from .. from + n. */
static void set_order(const result *r, size_t task, int i, size_t from, size_t n, ref *e)
{
    if (i >= r->nby) return;
    const x_query *x = r->x;
    const int o = r->by[i].col;
    const bool nulls_first = r->by[i].nulls_first;
    const uint64_t flip = r->by[i].desc ? ~UINT64_C(0) : 0;
    const x_part *p = &r->task[task].p;
    const brw_col *type = output_type(x, o);
    uint64_t v[2] = { 0 };
    brw_sv s;
    int slot = o < x->nkeys ? -1 : x->agg[o - x->nkeys].value;
    if (slot >= 0 && is_count(x->slot[slot].op)) {
        const uint64_t *count = (const uint64_t *)p->state[slot] + from;
        for (size_t g = 0; g < n; g++) { e[g].key[i] = count[g] ^ flip; e[g].side[i] = nulls_first; }
        return;
    }
    bool wide = is_wide(x, o);
    for (size_t g = 0; g < n; g++) {
        bool has = cell(x, o, p, from + g, v, &s);
        e[g].side[i] = has == nulls_first;
        e[g].key[i] = has ? sort_key(type, wide ? clamp_i128(v) : v[0], &s) ^ flip : 0;
    }
}

/* With only the first of the two numbers. */
static void make_refs(const result *r, size_t task, size_t from, size_t n, ref *e)
{
    for (size_t g = 0; g < n; g++) e[g] = (ref){ .task = (uint32_t)task, .g = (uint32_t)(from + g) };
    if (r->sorted) set_order(r, task, 0, from, n, e);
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

/* A number that never falls in the order of the groups. */
static uint64_t place(const result *r, const ref *e)
{
    if (r->by[0].nulls_first) return e->key[0];             /* that of a null is 0 */
    return e->side[0] ? UINT64_MAX : e->key[0];
}

/* The first `want` of the n groups of a task, in any order, without those behind the bound. Returns how many there are. */
static size_t select_first(const result *r, size_t task, size_t n, size_t want, ref *out)
{
    ref some[256];
    uint64_t bound = atomic_load(&r->bound);
    size_t have = 0;
    if (want == n && bound == UINT64_MAX) {
        make_refs(r, task, 0, n, out);
        if (r->sorted) set_order(r, task, 1, 0, n, out);
        return n;
    }
    for (size_t from = 0, m; want > 0 && from < n; from += m) {
        m = brw_min(256, n - from);
        make_refs(r, task, from, m, some);
        for (size_t g = 0; g < m; g++) {
            ref *e = &some[g];
            if (place(r, e) > bound || (have == want && place(r, e) > place(r, out))) continue;
            set_order(r, task, 1, e->g, 1, e);              /* of few, as it may read a string */
            if (have < want) {
                out[have++] = *e;
                if (have == want) for (size_t i = want / 2; i-- > 0;) sift(r, out, want, i, true);
            } else if (before(r, e, out)) {
                out[0] = *e;
                sift(r, out, want, 0, true);
            }
        }
    }
    return have;
}

/* Take the places of the groups that a task keeps, in order, into account for the bound. */
static void tighten(result *r, const ref *e, size_t n)
{
    size_t want = (size_t)r->x->q->limit;
    uint64_t *v = r->best;
    pthread_mutex_lock(&r->lock);
    for (size_t k = 0; k < n; k++) {
        uint64_t at = place(r, &e[k]);
        size_t i = 0;
        if (r->nbest < want) {                      /* up from the end */
            for (i = r->nbest++; i > 0 && v[(i - 1) / 2] < at; i = (i - 1) / 2) v[i] = v[(i - 1) / 2];
        } else {                                    /* down from the top, whose place is free now */
            if (at >= v[0]) break;
            for (size_t c; (c = 2 * i + 1) < want; i = c) {
                if (c + 1 < want && v[c + 1] > v[c]) c++;
                if (v[c] <= at) break;
                v[i] = v[c];
            }
        }
        v[i] = at;
    }
    if (r->nbest == want) atomic_store(&r->bound, v[0]);
    pthread_mutex_unlock(&r->lock);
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
    want = select_first(r, task, p->n, want, f->ref);
    if (r->sorted) merge_sort(r, f->ref, tmp, want);
    if (r->best) tighten(r, f->ref, want);
    return copy_groups(x, p, want, f);
}

static int begin_result(x_query *x, size_t ntasks, void *ctx)
{
    result *r = ctx;
    r->ntasks = ntasks;
    r->sorted = x->q->norder > 0 || x->q->limit >= 0;
    r->task = brw_alloc(&x->arena, ntasks * sizeof *r->task);
    int64_t limit = x->q->limit;
    if (ntasks > 1 && x->q->norder > 0 && limit > 0 && limit <= MOST_BEST && !(r->best = brw_alloc_raw(&x->arena, (size_t)limit * sizeof *r->best))) return -1;
    return r->task ? 0 : -1;
}

/* Without an order and a limit, a result with so many groups or fewer goes by its keys. */
#define SORTED_GROUPS 16384

/* Sort the groups of a task, all of which were kept, by their keys. */
static void sort_task(void *ctx, size_t task, int worker)
{
    const result *r = ctx;
    found *f = &r->task[task];
    size_t n = f->p.n;
    ref *tmp = brw_alloc_raw(&f->arena, n * sizeof *tmp);
    if (!tmp) { brw_x_fail(r->x); return; }
    for (int i = 0; i < 2; i++) set_order(r, task, i, 0, n, f->ref);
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
    if (brw_x_scan_init(w) == 0 && brw_x_join_init(w) == 0 && brw_x_calc_init(w) == 0 && brw_x_agg_init(w) == 0 && brw_x_group_init(w) == 0 && brw_x_distinct_init(w) == 0) return w;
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
    brw_x_calc_help(h, w);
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
        for (int c = 0; c < x->ncols; c++) if (!x->col[c].calc && !x->col[c].joined) x->turn[t].bytes += brw_chunk_bytes(x->f, x->rgs[t], x->col[c].col);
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

/* Set r->by. A column that is there twice counts once. `before` always looks at the first two places: nothing decides at one that is not used. */
static int choose_order(result *r)
{
    const x_query *x = r->x;
    const brw_query *q = x->q;
    if (!(r->by = brw_alloc(&r->x->arena, (size_t)(q->norder + q->nkeys + 2) * sizeof *r->by))) return -1;
    for (int i = 0; i < q->norder + q->nkeys; i++) {
        brw_order o = i < q->norder ? q->order[i] : (brw_order){ .col = i - q->norder };
        bool again = false;
        for (int k = 0; k < r->nby; k++) again |= r->by[k].col == o.col;
        if (again) continue;
        r->by[r->nby++] = (x_order){ .col = o.col, .desc = o.flags & BRW_ORDER_DESC, .nulls_first = o.flags & BRW_ORDER_NULLS_FIRST,
                                     .rounded = output_type(x, o.col)->cls == BRW_CLS_STR || is_wide(x, o.col) };
    }
    return 0;
}

static int run(x_query *x, struct ArrowArray *out, struct ArrowSchema *schema)
{
    result r = { .x = x, .bound = UINT64_MAX, .lock = PTHREAD_MUTEX_INITIALIZER };
    if (choose_order(&r)) return -1;
    x->nthreads = x->q->nthreads;
    x->nworkers = brw_workers(x->nthreads);
    x->worker = brw_alloc(&x->arena, (size_t)x->nworkers * sizeof *x->worker);
    if (!x->worker || (!x->nkeys && alloc_totals(x)) || (x->nmed && brw_x_median_init(x)) || order_tasks(x)) return -1;
    brw_parallel(x->nthreads, x->nrgs, run_task, x);
    int bad = atomic_load(&x->failed) ? -1 : 0;
    if (!bad && x->nmed) bad = brw_x_median_finish(x);
    if (!bad) bad = x->nkeys ? brw_x_merge(x, begin_result, keep_groups, &r) : merge_scalars(x, &r);
    if (!bad) bad = write_result(&r, out, schema);
    if (atomic_load(&x->failed)) brw_fail("%s", x->error);
    for (size_t t = 0; r.task && t < r.ntasks; t++) brw_arena_free(&r.task[t].arena);
    return bad;
}

static void fill_stats(const x_query *x, brw_query_stats *stats)
{
    *stats = (brw_query_stats){ .rows_scanned = x->rows, .rgs_total = brw_num_rgs(x->f), .bytes_touched = brw_x_join_bytes(x) };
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
    brw_x_median_free(x);
    brw_x_join_free(x);
    brw_arena_free(&x->arena);
    free(x);
    return bad;
}
