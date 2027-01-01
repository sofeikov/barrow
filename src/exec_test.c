/* Conditions that compare calculated values: a < b, or a * 2 > b + 1.
 *
 * Such a comparison is a calculated value too, which is 1 or 0. So each one has a small query of its own, without keys and aggregates.
 * It has the columns that the comparison reads, and its workers walk over the rows that are still wanted, like those of any query. Then
 * filters take it like a test of a single column: in queries, in joined tables, in the conditions of an IF, in scans and in top. */
#include "exec.h"

#define MOST_LEVELS 32

struct brw_ctest {
    x_query *x;
    int value;                  /* the x_col that is 1 where the comparison holds */
    uint32_t *col;              /* the columns that it reads, */
    int *place, ncols;          /* and the x_col of each */
    double cost;
    int nulls;
    bool alone;                 /* it cannot become a part of a larger one: see brw_ctest_alike */
    bool text;                  /* it reads a string */
    bool direct_cmp;            /* 3-step plain I64 a op b eligible for bit-plane comparison */
    int cmp_a, cmp_b, cmp_op;   /* indices into `c[]` passed to brw_ctest_mask, and BRW_OP_* */
    int way;                    /* BRW_OP_GT to BRW_OP_NE */
    const brw_expr *expr;       /* as it was given, while the filter is compiled */
    int nexpr;
};

/* Whether the value is surely null for a row that has only nulls. */
static bool is_null_of_nulls(const x_query *x, const brw_expr *e, int n)
{
    bool null[BRW_X_MAX_DEPTH + 1];
    int top = 0;
    for (int i = 0; i < n; i++) {
        switch (e[i].op) {
        case BRW_X_COL: case BRW_X_NULL: null[top++] = true; break;
        case BRW_X_CONST: case BRW_X_DEC: case BRW_X_STR: null[top++] = false; break;
        case BRW_X_IDIV: case BRW_X_MOD: case BRW_X_MONTHS: case BRW_X_MONTH_START: case BRW_X_BYTES: case BRW_X_CHARS: case BRW_X_TYPE: break;
        case BRW_X_IF: top--; null[top - 1] &= null[top]; break;            /* whichever it chooses */
        case BRW_X_AND: case BRW_X_OR: top--; null[top - 1] = false; break;
        default: top--; null[top - 1] |= null[top];
        }
    }
    return null[0];
}

/* Whether the conditions of an IF have an IF with conditions, and so on, more than `most` deep. Each level needs some stack of its own. */
static bool too_deep(const brw_expr *e, int n, int most)
{
    for (int i = 0; e && i < n; i++) {
        for (int k = 0; e[i].op == BRW_X_IF && e[i].preds && k < e[i].npreds; k++) {
            const brw_pred *p = &e[i].preds[k];
            if (p->op == BRW_OP_TRUE && (most == 0 || too_deep(p->expr, p->nexpr, most - 1))) return true;
        }
    }
    return false;
}

static int check_steps(const brw_expr *e, int n)
{
    if (!e || n <= 0) return brw_fail("a condition without the steps that it compares");
    if (too_deep(e, n, MOST_LEVELS)) return brw_fail("a comparison with an IF, whose conditions have a comparison with an IF, and so on, more than %d deep", MOST_LEVELS);
    if (e[n - 1].op != BRW_X_CMP) return brw_fail("a condition that does not end with a comparison");
    for (int i = 0; i < n; i++) {
        if (e[i].op == BRW_X_AND || e[i].op == BRW_X_OR) return brw_fail("a comparison with an AND or an OR in it: these join conditions");
        if ((e[i].op == BRW_X_COL || e[i].op == BRW_X_IF) && e[i].table != 0) return brw_fail("a condition on one table that reads a column of table %d", e[i].table);
    }
    return 0;
}

