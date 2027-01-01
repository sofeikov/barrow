/* Conditions joined by AND, OR and NOT, and the rows of a row group that satisfy them. */
#include "internal.h"

#include <math.h>

/* ---- the tree ----
 *
 * NOT moves down to the tests: not (a and b) is (not a) or (not b). In SQL, a test of a null is neither
 * true nor false, and so is its opposite. Then "not" is another test, and a row satisfies an OR when
 * it satisfies one of the parts, and an AND when it satisfies all. Nulls need no more care than that. */

#define TEST (-1)               /* the kind of a node that is no BRW_OP_AND and no BRW_OP_OR */

typedef struct {
    const brw_pred *in;
    int at;                     /* in[0 .. at) is not read yet */
    int tests;                  /* in these */
    brw_filter *f;
    brw_arena *a;
} parser;

static int add_node(brw_filter *f, int above, int kind)
{
    int i = f->nnodes++;
    int level = above < 0 ? 0 : f->node[above].level + 1;
    f->node[i] = (brw_fnode){ .kind = kind, .first = -1, .next = -1, .level = level };
    if (kind != TEST && level >= f->levels) f->levels = level + 1;
    if (above < 0) return i;
    f->node[i].next = f->node[above].first;
    f->node[above].first = i;
    return i;
}

static void negate(brw_fpred *p)
{
    if (p->op == BRW_OP_IS_NULL) p->op = BRW_OP_NOT_NULL;
    else if (p->op == BRW_OP_NOT_NULL) p->op = BRW_OP_IS_NULL;
    p->p.invert = !p->p.invert;
}

/* Read the condition that ends at p->at, or its opposite, as a part of node `above`. The order is read
 * from its end, where the operation comes before its parts. */
static int read_part(parser *p, int above, bool not, int depth)
{
    brw_filter *f = p->f;
    const brw_pred *in = &p->in[--p->at];
    for (; in->op == BRW_OP_NOT; in = &p->in[--p->at]) {
        if (in->nvals != 1) return brw_fail("NOT of %d conditions", in->nvals);
        if (p->at == 0) return brw_fail("NOT without a condition before it");
        not = !not;
    }
    if (in->op != BRW_OP_AND && in->op != BRW_OP_OR) {
        int i = add_node(f, above, TEST);
        f->node[i].test = --p->tests;
        if (brw_pred_compile(f->file, in, &f->test[p->tests], p->a)) return -1;
        if (not) negate(&f->test[p->tests]);
        return 0;
    }
    if (depth > BRW_MAX_NESTED) return brw_fail("conditions are nested more than %d deep", BRW_MAX_NESTED);
    const char *name = in->op == BRW_OP_AND ? "AND" : "OR";
    if (in->nvals < 0) return brw_fail("%s of %d conditions", name, in->nvals);
    int kind = (in->op == BRW_OP_OR) != not ? BRW_OP_OR : BRW_OP_AND;
    int to = f->node[above].kind == kind ? above : add_node(f, above, kind);      /* a or (b or c) is one OR */
    for (int i = 0; i < in->nvals; i++) {
        if (p->at == 0) return brw_fail("%s of %d conditions, but only %d come before it", name, in->nvals, i);
        if (read_part(p, to, not, depth + 1)) return -1;
    }
    return 0;
}

#define MOST_JOINED 16          /* comparisons in one. Each of them needs some memory while it runs */

/* Comparisons of the same columns that are parts of one AND or OR may become one test. Example: length(t) = 3 or length(t) > 9 reads t once. */
static int join_comparisons(brw_filter *f, brw_arena *a)
{
    bool any = false;
    for (int i = 0; i < f->nnodes; i++) {
        for (int k = f->node[i].kind == TEST ? -1 : f->node[i].first; k >= 0; k = f->node[k].next) {
            brw_fpred *p = f->node[k].kind == TEST ? &f->test[f->node[k].test] : NULL;
            if (!p || !p->calc) continue;
            const brw_ctest *t[MOST_JOINED] = { p->calc };
            bool invert[MOST_JOINED] = { p->p.invert };
            int part[MOST_JOINED], n = 1;
            for (int o = f->node[k].next; o >= 0 && n < MOST_JOINED; o = f->node[o].next) {
                const brw_fpred *q = f->node[o].kind == TEST ? &f->test[f->node[o].test] : NULL;
                if (!q || !q->calc || !brw_ctest_alike(p->calc, p->p.invert, q->calc, q->p.invert, f->node[i].kind)) continue;
                t[n] = q->calc;
                invert[n] = q->p.invert;
                part[n++] = o;
            }
            const brw_ctest *all = n > 1 ? brw_ctest_join(f->file, f->node[i].kind, t, invert, n, a) : NULL;
            if (!all) continue;
            p->calc = all;
            p->p.invert = false;
            for (int j = 1, o = k; j < n; j++) {        /* `part` is in the order of the list */
                while (f->node[o].next != part[j]) o = f->node[o].next;
                f->node[o].next = f->node[part[j]].next;
                f->node[part[j]].test = -1;
            }
            any = true;
        }
    }
    if (!any) return 0;
    int *to = brw_alloc_raw(a, (size_t)f->ntests * sizeof *to), n = 0;
    if (!to) return -1;
    for (int t = 0; t < f->ntests; t++) to[t] = -1;
    for (int i = 0; i < f->nnodes; i++) if (f->node[i].kind == TEST && f->node[i].test >= 0) to[f->node[i].test] = 0;
    for (int t = 0; t < f->ntests; t++) {
        if (to[t] < 0) continue;
        f->test[n] = f->test[t];
        to[t] = n++;
    }
    for (int i = 0; i < f->nnodes; i++) if (f->node[i].kind == TEST && f->node[i].test >= 0) f->node[i].test = to[f->node[i].test];
    f->ntests = n;
    return 0;
}

/* Which columns each test reads. */
static int list_columns(brw_filter *f, brw_arena *a)
{
    if (!(f->at = brw_alloc_raw(a, ((size_t)f->ntests + 1) * sizeof *f->at))) return -1;
    for (int t = 0; t < f->ntests; t++) {
        int n = 1;
        if (f->test[t].calc) brw_ctest_cols(f->test[t].calc, &n);
        f->at[t] = f->ncols;
        f->ncols += n;
    }
    f->at[f->ntests] = f->ncols;
    if (!(f->col = brw_alloc_raw(a, brw_max((size_t)f->ncols, 1) * sizeof *f->col))) return -1;
    for (int t = 0; t < f->ntests; t++) {
        int n;
        const brw_ctest *calc = f->test[t].calc;
        if (calc) memcpy(f->col + f->at[t], brw_ctest_cols(calc, &n), (size_t)(f->at[t + 1] - f->at[t]) * sizeof *f->col);
        else f->col[f->at[t]] = (uint32_t)f->test[t].col;
    }
    return 0;
}

int brw_filter_compile(brw_filter *f, const brw_file *file, const brw_pred *in, int32_t n, brw_arena *a)
{
    parser p = { .in = in, .at = n, .f = f, .a = a };
    *f = (brw_filter){ .file = file };
    f->node = brw_alloc_raw(a, ((size_t)n + 1) * sizeof *f->node);
    f->test = brw_alloc_raw(a, brw_max((size_t)n, 1) * sizeof *f->test);
    if (!f->node || !f->test) return -1;
    for (int i = 0; i < n; i++) p.tests += in[i].op != BRW_OP_AND && in[i].op != BRW_OP_OR && in[i].op != BRW_OP_NOT;
    f->ntests = p.tests;
    add_node(f, -1, BRW_OP_AND);
    while (p.at > 0) if (read_part(&p, 0, false, 1)) return -1;
    return join_comparisons(f, a) || list_columns(f, a) ? -1 : 0;
}

int brw_filter_work(const brw_filter *f, brw_fwork *w, brw_arena *a)
{
    size_t n = (size_t)f->nnodes;
    w->words = brw_blocks(brw_rg_size(f->file)) * BRW_BLOCK_WORDS;
    w->zone = brw_alloc_raw(a, n * sizeof *w->zone);
    w->first = brw_alloc_raw(a, n * sizeof *w->first);
    w->next = brw_alloc_raw(a, n * sizeof *w->next);
    w->rank = brw_alloc_raw(a, n * sizeof *w->rank);
    w->masks = brw_alloc_raw(a, (size_t)f->levels * 2 * w->words * sizeof *w->masks);
    return w->zone && w->first && w->next && w->rank && w->masks ? 0 : -1;
}

static int nulls_satisfy(const brw_filter *f, int i)
{
    const brw_fnode *nd = &f->node[i];
    if (nd->kind == TEST) return f->test[nd->test].calc ? brw_ctest_nulls(f->test[nd->test].calc) : f->test[nd->test].op == BRW_OP_IS_NULL;
    int settled = nd->kind == BRW_OP_OR, r = !settled;      /* one part that gives this settles it */
    for (int k = nd->first; k >= 0; k = f->node[k].next) {
        int s = nulls_satisfy(f, k);
        if (s == settled) return s;
        if (s < 0) r = s;
    }
    return r;
}