static int compile(brw_ctest *t, const brw_file *f, const brw_expr *e, int32_t n)
{
    x_query *x = t->x;
    size_t most = 1;
    int conds = 0;
    brw_query *q = brw_alloc(&x->arena, sizeof *q);
    brw_x_count_steps(e, n, &most, &conds);
    x->col = brw_alloc(&x->arena, most * sizeof *x->col);
    x->cond = brw_alloc(&x->arena, (size_t)conds * sizeof *x->cond);
    x->most_cols = (int)most;
    x->rgs = brw_alloc_raw(&x->arena, brw_num_rgs(f) * sizeof *x->rgs);
    if (!q || !x->col || !x->cond || !x->rgs || brw_filter_compile(&x->filter, f, NULL, 0, &x->arena)) return -1;
    *q = (brw_query){ .file = (brw_file *)f, .nthreads = 1 };
    x->q = q;
    x->f = q->file;
    for (; x->nrgs < brw_num_rgs(f); x->nrgs++) x->rgs[x->nrgs] = x->nrgs;
    x_value v;
    if (brw_x_calc(x, e, n, "a condition", &v)) return -1;
    t->value = v.col;
    t->nulls = is_null_of_nulls(x, e, n) ? 0 : -1;
    brw_x_use_values(x, v.col);
    t->col = brw_alloc_raw(&x->arena, (size_t)x->ncols * sizeof *t->col);
    t->place = brw_alloc_raw(&x->arena, (size_t)x->ncols * sizeof *t->place);
    if (!t->col || !t->place) return -1;
    t->expr = e;
    t->nexpr = n;
    t->way = e[n - 1].col;
    t->cost = 4 * n;
    for (int i = 0; i < n; i++) for (int k = 0; e[i].op == BRW_X_IF && k < e[i].npreds; k++) t->alone |= e[i].preds[k].op == BRW_OP_TRUE;
    for (int c = 0; c < x->ncols; c++) {
        const x_calc *k = x->col[c].calc;
        for (int i = 0; k && i < k->n; i++) t->alone |= k->step[i].check;
        if (k) continue;
        t->col[t->ncols] = x->col[c].col;
        t->place[t->ncols++] = c;
        if (x->col[c].type->cls != BRW_CLS_STR) continue;
        t->cost += 50;
        t->text = true;
    }
    if (n == 3 && e[0].op == BRW_X_COL && e[1].op == BRW_X_COL && e[2].op == BRW_X_CMP) {
        const x_calc *k = x->col[t->value].calc;
        if (k && k->n == 3 && k->step[2].op == BRW_X_CMP && k->step[2].way == 0 /* CMP_I64 */
            && k->step[2].up_a == 1 && k->step[2].up_b == 1) {
            int ca = k->step[0].col, cb = k->step[1].col;
            const brw_col *ta = x->col[ca].type, *tb = x->col[cb].type;
            if (ta->cls == BRW_CLS_I64 && tb->cls == BRW_CLS_I64
                && ta->xform == tb->xform && ta->xform != BRW_XF_F32) {
                int ia = -1, ib = -1;
                for (int i = 0; i < t->ncols; i++) {
                    if (t->place[i] == ca) ia = i;
                    if (t->place[i] == cb) ib = i;
                }
                if (ia >= 0 && ib >= 0) {
                    t->direct_cmp = true;
                    t->cmp_a = ia;
                    t->cmp_b = ib;
                    t->cmp_op = e[2].col;
                }
            }
        }
    }
    return t->ncols <= BRW_TEST_COLS ? 0 : brw_fail("a condition that reads %d columns; there can be %d", t->ncols, BRW_TEST_COLS);
}

static brw_ctest *make(const brw_file *f, const brw_expr *e, int n, brw_arena *a)
{
    brw_ctest *t = brw_alloc(a, sizeof *t);
    if (!t || !(t->x = brw_alloc(a, sizeof *t->x))) return NULL;
    /* The query lives in the memory of the filter. */
    t->x->arena = *a;
    int bad = compile(t, f, e, n);
    *a = t->x->arena;
    t->x->arena = (brw_arena){ 0 };
    return bad ? NULL : t;
}

const brw_ctest *brw_ctest_compile(const brw_file *f, const brw_expr *e, int32_t n, brw_arena *a) { return check_steps(e, n) ? NULL : make(f, e, n, a); }

bool brw_ctest_alike(const brw_ctest *a, bool not_a, const brw_ctest *b, bool not_b, int op)
{
    if (a->alone || b->alone || a->ncols != b->ncols) return false;
    /* One after the other, each test has only the rows that the ones before it leave open. With x = 3 or x = 5, or with x <> 3 and x <> 5,
     * these are nearly all. With other tests of numbers they may be few, and then it is quicker to read the numbers again. */
    int few = op == BRW_OP_OR ? BRW_OP_EQ : BRW_OP_NE, other = op == BRW_OP_OR ? BRW_OP_NE : BRW_OP_EQ;
    if (!a->text && ((not_a ? other : few) != a->way || (not_b ? other : few) != b->way)) return false;
    bool same = true;
    for (int i = 0; same && i < a->ncols; i++) {
        same = false;
        for (int k = 0; k < b->ncols; k++) same |= a->col[i] == b->col[k];
    }
    return same;
}

const brw_ctest *brw_ctest_join(const brw_file *f, int op, const brw_ctest *const *part, const bool *invert, int n, brw_arena *a)
{
    size_t steps = 0;
    for (int i = 0; i < n; i++) steps += (size_t)part[i]->nexpr + 3;
    brw_expr *e = brw_alloc_raw(a, steps * sizeof *e);
    if (!e) return NULL;
    int at = 0;
    for (int i = 0; i < n; i++) {
        memcpy(e + at, part[i]->expr, (size_t)part[i]->nexpr * sizeof *e);
        at += part[i]->nexpr;
        if (invert[i]) {                /* it is 0, and not null */
            e[at++] = (brw_expr){ .op = BRW_X_DEC };
            e[at++] = (brw_expr){ .op = BRW_X_CMP, .col = BRW_OP_EQ };
        }
        if (i > 0) e[at++] = (brw_expr){ .op = op == BRW_OP_OR ? BRW_X_OR : BRW_X_AND };
    }
    brw_ctest *t = make(f, e, at, a);
    if (!t) return NULL;
    int known = 0;
    for (int i = 0; i < n; i++) known += part[i]->nulls == 0;
    t->nulls = known == n || (known > 0 && op == BRW_OP_AND) ? 0 : -1;
    return t;
}