int brw_filter_nulls(const brw_filter *f) { return nulls_satisfy(f, 0); }

/* ---- zone maps ---- */

/* As brw_zone_test for node i. When the answer is 1, w->zone has those of its parts. */
static int zone_of(const brw_filter *f, brw_fwork *w, uint32_t rg, bool zones, int i)
{
    const brw_fnode *nd = &f->node[i];
    int r = 1;
    if (nd->kind == TEST) {
        if (zones) r = brw_zone_test(f->file, rg, &f->test[nd->test]);
    } else {
        int settled = nd->kind == BRW_OP_OR ? 2 : 0;    /* one part that gives this settles it */
        r = 2 - settled;
        for (int k = nd->first; k >= 0 && r != settled; k = f->node[k].next) {
            int z = zone_of(f, w, rg, zones, k);
            if (z == settled || z == 1) r = z;
        }
    }
    w->zone[i] = (uint8_t)r;
    return r;
}

int brw_filter_zone(const brw_filter *f, brw_fwork *w, uint32_t rg) { return zone_of(f, w, rg, true, 0); }

/* ---- the order of the parts ---- */

/* A guess of the share of rows that satisfy a condition, and about how long it takes, in units of the
 * quickest comparison. */
typedef struct { double share, cost; } guess;

static guess guess_test(const brw_zone *z, uint32_t rows, const brw_fpred *fp)
{
    const brw_cpred *p = &fp->p;
    if (fp->op == BRW_OP_IS_NULL) return (guess){ (double)z->nulls / rows, 0.1 };
    if (fp->op == BRW_OP_NOT_NULL) return (guess){ 1 - (double)z->nulls / rows, 0.1 };
    bool equal = p->kind == BRW_P_SET || (p->kind != BRW_P_RANGE && p->op1 == BRW_OP_EQ);
    guess g = { p->kind == BRW_P_ALL ? 1 : equal ? 0.1 : 0.4, 3 };
    if (p->kind == BRW_P_RANGE && (z->flags & BRW_ZONE_VALID)) {
        double mn = (double)(int64_t)z->min, mx = (double)(int64_t)z->max;
        g.share = fmax((fmin((double)p->hi, mx) - fmax((double)p->lo, mn) + 1) / (mx - mn + 1), 0);
    }
    if (p->invert) g.share = 1 - g.share;
    if (p->kind == BRW_P_ALL) g.cost = 0.1;
    else if (p->dom == BRW_DOM_STR && p->kind == BRW_P_STR && p->op1 != BRW_OP_EQ && p->op1 != BRW_OP_NE) g.cost = 50;
    else if (p->dom == BRW_DOM_I64 && p->kind == BRW_P_RANGE) g.cost = 1;
    else if (p->dom != BRW_DOM_STR && p->kind == BRW_P_SET) g.cost = fmin(p->nset, 20);     /* one comparison for each, or a hash table */
    return g;
}

/* Take n parts from the start of a list, and return them in the order of their ranks. */
static int sorted(brw_fwork *w, int *list, int n)
{
    int first = *list, *at = &first;
    if (n == 1) {
        *list = w->next[first];
        w->next[first] = -1;
        return first;
    }
    int a = sorted(w, list, n / 2), b = sorted(w, list, n - n / 2);
    while (a >= 0 && b >= 0) {
        int *from = w->rank[b] < w->rank[a] ? &b : &a;
        *at = *from;
        at = &w->next[*from];
        *from = *at;
    }
    *at = a >= 0 ? a : b;
    return first;
}

/* List the parts that decide anything, the most promising first: for AND, those that are quick and leave
 * few rows, and for OR those that are quick and leave many. */
static guess plan(const brw_filter *f, brw_fwork *w, uint32_t rg, int i)
{
    const brw_fnode *nd = &f->node[i];
    if (nd->kind == TEST) {
        const brw_fpred *p = &f->test[nd->test];
        if (p->calc) return (guess){ 0.5, brw_ctest_cost(p->calc) };
        return guess_test(brw_file_zone(f->file, rg, (uint32_t)p->col), brw_rg_rows(f->file, rg), p);
    }
    bool any = nd->kind == BRW_OP_OR;
    guess all = { 1, 0 };           /* `share` of the rows that stay undecided */
    int n = 0, *end = &w->first[i];
    for (int k = nd->first; k >= 0; k = f->node[k].next) {
        if (w->zone[k] != 1) continue;
        guess g = plan(f, w, rg, k);
        double open = any ? 1 - g.share : g.share;
        w->rank[k] = g.cost / (1.05 - open);
        *end = k;
        end = &w->next[k];
        n++;
        all.share *= open;
        all.cost += g.cost;
    }
    *end = -1;
    if (n > 1) w->first[i] = sorted(w, &w->first[i], n);
    if (any) all.share = 1 - all.share;
    return all;
}

/* ---- the rows ---- */

int brw_test_mask(const brw_filter *f, int test, uint32_t rg, const brw_chunk *const *c, const uint64_t *sel, uint64_t *words, bool use_bitplane)
{
    const brw_fpred *p = &f->test[test];
    if (p->calc) return brw_ctest_mask(p->calc, rg, c, p->p.invert, sel, words, use_bitplane);
    brw_chunk_mask(*c, p, 0, brw_blocks(brw_rg_rows(f->file, rg)), sel, words);
    return 0;
}

int brw_test_file(const brw_filter *f, int test, brw_file *file, uint32_t rg, const uint64_t *sel, uint64_t *words)
{
    const brw_chunk *c[BRW_TEST_COLS];
    const uint32_t *col = f->col + f->at[test];
    int n = f->at[test + 1] - f->at[test], open = 0;
    while (open < n && (c[open] = brw_file_chunk(file, rg, col[open]))) open++;
    int bad = open < n || brw_test_mask(f, test, rg, c, sel, words, true) ? -1 : 0;
    for (int i = 0; i < open; i++) {
        bad = bad || brw_chunk_check(file, rg, col[i], c[i]) ? -1 : 0;
        brw_chunk_done(c[i]);
    }
    return bad;
}

typedef struct {
    const brw_filter *f;
    brw_fwork *w;
    brw_test_rows *test;
    void *ctx;
    size_t rows, words, whole;      /* words with rows, and of whole blocks */
} run;

/* The rows of `sel`, or of all, that satisfy node i. Zeros above the last row, as in `sel`. */
static int rows_of(const run *r, int i, const uint64_t *sel, uint64_t *out)
{
    const brw_fnode *nd = &r->f->node[i];
    if (nd->kind == TEST) {
        memset(out + r->words, 0, (r->whole - r->words) * 8);
        if (r->test(r->ctx, nd->test, sel, out)) return -1;
        for (size_t k = 0; sel && k < r->words; k++) out[k] &= sel[k];
        return 0;
    }
    uint64_t *more = r->w->masks + (size_t)nd->level * 2 * r->w->words, *open = more + r->w->words;
    int k = r->w->first[i];
    if (rows_of(r, k, sel, out)) return -1;
    if (nd->kind == BRW_OP_AND) {
        while ((k = r->w->next[k]) >= 0 && bm_any(out, r->rows)) {
            if (rows_of(r, k, out, more)) return -1;
            memcpy(out, more, r->words * 8);
        }
        return 0;
    }
    while ((k = r->w->next[k]) >= 0) {
        for (size_t j = 0; j < r->words; j++) open[j] = ~out[j] & (sel ? sel[j] : ~UINT64_C(0));
        open[r->words - 1] &= bm_tail_mask(r->rows);
        memset(open + r->words, 0, (r->whole - r->words) * 8);
        if (!bm_any(open, r->rows)) return 0;
        if (rows_of(r, k, open, more)) return -1;
        for (size_t j = 0; j < r->words; j++) out[j] |= more[j];
    }
    return 0;
}

int brw_filter_rows(const brw_filter *f, brw_fwork *w, uint32_t rg, bool zones, brw_test_rows *test, void *ctx, const uint64_t *sel, uint64_t *mask,
                    uint32_t *left)
{
    uint32_t rows = brw_rg_rows(f->file, rg);
    run r = { f, w, test, ctx, rows, brw_words(rows), brw_blocks(rows) * BRW_BLOCK_WORDS };
    int zone = zone_of(f, w, rg, zones, 0);
    *left = zone == 2 ? rows : 0;
    if (zone == 2 && sel) {
        memcpy(mask, sel, r.whole * 8);
        *left = (uint32_t)bm_count(sel, rows);
    }
    if (zone != 1) return 0;
    plan(f, w, rg, 0);
    if (rows_of(&r, 0, sel, mask)) return -1;
    *left = (uint32_t)bm_count(mask, rows);
    return 0;
}