const uint32_t *brw_ctest_cols(const brw_ctest *t, int *n)
{
    *n = t->ncols;
    return t->col;
}

double brw_ctest_cost(const brw_ctest *t) { return t->cost; }
int brw_ctest_nulls(const brw_ctest *t) { return t->nulls; }

/* The bits of the rows of v. */
static void set_hits(const x_vec *v, const uint64_t *value, const uint8_t *flag, bool invert, uint64_t *words)
{
    uint8_t hit[VEC];
    for (uint32_t i = 0; i < v->n; i++) hit[i] = (uint8_t)(value[i] ^ invert);
    for (uint32_t i = 0; flag && i < v->n; i++) hit[i] &= flag[i] == 0;
    if (v->idx) {
        for (uint32_t i = 0; i < v->n; i++) words[v->idx[i] / 64] |= (uint64_t)hit[i] << (v->idx[i] % 64);
        return;
    }
    memset(hit + v->n, 0, VEC - v->n);
    uint64_t block[BRW_BLOCK_WORDS];
    brw_x_pack_bytes(hit, block);
    memcpy(words + (size_t)v->block * BRW_BLOCK_WORDS, block, brw_words(v->n) * 8);
}

static int walk(x_worker *w, const brw_ctest *t, bool invert, uint64_t *words)
{
    x_vec v;
    if (brw_x_open(w, t->value)) return -1;
    for (brw_x_start(w); brw_x_next(w, &v);) {
        if (brw_x_ready(w, t->value, &v)) return -1;
        set_hits(&v, w->num[t->value], w->flag[t->value], invert, words);
    }
    return 0;
}

int brw_ctest_mask(const brw_ctest *t, uint32_t rg, const brw_chunk *const *c, bool invert, const uint64_t *sel, uint64_t *words, bool use_bitplane)
{
    if (use_bitplane && t->direct_cmp) {
        _Static_assert(BRW_OP_GT == BM_CMP_GT && BRW_OP_GE == BM_CMP_GE && BRW_OP_LT == BM_CMP_LT
                       && BRW_OP_LE == BM_CMP_LE && BRW_OP_EQ == BM_CMP_EQ && BRW_OP_NE == BM_CMP_NE,
                       "BRW_OP matches BM_CMP");
        const brw_chunk *ca = c[t->cmp_a], *cb = c[t->cmp_b];
        size_t rows = brw_rg_rows(t->x->f, rg);
        if (!ca->root || !cb->root) {
            memset(words, 0, brw_words(rows) * 8);
            return 0;
        }
        bool a_bp = ca->root->enc == BRW_ENC_BITPLANE, b_bp = cb->root->enc == BRW_ENC_BITPLANE;
        bool a_ok = a_bp || ca->root->enc == BRW_ENC_CONST;
        bool b_ok = b_bp || cb->root->enc == BRW_ENC_CONST;
        if (a_ok && b_ok && (a_bp || b_bp)) {
            int op = t->cmp_op;
            if (invert) {
                op = op == BRW_OP_GT ? BRW_OP_LE : op == BRW_OP_GE ? BRW_OP_LT :
                     op == BRW_OP_LT ? BRW_OP_GE : op == BRW_OP_LE ? BRW_OP_GT :
                     op == BRW_OP_EQ ? BRW_OP_NE : BRW_OP_EQ;
            }
            brw_bitplane_cmp_cols(ca->root, ca->valid, cb->root, cb->valid, op, sel, rows, words);
            return 0;
        }
    }
    x_worker *w = calloc(1, sizeof *w);
    if (!w) return brw_fail("out of memory");
    w->x = t->x;
    w->rg = rg;
    w->rows = brw_rg_rows(t->x->f, rg);
    w->blocks = (uint32_t)brw_blocks(w->rows);
    w->left = sel ? (uint32_t)bm_count(sel, w->rows) : w->rows;
    w->all = w->left == w->rows;
    memset(words, 0, brw_words(w->rows) * 8);
    int bad = brw_x_scan_init(w) || brw_x_calc_init(w) ? -1 : 0;
    if (!bad && w->left > 0) {
        if (!w->all) memcpy(w->mask, sel, (size_t)w->blocks * BRW_BLOCK / 8);
        for (int i = 0; i < t->ncols; i++) w->chunk[t->place[i]] = c[i];
        bad = walk(w, t, invert, words);
    }
    brw_heap_free(&w->heap);
    brw_arena_free(&w->arena);
    free(w);
    return bad;
}
