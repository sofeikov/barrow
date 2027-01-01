/* Queries against a naive evaluator that looks at one row after the other.
 *
 * Random tables are written to files. Each random query runs with 1 and with up to 16 threads and with
 * its ideas switched off in several ways, and must give what the evaluator gives. */
#include "frames.h"

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <time.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <malloc/malloc.h>
#define size_of_block malloc_size
#else
#include <malloc.h>
#define size_of_block malloc_usable_size
#endif

static int failures;
static char FACTS[600], DIM[600], DIM2[600];       /* files next to this program */

#define CHECK(cond, ...) do { \
        if (!(cond)) { \
            if (failures++ < 20) { printf("%s:%d: %s: ", __FILE__, __LINE__, #cond); printf(__VA_ARGS__); printf("\n"); } \
        } \
    } while (0)
#define NEED(cond, ...) do { \
        if (!(cond)) { printf("%s:%d: %s: ", __FILE__, __LINE__, #cond); printf(__VA_ARGS__); printf("\n"); exit(1); } \
    } while (0)

static uint64_t rng_state = 88172645463325252ull;
static uint64_t rnd(void)
{
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state * UINT64_C(0x2545F4914F6CDD1D);
}
static size_t below(size_t n) { return (size_t)((rnd() >> 16) % n); }
#include "conditions.h"
#include "open_writer.h"
static void *mem(size_t n) { void *p = calloc(n ? n : 1, 1); NEED(p, "memory"); return p; }

/* ---- tables ---- */

typedef struct {
    char name[8];
    const char *format;
    brw_col type;
    size_t n;
    uint64_t *num;             /* integers as int64, uint64 as they are, floats as their bits */
    brw_sv *str;               /* long ones point into `bytes` */
    uint8_t *bytes;
    uint8_t *valid;            /* NULL: no nulls */
    bool exact;                /* sums of the values are exact in any order */
} column;

typedef struct {
    column *col;
    size_t ncols, n;
} table;

static bool is_str(const column *c) { return c->type.cls == BRW_CLS_STR; }
static bool is_f64(const column *c) { return c->type.cls == BRW_CLS_F64; }
static bool is_f32(const column *c) { return c->type.xform == BRW_XF_F32; }
static bool is_u64(const column *c) { return c->type.xform == BRW_XF_U64; }
static bool is_number(const column *c) { return c->type.is_dec || (strlen(c->format) == 1 && strchr("cCsSiIlLfgbn", c->format[0])); }

enum { KIND_CONST, KIND_SMALL, KIND_RUNS, KIND_SORTED, KIND_RARE, KIND_WIDE, KIND_SPECIAL, KIND_COUNT };

static uint64_t to_type(const column *c, int64_t x)
{
    switch (c->type.width) {
    case 0: return (uint64_t)x & 1;
    case 1: return c->type.is_signed ? (uint64_t)(int64_t)(int8_t)x : (uint8_t)x;
    case 2: return c->type.is_signed ? (uint64_t)(int64_t)(int16_t)x : (uint16_t)x;
    case 4: return c->type.is_signed ? (uint64_t)(int64_t)(int32_t)x : (uint32_t)x;
    default: return (uint64_t)x;
    }
}

static uint64_t float_bits(const column *c, double x)
{
    float f = (float)x;
    uint32_t b;
    if (is_f64(c)) return brw_f64_bits(x);
    memcpy(&b, &f, 4);
    return b;
}

static uint64_t random_num(const column *c, int kind, size_t i, uint64_t before)
{
    static const double SPECIAL[] = { 0.0, -0.0, INFINITY, -INFINITY, NAN, -NAN, 1.5, -1.5, 1e-310, 3.25 };
    static const int64_t EXTREME[] = { INT64_MIN, INT64_MIN + 1, -1, 0, 1, INT64_MAX - 1, INT64_MAX };
    if (kind == KIND_RUNS && i > 0 && below(20)) return before;
    if (kind == KIND_RARE) kind = below(50) ? KIND_CONST : KIND_SMALL;
    if (is_f64(c) || is_f32(c)) {
        switch (kind) {
        case KIND_CONST: return float_bits(c, 2.5);
        case KIND_SMALL: case KIND_RUNS: return float_bits(c, (double)below(9) / 4 - 1);
        case KIND_SORTED: return float_bits(c, (double)(i / 3) - 20);
        case KIND_SPECIAL: return float_bits(c, SPECIAL[below(10)]);
        default: return float_bits(c, (double)(int64_t)rnd() / 1e13);
        }
    }
    switch (kind) {
    case KIND_CONST: return to_type(c, 7);
    case KIND_SMALL: case KIND_RUNS: return to_type(c, (int64_t)below(9) - (c->type.is_signed ? 4 : 0));
    case KIND_SORTED: return to_type(c, c->type.width == 1 ? 1 : (int64_t)(i / 3));
    case KIND_SPECIAL: return to_type(c, EXTREME[below(7)]);
    default: return to_type(c, (int64_t)rnd());
    }
}

static size_t random_str(int kind, size_t i, uint8_t *to)
{
    static const char *const STEM[] = { "", "a", "ab", "apple", "watermel", "watermelon", "watermelons and pears" };
    if (kind == KIND_CONST || (kind == KIND_RARE && below(50))) { memcpy(to, "constant value", 14); return 14; }
    if (kind == KIND_SORTED) return (size_t)snprintf((char *)to, 48, "number %09zu", i / 2);
    if (kind == KIND_WIDE) {
        size_t len = below(40);
        for (size_t k = 0; k < len; k++) to[k] = (uint8_t)rnd();
        return len;
    }
    const char *stem = STEM[below(7)];
    size_t len = strlen(stem);
    memcpy(to, stem, len);
    if (kind == KIND_SPECIAL) for (size_t k = below(3); k > 0; k--) to[len++] = below(2) ? 0 : 0xff;
    return len;
}

/* nulls: 0 none, 1 a few, 2 many, 3 all, 4 whole blocks of them */
static void random_column(column *c, const char *format, size_t n, int kind, int nulls)
{
    c->format = format;
    c->n = n;
    c->exact = kind != KIND_WIDE && kind != KIND_SPECIAL;
    NEED(brw_col_parse(format, &c->type) == 0, "%s", brw_last_error());
    if (c->type.is_null) nulls = 3;
    if (is_str(c)) {
        c->str = mem(n * sizeof *c->str);
        c->bytes = mem(n * 48);
        for (size_t i = 0; i < n; i++) {
            if (kind == KIND_RUNS && i > 0 && below(20)) { c->str[i] = c->str[i - 1]; continue; }
            c->str[i] = brw_sv_make(c->bytes + i * 48, random_str(kind, i, c->bytes + i * 48));
        }
    } else {
        c->num = mem(n * 8);
        for (size_t i = 0; i < n; i++) c->num[i] = random_num(c, kind, i, i ? c->num[i - 1] : 0);
    }
    if (nulls == 0) return;
    c->valid = mem(n);
    for (size_t i = 0; i < n; i++)
        c->valid[i] = nulls == 1 ? below(50) != 0 : nulls == 2 ? below(3) == 0 : nulls == 3 ? 0 : i / 1024 % 3 == 0 || (i / 1024 % 3 == 1 && below(2));
}

static void table_free(table *t)
{
    for (size_t c = 0; c < t->ncols; c++) { free(t->col[c].num); free(t->col[c].str); free(t->col[c].bytes); free(t->col[c].valid); }
    free(t->col);
}

/* ---- writing them ---- */

static void put_bit(uint8_t *bits, size_t i, bool on) { if (on) bits[i / 8] |= (uint8_t)(1u << (i % 8)); }

/* A number as Arrow data of w bytes. Decimals may have more than 8. */
static void put_num(uint8_t *to, size_t w, uint64_t x)
{
    const uint64_t words[4] = { x, (int64_t)x < 0 ? ~UINT64_C(0) : 0, (int64_t)x < 0 ? ~UINT64_C(0) : 0, (int64_t)x < 0 ? ~UINT64_C(0) : 0 };
    memcpy(to, words, w);
}

static void fill_array(const column *c, size_t from, size_t n, struct ArrowArray *a)
{
    if (c->type.is_null) { *a = (struct ArrowArray){ .length = (int64_t)n, .null_count = (int64_t)n }; return; }
    uint8_t *bits = c->valid ? mem((n + 7) / 8) : NULL;
    size_t w = c->type.width;
    *a = (struct ArrowArray){ .length = (int64_t)n, .null_count = c->valid ? -1 : 0, .n_buffers = is_str(c) ? 3 : 2, .buffers = mem(24) };
    for (size_t i = 0; bits && i < n; i++) put_bit(bits, i, c->valid[from + i]);
    a->buffers[0] = bits;
    if (!is_str(c)) {
        uint8_t *data = mem(w ? n * w : (n + 7) / 8);
        for (size_t i = 0; i < n; i++) if (w) put_num(data + i * w, w, c->num[from + i]); else put_bit(data, i, c->num[from + i] & 1);
        a->buffers[1] = data;
        return;
    }
    size_t total = 0;
    for (size_t i = 0; i < n; i++) total += c->str[from + i].len;
    int32_t *off = mem((n + 1) * 4);
    uint8_t *data = mem(total);
    for (size_t i = 0; i < n; i++) {
        const brw_sv *s = &c->str[from + i];
        if (s->len) memcpy(data + off[i], brw_sv_data(s), s->len);
        off[i + 1] = off[i] + (int32_t)s->len;
    }
    a->buffers[1] = off;
    a->buffers[2] = data;
}

static uint32_t disable;       /* encodings that the writer may not use */
static int32_t text = BRW_TEXT_AUTO;           /* and its profile for text */

static void write_rows(const table *t, size_t first, size_t count, const char *path, uint32_t rg_rows)
{
    size_t nc = t->ncols;
    struct ArrowSchema *fields = mem(nc * sizeof *fields), **fp = mem(nc * sizeof *fp);
    struct ArrowArray *arrays = mem(nc * sizeof *arrays), **ap = mem(nc * sizeof *ap);
    for (size_t c = 0; c < nc; c++) {
        fields[c] = (struct ArrowSchema){ .format = t->col[c].format, .name = t->col[c].name, .flags = ARROW_FLAG_NULLABLE };
        fp[c] = &fields[c];
        ap[c] = &arrays[c];
    }
    struct ArrowSchema schema = { .format = "+s", .n_children = (int64_t)nc, .children = fp };
    brw_writer *w = open_writer(path, &schema, &(brw_write_opts){ .rg_rows = rg_rows, .max_depth = -1, .disable = disable, .text = text });
    NEED(w, "%s", brw_last_error());
    size_t step = rg_rows ? rg_rows : BRW_DEFAULT_RG;
    for (size_t at = first; at < first + count; at += step) {
        size_t n = brw_min(step, first + count - at);
        const void *none[1] = { NULL };
        struct ArrowArray batch = { .length = (int64_t)n, .n_buffers = 1, .buffers = none, .n_children = (int64_t)nc, .children = ap };
        for (size_t c = 0; c < nc; c++) fill_array(&t->col[c], at, n, &arrays[c]);
        NEED(brw_writer_write(w, &batch) == 0, "%s", brw_last_error());
        for (size_t c = 0; c < nc; c++) {
            for (int64_t b = 0; b < arrays[c].n_buffers; b++) free((void *)arrays[c].buffers[b]);
            if (arrays[c].buffers) free(arrays[c].buffers);
        }
    }
    NEED(brw_writer_close(w) == 0, "%s", brw_last_error());
    free(fields); free(fp); free(arrays); free(ap);
}

static void write_table(const table *t, const char *path, uint32_t rg_rows) { write_rows(t, 0, t->n, path, rg_rows); }

/* The same as several files, which may be empty. An open file needs no name. */
static brw_file *in_parts(const table *t, const char *path, uint32_t rg_rows)
{
    char part[5][620];
    const char *paths[5];
    uint32_t n = 2 + (uint32_t)below(4);
    for (size_t i = 0, at = 0; i < n; i++) {
        size_t left = t->n - at, rows = i + 1 == n ? left : brw_min(left, below(left / 2 + 2));
        snprintf(part[i], sizeof part[i], "%s.%zu", path, i);
        paths[i] = part[i];
        write_rows(t, at, rows, paths[i], below(2) ? rg_rows : 1024 * (1 + (uint32_t)below(4)));
        at += rows;
    }
    brw_file *f = brw_open_many(paths, n, 0);
    for (uint32_t i = 0; i < n; i++) unlink(paths[i]);
    return f;
}

/* ---- values ---- */

typedef struct {
    enum { V_NULL, V_INT, V_FLOAT, V_STR } kind;
    bool dec;                  /* V_INT: the value is i / 10^scale */
    int scale;
    brw_i128 i;
    double f;
    brw_sv s;
} val;

static val value_at(const column *c, size_t row)
{
    val v = { .kind = V_NULL };
    if (c->valid && !c->valid[row]) return v;
    if (is_str(c)) { v.kind = V_STR; v.s = c->str[row]; }
    else if (is_f64(c)) { v.kind = V_FLOAT; v.f = brw_bits_f64(c->num[row]); }
    else if (is_f32(c)) { v.kind = V_FLOAT; v.f = brw_bits_f32(c->num[row]); }
    else { v.kind = V_INT; v.dec = c->type.is_dec; v.scale = c->type.scale; v.i = is_u64(c) ? (brw_i128)c->num[row] : (brw_i128)(int64_t)c->num[row]; }
    return v;
}

/* The nearest double. The simple division rounds twice when the integer has more than 53 bits. */
static double as_double(const val *v)
{
    if (v->kind != V_INT) return v->f;
    if (v->scale == 0 || (v->i >> 53 == v->i >> 63 && v->scale <= 22)) return (double)v->i / brw_pow10[v->scale];
    char text[48];
    snprintf(text, sizeof text, "%llde-%d", (long long)v->i, v->scale);
    return strtod(text, NULL);
}

/* The order of a result: NaN above all numbers, and nulls last. */
static int compare(const val *a, const val *b)
{
    if (a->kind == V_NULL || b->kind == V_NULL) return (a->kind == V_NULL) - (b->kind == V_NULL);
    if (a->kind == V_STR) return brw_sv_cmp(&a->s, &b->s);
    if (a->kind == V_INT) return (a->i > b->i) - (a->i < b->i);
    if (isnan(a->f) || isnan(b->f)) return !!isnan(a->f) - !!isnan(b->f);
    return (a->f > b->f) - (a->f < b->f);
}

/* ---- the naive evaluator ---- */

#define MOST_PREDS 24

static bool satisfies(const column *c, size_t row, const brw_pred *p)
{
    val v = value_at(c, row);
    if (p->op == BRW_OP_IS_NULL) return v.kind == V_NULL;
    if (v.kind == V_NULL) return false;
    if (p->op == BRW_OP_NOT_NULL) return true;
    bool found = false;
    int sign[2] = { 0, 0 };
    bool nan = v.kind == V_FLOAT && isnan(v.f);
    for (int k = 0; k < p->nvals; k++) {
        val x = { .kind = v.kind };
        if (v.kind == V_STR) x.s = brw_sv_make(p->str[k].p, p->str[k].len);
        else if (v.kind == V_FLOAT) { x.f = p->f64[k]; nan |= isnan(x.f) && p->op != BRW_OP_IN; }
        else x.i = is_u64(c) ? (brw_i128)(uint64_t)p->i64[k] : (brw_i128)p->i64[k];
        int s = compare(&v, &x);
        if (k < 2) sign[k] = s;
        found |= s == 0 && !(v.kind == V_FLOAT && isnan(v.f));
        if (p->op < BRW_OP_PREFIX) continue;
        const uint8_t *hay = brw_sv_data(&v.s), *needle = p->str[k].p;
        size_t n = v.s.len, m = p->str[k].len;
        if (p->op == BRW_OP_PREFIX) return n >= m && memcmp(hay, needle, m) == 0;
        for (size_t i = 0; i + m <= n; i++) if (memcmp(hay + i, needle, m) == 0) return p->op == BRW_OP_CONTAINS;
        return p->op == BRW_OP_NOT_CONTAINS;
    }
    if (nan) return p->op == BRW_OP_NE;
    switch (p->op) {
    case BRW_OP_GT: return sign[0] > 0;
    case BRW_OP_GE: return sign[0] >= 0;
    case BRW_OP_LT: return sign[0] < 0;
    case BRW_OP_LE: return sign[0] <= 0;
    case BRW_OP_EQ: return sign[0] == 0;
    case BRW_OP_NE: return sign[0] != 0;
    case BRW_OP_BETWEEN: return sign[0] >= 0 && sign[1] <= 0;
    default: return found;
    }
}

typedef struct {
    uint64_t count;
    brw_i128 sum;
    double fsum, lost, size;   /* `lost`: what rounding took from `fsum`. `size`: the sum of the magnitudes, for the tolerance */
    val min, max;
    val *seen;                 /* for COUNT_DISTINCT: every value */
    size_t nseen, cap;
} acc;

/* An expression as a tree, and what is known about each step before any row is read. */
#define MOST_STEPS 48
typedef struct {
    const brw_expr *e;         /* NULL: a column */
    int n, table, col;
    int a[MOST_STEPS], b[MOST_STEPS], scale[MOST_STEPS];
    bool flt[MOST_STEPS], dec[MOST_STEPS], none[MOST_STEPS], text[MOST_STEPS];
    const char *fmt[MOST_STEPS];
    bool no[MOST_STEPS];       /* too many digits */
    bool refused;
} plan;

typedef struct {
    val *key;
    acc *acc;
} group;

typedef struct {
    int ncols;
    size_t n;
    val *cell;                 /* row by row */
    double *size;              /* what a float sum may be off by, in units of 1e-9 */
    bool overflow;
    bool open;                 /* a condition has a number that does not fit. Whether it is calculated depends on the other conditions */
    bool refusable;            /* a join that the engine may not take */
    size_t passed;
} answer;

enum { MOST_TABLES = 6 };

/* A row of the join: the row of each table, the queried one first, or -1 where a LEFT join found nothing. */
typedef struct { int32_t of[MOST_TABLES]; } joined_row;

typedef struct {
    const brw_query *q;
    const table *const *t;     /* the queried table, and that of each join */
    group *g;
    size_t n, cap, slots, *slot;    /* a hash table of numbers + 1 */
    plan key[8], agg[8];
    bool overflow;             /* in an exact expression */
} evaluator;

static uint64_t hash_key(const val *v)
{
    if (v->kind == V_NULL) return 77;
    if (v->kind == V_STR) return brw_sv_hash(&v->s);
    if (v->kind == V_INT) return brw_mix((uint64_t)v->i + 5);
    return isnan(v->f) ? 99 : v->f == 0 ? 98 : brw_mix(brw_f64_bits(v->f));
}

static group *find_group(evaluator *e, const val *key)
{
    int nk = e->q->nkeys;
    uint64_t h = 1;
    for (int k = 0; k < nk; k++) h = brw_mix(h * 31 + hash_key(&key[k]));
    for (size_t at = h % e->slots;; at = (at + 1) % e->slots) {
        if (e->slot[at] == 0) {
            NEED(e->n < e->cap, "groups");
            group *g = &e->g[e->n++];
            e->slot[at] = e->n;
            g->key = mem((size_t)nk * sizeof *key);
            if (nk) memcpy(g->key, key, (size_t)nk * sizeof *key);
            g->acc = mem((size_t)e->q->naggs * sizeof *g->acc);
            return g;
        }
        group *g = &e->g[e->slot[at] - 1];
        bool same = true;
        for (int k = 0; k < nk && same; k++) same = compare(&g->key[k], &key[k]) == 0;
        if (same) return g;
    }
}

static bool in_int64(brw_i128 x) { return x >= INT64_MIN && x <= INT64_MAX; }

static bool same_format(const char *a, const char *b) { return a == b || (a && b && strcmp(a, b) == 0); }

static plan plan_of(const table *const *t, const brw_expr *e, int n, int32_t table, int32_t col)
{
    plan p = { .e = e, .n = e ? n : 0, .table = table, .col = col };
    int stack[MOST_STEPS], top = 0;
    NEED(p.n <= MOST_STEPS, "an expression of %d steps", n);
    for (int i = 0; i < p.n; i++) {
        const brw_expr *x = &e[i];
        bool math = x->op >= BRW_X_ADD && x->op <= BRW_X_DIV, test = x->op >= BRW_X_CMP, two = math || test || x->op == BRW_X_IF;
        int b = two ? stack[--top] : 0, a = two || (x->op > BRW_X_NULL && x->op != BRW_X_STR) ? stack[--top] : 0;
        p.a[i] = a;
        p.b[i] = b;
        stack[top++] = i;
        if (x->op == BRW_X_COL) {
            const column *c = &t[x->table]->col[x->col];
            p.flt[i] = is_f64(c) || is_f32(c);
            p.text[i] = is_str(c);
            p.dec[i] = c->type.is_dec;
            p.scale[i] = c->type.scale;
            p.fmt[i] = c->format;
            p.none[i] = strcmp(c->format, "n") == 0;
        }
        if (x->op == BRW_X_CONST) p.flt[i] = true;
        if (x->op == BRW_X_NULL) p.none[i] = true;
        if (x->op == BRW_X_STR) p.text[i] = true;
        if (x->op == BRW_X_DEC) { p.scale[i] = x->col; p.dec[i] = x->col > 0; }
        if (x->op == BRW_X_TYPE) { p.fmt[i] = x->type; p.flt[i] = strcmp(x->type, "g") == 0; }
        if (!two) { p.no[i] = x->op != BRW_X_COL && x->op != BRW_X_CONST && x->op != BRW_X_DEC && x->op != BRW_X_NULL && x->op != BRW_X_STR && p.no[a]; continue; }
        p.no[i] = p.no[a] || p.no[b];
        if (test) {
            bool flt = p.flt[a] || p.flt[b];
            if (x->op == BRW_X_CMP) p.no[i] = !flt && (p.no[i] || (!p.none[a] && !p.none[b] && abs(p.scale[a] - p.scale[b]) > 18));
            continue;
        }
        p.flt[i] = p.flt[a] || p.flt[b] || x->op == BRW_X_DIV;
        p.dec[i] = p.dec[a] || p.dec[b];
        int more = p.scale[a] > p.scale[b] ? p.scale[a] : p.scale[b], less = p.scale[a] + p.scale[b] - more;
        if (x->op == BRW_X_IF) {
            p.none[i] = p.none[a] && p.none[b];
            p.text[i] = p.text[a] || p.text[b];
            p.fmt[i] = p.none[a] ? p.fmt[b] : p.none[b] || same_format(p.fmt[a], p.fmt[b]) ? p.fmt[a] : p.text[a] ? p.fmt[p.fmt[a] ? a : b] : NULL;
        }
        p.scale[i] = x->op == BRW_X_MUL ? p.scale[a] + p.scale[b] : more;
        p.no[i] |= x->op == BRW_X_MUL ? p.scale[i] > 38 : !p.none[a] && !p.none[b] && more - less > 18;
    }
    p.refused = p.n > 0 && p.no[p.n - 1] && !p.flt[p.n - 1];        /* only the whole of an expression can have decimals and no floats */
    return p;
}

typedef struct {
    bool null, bad;            /* bad: it left int64, or its type */
    brw_i128 i;
    int scale;
    double f;
    brw_sv s;
} part;

static void raise_part(part *v, int scale)
{
    for (; v->scale < scale; v->scale++) { v->i *= 10; v->bad |= !in_int64(v->i); if (v->bad) v->i = 0; }
}

static int64_t down_div(int64_t a, int64_t b) { return a / b - (a % b < 0); }

/* The calendar of the C library, within 400 years from 1970. */
static int64_t month_of_day(int64_t day)
{
    struct tm tm;
    int64_t era = down_div(day, 146097);
    time_t at = (time_t)((day - era * 146097) * 86400);
    gmtime_r(&at, &tm);
    return era * 4800 + (tm.tm_year - 70) * 12 + tm.tm_mon;
}
static int64_t day_of_month(int64_t month)
{
    int64_t era = down_div(month, 4800), m = month - era * 4800;
    struct tm tm = { .tm_year = (int)(70 + m / 12), .tm_mon = (int)(m % 12), .tm_mday = 1 };
    return era * 146097 + timegm(&tm) / 86400;
}

static void check_type(part *v, const char *format, const char *from)
{
    brw_col type;
    NEED(brw_col_parse(format, &type) == 0, "%s", brw_last_error());
    int bits = type.is_bool ? 1 : type.width * 8 - type.is_signed;
    brw_i128 most = ((brw_i128)1 << bits) - 1, least = type.is_signed ? -most - 1 : 0;
    from = from ? from : "";
    bool day = !strcmp(format, "tdD") || !strcmp(from, "tdD");
    v->bad |= v->i < least || v->i > most;
    if (day) v->bad |= v->i >= INT32_MAX || v->i <= -(brw_i128)INT32_MAX;
    else if (!strncmp(format, "ts", 2) || !strncmp(from, "ts", 2)) v->bad |= v->i >= INT64_MAX || v->i <= -(brw_i128)INT64_MAX;
}

static bool passes(const table *t, int64_t row, const brw_pred *p, int n);

static val joined_value(const table *const *t, const joined_row *row, int table, int32_t col)
{
    return row->of[table] < 0 ? (val){ .kind = V_NULL } : value_at(&t[table]->col[col], (size_t)row->of[table]);
}

static part part_of(const plan *p, const table *const *t, int i, const joined_row *row, bool want);

/* One side of a comparison. A column of large unsigned numbers is not an error here. */
static part side_of(const plan *p, const table *const *t, int i, const joined_row *row, bool f)
{
    part v = part_of(p, t, i, row, f);
    if (p->e[i].op != BRW_X_COL || v.null || f || p->text[i]) return v;
    v.i = joined_value(t, row, p->e[i].table, p->e[i].col).i;
    v.bad = false;
    return v;
}

/* A comparison, or two conditions: null when that is open. */
static part test_of(const plan *p, const table *const *t, int i, const joined_row *row)
{
    const brw_expr *x = &p->e[i];
    int ka = p->a[i], kb = p->b[i], s;
    bool f = x->op == BRW_X_CMP && (p->flt[ka] || p->flt[kb]), nan = false;
    part a = side_of(p, t, ka, row, f), b = side_of(p, t, kb, row, f), v = { .bad = a.bad || b.bad };
    if (x->op != BRW_X_CMP) {
        int64_t strong = x->op == BRW_X_OR;
        bool sure = (!a.null && a.i == strong) || (!b.null && b.i == strong);
        v.null = !sure && (a.null || b.null);
        v.i = sure ? strong : !v.null && !strong;
        return v;
    }
    v.null = a.null || b.null;
    if (v.null) return v;
    if (p->text[ka]) s = brw_sv_cmp(&a.s, &b.s);
    else if (f) {
        nan = (isnan(a.f) || isnan(b.f)) && !x->i64;
        s = isnan(a.f) || isnan(b.f) ? !!isnan(a.f) - !!isnan(b.f) : (a.f > b.f) - (a.f < b.f);
    } else {
        for (; a.scale < b.scale; a.scale++) a.i *= 10;
        for (; b.scale < a.scale; b.scale++) b.i *= 10;
        s = (a.i > b.i) - (a.i < b.i);
    }
    const bool so[] = { s > 0, s >= 0, s < 0, s <= 0, s == 0, s != 0 };
    v.i = nan ? x->col == BRW_OP_NE : so[x->col];
    return v;
}

/* The value of step i. `want`: as a double. */
static part part_of(const plan *p, const table *const *t, int i, const joined_row *row, bool want)
{
    if (p->e[i].op >= BRW_X_CMP) return test_of(p, t, i, row);
    const brw_expr *x = &p->e[i];
    bool f = p->flt[i] || (want && (x->op <= BRW_X_NULL || x->op == BRW_X_IF));
    part v = { 0 }, b = { 0 };
    val c = { .kind = V_INT, .i = x->i64, .scale = x->col };
    switch (x->op) {
    case BRW_X_COL:
        c = joined_value(t, row, x->table, x->col);
        v.null = c.kind == V_NULL;
        if (v.null) return v;
        if (c.kind == V_STR) v.s = c.s;
        else if (f) v.f = as_double(&c);
        else { v.i = c.i; v.scale = c.scale; v.bad = !in_int64(v.i); if (v.bad) v.i = 0; }
        return v;
    case BRW_X_CONST: v.f = x->value; return v;
    case BRW_X_DEC: v.i = x->i64; v.scale = x->col; v.f = as_double(&c); return v;
    case BRW_X_NULL: v.null = true; return v;
    case BRW_X_STR: v.s = brw_sv_make(x->str.p, x->str.len); return v;
    case BRW_X_IF:
        v = part_of(p, t, passes(t[x->table], row->of[x->table], x->preds, x->npreds) != (x->col == 1) ? p->a[i] : p->b[i], row, f);
        if (!f && !v.null && !p->text[i]) raise_part(&v, p->scale[i]);
        return v;
    case BRW_X_TYPE:
        v = part_of(p, t, p->a[i], row, f);
        if (!f && !v.null) check_type(&v, x->type, p->fmt[p->a[i]]);
        break;
    case BRW_X_BYTES: case BRW_X_CHARS:
        v = part_of(p, t, p->a[i], row, false);
        for (uint32_t k = 0; !v.null && k < v.s.len; k++) v.i += x->op == BRW_X_BYTES || (brw_sv_data(&v.s)[k] & 0xc0) != 0x80;
        break;
    case BRW_X_IDIV: case BRW_X_MOD: {
        v = part_of(p, t, p->a[i], row, false);
        int64_t q = x->col ? (int64_t)v.i / x->i64 : down_div((int64_t)v.i, x->i64);
        v.i = x->op == BRW_X_IDIV ? q : v.i - (brw_i128)q * x->i64;
        break;
    }
    case BRW_X_MONTHS: case BRW_X_MONTH_START: {
        v = part_of(p, t, p->a[i], row, false);
        int64_t most = x->op == BRW_X_MONTHS ? INT64_C(1) << 40 : INT64_C(1) << 35;
        if (v.i < -most || v.i > most) { v.bad = true; v.i = 0; }
        v.i = x->op == BRW_X_MONTHS ? month_of_day((int64_t)v.i) : day_of_month((int64_t)v.i);
        break;
    }
    default:
        v = part_of(p, t, p->a[i], row, f);
        b = part_of(p, t, p->b[i], row, f);
        v.null |= b.null;
        v.bad |= b.bad;
        if (f) { v.f = x->op == BRW_X_ADD ? v.f + b.f : x->op == BRW_X_SUB ? v.f - b.f : x->op == BRW_X_MUL ? v.f * b.f : v.f / b.f; return v; }
        if (v.null) return v;
        if (x->op == BRW_X_MUL) { v.i *= b.i; v.scale += b.scale; }
        else {
            raise_part(&v, p->scale[i]);
            raise_part(&b, p->scale[i]);
            v.i = x->op == BRW_X_ADD ? v.i + b.i : v.i - b.i;
        }
        v.bad |= b.bad || !in_int64(v.i);
        if (v.bad) v.i = 0;
    }
    if (v.bad) v.i = 0;
    if (want && !f) v.f = (double)(int64_t)v.i;
    return v;
}

static val evaluate(const table *const *t, const plan *p, const joined_row *row, bool *over)
{
    if (!p->e) return joined_value(t, row, p->table, p->col);
    int last = p->n - 1;
    if (p->refused) return (val){ .kind = V_NULL };
    part v = part_of(p, t, last, row, false);
    if (v.null) return (val){ .kind = V_NULL };
    *over |= v.bad;
    if (p->text[last]) return (val){ .kind = V_STR, .s = v.s };
    if (p->flt[last]) return (val){ .kind = V_FLOAT, .f = v.f };
    return (val){ .kind = V_INT, .dec = p->dec[last], .scale = p->scale[last], .i = v.i };
}

static void add_row(evaluator *e, const joined_row *row)
{
    const brw_query *q = e->q;
    val key[8];
    for (int k = 0; k < q->nkeys; k++) key[k] = evaluate(e->t, &e->key[k], row, &e->overflow);
    group *g = find_group(e, key);
    for (int i = 0; i < q->naggs; i++) {
        acc *a = &g->acc[i];
        if (q->aggs[i].kind == BRW_AGG_COUNT_STAR) { a->count++; continue; }
        val v = evaluate(e->t, &e->agg[i], row, &e->overflow);
        if (v.kind == V_NULL) continue;
        if (q->aggs[i].kind == BRW_AGG_COUNT_DISTINCT) {
            if (a->nseen == a->cap) {
                val *more = mem((a->cap = 2 * a->cap + 8) * sizeof *more);
                if (a->nseen) memcpy(more, a->seen, a->nseen * sizeof *more);
                free(a->seen);
                a->seen = more;
            }
            a->seen[a->nseen++] = v;
            continue;
        }
        if (a->count++ == 0) a->min = a->max = v;
        if (compare(&v, &a->min) < 0) a->min = v;
        if (compare(&v, &a->max) > 0) a->max = v;
        if (v.kind == V_INT) a->sum += v.i;
        if (v.kind == V_FLOAT) {        /* rows that are alike may all lose the same bits */
            double next = a->fsum + v.f;
            if (isfinite(next)) a->lost += fabs(a->fsum) >= fabs(v.f) ? a->fsum - next + v.f : v.f - next + a->fsum;
            a->fsum = next;
            a->size += fabs(v.f);
        }
    }
}

static int value_order(const void *a, const void *b) { return compare(a, b); }

static val finish(const acc *a, int kind, bool *overflow)
{
    val v = { .kind = V_INT, .i = a->count };
    if (kind == BRW_AGG_COUNT_DISTINCT) {
        if (a->nseen) qsort(a->seen, a->nseen, sizeof *a->seen, value_order);
        for (size_t i = 0; i < a->nseen; i++) v.i += i == 0 || compare(&a->seen[i], &a->seen[i - 1]) != 0;
        free(a->seen);
        return v;
    }
    if (kind == BRW_AGG_COUNT_STAR || kind == BRW_AGG_COUNT) return v;
    if (a->count == 0) return (val){ .kind = V_NULL };
    if (kind == BRW_AGG_MIN) return a->min;
    if (kind == BRW_AGG_MAX) return a->max;
    bool ints = a->min.kind == V_INT;
    if (kind == BRW_AGG_AVG) return (val){ .kind = V_FLOAT, .f = ints ? (double)a->sum / ((double)a->count * brw_pow10[a->min.scale]) : (a->fsum + a->lost) / (double)a->count };
    if (!ints) return (val){ .kind = V_FLOAT, .f = a->fsum + a->lost };
    *overflow |= !a->min.dec && !in_int64(a->sum);
    v.dec = a->min.dec;
    v.scale = a->min.scale;
    v.i = a->sum;
    return v;
}

static const brw_query *sort_query;        /* for the comparison below: by its order, or by keys only */
static int sort_by;
static int row_order(const void *a, const void *b)
{
    const val *x = a, *y = b;
    int c = 0;
    for (int i = 0; c == 0 && i < sort_by; i++) {
        const brw_order *o = &sort_query->order[i];
        bool null = x[o->col].kind == V_NULL || y[o->col].kind == V_NULL;
        c = compare(&x[o->col], &y[o->col]);
        if (o->flags & (null ? BRW_ORDER_NULLS_FIRST : BRW_ORDER_DESC)) c = -c;
    }
    for (int k = 0; c == 0 && k < sort_query->nkeys; k++) c = compare(&x[k], &y[k]);
    return c;
}
static void sort_rows(const brw_query *q, val *cell, size_t n, int by)
{
    sort_query = q;
    sort_by = by;
    qsort(cell, n, (size_t)(q->nkeys + q->naggs + 1) * sizeof *cell, row_order);
}

/* Whether a row satisfies all conditions. Row -1 has only nulls. */
/* For the conditions of a query: whether one has a number that does not fit, or too many digits. */
static bool open_condition, refused_condition;

/* The value of a condition that is calculated: 0, 1 when it is open, or 2. */
static int calculated(const table *const *t, const joined_row *row, const brw_expr *e, int n)
{
    plan p = plan_of(t, e, n, 0, -1);
    refused_condition |= p.no[p.n - 1];
    if (p.no[p.n - 1]) return 0;
    part v = part_of(&p, t, p.n - 1, row, false);
    open_condition |= v.bad;
    for (int i = 0; i < n; i++) if (e[i].op == BRW_X_IF) passes(t[e[i].table], row->of[e[i].table], e[i].preds, e[i].npreds);       /* see look_at_ifs */
    return v.null ? 1 : 2 * (int)v.i;
}

static bool passes(const table *t, int64_t row, const brw_pred *p, int n)
{
    int value[MOST_PREDS], depth = 0, all = 2;
    for (int i = 0; i < n; i++) {
        if (p[i].op == BRW_OP_TRUE) { value[depth++] = calculated(&t, &(joined_row){ { (int32_t)row } }, p[i].expr, p[i].nexpr); continue; }
        if (p[i].op >= BRW_OP_AND) { depth = join_values(&p[i], value, depth); continue; }
        const column *c = &t->col[p[i].col];
        bool about_null = p[i].op == BRW_OP_IS_NULL || p[i].op == BRW_OP_NOT_NULL;
        if (row < 0) { value[depth++] = about_null ? 2 * (p[i].op == BRW_OP_IS_NULL) : 1; continue; }
        value[depth++] = value_at(c, (size_t)row).kind == V_NULL && !about_null ? 1 : 2 * satisfies(c, (size_t)row, &p[i]);
    }
    for (int i = 0; i < depth; i++) all = value[i] < all ? value[i] : all;
    return all == 2;
}

typedef struct { joined_row *row; size_t n, cap; } joined_rows;

static void put_row(joined_rows *to, joined_row row)
{
    if (to->n == to->cap) {
        to->row = realloc(to->row, (to->cap = 2 * to->cap + 64) * sizeof row);
        NEED(to->row, "memory");
    }
    to->row[to->n++] = row;
}

/* Whether the pairs of columns after the first are equal. */
static bool more_match(const table *const *t, const brw_join *join, int j, const joined_row *a, const joined_row *b)
{
    for (int i = 0; i < join->nmore; i++) {
        val x = joined_value(t, a, join->table, join->more[2 * i]), y = joined_value(t, b, j, join->more[2 * i + 1]);
        if (x.kind == V_NULL || y.kind == V_NULL || compare(&x, &y) != 0) return false;
    }
    return true;
}

/* The rows of a table that satisfy its conditions, joined to all that is joined to it. */
static joined_rows rows_of_table(const brw_query *q, const table *const *t, int table, size_t *passed)
{
    joined_rows rows = { 0 };
    for (size_t i = 0; i < t[table]->n; i++) {
        joined_row row;
        for (int k = 0; k < MOST_TABLES; k++) row.of[k] = k == table ? (int32_t)i : -1;
        if (passes(t[table], (int64_t)i, table ? q->joins[table - 1].preds : q->preds, table ? q->joins[table - 1].npreds : q->npreds)) put_row(&rows, row);
    }
    if (passed) *passed = rows.n;
    for (int j = 1; j <= q->njoins; j++) {
        const brw_join *join = &q->joins[j - 1];
        if (join->table != table) continue;
        joined_rows other = rows_of_table(q, t, j, NULL), next = { 0 };
        val *key = mem(other.n * sizeof *key);
        bool nulls = false;
        for (size_t b = 0; b < other.n; b++) {
            key[b] = joined_value(t, &other.row[b], j, join->key);
            nulls |= key[b].kind == V_NULL;
        }
        for (size_t a = 0; a < rows.n; a++) {
            val k = joined_value(t, &rows.row[a], table, join->col);
            bool found = false;
            for (size_t b = 0; b < other.n && k.kind != V_NULL; b++) {
                if (key[b].kind == V_NULL || compare(&k, &key[b]) != 0 || !more_match(t, join, j, &rows.row[a], &other.row[b])) continue;
                found = true;
                if (join->kind > BRW_JOIN_LEFT) break;
                joined_row both = rows.row[a];
                for (int i = 0; i < MOST_TABLES; i++) if (other.row[b].of[i] >= 0) both.of[i] = other.row[b].of[i];
                put_row(&next, both);
            }
            bool alone = join->kind == BRW_JOIN_LEFT || join->kind == BRW_JOIN_ANTI || (join->kind == BRW_JOIN_NOT_IN && (other.n == 0 || (k.kind != V_NULL && !nulls)));
            if (found ? join->kind == BRW_JOIN_SEMI : alone) put_row(&next, rows.row[a]);
        }
        free(key);
        free(other.row);
        free(rows.row);
        rows = next;
    }
    return rows;
}

/* The conditions of an IF are tested before the joins, for all rows that satisfy the conditions on their own table. So they may have a
 * number that does not fit although the row is not in the result, or another IF does not choose this one. */
static void look_at_ifs(const brw_query *q, const table *const *t, const brw_expr *e, int n)
{
    for (int i = 0; e && i < n; i++) {
        if (e[i].op != BRW_X_IF) continue;
        int k = e[i].table;
        for (size_t row = 0; row < t[k]->n; row++)
            if (passes(t[k], (int64_t)row, k ? q->joins[k - 1].preds : q->preds, k ? q->joins[k - 1].npreds : q->npreds)) passes(t[k], (int64_t)row, e[i].preds, e[i].npreds);
    }
}

/* The rows have one cell more: the magnitude of what was added up, as a tolerance. */
static answer solve(const brw_query *q, const table *const *t)
{
    answer r = { .ncols = q->nkeys + q->naggs };
    open_condition = refused_condition = false;
    joined_rows rows = rows_of_table(q, t, 0, &r.passed);
    size_t all = rows.n;
    for (size_t i = rows.n = 0; i < all && q->nwhere; i++) if (calculated(t, &rows.row[i], q->where, q->nwhere) == 2) rows.row[rows.n++] = rows.row[i];
    if (!q->nwhere) rows.n = all;
    for (int i = 0; i < q->njoins; i++) {
        bool inner = true;
        for (int k = i + 1; k > 0; k = q->joins[k - 1].table) inner &= q->joins[k - 1].kind == BRW_JOIN_INNER;
        r.refusable |= q->joins[i].nmore && !inner;
    }
    evaluator e = { .q = q, .t = t, .cap = rows.n + 1, .slots = 2 * rows.n + 3 };
    e.g = mem(e.cap * sizeof *e.g);
    e.slot = mem(e.slots * sizeof *e.slot);
    if (q->nkeys == 0) find_group(&e, NULL);
    for (int k = 0; k < q->nkeys; k++) e.key[k] = plan_of(t, q->keys[k].expr, q->keys[k].nexpr, q->keys[k].table, q->keys[k].col);
    for (int i = 0; i < q->naggs; i++) e.agg[i] = plan_of(t, q->aggs[i].expr, q->aggs[i].nexpr, q->aggs[i].table, q->aggs[i].col);
    for (size_t i = 0; i < rows.n; i++) add_row(&e, &rows.row[i]);
    free(rows.row);
    r.overflow = e.overflow;
    look_at_ifs(q, t, q->where, q->nwhere);
    for (int k = 0; k < q->nkeys; k++) look_at_ifs(q, t, q->keys[k].expr, q->keys[k].nexpr);
    for (int i = 0; i < q->naggs; i++) look_at_ifs(q, t, q->aggs[i].expr, q->aggs[i].nexpr);
    r.open = open_condition || refused_condition;
    for (int i = 0; i < 8; i++) r.overflow |= e.key[i].refused || e.agg[i].refused;
    r.cell = mem(e.n * (size_t)(r.ncols + 1) * sizeof *r.cell);
    for (size_t g = 0; g < e.n; g++) {
        val *to = r.cell + g * (size_t)(r.ncols + 1);
        for (int k = 0; k < q->nkeys; k++) to[k] = e.g[g].key[k];
        for (int i = 0; i < q->naggs; i++) {
            to[q->nkeys + i] = finish(&e.g[g].acc[i], q->aggs[i].kind, &r.overflow);
            to[r.ncols].f = fmax(to[r.ncols].f, isfinite(e.g[g].acc[i].size) ? e.g[g].acc[i].size : 0);
        }
        free(e.g[g].key);
        free(e.g[g].acc);
    }
    sort_rows(q, r.cell, e.n, q->norder);
    r.n = q->limit >= 0 && (size_t)q->limit < e.n ? (size_t)q->limit : e.n;
    free(e.g);
    free(e.slot);
    return r;
}

/* ---- reading a result ---- */

static val cell_of(const struct ArrowArray *a, const char *format, size_t row)
{
    val v = { .kind = V_NULL };
    brw_col type;
    NEED(brw_col_parse(format, &type) == 0, "%s", brw_last_error());
    if (type.is_null) { CHECK(a->n_buffers == 0 && a->null_count == a->length, "a column of nulls"); return v; }
    const uint8_t *bits = a->buffers[0], *data = a->buffers[1];
    if (bits && !(bits[row / 8] >> (row % 8) & 1)) return v;
    if (type.cls == BRW_CLS_STR) {
        const int32_t *off = a->buffers[1];
        v.kind = V_STR;
        v.s = brw_sv_make((const uint8_t *)a->buffers[2] + off[row], (size_t)(off[row + 1] - off[row]));
        return v;
    }
    if (type.width >= 16) {
        v = (val){ .kind = V_INT, .dec = true, .scale = type.scale };
        memcpy(&v.i, data + row * type.width, 16);
        if (type.width == 32) CHECK(memcmp(data + row * 32 + 16, (int64_t[2]){ v.i < 0 ? -1 : 0, v.i < 0 ? -1 : 0 }, 16) == 0, "the high half");
        return v;
    }
    uint64_t x = 0;
    if (type.width) memcpy(&x, data + row * type.width, type.width); else x = data[row / 8] >> (row % 8) & 1;
    column one = { .format = format, .type = type, .num = &x };
    uint64_t wide = type.is_signed ? to_type(&one, (int64_t)x) : x;
    one.num = &wide;
    return value_at(&one, 0);
}

static bool close_enough(const val *a, const val *b, double size)
{
    if (a->kind != b->kind || a->dec != b->dec || a->scale != b->scale) return false;
    if (a->kind != V_FLOAT || compare(a, b) == 0) return compare(a, b) == 0;
    return fabs(a->f - b->f) <= 1e-12 * size + 1e-300;
}

static void print_val(const val *v)
{
    if (v->kind == V_NULL) printf("null ");
    else if (v->kind == V_INT) printf("%lld ", (long long)v->i);
    else if (v->kind == V_FLOAT) printf("%.17g ", v->f);
    else printf("'%.*s' ", (int)v->s.len, brw_sv_data(&v->s));
}

static const brw_file *file_of(const brw_query *q, int table) { return table ? q->joins[table - 1].file : q->file; }

static void describe_expr(const brw_query *q, const char *kind, int i, const brw_expr *x, int n)
{
    static const char *const NAME[] = { "col", "const", "+", "-", "*", "/", "dec", "null", "div", "mod", "months", "month_start", "bytes", "chars", "if", "str", "type", "cmp", "and", "or" };
    if (x) printf(" %s %d:", kind, i);
    for (const brw_expr *e = x; x && e < x + n; e++) {
        printf(" %s", NAME[e->op]);
        if (e->op == BRW_X_COL) printf("(table %d, %d %s)", e->table, e->col, brw_col_format(file_of(q, e->table), (uint32_t)e->col));
        if (e->op == BRW_X_CONST) printf("(%.17g)", e->value);
        if (e->op == BRW_X_DEC || e->op == BRW_X_IDIV || e->op == BRW_X_MOD) printf("(%lld, %d)", (long long)e->i64, e->col);
        if (e->op == BRW_X_CMP) printf("(op %d%s)", e->col, e->i64 ? ", NaN is the largest" : "");
        if (e->op == BRW_X_TYPE) printf("(%s)", e->type);
        if (e->op == BRW_X_STR) printf("(%d bytes)", (int)e->str.len);
        if (e->op == BRW_X_IF) printf("(%d conditions on table %d%s)", e->npreds, e->table, e->col ? ", the second" : "");
    }
}

static void describe(const brw_query *q)
{
    printf("  query: threads %d, flags %u, limit %lld;", q->nthreads, q->flags, (long long)q->limit);
    for (int i = 0; i < q->norder; i++) printf(" order(%d, flags %d)", q->order[i].col, q->order[i].flags);
    for (int i = 0; i < q->npreds; i++) printf(" pred(%s %s op %d, %d values)", brw_col_name(q->file, (uint32_t)q->preds[i].col), brw_col_format(q->file, (uint32_t)q->preds[i].col), q->preds[i].op, q->preds[i].nvals);
    for (int i = 0; i < q->nkeys; i++) if (!q->keys[i].expr) printf(" key(table %d, %d %s)", q->keys[i].table, q->keys[i].col, brw_col_format(file_of(q, q->keys[i].table), (uint32_t)q->keys[i].col));
    for (int i = 0; i < q->naggs; i++) printf(" agg(%d of table %d, %d %s)", q->aggs[i].kind, q->aggs[i].table, q->aggs[i].col, q->aggs[i].col >= 0 ? brw_col_format(file_of(q, q->aggs[i].table), (uint32_t)q->aggs[i].col) : "");
    for (int i = 0; i < q->nkeys; i++) describe_expr(q, "key", i, q->keys[i].expr, q->keys[i].nexpr);
    for (int i = 0; i < q->naggs; i++) describe_expr(q, "agg", i, q->aggs[i].expr, q->aggs[i].nexpr);
    for (int i = 0; i < q->njoins; i++) {
        const brw_join *j = &q->joins[i];
        printf(" join(%s table %d, %d %s = %d, %d pairs more, %d rows, %d preds)", (const char *[]){ "inner", "left", "semi", "anti", "not in" }[j->kind], j->table, j->col, brw_col_format(j->file, (uint32_t)j->key), j->key, j->nmore,
               (int)brw_num_rows(j->file), j->npreds);
    }
    for (int i = 0; i < q->npreds; i++) if (q->preds[i].op == BRW_OP_TRUE) describe_expr(q, "pred", i, q->preds[i].expr, q->preds[i].nexpr);
    for (int i = 0; i < q->njoins; i++)
        for (int k = 0; k < q->joins[i].npreds; k++) {
            const brw_pred *p = &q->joins[i].preds[k];
            const brw_query own = { .file = q->joins[i].file };
            if (p->op == BRW_OP_TRUE) { printf(" on join %d", i); describe_expr(&own, "pred", k, p->expr, p->nexpr); }
            else if (p->op < BRW_OP_AND) printf(" on join %d pred %d: %s op %d", i, k, brw_col_format(q->joins[i].file, (uint32_t)p->col), p->op);
        }
    if (q->nwhere) describe_expr(q, "where", 0, q->where, q->nwhere);
    printf("\n");
}

static size_t done, refused, open_ones;         /* queries that gave a result, and that did not */
static brw_query_stats st;          /* of the last query */

/* Run q and compare. Returns the cells in order, for a comparison between runs. */
static val *run_and_check(const brw_query *q, const answer *want, struct ArrowArray *out)
{
    struct ArrowSchema schema;
    int before = failures, nc = want->ncols;
    int bad = brw_query_run(q, out, &schema, &st);
    if (bad && want->refusable && strstr(brw_last_error(), "is not below a join of another kind")) { refused++; return NULL; }
    CHECK(bad ? want->overflow || want->open : !want->overflow, "%s", bad ? brw_last_error() : "no error");
    done += !bad;
    open_ones += bad && !want->overflow;
    if (bad) {
        CHECK((strstr(brw_last_error(), "fit into") || strstr(brw_last_error(), "digits") || strstr(brw_last_error(), "calendar")) && !out->release && !schema.release, "%s", brw_last_error());
        if (failures != before) describe(q);
        return NULL;
    }
    CHECK(out->n_children == nc && schema.n_children == nc, "columns");
    CHECK(st.rows_passed == want->passed || q->file == NULL, "%llu rows passed, not %llu", (unsigned long long)st.rows_passed, (unsigned long long)want->passed);
    CHECK(st.rgs_total == brw_num_rgs(q->file) && (!(q->flags & BRW_Q_NO_ZONEMAP) || st.rgs_pruned == 0) && st.rows_scanned <= brw_num_rows(q->file), "statistics");
    size_t n = (size_t)out->length;
    CHECK(n == want->n, "%zu rows, not %zu", n, want->n);
    val *cell = mem(n * (size_t)(nc + 1) * sizeof *cell);
    for (int c = 0; c < nc; c++) {
        CHECK(out->children[c]->length == out->length, "length");
        for (size_t i = 0; i < n; i++) cell[i * (size_t)(nc + 1) + (size_t)c] = cell_of(out->children[c], schema.children[c]->format, i);
    }
    if (n == want->n) {
        if (q->norder == 0 && q->limit < 0 && n > 16384) sort_rows(q, cell, n, 0);       /* fewer are in order */
        for (size_t i = 0; i < n && failures - before < 3; i++) {
            const val *a = cell + i * (size_t)(nc + 1), *b = want->cell + i * (size_t)(nc + 1);
            for (int c = 0; c < nc; c++) {
                if (close_enough(&a[c], &b[c], b[nc].f)) continue;
                CHECK(false, "row %zu, column %d", i, c);
                printf("    got ");
                for (int k = 0; k < nc; k++) print_val(&a[k]);
                printf("\n   want ");
                for (int k = 0; k < nc; k++) print_val(&b[k]);
                printf("\n");
                break;
            }
        }
    }
    if (failures != before) describe(q);
    schema.release(&schema);
    return cell;
}

/* Let threads share everything that they can, block by block, or only what pays. */
static void share_all(bool on)
{
    brw_help_ns = on ? 0 : 100000;
    brw_piece = on ? 1 : 16;
}

/* Run q on more threads, and compare with the cells that it gave on one, to the last bit. */
static void check_threads(brw_query *q, int threads, const answer *want, const val *one)
{
    struct ArrowArray out;
    const brw_query_stats alone = st;
    q->nthreads = threads;
    val *many = run_and_check(q, want, &out);
    CHECK(!many || memcmp(&st, &alone, sizeof st) == 0, "statistics on %d threads: %llu bytes, not %llu", threads, (unsigned long long)st.bytes_touched, (unsigned long long)alone.bytes_touched);
    for (size_t k = 0; one && many && k < want->n * (size_t)(want->ncols + 1); k++) {
        bool same = one[k].kind == many[k].kind && one[k].i == many[k].i && (one[k].kind != V_FLOAT || brw_f64_bits(one[k].f) == brw_f64_bits(many[k].f));
        CHECK(same, "cell %zu depends on the threads: %.17g, %.17g", k, one[k].f, many[k].f);
        if (!same) { describe(q); break; }
    }
    if (many) out.release(&out);
    free(many);
}

/* The same query with one thread and with several, and with switches. */
static void check_query(brw_query *q, const table *const *t)
{
    answer want = solve(q, t);
    static const uint32_t FLAGS[] = { 0, 0, 1, 2, 4, 8, 3, 6, 12, 15 };
    static const int THREADS[] = { 2, 3, 5, 8, 16 };
    uint32_t some = (uint32_t)below(16);
    for (size_t i = 0; i < sizeof FLAGS / sizeof *FLAGS + 1; i++) {
        struct ArrowArray out;
        q->flags = i < sizeof FLAGS / sizeof *FLAGS ? FLAGS[i] : some;
        if (i > 1 && i % 3 != rnd() % 3) continue;
        q->nthreads = 1;
        val *one = run_and_check(q, &want, &out);
        if (i == 0) check_threads(q, 8, &want, one);
        share_all(true);
        for (int k = 0; i == 0 && k < 5; k++) check_threads(q, THREADS[k], &want, one);
        if (i > 0) check_threads(q, THREADS[below(5)], &want, one);
        share_all(false);
        if (one) out.release(&out);
        free(one);
    }
    free(want.cell);
}

/* ---- random queries ---- */

static const char *const FORMATS[] = { "l", "u", "i", "g", "s", "z", "L", "f", "b", "tdD", "c", "tsu:UTC", "I", "ttn", "C", "S", "tdm",
                                       "d:15,2", "n", "d:9,4,32", "d:20,0", "d:18,6,64", "d:40,2,256" };
#define NFORMATS (sizeof FORMATS / sizeof *FORMATS)

static table random_table(size_t ncols, size_t n)
{
    table t = { mem(ncols * sizeof(column)), ncols, n };
    for (size_t c = 0; c < ncols; c++) {
        int nulls = below(2) ? 0 : (int)below(5);
        snprintf(t.col[c].name, sizeof t.col[c].name, "c%zu", c);
        random_column(&t.col[c], FORMATS[c < NFORMATS && below(4) ? c : below(NFORMATS)], n, (int)below(KIND_COUNT), nulls);
    }
    return t;
}

/* Room for the constants of a predicate. */
typedef struct { int64_t i[20]; double f[20]; brw_bytes s[20]; uint8_t bytes[20][48]; } constants;

static void random_pred(const table *t, int32_t col, brw_pred *p, constants *k)
{
    const column *c = &t->col[col];
    int op = (int)below(is_str(c) ? 13 : 10);
    if (!is_str(c) && op >= 8) op += 3;
    int n = op == BRW_OP_IN ? (int)below(20) : op == BRW_OP_BETWEEN ? 2 : op >= BRW_OP_IS_NULL ? 0 : 1;
    *p = (brw_pred){ .col = col, .op = op, .nvals = n, .i64 = k->i, .f64 = k->f, .str = k->s };
    for (int i = 0; i < n; i++) {
        size_t row = t->n ? below(t->n) : 0;
        int64_t shift = (int64_t)below(3) - 1;
        if (t->n == 0) { k->i[i] = shift; k->f[i] = 0.5; k->s[i] = (brw_bytes){ k->bytes[i], 1 }; continue; }
        if (is_str(c)) {
            const brw_sv *s = &c->str[row];
            size_t from = op == BRW_OP_CONTAINS || op == BRW_OP_NOT_CONTAINS ? below(s->len + 1) : 0, len = s->len - from;
            if (op >= BRW_OP_PREFIX) len = below(len + 1);
            memcpy(k->bytes[i], brw_sv_data(s) + from, len);
            k->s[i] = (brw_bytes){ k->bytes[i], len };
        } else if (is_f64(c) || is_f32(c)) {
            k->f[i] = (is_f64(c) ? brw_bits_f64(c->num[row]) : brw_bits_f32(c->num[row])) + (double)shift / 4;
        } else {
            k->i[i] = (int64_t)(c->num[row] + (uint64_t)shift);
        }
    }
    if (op == BRW_OP_BETWEEN && !is_str(c) && k->i[0] > k->i[1] && below(4) && !is_u64(c)) { int64_t x = k->i[0]; k->i[0] = k->i[1]; k->i[1] = x; }
    if (op == BRW_OP_BETWEEN && k->f[0] > k->f[1] && below(4)) { double x = k->f[0]; k->f[0] = k->f[1]; k->f[1] = x; }
}

typedef struct expression expression;
static expression *random_test(const table *t);
static bool plain_tests;        /* an IF inside of a comparison is not possible in the conditions of an IF on a joined table */
static brw_expr *steps_of(const expression *x, int *n);

/* Conditions on up to `tests` columns, half the time joined. Returns their number. */
static int random_preds(const table *t, brw_pred *p, constants *k, int tests)
{
    int n = 0, depth = 0;
    bool joined = below(2);
    for (int i = 0; i < tests; i++) {
        expression *x = below(4) ? NULL : random_test(t);
        if (x) { p[n] = (brw_pred){ .op = BRW_OP_TRUE }; p[n].expr = steps_of(x, &p[n].nexpr); n++; }
        else random_pred(t, (int32_t)below(t->ncols), &p[n++], &k[i]);
        depth++;
        while (joined && below(2) && n < MOST_PREDS - tests) {
            p[n] = random_join(depth);
            depth -= p[n++].nvals - 1;
        }
    }
    return n;
}

/* ---- random expressions ---- */

struct expression {
    brw_expr e[MOST_STEPS];
    int n, nconds;
    bool binary;                /* an IF cannot mix text and binary data */
    brw_pred preds[2][MOST_PREDS];
    constants consts[2][3];
};
static brw_expr *steps_of(const expression *x, int *n) { *n = x->n; return (brw_expr *)x->e; }

enum { WANT_INT, WANT_NUMBER, WANT_TEXT, WANT_TIME };
static const table *const *leaf_table;         /* the tables whose columns an expression may have, and their numbers */
static const int *leaf_of;
static size_t nleaves;
static size_t exact_exprs, float_exprs, text_exprs, time_exprs;       /* of each kind that were made */

/* A column of table t that is of this kind, or -1. */
static int32_t column_of(const table *t, int want, bool binary)
{
    for (int tries = 0; tries < 60; tries++) {
        size_t c = below(t->ncols);
        const column *k = &t->col[c];
        bool number = is_number(k), flt = is_f64(k) || is_f32(k);
        if (number && !flt && !k->exact && below(8)) continue;         /* or most would overflow */
        if (want == WANT_INT ? number && !flt && !k->type.is_dec : want == WANT_NUMBER ? number : want == WANT_TEXT ? is_str(k) && (k->format[0] == 'z') == binary : !number && !is_str(k)) return (int32_t)c;
    }
    return -1;
}

static void put_step(expression *x, brw_expr e) { x->e[x->n++] = e; }

static void random_part(const table *t, expression *x, int want, int depth);

static void random_if(const table *t, expression *x, int want, int depth)
{
    static const brw_pred ALWAYS[1];
    int k = x->nconds++, on = nleaves && below(3) ? leaf_of[below(nleaves)] : 0;
    random_part(t, x, want, depth);
    if (want != WANT_TIME && below(3)) random_part(t, x, want, depth);
    else put_step(x, (brw_expr){ .op = BRW_X_NULL });
    bool plain = plain_tests;
    plain_tests |= on != 0;
    int n = random_preds(on ? leaf_table[on] : t, x->preds[k], x->consts[k], (int)below(4));
    plain_tests = plain;
    put_step(x, (brw_expr){ .op = BRW_X_IF, .col = (int32_t)below(2), .preds = n ? x->preds[k] : ALWAYS, .npreds = n, .table = on });
}

static void random_leaf(const table *t, expression *x, int want)
{
    static uint8_t WORDS[] = "a watermel\xc3\xb3n, \xe2\x82\xac 5 and more";
    int from = nleaves ? leaf_of[below(nleaves)] : 0;
    int32_t c = below(5) ? column_of(from ? leaf_table[from] : t, want, x->binary) : -1;
    if (c >= 0) put_step(x, (brw_expr){ .op = BRW_X_COL, .col = c, .table = from });
    else if (want == WANT_TEXT) put_step(x, (brw_expr){ .op = BRW_X_STR, .str = { WORDS, below(sizeof WORDS) } });
    else if (want == WANT_TIME) { put_step(x, (brw_expr){ .op = BRW_X_DEC, .i64 = (int64_t)below(30000) - 9000 }); put_step(x, (brw_expr){ .op = BRW_X_TYPE, .type = "tdD" }); }
    else if (want == WANT_NUMBER && below(3) == 0) put_step(x, (brw_expr){ .op = BRW_X_CONST, .value = (double)below(5) / 2 - 1 });
    else if (below(12) == 0) put_step(x, (brw_expr){ .op = BRW_X_NULL });
    else put_step(x, (brw_expr){ .op = BRW_X_DEC, .col = want == WANT_INT ? 0 : (int32_t)below(4), .i64 = (int64_t)below(400) - 100 });
}

static void random_part(const table *t, expression *x, int want, int depth)
{
    static const char *const INTS[] = { "c", "C", "s", "S", "i", "I", "l", "b" };
    static const int64_t BY[] = { 1, 2, 3, 7, 10, 60, 64, 1000, 86400, INT64_C(1) << 31, INT64_C(3600000000), INT64_C(1) << 62, INT64_MAX };
    if (depth == 0) { random_leaf(t, x, want); return; }
    if (below(5) == 0 && x->nconds < 2 && !(plain_tests && nleaves == 0)) { random_if(t, x, want, depth - 1); return; }
    if (want == WANT_TEXT || want == WANT_TIME) { random_leaf(t, x, want); return; }
    if (want == WANT_NUMBER && below(4) == 0) want = WANT_INT;
    int op = (int)below(want == WANT_INT ? 9 : 5);
    if (op < 4) {
        random_part(t, x, want, depth - 1);
        random_part(t, x, want, depth - 1);
        put_step(x, (brw_expr){ .op = op == 3 && want == WANT_INT ? BRW_X_ADD : BRW_X_ADD + op });
        return;
    }
    if (want == WANT_NUMBER) { random_part(t, x, want, depth - 1); put_step(x, (brw_expr){ .op = BRW_X_TYPE, .type = "g" }); return; }
    if (op == 7) { random_part(t, x, WANT_TEXT, depth - 1); put_step(x, (brw_expr){ .op = BRW_X_BYTES + (int)below(2) }); return; }
    bool time = op != 5 && below(3) == 0;
    random_part(t, x, time ? WANT_TIME : WANT_INT, depth - 1);
    if (time) put_step(x, (brw_expr){ .op = BRW_X_TYPE, .type = "l" });
    if (op == 5) put_step(x, (brw_expr){ .op = BRW_X_TYPE, .type = INTS[below(4) ? 6 : below(8)] });
    else if (op == 6) {
        put_step(x, (brw_expr){ .op = BRW_X_MONTHS });
        if (below(2)) put_step(x, (brw_expr){ .op = BRW_X_MONTH_START });
    } else put_step(x, (brw_expr){ .op = BRW_X_IDIV + (int)below(2), .col = (int32_t)below(2), .i64 = BY[below(13)] });
}

/* Two values of one kind, and how they are compared. */
static void random_comparison(const table *t, expression *x, int depth)
{
    static const int WANT[] = { WANT_INT, WANT_INT, WANT_NUMBER, WANT_NUMBER, WANT_TEXT, WANT_TIME };
    int want = WANT[below(6)], op = (int)below(6);
    if (want == WANT_TIME) {            /* the same type on both sides */
        int from = nleaves ? leaf_of[below(nleaves)] : 0;
        const table *on = nleaves ? leaf_table[from] : t;
        int32_t a = column_of(on, want, false), b = a;
        for (int32_t c = 0; a >= 0 && c < (int32_t)on->ncols; c++) if (c != a && !strcmp(on->col[c].format, on->col[a].format)) b = c;
        if (a < 0) want = WANT_INT;
        else { put_step(x, (brw_expr){ .op = BRW_X_COL, .col = a, .table = from }); put_step(x, (brw_expr){ .op = BRW_X_COL, .col = b, .table = from }); }
    }
    if (want != WANT_TIME) {
        x->binary = below(3) == 0;
        random_part(t, x, want, (int)below((size_t)depth));
        random_part(t, x, below(4) || want > WANT_NUMBER ? want : WANT_INT + WANT_NUMBER - want, (int)below((size_t)depth));
    }
    put_step(x, (brw_expr){ .op = BRW_X_CMP, .col = op, .i64 = (int64_t)below(2) });
}

static bool has_column(const expression *x)
{
    for (int i = 0; i < x->n; i++) if (x->e[i].op == BRW_X_COL) return true;
    return false;
}

/* The conditions of a query that are calculated. */
static expression pool[40];
static size_t pooled, tests_made, wheres_made;

/* A comparison of values of one table. */
static expression *random_test(const table *t)
{
    static int inside;
    if (inside == 2 || pooled == sizeof pool / sizeof *pool) return NULL;
    expression *x = &pool[pooled++];
    size_t leaves = nleaves;
    nleaves = 0;
    inside++;
    do {
        x->n = x->nconds = 0;
        random_comparison(t, x, 3);
    } while (!has_column(x));
    inside--;
    nleaves = leaves;
    tests_made++;
    return x;
}

/* A condition on the joined rows: comparisons, or an IF that is 1 or 0, with AND and OR. */
static expression *random_where(const table *t)
{
    expression *x = &pool[pooled++];
    int depth = 0;
    x->n = x->nconds = 0;
    for (int more = 1 + (int)below(3); more > 0 || depth > 1;) {
        if (more && (depth < 2 || below(2))) {
            int from = leaf_of[below(nleaves)];
            if (x->nconds < 2 && below(4) == 0) {
                plain_tests = from != 0;
                int k = x->nconds++, n = random_preds(leaf_table[from], x->preds[k], x->consts[k], 1 + (int)below(3));
                plain_tests = false;
                for (int i = 0; i < 2; i++) put_step(x, (brw_expr){ .op = BRW_X_DEC, .i64 = 1 - i });
                put_step(x, (brw_expr){ .op = BRW_X_IF, .col = (int32_t)below(2), .preds = x->preds[k], .npreds = n, .table = from });
            } else random_comparison(t, x, 2);
            more--;
            depth++;
        } else {
            put_step(x, (brw_expr){ .op = BRW_X_AND + (int)below(2) });
            depth--;
        }
    }
    wheres_made++;
    return x;
}

/* `sum`: it must be a number. Sets whether sums of it are exact. */
static int random_expr(const table *t, expression *x, bool sum, bool *exact)
{
    static const int WANT[] = { WANT_INT, WANT_INT, WANT_NUMBER, WANT_NUMBER, WANT_TEXT, WANT_TIME };
    int want = WANT[below(sum ? 4 : 6)];
    x->n = x->nconds = 0;
    x->binary = below(3) == 0;
    memset(x->consts, 0, sizeof x->consts);
    random_part(t, x, want, 1 + (int)below(3));
    if (want == WANT_INT && !sum && below(6) == 0) put_step(x, (brw_expr){ .op = BRW_X_TYPE, .type = below(2) ? "tdD" : "tsu:" });
    const plan p = plan_of(nleaves ? leaf_table : &t, x->e, x->n, 0, -1);
    *exact = !p.flt[x->n - 1];
    exact_exprs += *exact;
    float_exprs += !*exact;
    text_exprs += want == WANT_TEXT;
    time_exprs += want == WANT_TIME;
    return x->n;
}

/* Whether two columns can be a pair of a join. */
static bool go_together(const column *x, const column *y)
{
    if (x->type.cls != y->type.cls || is_f64(x) || is_f32(x) || is_f32(y) || x->type.is_bool != y->type.is_bool) return false;
    if (x->type.scale != y->type.scale || x->type.is_null || y->type.is_null) return false;
    return (x->format[0] != 't' && y->format[0] != 't') || !strcmp(x->format, y->format);
}

/* Up to four joins, each to the facts or to another joined table, with columns that go together. */
static int random_joins(const table **t, const table *dims, brw_file *const *files, brw_join *joins, brw_pred (*preds)[MOST_PREDS], constants (*consts)[4], int32_t (*pairs)[6])
{
    int n = 0;
    size_t rows = t[0]->n + 1;
    for (int more = (int)below(5); more > 0; more--) {
        int up = n == 0 || below(3) ? 0 : 1 + (int)below((size_t)n), which = (int)below(2);
        const table *dim = &dims[which];
        for (int tries = 0; tries < 50; tries++) {
            size_t a = below(t[up]->ncols), b = below(dim->ncols);
            const column *x = &t[up]->col[a], *y = &dim->col[b];
            if (!go_together(x, y)) continue;
            int kind = below(2) ? BRW_JOIN_INNER : (int)below(5);
            if (kind <= BRW_JOIN_LEFT && rows * (dim->n + 1) > 200000) kind += BRW_JOIN_SEMI;      /* all of them may match */
            if (kind <= BRW_JOIN_LEFT) rows *= dim->n + 1;
            joins[n] = (brw_join){ .file = files[which], .kind = kind, .table = up, .col = (int32_t)a, .key = (int32_t)b, .preds = preds[n] };
            joins[n].npreds = random_preds(dim, preds[n], consts[n], (int)below(4));
            joins[n].more = pairs[n];
            for (int k = 0; k < 20 && joins[n].nmore < 3 && kind != BRW_JOIN_NOT_IN && below(6); k++) {
                int32_t c = (int32_t)below(t[up]->ncols), e = (int32_t)below(dim->ncols);
                if (!go_together(&t[up]->col[c], &dim->col[e]) || !(t[up]->col[c].exact || below(4) == 0)) continue;
                pairs[n][2 * joins[n].nmore] = c;
                pairs[n][2 * joins[n].nmore++ + 1] = e;
            }
            t[++n] = dim;
            break;
        }
    }
    return n;
}

static void random_query(const table *facts, const table *dims, brw_file *f, brw_file *const *files)
{
    brw_pred preds[MOST_PREDS], join_preds[4][MOST_PREDS];
    static constants consts[4], join_consts[4][4];
    brw_key keys[4];
    brw_agg aggs[5];
    brw_join joins[4];
    static expression exprs[9];
    bool sortable[9];
    const table *t[MOST_TABLES] = { facts };
    int seen[MOST_TABLES] = { 0 };                      /* the tables whose columns can be used */
    brw_query q = { .file = f, .preds = preds, .keys = keys, .aggs = aggs, .joins = joins, .limit = -1 };
    int32_t pairs[4][6];
    memset(consts, 0, sizeof consts);
    memset(join_consts, 0, sizeof join_consts);
    pooled = nleaves = 0;
    q.npreds = random_preds(facts, preds, consts, (int)below(5));
    if (dims && below(3)) q.njoins = random_joins(t, dims, files, joins, join_preds, join_consts, pairs);
    leaf_table = t;
    leaf_of = seen;
    nleaves = 1;
    for (int i = 1; i <= q.njoins; i++) {
        bool open = false;
        for (size_t k = 0; k < nleaves; k++) open |= seen[k] == joins[i - 1].table;
        if (open && joins[i - 1].kind <= BRW_JOIN_LEFT) seen[nleaves++] = i;
    }
    if (pooled < 30 && below(3) == 0) q.where = steps_of(random_where(facts), &q.nwhere);
    q.nkeys = (int)below(4);
    for (int i = 0; i < q.nkeys; i++) {
        keys[i] = (brw_key){ .table = seen[below(nleaves)] };
        keys[i].col = (int32_t)below(t[keys[i].table]->ncols);
        sortable[i] = true;
        bool exact;
        if (below(4)) continue;
        keys[i] = (brw_key){ .col = -1 };
        keys[i].nexpr = random_expr(facts, &exprs[5 + i], false, &exact);
        keys[i].expr = exprs[5 + i].e;
    }
    q.naggs = (int)below(5) + (q.nkeys == 0);
    for (int i = 0; i < q.naggs; i++) {
        int kind = (int)below(7), n = 0, from = seen[below(nleaves)];
        size_t col = below(t[from]->ncols);
        const column *c = &t[from]->col[col];
        bool exact = c->exact || !(is_f64(c) || is_f32(c));
        if ((kind == BRW_AGG_SUM || kind == BRW_AGG_AVG) && !is_number(c)) kind = BRW_AGG_MIN;
        if (kind == BRW_AGG_SUM && c->type.width == 8 && !c->exact && below(8)) kind = BRW_AGG_AVG;      /* or most would overflow */
        if (kind != BRW_AGG_COUNT_STAR && below(3) == 0) n = random_expr(facts, &exprs[i], kind == BRW_AGG_SUM || kind == BRW_AGG_AVG, &exact);
        bool plain = kind != BRW_AGG_COUNT_STAR && !n;
        aggs[i] = (brw_agg){ .kind = kind, .col = plain ? (int32_t)col : -1, .table = plain ? from : 0, .expr = n ? exprs[i].e : NULL, .nexpr = n };
        if (n && i > 0 && aggs[i - 1].nexpr && below(3) == 0 && kind != BRW_AGG_SUM && kind != BRW_AGG_AVG) {     /* the same again */
            aggs[i].expr = aggs[i - 1].expr;
            aggs[i].nexpr = aggs[i - 1].nexpr;
        }
        sortable[q.nkeys + i] = exact || (kind != BRW_AGG_SUM && kind != BRW_AGG_AVG);
    }
    static brw_order order[3];
    int by = (int)below(4);
    if (q.nkeys + q.naggs == 0) { q.naggs = 1; aggs[0] = (brw_agg){ .kind = BRW_AGG_COUNT_STAR, .col = -1 }; sortable[0] = true; }
    for (q.order = order; by > 0; by--) {
        int at = (int)below((size_t)(q.nkeys + q.naggs));
        if (sortable[at]) order[q.norder++] = (brw_order){ .col = at, .flags = (int32_t)below(4) };
    }
    if (below(2)) q.limit = (int64_t)below(12);
    check_query(&q, t);
    nleaves = 0;
}

static int rounds = 60;
static size_t zstd_chunks;     /* in the files of test_random */

static void test_random(void)
{
    static const size_t SIZES[] = { 0, 1, 700, 1024, 2500, 5000, 9000 };
    for (int round = 0; round < rounds; round++) {
        table facts = random_table(NFORMATS, SIZES[round % 7]), dims[2] = { random_table(5, below(40)), random_table(NFORMATS, below(12)) };
        disable = below(2) ? 0 : (uint32_t)rnd() | 1u << BRW_ENC_DICT;       /* a dictionary mostly wins */
        disable &= (1u << BRW_ENC_COUNT) - 1;
        text = (int32_t)below(3);
        if (disable && text == BRW_TEXT_SMALL) disable = (disable | 1u << BRW_ENC_FSST) & ~(1u << BRW_ENC_ZSTD);
        uint32_t rg_rows = (uint32_t)(1 + below(4)) * 1024;
        bool parts = below(2), dim_parts = below(2);
        write_table(&facts, FACTS, rg_rows);
        brw_file *f = parts ? in_parts(&facts, FACTS, rg_rows) : brw_open(FACTS, 0);
        disable = below(2) ? 0 : 1u << BRW_ENC_DICT | 1u << BRW_ENC_FSST;
        text = disable ? BRW_TEXT_SMALL : BRW_TEXT_AUTO;
        write_table(&dims[0], DIM, 1024);
        write_table(&dims[1], DIM2, 1024);
        brw_file *d[2] = { dim_parts ? in_parts(&dims[0], DIM, 1024) : brw_open(DIM, 0), brw_open(DIM2, 0) };
        disable = 0;
        text = BRW_TEXT_AUTO;
        NEED(f && d[0] && d[1], "%s", brw_last_error());
        for (uint32_t i = 0; i < facts.ncols * brw_num_rgs(f); i++) {
            const brw_chunk *ch = brw_file_chunk(f, i / facts.ncols, i % facts.ncols);
            zstd_chunks += ch && ch->root && ch->root->enc == BRW_ENC_ZSTD;
        }
        /* Without room for text, a chunk with frames is for a single use. */
        brw_drop_cache(f);
        if (below(2)) { brw_file_keep_text(f, 0); brw_file_keep_text(d[0], 0); }
        for (int i = 0; i < 25; i++) random_query(&facts, dims, f, d);
        brw_close(f);
        table_free(&facts);
        for (int i = 0; i < 2; i++) { brw_close(d[i]); table_free(&dims[i]); }
    }
}

/* ---- errors in other threads ---- */

static bool fails(const brw_query *q, const char *why)
{
    struct ArrowArray a;
    struct ArrowSchema s;
    if (brw_query_run(q, &a, &s, NULL) == 0) { a.release(&a); s.release(&s); return false; }
    return strstr(brw_last_error(), why) && !a.release && !s.release;
}

static atomic_int until_none;       /* so many calls from now, there is no memory */
static atomic_bool for_good;        /* also for all calls after that one */
static bool none_left(void)
{
    if (atomic_load(&until_none) <= 0) return false;
    int left = atomic_fetch_sub(&until_none, 1);
    if (left > 1) return false;
    if (atomic_load(&for_good)) atomic_store(&until_none, 1);
    return left == 1 || atomic_load(&for_good);
}

/* The library calls these, as it is linked into the test. */
void *calloc(size_t n, size_t size)
{
    void *p = none_left() ? NULL : malloc(n * size);
    return p ? memset(p, 0, n * size) : NULL;
}
void *realloc(void *p, size_t n)
{
    void *q = none_left() ? NULL : malloc(n);
    if (q && p) memcpy(q, p, brw_min(n, size_of_block(p)));
    if (q) free(p);
    return q;
}

static atomic_bool arenas;          /* whether these fail as well */
int posix_memalign(void **p, size_t align, size_t n)
{
    void *q = atomic_load(&arenas) && none_left() ? NULL : aligned_alloc(align, (n + align - 1) / align * align);
    if (q) *p = q;
    return q ? 0 : ENOMEM;
}

/* The caller gets the error of a thread of the pool, also when it had another one before. */
static void test_failures(void)
{
    enum { N = 200000, GROUPS = 40000 };
    table t = { mem(3 * sizeof(column)), 3, N };
    for (int c = 0; c < 3; c++) {
        snprintf(t.col[c].name, sizeof t.col[c].name, "c%d", c);
        random_column(&t.col[c], c < 2 ? "l" : "u", N, KIND_SMALL, 0);
    }
    for (size_t i = 0; i < N; i++) {
        t.col[0].num[i] = i % GROUPS * UINT64_C(0x123456789abc);
        t.col[1].num[i] = i % GROUPS == 7 ? INT64_MAX / 3 : 1;         /* five times: one group fails */
        t.col[2].str[i] = brw_sv_make(t.col[2].bytes + i * 48, (size_t)snprintf((char *)t.col[2].bytes + i * 48, 48, "%s%zu", i % 2 ? "a longer text " : "", i));
    }
    write_table(&t, FACTS, 65536);
    brw_file *f = brw_open(FACTS, 0);
    NEED(f, "%s", brw_last_error());
    const brw_key key = { .col = 0 };
    const brw_agg sum = { .kind = BRW_AGG_SUM, .col = 1 }, count = { .kind = BRW_AGG_COUNT_STAR, .col = -1 };
    brw_query q = { .file = f, .keys = &key, .nkeys = 1, .aggs = &sum, .naggs = 1, .limit = -1, .nthreads = 8 };
    for (int i = 0; i < 40; i++) {
        brw_fail("an earlier error");
        CHECK(fails(&q, "fit into int64"), "%s", brw_last_error());
    }
    const brw_agg some[] = { { .kind = BRW_AGG_COUNT_DISTINCT, .col = 0 }, { .kind = BRW_AGG_COUNT_DISTINCT, .col = 1 }, { .kind = BRW_AGG_COUNT_DISTINCT, .col = 2 } };
    share_all(true);
    const int64_t ONE = 1;
    const brw_pred is_one = { .col = 1, .op = BRW_OP_EQ, .nvals = 1, .i64 = &ONE };
    const brw_expr part[] = { { .op = BRW_X_COL }, { .op = BRW_X_IDIV, .i64 = 7 }, { .op = BRW_X_NULL }, { .op = BRW_X_IF, .preds = &is_one, .npreds = 1 } },
                   half[] = { { .op = BRW_X_COL, .col = 1 }, { .op = BRW_X_CONST, .value = 0.5 }, { .op = BRW_X_MUL } },
                   length[] = { { .op = BRW_X_COL, .col = 2 }, { .op = BRW_X_CHARS } },
                   word[] = { { .op = BRW_X_COL, .col = 2 }, { .op = BRW_X_STR, .str = { (const uint8_t *)"a word that is long", 19 } }, { .op = BRW_X_IF, .preds = &is_one, .npreds = 1 } };
    const brw_key calculated = { .col = -1, .expr = part, .nexpr = 4 };
    const brw_agg over[] = { { .kind = BRW_AGG_AVG, .col = -1, .expr = half, .nexpr = 3 }, { .kind = BRW_AGG_COUNT_DISTINCT, .col = -1, .expr = length, .nexpr = 2 },
                             { .kind = BRW_AGG_MAX, .col = -1, .expr = word, .nexpr = 3 } };
    /* A condition on two columns, a join on two pairs of numbers and one of text, and a condition on both tables. */
    table d = { mem(3 * sizeof(column)), 3, 600 };
    for (int c = 0; c < 3; c++) {
        d.col[c] = t.col[c];            /* its first rows */
        snprintf(d.col[c].name, sizeof d.col[c].name, "d%d", c);
    }
    write_table(&d, DIM, 1024);
    brw_file *g = brw_open(DIM, 0);
    NEED(g, "%s", brw_last_error());
    static const int32_t PAIRS[] = { 1, 1, 2, 2 };
    const brw_join join = { .file = g, .more = PAIRS, .nmore = 2 };
    const brw_expr larger[] = { { .op = BRW_X_COL }, { .op = BRW_X_COL, .col = 1 }, { .op = BRW_X_CMP, .col = BRW_OP_GE } },
                   after[] = { { .op = BRW_X_COL, .col = 1, .table = 1 }, { .op = BRW_X_COL, .col = 2 }, { .op = BRW_X_CHARS }, { .op = BRW_X_CMP, .col = BRW_OP_LT } };
    const brw_pred test = { .op = BRW_OP_TRUE, .expr = larger, .nexpr = 3 };
    for (int way = 0; way < 6; way++) {             /* one aggregate; three that count values, with and without keys, and by few groups; calculated values; conditions and a join */
        const brw_key other = { .col = 1 };
        q.aggs = way == 4 ? over : way ? some : &count;
        q.naggs = way ? 3 : 1;
        q.nkeys = way != 2;
        q.keys = way == 4 ? &calculated : way == 3 ? &other : &key;
        if (way == 5) { q.preds = &test; q.npreds = 1; q.joins = &join; q.njoins = 1; q.where = after; q.nwhere = 4; q.aggs = &count; q.naggs = 1; }
        for (int k = 1; k <= (way ? 300 : 200); k++) {
            atomic_store(&until_none, k);
            bool failed = fails(&q, "out of memory"), none = atomic_exchange(&until_none, 0) <= 0;
            CHECK(failed == none, "way %d, call %d without memory: %s", way, k, failed ? "an error without cause" : "no error, or another one");
        }
    }
    brw_close(g);
    free(d.col);
    /* The first rows, by numbers and without an order. When a thread has no memory, one thread tries again. Text is not
     * part of this, because the functions that read it end the process without memory. */
    brw_close(f);
    write_table(&t, FACTS, 2048);
    f = brw_open(FACTS, 0);
    NEED(f, "%s", brw_last_error());
    enum { MOST = 5000 };
    int64_t *rows = mem(MOST * sizeof *rows), *want = mem(MOST * sizeof *want);
    const int64_t least = 1;
    const brw_pred ones = { .col = 1, .op = BRW_OP_EQ, .i64 = &least, .nvals = 1 };
    atomic_store(&arenas, true);
    for (int way = 0; way < 3; way++) {
        const brw_order by[] = { { 1, 0 }, { 0, BRW_ORDER_DESC } };
        const int norder = way == 2 ? 0 : 2 - way;
        int64_t n = brw_top(f, &ones, 1, by, norder, MOST, 1, want);
        CHECK(n == MOST, "way %d: %s", way, brw_last_error());
        brw_drop_cache(f);
        atomic_store(&until_none, INT_MAX);
        CHECK(brw_top(f, &ones, 1, by, norder, MOST, 8, rows) == n, "way %d: %s", way, brw_last_error());
        const int calls = INT_MAX - atomic_exchange(&until_none, 0);
        int errors = 0;
        for (int i = 0; i < 200; i++) {
            const int k = 1 + (int)((int64_t)(i / 2) * calls / 100);
            brw_drop_cache(f);
            brw_fail("an earlier error");
            atomic_store(&for_good, i % 2);
            atomic_store(&until_none, k);
            int64_t got = brw_top(f, &ones, 1, by, norder, MOST, 8, rows);
            atomic_store(&until_none, 0);
            errors += got < 0;
            if (got < 0) CHECK(i % 2 && strstr(brw_last_error(), "out of memory"), "way %d, call %d without memory: %s", way, k, brw_last_error());
            else CHECK(got == n && !memcmp(rows, want, (size_t)n * sizeof *rows), "way %d, call %d without memory: other rows", way, k);
        }
        CHECK(errors > 20, "way %d: %d errors, %d calls", way, errors, calls);
    }
    atomic_store(&for_good, false);
    atomic_store(&arenas, false);
    free(rows);
    free(want);
    share_all(false);
    brw_close(f);
    table_free(&t);
}

/* ---- many groups ---- */

static void test_many_groups(void)
{
    enum { N = 200000 };
    table t = { mem(7 * sizeof(column)), 7, N };
    static const char *const FORMAT[] = { "l", "u", "i", "g", "l", "u", "u" };
    for (int c = 0; c < 7; c++) {
        snprintf(t.col[c].name, sizeof t.col[c].name, "c%d", c);
        random_column(&t.col[c], FORMAT[c], N, KIND_SMALL, c == 2 ? 1 : 0);
        t.col[c].exact = c != 3;
    }
    for (size_t i = 0; i < N; i++) {
        t.col[0].num[i] = rnd() % 180000 * UINT64_C(0x123456789abc);            /* anywhere in 64 bits */
        t.col[1].str[i] = brw_sv_make(t.col[1].bytes + i * 48, (size_t)snprintf((char *)t.col[1].bytes + i * 48, 48, "a longer string %zu", below(120000)));
        t.col[2].num[i] = i / 7;                                                /* runs */
        t.col[3].num[i] = brw_f64_bits((double)(int64_t)rnd() / 1e15);
        t.col[4].num[i] = i / 100;
        t.col[5].str[i] = brw_sv_make(t.col[5].bytes + i * 48, (size_t)snprintf((char *)t.col[5].bytes + i * 48, 48, "s%zu", i / 11 % 5000));
        t.col[6].str[i] = brw_sv_make(t.col[6].bytes + i * 48, (size_t)snprintf((char *)t.col[6].bytes + i * 48, 48, "%zu", below(150000)));
    }
    write_table(&t, FACTS, 65536);
    brw_file *f = brw_open(FACTS, 0);
    NEED(f, "%s", brw_last_error());
    const brw_agg aggs[] = { { .kind = BRW_AGG_COUNT_STAR, .col = -1 }, { .kind = BRW_AGG_SUM, .col = 2 }, { .kind = BRW_AGG_MIN, .col = 1 },
                             { .kind = BRW_AGG_SUM, .col = 3 }, { .kind = BRW_AGG_AVG, .col = 3 } };        /* the last two add floats */
    static const brw_key KEYS[][2] = { { { .col = 0 } }, { { .col = 1 } }, { { .col = 0 }, { .col = 1 } }, { { .col = 2 }, { .col = 4 } }, { { .col = 5 }, { .col = 2 } }, { { .col = 3 } }, { { .col = 4 }, { .col = 0 } }, { { .col = 2 } }, { { .col = 5 } } };
    static const int NKEYS[] = { 1, 1, 2, 2, 2, 1, 2, 1, 1 };
    const brw_pred few = { .col = 3, .op = BRW_OP_GT, .nvals = 1, .f64 = (double[]){ 8300 } };       /* about one row in 20 */
    for (int i = 0; i < 9; i++) {
        for (int naggs = i % 3 ? 3 : 1; naggs <= 5; naggs += i % 3 ? 2 : 4) {
            brw_query q = { .file = f, .preds = &few, .npreds = naggs == 3, .keys = KEYS[i], .nkeys = NKEYS[i], .aggs = aggs, .naggs = naggs, .limit = -1 };
            const brw_order last = { .col = NKEYS[i], .flags = BRW_ORDER_DESC };
            if (i % 2) { q.norder = 1; q.order = &last; q.limit = 1000; }
            check_query(&q, (const table *[]){ &t });
        }
    }
    const brw_agg values[] = { { .kind = BRW_AGG_COUNT_DISTINCT, .col = 1 }, { .kind = BRW_AGG_COUNT_DISTINCT, .col = 0 }, { .kind = BRW_AGG_SUM, .col = 2 },
                               { .kind = BRW_AGG_COUNT_DISTINCT, .col = 4 }, { .kind = BRW_AGG_SUM, .col = 3 }, { .kind = BRW_AGG_COUNT_DISTINCT, .col = 2 },
                               { .kind = BRW_AGG_COUNT_DISTINCT, .col = 6 } };
    for (int i = 0; i < 10; i++) {      /* different values of several columns; the last time without keys */
        brw_query q = { .file = f, .preds = &few, .npreds = i % 3 == 1, .keys = KEYS[i % 9], .nkeys = i < 9 ? NKEYS[i] : 0, .aggs = values + i % 2, .naggs = i % 4 + 2, .limit = -1 };
        const brw_order last = { .col = q.nkeys, .flags = BRW_ORDER_DESC };
        if (i % 2) { q.norder = 1; q.order = &last; q.limit = 1000; }
        check_query(&q, (const table *[]){ &t });
    }
    for (int i = 0; i < 6; i++) {       /* few groups, which keep their numbers from one row group to the next when doubles are added up */
        const brw_key few_keys[] = { { .col = 5 }, { .col = 4 } };
        brw_query q = { .file = f, .preds = &few, .npreds = i % 3 == 2, .keys = few_keys + i % 2, .nkeys = i < 4, .aggs = values + i % 3, .naggs = 7 - i % 3, .limit = -1 };
        check_query(&q, (const table *[]){ &t });
    }
    for (int i = 0; i < 10; i++) {      /* one group: the sum of doubles goes row group by row group */
        const brw_pred above = { .col = 3, .op = BRW_OP_GT, .nvals = 1, .f64 = (double[]){ 1000 * i - 9000 } };
        brw_query q = { .file = f, .preds = &above, .npreds = 1, .aggs = &aggs[3], .naggs = 1, .limit = -1 };
        check_query(&q, (const table *[]){ &t });
    }
    brw_close(f);
    table_free(&t);
}

static void test_errors(void)
{
    static const char *const FORMAT[] = { "l", "u", "tdD", "g", "L", "z" };
    table t = { mem(6 * sizeof(column)), 6, 5000 };
    for (int c = 0; c < 6; c++) {
        snprintf(t.col[c].name, sizeof t.col[c].name, "c%d", c);
        random_column(&t.col[c], FORMAT[c], 5000, KIND_SMALL, 0);
    }
    for (size_t i = 0; i < 5000; i++) t.col[0].num[i] = INT64_MAX - i % 3;
    write_table(&t, FACTS, 1024);
    brw_file *f = brw_open(FACTS, 0);
    NEED(f, "%s", brw_last_error());
    brw_agg agg = { .kind = BRW_AGG_COUNT_STAR, .col = -1 };
    brw_key key = { .col = 1 };
    brw_pred pred = { .col = 0, .op = BRW_OP_NOT_NULL };
    const brw_query good = { .file = f, .aggs = &agg, .naggs = 1, .keys = &key, .nkeys = 1, .limit = -1 };
    brw_query q = good;
#define FAILS(CHANGE, WHY) do { q = good; CHANGE; CHECK(fails(&q, WHY), "%s", brw_last_error()); } while (0)
    FAILS(q.file = NULL, "without a file");
    FAILS(q.nkeys = q.naggs = 0, "without output");
    FAILS(q.naggs = -1, "negative");
    FAILS(q.keys = NULL, "without the array");
    static const brw_order BY[] = { { .col = 2 }, { .col = -1 }, { .col = 1, .flags = 4 } };
    FAILS((q.norder = 1, q.order = &BY[0]), "column 2 of the result");
    FAILS((q.norder = 1, q.order = &BY[1]), "column -1 of the result");
    FAILS((q.norder = 1, q.order = &BY[2]), "unknown flags 4");
    FAILS(q.norder = 1, "without the array");
    FAILS(q.limit = -2, "limit");
    FAILS(q.flags = 32, "flags");
    FAILS((q.preds = &pred, q.npreds = 1, pred.col = 9), "column 9");
    pred.col = 0;
    FAILS((q.preds = &pred, q.npreds = 1, pred.op = BRW_OP_PREFIX, pred.nvals = 1), "PREFIX");
    pred = (brw_pred){ .col = 0, .op = BRW_OP_NOT_NULL };
    enum { MANY = 204 };
    brw_pred steps[MANY] = { pred, pred, { .op = BRW_OP_OR, .nvals = 3 } }, not = { .op = BRW_OP_NOT, .nvals = 1 };
    FAILS((q.preds = steps, q.npreds = 3), "OR of 3 conditions, but only 2 come before it");
    FAILS((q.preds = steps, q.npreds = 3, steps[2].nvals = -1), "OR of -1 conditions");
    FAILS((q.preds = steps, q.npreds = 3, steps[2].op = BRW_OP_AND), "AND of -1 conditions");
    FAILS((q.preds = &not, q.npreds = 1), "NOT without a condition");
    FAILS((q.preds = steps, q.npreds = 3, steps[2] = not, steps[2].nvals = 2), "NOT of 2 conditions");
    for (int i = 1; i < MANY; i++) steps[i] = i % 2 ? pred : (brw_pred){ .op = i % 4 ? BRW_OP_AND : BRW_OP_OR, .nvals = 2 };
    FAILS((q.preds = steps, q.npreds = 203), "nested more than 100 deep");
    q = good, q.preds = steps, q.npreds = 201;
    struct ArrowArray nested;
    struct ArrowSchema nested_schema;
    NEED(brw_query_run(&q, &nested, &nested_schema, NULL) == 0, "%s", brw_last_error());
    nested.release(&nested);
    nested_schema.release(&nested_schema);
    pred.op = BRW_OP_PREFIX;
    brw_key bad_key = { .table = 1, .col = 0 };
    FAILS(q.keys = &bad_key, "table 1");
    bad_key = (brw_key){ .col = -1 };
    FAILS(q.keys = &bad_key, "column -1");
    brw_join joins[2] = { { .file = f, .key = 1 }, { .file = f } };
#define JOIN_FAILS(N, CHANGE, WHY) do { \
        joins[0] = joins[1] = (brw_join){ .file = f }; \
        FAILS((q.joins = joins, q.njoins = N, CHANGE), WHY); \
    } while (0)
    JOIN_FAILS(1, joins[0].key = 1, "do not go together");
    JOIN_FAILS(1, joins[0].key = joins[0].col = 3, "cannot be a join key");
    JOIN_FAILS(1, joins[0].key = 2, "do not go together");
    JOIN_FAILS(1, joins[0].key = 6, "column 6");
    JOIN_FAILS(1, joins[0].col = -1, "column -1");
    JOIN_FAILS(1, joins[0].kind = 5, "kind 5");
    JOIN_FAILS(1, joins[0].file = NULL, "there is no file");
    JOIN_FAILS(1, joins[0].table = 1, "table 1");
    JOIN_FAILS(2, joins[1].table = 2, "table 2");
    JOIN_FAILS(2, joins[1].table = -1, "table -1");
    JOIN_FAILS(1, q.joins = NULL, "without the array");
    JOIN_FAILS(-1, (void)0, "negative");
    JOIN_FAILS(1, joins[0].npreds = 1, "wrong number of conditions");
    static const int32_t MORE[] = { 1, 1, 0, 9, 2, 2, 0, 1 };
    JOIN_FAILS(1, joins[0].nmore = 1, "wrong number of pairs");
    JOIN_FAILS(1, (joins[0].nmore = -1, joins[0].more = MORE), "wrong number of pairs");
    JOIN_FAILS(1, (joins[0].nmore = 2, joins[0].more = MORE), "column 9");
    JOIN_FAILS(1, (joins[0].nmore = 1, joins[0].more = MORE + 6), "do not go together");
    JOIN_FAILS(1, (joins[0].nmore = 1, joins[0].more = MORE, joins[0].kind = BRW_JOIN_NOT_IN), "a NOT_IN on several columns");
    JOIN_FAILS(1, (joins[0].nmore = 1, joins[0].more = MORE, joins[0].kind = BRW_JOIN_LEFT), "is not below a join of another kind");
    JOIN_FAILS(2, (joins[0].kind = BRW_JOIN_SEMI, joins[1].table = 1, joins[1].nmore = 1, joins[1].more = MORE), "is not below a join of another kind");
    bad_key = (brw_key){ .table = 1 };
    JOIN_FAILS(1, (joins[0].kind = BRW_JOIN_SEMI, q.keys = &bad_key), "only tells which rows stay");
    JOIN_FAILS(2, (joins[0].kind = BRW_JOIN_ANTI, joins[1].table = 1, bad_key.table = 2, q.keys = &bad_key), "only tells which rows stay");
    static const struct { brw_agg a; const char *why; } AGG[] = {
        { { .kind = 8, .col = 0 }, "unknown kind" }, { { .kind = -1, .col = 0 }, "unknown kind" }, { { .kind = BRW_AGG_SUM, .col = 1 }, "not a number" },
        { { .kind = BRW_AGG_AVG, .col = 2 }, "not a number" }, { { .kind = BRW_AGG_MIN, .col = 6 }, "column 6" }, { { .kind = BRW_AGG_SUM, .col = -1 }, "column -1" },
        { { .kind = BRW_AGG_SUM, .col = 0 }, "fit into int64" }, { { .kind = BRW_AGG_COUNT_DISTINCT, .col = 6 }, "column 6" },
    };
    for (size_t i = 0; i < sizeof AGG / sizeof *AGG; i++) FAILS(q.aggs = &AGG[i].a, AGG[i].why);
    static const brw_expr LONELY[] = { { .op = BRW_X_COL }, { .op = BRW_X_ADD } }, TWO[] = { { .op = BRW_X_COL }, { .op = BRW_X_COL, .col = 3 } },
                          TEXT[] = { { .op = BRW_X_COL, .col = 1 } }, ODD[] = { { .op = 20 } }, FINE[] = { { .op = BRW_X_DEC, .col = 39 } },
                          BELOW[] = { { .op = BRW_X_DEC, .col = -1 } };
    static const struct { const brw_expr *e; int n; const char *why; } EXPR[] = {
        { LONELY, 2, "too few operands" }, { TWO, 2, "leaves 2 values" }, { TEXT, 1, "not a number" }, { ODD, 1, "unknown operation" }, { ODD, 0, "without steps" },
        { FINE, 1, "39 digits" }, { BELOW, 1, "-1 digits" },
    };
    for (size_t i = 0; i < sizeof EXPR / sizeof *EXPR; i++) {
        agg = (brw_agg){ .kind = BRW_AGG_SUM, .col = -1, .expr = EXPR[i].e, .nexpr = EXPR[i].n };
        FAILS((void)0, EXPR[i].why);
    }
    static const uint8_t WORD[] = "word";
    static const brw_pred NINTH = { .col = 9, .op = BRW_OP_NOT_NULL };
#define C(c) { .op = BRW_X_COL, .col = c }
    static const struct { brw_expr e[3]; int n; const char *why; } CALC[] = {
        { { C(3), { .op = BRW_X_IDIV, .i64 = 2 } }, 2, "needs an integer" }, { { C(2), { .op = BRW_X_MOD, .i64 = 2 } }, 2, "needs an integer" },
        { { C(1), { .op = BRW_X_MONTHS } }, 2, "needs an integer" }, { { C(0), { .op = BRW_X_IDIV } }, 2, "positive constant" },
        { { C(0), { .op = BRW_X_MOD, .i64 = -3 } }, 2, "by -3" }, { { C(0), { .op = BRW_X_MOD, .i64 = 3, .col = 2 } }, 2, "unknown way 2" },
        { { C(0), { .op = BRW_X_BYTES } }, 2, "only a string" }, { { { .op = BRW_X_CHARS } }, 1, "too few operands" },
        { { C(0), C(0), { .op = BRW_X_IF, .npreds = -1 } }, 3, "wrong number" }, { { C(0), C(0), { .op = BRW_X_IF, .npreds = 1 } }, 3, "wrong number" }, { { C(0), C(0), { .op = BRW_X_IF, .col = 2 } }, 3, "unknown way 2" },
        { { C(0), C(0), { .op = BRW_X_IF, .npreds = 1, .preds = &NINTH } }, 3, "column 9" }, { { C(1), C(0), { .op = BRW_X_IF } }, 3, "a string and a number" },
        { { C(2), C(0), { .op = BRW_X_IF } }, 3, "of type 'tdD' and one of type 'l'" }, { { C(1), C(5), { .op = BRW_X_IF } }, 3, "between text and binary" }, { { C(0), { .op = BRW_X_TYPE } }, 2, "without a type" },
        { { C(0), { .op = BRW_X_TYPE, .type = "L" } }, 2, "cannot become one of type 'L'" }, { { C(0), { .op = BRW_X_TYPE, .type = "u" } }, 2, "cannot become" },
        { { C(0), { .op = BRW_X_TYPE, .type = "f" } }, 2, "cannot become" }, { { C(0), { .op = BRW_X_TYPE, .type = "d:9,2" } }, 2, "cannot become" },
        { { C(0), { .op = BRW_X_TYPE, .type = "what" } }, 2, "not supported" }, { { C(3), { .op = BRW_X_TYPE, .type = "l" } }, 2, "only an integer" },
        { { C(1), { .op = BRW_X_TYPE, .type = "l" } }, 2, "only an integer" }, { { C(1), { .op = BRW_X_TYPE, .type = "g" } }, 2, "not a number" },
        { { C(0), { .op = BRW_X_TYPE, .type = "i" } }, 2, "does not fit into the type 'i'" }, { { C(0), { .op = BRW_X_TYPE, .type = "tsu:" } }, 2, "does not fit into the type 'tsu:'" },
        { { { .op = BRW_X_STR, .str = { NULL, 4 } } }, 1, "without bytes" }, { { { .op = BRW_X_STR, .str = { WORD, UINT32_MAX } } }, 1, "4 GB" },
        { { { .op = BRW_X_STR, .str = { WORD, 4 } }, C(0), { .op = BRW_X_ADD } }, 3, "not a number" }, { { C(0), { .op = -1 } }, 2, "unknown operation" },
        { { C(0), C(0), { .op = BRW_X_ADD } }, 3, "needs more than int64" }, { { C(0), C(0), { .op = BRW_X_CMP, .col = 6 } }, 3, "unknown" }, { { C(0), { .op = BRW_X_CMP } }, 2, "too few operands" },
        { { C(0), C(1), { .op = BRW_X_CMP } }, 3, "between a string and a number" }, { { C(0), C(2), { .op = BRW_X_CMP } }, 3, "a comparison between a value of type 'l' and one of type 'tdD'" },
        { { C(0), C(1), { .op = BRW_X_AND } }, 3, "" },
    };
    static const struct { brw_expr e[4]; int n; const char *why, *after; } TESTS[] = {      /* the error of a condition on one table, and of one after the joins */
        { { C(0), C(0), { .op = BRW_X_CMP }, { .op = BRW_X_TYPE, .type = "l" } }, 4, "does not end with a comparison", "does not end with a comparison" },
        { { { .op = BRW_X_CMP } }, 1, "too few operands", "too few operands" }, { { C(0), { .op = BRW_X_CMP } }, 2, "too few operands", "too few operands" }, { { { .op = BRW_X_AND } }, 1, "does not end with", "too few operands" },
        { { C(0), C(0), C(0), { .op = BRW_X_CMP } }, 4, "leaves 2 values", "leaves 2 values" }, { { C(0), C(9), { .op = BRW_X_CMP } }, 3, "column 9", "column 9" },
        { { C(0), { .op = BRW_X_COL, .table = 1 }, { .op = BRW_X_CMP } }, 3, "on one table that reads a column of table 1", "a column of table 1" },
        { { C(0), C(1), { .op = BRW_X_CMP, .col = BRW_OP_EQ } }, 3, "a condition: a comparison between a string and a number", "where: a comparison between a string and a number" },
        { { C(0), C(0), { .op = BRW_X_IF } }, 3, "does not end with a comparison", "not 1 and 0" }, { { C(1), C(1), { .op = BRW_X_IF } }, 3, "does not end with a comparison", "not 1 and 0" },
        { { C(0) }, 0, "without the steps", NULL }, { { C(0) }, -1, "without the steps", "negative" },
    };
#undef C
    agg = (brw_agg){ .kind = BRW_AGG_COUNT_STAR, .col = -1 };
    for (size_t i = 0; i < sizeof TESTS / sizeof *TESTS; i++) {
        const brw_pred test = { .op = BRW_OP_TRUE, .expr = TESTS[i].e, .nexpr = TESTS[i].n };
        FAILS((q.preds = &test, q.npreds = 1), TESTS[i].why);
        if (TESTS[i].after) FAILS((q.where = TESTS[i].e, q.nwhere = TESTS[i].n), TESTS[i].after);
    }
    FAILS(q.nwhere = 3, "without the array");
    for (size_t i = 0; i < sizeof CALC / sizeof *CALC; i++) {
        agg = (brw_agg){ .kind = BRW_AGG_MAX, .col = -1, .expr = CALC[i].e, .nexpr = CALC[i].n };
        FAILS((void)0, CALC[i].why);
        agg = (brw_agg){ .kind = BRW_AGG_COUNT_STAR, .col = -1 };
        const brw_key by = { .col = -1, .expr = CALC[i].e, .nexpr = CALC[i].n };
        FAILS(q.keys = &by, CALC[i].why);
    }
    static const brw_expr TIMES[] = { { .op = BRW_X_COL }, { .op = BRW_X_DEC, .i64 = 5 }, { .op = BRW_X_SUB } };
    agg = (brw_agg){ .kind = BRW_AGG_SUM, .col = -1, .expr = TIMES, .nexpr = 3 };
    FAILS((void)0, "the sum of a calculated value does not fit into int64");
    agg.nexpr = -1;
    FAILS((void)0, "without steps");
    static const brw_expr WORDS[] = { { .op = BRW_X_STR, .str = { WORD, 4 } } };
    agg = (brw_agg){ .kind = BRW_AGG_SUM, .col = -1, .expr = WORDS, .nexpr = 1 };
    FAILS((void)0, "a calculated value of type 'u'");
    brw_expr deep[200];
    for (int i = 0; i < 200; i++) deep[i] = (brw_expr){ .op = i < 100 ? BRW_X_CONST : BRW_X_ADD, .value = 1 };
    agg = (brw_agg){ .kind = BRW_AGG_SUM, .col = -1, .expr = deep, .nexpr = 199 };
    FAILS((void)0, "at once");

    /* A sum that leaves int64 on the way but not in the end, and one that is just too large. */
    for (size_t i = 0; i < 5000; i++) t.col[0].num[i] = i % 2 ? (uint64_t)INT64_MIN : INT64_MAX;
    brw_close(f);
    write_table(&t, FACTS, 1024);
    f = brw_open(FACTS, 0);
    NEED(f, "%s", brw_last_error());
    agg = (brw_agg){ .kind = BRW_AGG_SUM, .col = 0 };
    q = (brw_query){ .file = f, .aggs = &agg, .naggs = 1, .limit = -1 };
    check_query(&q, (const table *[]){ &t });
    q.keys = &key;
    q.nkeys = 1;
    check_query(&q, (const table *[]){ &t });
    brw_close(f);
    table_free(&t);
}

/* All days of 400 years, after which the calendar repeats, and a few that are far away. */
static void test_calendar(void)
{
    enum { DAYS = 146097, FAR = 2000 };
    table t = { mem(sizeof(column)), 1, DAYS + FAR };
    snprintf(t.col[0].name, sizeof t.col[0].name, "day");
    random_column(&t.col[0], "l", t.n, KIND_SMALL, 0);
    for (size_t i = 0; i < DAYS; i++) t.col[0].num[i] = i - 100000;
    for (size_t i = 0; i < FAR; i++) t.col[0].num[DAYS + i] = (below(2) ? 1 : -1) * (rnd() >> (24 + below(40)));     /* of any size */
    for (size_t i = 0; i < 64; i++) t.col[0].num[DAYS + i] = (i % 2 ? 1 : -1) * ((UINT64_C(1) << 24) + i / 4 - 8);        /* where the short way ends */
    for (size_t i = 64; i < 128; i++) t.col[0].num[DAYS + i] = (i % 2 ? 1 : -1) * (uint64_t)(((UINT64_C(1) << 19) + i / 4 - 24) * 146097 / 4800);   /* and for the months */
    write_table(&t, FACTS, 0);
    brw_file *f = brw_open(FACTS, 0);
    NEED(f, "%s", brw_last_error());
    static const brw_expr MONTH[] = { { .op = BRW_X_COL }, { .op = BRW_X_MONTHS } };
    static const brw_expr OF_MONTH[] = { { .op = BRW_X_COL }, { .op = BRW_X_COL }, { .op = BRW_X_MONTHS }, { .op = BRW_X_MONTH_START }, { .op = BRW_X_SUB } };
    const brw_key key = { .col = -1, .expr = MONTH, .nexpr = 2 };
    const brw_agg aggs[] = { { .kind = BRW_AGG_MIN, .col = 0 }, { .kind = BRW_AGG_MAX, .col = 0 }, { .kind = BRW_AGG_MIN, .col = -1, .expr = OF_MONTH, .nexpr = 5 },
                             { .kind = BRW_AGG_MAX, .col = -1, .expr = OF_MONTH, .nexpr = 5 }, { .kind = BRW_AGG_COUNT_DISTINCT, .col = -1, .expr = OF_MONTH, .nexpr = 5 } };
    brw_query q = { .file = f, .keys = &key, .nkeys = 1, .aggs = aggs, .naggs = 5, .limit = -1 };
    check_query(&q, (const table *[]){ &t });
    brw_close(f);
    table_free(&t);
}

/* Constants of every size, so that whatever a query allocates next is once at the very end of a
 * block of its memory. A read past it only shows with a sanitizer. */
static void test_memory(void)
{
    enum { MOST = 8200 };
    table t = { mem(sizeof(column)), 1, 3 };
    snprintf(t.col[0].name, sizeof t.col[0].name, "c0");
    random_column(&t.col[0], "l", 3, KIND_SMALL, 0);
    for (size_t i = 0; i < 3; i++) t.col[0].num[i] = 10 * i;
    write_table(&t, FACTS, 1024);
    brw_file *f = brw_open(FACTS, 0);
    NEED(f, "%s", brw_last_error());
    static int64_t vals[MOST];
    for (int i = 0; i < MOST; i++) vals[i] = 10 * i;
    const brw_agg count = { .kind = BRW_AGG_COUNT_STAR, .col = -1 };
    const brw_key key = { .col = 0 };
    for (int n = MOST - 200; n < MOST; n++) {
        const brw_pred in = { .col = 0, .op = BRW_OP_IN, .nvals = n, .i64 = vals };
        for (int nkeys = 0; nkeys < 2; nkeys++) {
            brw_query q = { .file = f, .preds = &in, .npreds = 1, .keys = &key, .nkeys = nkeys, .aggs = &count, .naggs = 1, .limit = -1 };
            check_query(&q, (const table *[]){ &t });
        }
    }
    brw_close(f);
    table_free(&t);
}

/* An error in a worker reaches the caller: a chunk whose bytes were overwritten. */
static void test_corrupt(void)
{
    table t = { mem(2 * sizeof(column)), 2, 20000 };
    for (int c = 0; c < 2; c++) {
        snprintf(t.col[c].name, sizeof t.col[c].name, "c%d", c);
        random_column(&t.col[c], c ? "u" : "l", t.n, KIND_WIDE, 0);
    }
    write_table(&t, FACTS, 1024);
    FILE *file = fopen(FACTS, "r+b");
    NEED(file, "open");
    char junk[4096];
    memset(junk, 0xee, sizeof junk);
    fseek(file, 60000, SEEK_SET);
    fwrite(junk, 1, sizeof junk, file);
    fclose(file);
    brw_file *f = brw_open(FACTS, BRW_OPEN_VERIFY);
    NEED(f, "%s", brw_last_error());
    const brw_agg aggs[] = { { .kind = BRW_AGG_AVG, .col = 0 }, { .kind = BRW_AGG_MIN, .col = 1 } };
    const brw_key key = { .col = 1 };
    for (int nkeys = 0; nkeys < 2; nkeys++) {
        for (int threads = 1; threads <= 8; threads += 7) {
            brw_query q = { .file = f, .aggs = aggs, .naggs = 2, .keys = &key, .nkeys = nkeys, .limit = -1, .nthreads = threads };
            CHECK(fails(&q, "checksum"), "%s", brw_last_error());
        }
    }
    brw_close(f);
    table_free(&t);
}

/* The memory that a query takes at its peak, in MB, in a process of its own. -1 where the sanitizers use
 * memory for themselves. */
static int peak_memory(brw_query q)
{
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    return -1;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
    return -1;
#endif
#endif
    fflush(stdout);
    pid_t child = fork();
    if (child == 0) {
        struct rusage before, after;
        struct ArrowArray a;
        struct ArrowSchema s;
        q.file = brw_open(FACTS, 0);
        q.nthreads = 1;
        if (!q.file) _exit(255);
        brw_file_keep_text(q.file, 0);
        getrusage(RUSAGE_SELF, &before);
        if (brw_query_run(&q, &a, &s, NULL)) _exit(255);
        getrusage(RUSAGE_SELF, &after);
#if defined(__APPLE__)
        const long MB = 1 << 20;
#else
        const long MB = 1 << 10;
#endif
        _exit((int)brw_min((size_t)((after.ru_maxrss - before.ru_maxrss) / MB), 254));
    }
    int st;
    waitpid(child, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) != 255, "the child ended with %d", st);
    return WEXITSTATUS(st);
}

/* Text that rises from row to row: each string is a new maximum, of all rows and of its group. The
 * strings that were the best before must not stay in memory. */
static void test_rising_text(void)
{
    enum { N = 400000, LONGEST = 500 };
    table t = { mem(3 * sizeof(column)), 3, N };
    size_t bytes = 0;
    for (int c = 0; c < 3; c++) {
        snprintf(t.col[c].name, sizeof t.col[c].name, "c%d", c);
        random_column(&t.col[c], c == 0 ? "l" : c == 1 ? "u" : "g", N, KIND_SMALL, 0);
    }
    free(t.col[1].bytes);
    t.col[1].bytes = mem((size_t)N * LONGEST);
    for (size_t i = 0; i < N; i++) {
        uint8_t *to = t.col[1].bytes + i * LONGEST;
        size_t len = i % 17 ? 300 + i * 7919 % 200 : 8;
        char number[20];
        snprintf(number, sizeof number, "%08zu", i);
        memset(to, 'x', len);
        memcpy(to, number, 8);
        t.col[1].str[i] = brw_sv_make(to, len);
        t.col[0].num[i] = i % 1000;
        bytes += len;
    }
    const brw_agg aggs[] = { { .kind = BRW_AGG_MAX, .col = 1 }, { .kind = BRW_AGG_MIN, .col = 1 }, { .kind = BRW_AGG_SUM, .col = 2 } };
    const brw_key key = { .col = 0 };
    for (int round = 0; round < 4; round++) {        /* memory first: a child uses what its parent has freed */
        text = round % 2 ? BRW_TEXT_SMALL : BRW_TEXT_FAST;
        disable = 1u << BRW_ENC_DICT | 1u << (round % 2 ? BRW_ENC_FSST : BRW_ENC_ZSTD);
        write_table(&t, FACTS, 32768);
        for (int i = 0; i < 4; i++) {        /* with a sum of floats, the groups are set aside after each row group */
            brw_query q = { .keys = &key, .nkeys = i % 2, .aggs = aggs, .naggs = 2 + i / 2, .limit = -1 };
            if (round < 2) {
                int most = peak_memory(q);
                CHECK(most < (int)(bytes >> 21), "%d MB for %zu MB of text, %d keys", most, bytes >> 20, q.nkeys);
                continue;
            }
            q.file = brw_open(FACTS, 0);
            NEED(q.file, "%s", brw_last_error());
            if (i / 2) brw_file_keep_text(q.file, 0);
            check_query(&q, (const table *[]){ &t });
            brw_close(q.file);
        }
    }
    text = BRW_TEXT_AUTO;
    disable = 0;
    table_free(&t);
}

/* Several threads ask at the same time, each for eight workers. */
static const brw_query *shared_query;
static void *ask(void *ctx)
{
    int64_t *sum = ctx;
    for (int i = 0; i < 20; i++) {
        struct ArrowArray a;
        struct ArrowSchema s;
        if (brw_query_run(shared_query, &a, &s, NULL)) { *sum = -1; return NULL; }
        for (int64_t g = 0; g < a.length; g++) *sum += ((const int64_t *)a.children[1]->buffers[1])[g];
        a.release(&a);
        s.release(&s);
    }
    return NULL;
}

static void callers(uint32_t rg_rows)
{
    table t = { mem(sizeof(column)), 1, 50000 };
    snprintf(t.col[0].name, sizeof t.col[0].name, "c");
    random_column(&t.col[0], "u", t.n, KIND_SORTED, 0);
    write_table(&t, FACTS, rg_rows);
    brw_file *f = brw_open(FACTS, 0);
    NEED(f, "%s", brw_last_error());
    const brw_agg agg = { .kind = BRW_AGG_COUNT_STAR, .col = -1 };
    const brw_key key = { .col = 0 };
    const brw_query q = { .file = f, .aggs = &agg, .naggs = 1, .keys = &key, .nkeys = 1, .limit = -1, .nthreads = 8 };
    shared_query = &q;
    pthread_t thread[4];
    int64_t sum[4] = { 0 };
    for (int i = 0; i < 4; i++) NEED(pthread_create(&thread[i], NULL, ask, &sum[i]) == 0, "a thread");
    for (int i = 0; i < 4; i++) {
        pthread_join(thread[i], NULL);
        CHECK(sum[i] == 20 * (int64_t)t.n, "%lld rows", (long long)sum[i]);
    }
    brw_close(f);
    table_free(&t);
}

static void test_callers(void)
{
    callers(4096);
    /* The same with text whose frames are decompressed by whoever comes first. */
    text = BRW_TEXT_SMALL;
    disable = 1u << BRW_ENC_DICT | 1u << BRW_ENC_FSST;
    callers(48 * 1024);
    brw_file *f = brw_open(FACTS, 0);
    const brw_chunk *ch = f ? brw_file_chunk(f, 0, 0) : NULL;
    CHECK(ch && ch->root->enc == BRW_ENC_ZSTD && ch->root->u.str.frames->n > 1, "not several frames");
    brw_close(f);
    text = BRW_TEXT_AUTO;
    disable = 0;
}

/* A dimension table that is so large that the facts are looked at first, and text whose chunks are for
 * a single use: the join keys and the group keys must outlive them. */
static void test_large_dim(void)
{
    enum { N = 20000 };
    table t = { mem(3 * sizeof(column)), 3, N };
    for (int c = 0; c < 3; c++) {
        snprintf(t.col[c].name, sizeof t.col[c].name, "c%d", c);
        random_column(&t.col[c], c ? "u" : "l", N, KIND_SORTED, c == 2 ? 1 : 0);
    }
    for (size_t i = 0; i < N; i++) {
        t.col[0].num[i] = i;
        for (int c = 1; c < 3; c++) {
            uint8_t *to = t.col[c].bytes + i * 48;
            t.col[c].str[i] = brw_sv_make(to, (size_t)snprintf((char *)to, 48, "%s %06zu", c == 1 ? "the key of row" : "a text with the number", c == 1 ? i : i / 3));
        }
    }
    text = BRW_TEXT_SMALL;
    disable = 1u << BRW_ENC_DICT | 1u << BRW_ENC_FSST;
    write_table(&t, FACTS, 4096);
    write_table(&t, DIM, 8192);
    text = BRW_TEXT_AUTO;
    disable = 0;
    const int64_t some[3] = { 4000, 4300, 4350 };
    const brw_bytes seven = { (const uint8_t *)"7", 1 };
    const brw_pred few = { .col = 0, .op = BRW_OP_BETWEEN, .nvals = 2, .i64 = some }, has = { .col = 2, .op = BRW_OP_CONTAINS, .nvals = 1, .str = &seven };
    const brw_agg aggs[] = { { .kind = BRW_AGG_COUNT_STAR, .col = -1 }, { .kind = BRW_AGG_MAX, .col = 2 }, { .kind = BRW_AGG_SUM, .col = 0 } };
    const brw_key keys[] = { { .table = 1, .col = 2 }, { .col = 1 } };
    brw_query_stats stats[2][2];
    for (int kept = 0; kept < 2; kept++) {
        brw_file *f = brw_open(FACTS, 0), *d = brw_open(DIM, 0);
        NEED(f && d, "%s", brw_last_error());
        if (!kept) { brw_file_keep_text(f, 0); brw_file_keep_text(d, 0); }
        for (int by = 0; by < 2; by++) {             /* join on a number, and on the text itself */
            for (int more = 0; more < 2; more++) {
                const brw_join join = { .file = d, .col = by, .key = by, .preds = &has, .npreds = more };
                brw_query q = { .file = f, .preds = &few, .npreds = 1, .joins = &join, .njoins = 1,
                                .keys = keys, .nkeys = 2, .aggs = aggs, .naggs = 3, .limit = -1 };
                check_query(&q, (const table *[]){ &t, &t });
            }
            for (int kind = 0; kind < 10; kind++) {     /* of every kind, and with a table that is joined to the large one */
                const brw_pred others = { .col = 0, .op = BRW_OP_BETWEEN, .nvals = 2, .i64 = some + 1 };
                const brw_join two[] = { { .file = d, .kind = kind % 5, .col = by, .key = by, .preds = &has, .npreds = kind & 1 },
                                         { .file = d, .kind = kind / 2, .table = 1, .col = 1 - by, .key = 1 - by, .preds = &others, .npreds = 1 } };
                brw_query q = { .file = f, .preds = &few, .npreds = 1, .joins = two, .njoins = 1 + (int)below(2), .keys = kind % 5 > BRW_JOIN_LEFT ? keys + 1 : keys, .nkeys = 1,
                                .aggs = aggs, .naggs = 3, .limit = -1 };
                check_query(&q, (const table *[]){ &t, &t, &t });
            }
            const brw_join join = { .file = d, .col = by, .key = by };
            brw_query q = { .file = f, .preds = &few, .npreds = 1, .joins = &join, .njoins = 1, .aggs = aggs, .naggs = 3, .limit = -1, .nthreads = 8 };
            struct ArrowArray a;
            struct ArrowSchema s;
            NEED(brw_query_run(&q, &a, &s, &stats[kept][by]) == 0, "%s", brw_last_error());
            a.release(&a);
            s.release(&s);
        }
        brw_close(f);
        brw_close(d);
    }
    for (int by = 0; by < 2; by++)
        CHECK(stats[0][by].bytes_touched == stats[1][by].bytes_touched && stats[0][by].rows_passed == 301, "%llu and %llu bytes",
              (unsigned long long)stats[0][by].bytes_touched, (unsigned long long)stats[1][by].bytes_touched);
    table_free(&t);
}

/* Frames that do not decompress, in the facts and in the dimension table: every way to read them
 * gives an error. */
static void test_damaged_frames(void)
{
    table t = { mem(2 * sizeof(column)), 2, 20000 };
    for (int c = 0; c < 2; c++) {
        snprintf(t.col[c].name, sizeof t.col[c].name, "c%d", c);
        random_column(&t.col[c], c ? "u" : "l", t.n, KIND_SORTED, 0);
    }
    text = BRW_TEXT_SMALL;
    disable = 1u << BRW_ENC_DICT | 1u << BRW_ENC_FSST;
    write_table(&t, FACTS, 4096);
    write_table(&t, DIM, 4096);
    text = BRW_TEXT_AUTO;
    disable = 0;
    /* All frames of the file: each starts with the magic number of zstd, and its first block follows 9
     * bytes later. */
    FILE *file = fopen(FACTS, "r+b");
    NEED(file, "open");
    static uint8_t bytes[1 << 20];
    size_t size = fread(bytes, 1, sizeof bytes, file), found = 0;
    for (size_t at = 0; at + 12 <= size; at++) {
        if (memcmp(bytes + at, "\x28\xb5\x2f\xfd", 4)) continue;
        memset(bytes + at + 9, 0xff, 3);
        found++;
    }
    CHECK(found == 5 && size < sizeof bytes, "%zu frames in %zu bytes", found, size);
    rewind(file);
    fwrite(bytes, 1, size, file);
    fclose(file);
    brw_file *checked = brw_open(FACTS, 0), *bad = brw_open(FACTS, BRW_OPEN_NO_VERIFY), *good = brw_open(DIM, 0);
    NEED(checked && bad && good, "%s", brw_last_error());
    const brw_agg count = { .kind = BRW_AGG_COUNT_STAR, .col = -1 }, least = { .kind = BRW_AGG_MIN, .col = 1 };
    const brw_key key = { .col = 1 }, dim_key = { .table = 1, .col = 1 };
    const brw_bytes seven = { (const uint8_t *)"7", 1 };
    const brw_pred has = { .col = 1, .op = BRW_OP_CONTAINS, .nvals = 1, .str = &seven };
    const int64_t some = 100;
    const brw_pred few = { .col = 0, .op = BRW_OP_LT, .nvals = 1, .i64 = &some };
    brw_join text_good = { .file = good, .col = 1, .key = 1 }, text_bad = { .file = bad, .col = 1, .key = 1 }, number = { .file = bad }, has_seven = { .file = bad, .preds = &has, .npreds = 1 };
    brw_join *const all[] = { &text_bad, &number, &has_seven };
    const brw_query TRY[] = {
        { .file = bad, .aggs = &count, .preds = &has, .npreds = 1 },
        { .file = bad, .aggs = &count, .preds = &has, .npreds = 1, .flags = BRW_Q_NO_PUSHDOWN },
        { .file = bad, .aggs = &least },
        { .file = bad, .aggs = &least, .preds = &few, .npreds = 1 },
        { .file = bad, .aggs = &least, .flags = BRW_Q_NO_LATE },
        { .file = bad, .aggs = &count, .keys = &key, .nkeys = 1 },
        { .file = bad, .aggs = &count, .joins = &text_good, .njoins = 1 },
        { .file = bad, .aggs = &count, .joins = &text_good, .njoins = 1, .preds = &few, .npreds = 1 },
        { .file = good, .aggs = &count, .joins = &text_bad, .njoins = 1 },
        { .file = good, .aggs = &count, .joins = &has_seven, .njoins = 1 },
        { .file = good, .aggs = &count, .joins = &number, .njoins = 1, .keys = &dim_key, .nkeys = 1 },
    };
    for (size_t i = 0; i < 2 * (sizeof TRY / sizeof *TRY); i++) {
        brw_query q = TRY[i / 2];
        q.naggs = 1;
        q.limit = -1;
        q.nthreads = i % 2 ? 8 : 1;
        CHECK(fails(&q, "column 1 'c1', row group ") && strstr(brw_last_error(), "does not decompress"), "query %zu: %s", i / 2, brw_last_error());
        if (q.file == bad) q.file = checked;
        for (int k = 0; k < 3; k++) all[k]->file = checked;
        CHECK(fails(&q, "checksum"), "query %zu: %s", i / 2, brw_last_error());
        for (int k = 0; k < 3; k++) all[k]->file = bad;
    }
    brw_query q = { .file = bad, .aggs = &count, .naggs = 1, .limit = -1, .preds = &few, .npreds = 1 };
    struct ArrowArray a;
    struct ArrowSchema s;
    CHECK(brw_query_run(&q, &a, &s, NULL) == 0, "a query that reads no text: %s", brw_last_error());
    a.release(&a);
    s.release(&s);
    brw_close(checked);
    brw_close(bad);
    brw_close(good);
    table_free(&t);
}

static void test_bitplane_queries(void)
{
    enum { N = 4096 };
    table t = { .n = N, .ncols = 4, .col = calloc(4, sizeof *t.col) };
    const char *fmts[] = { "l", "l", "l", "g" };
    for (int c = 0; c < 4; c++) {
        t.col[c].format = fmts[c];
        snprintf(t.col[c].name, sizeof t.col[c].name, "c%d", c);
        NEED(brw_col_parse(fmts[c], &t.col[c].type) == 0, "parse");
        t.col[c].num = mem(N * 8);
        t.col[c].valid = c < 2 ? mem(N) : NULL;
    }
    for (size_t i = 0; i < N; i++) {
        t.col[0].num[i] = (uint64_t)(1 + (int64_t)(i % 50));
        t.col[1].num[i] = (uint64_t)(int64_t)(i % 11);
        t.col[2].num[i] = (uint64_t)(100 + (int64_t)(i % 200));
        t.col[3].num[i] = brw_f64_bits((double)(i % 100));
        t.col[0].valid[i] = (uint8_t)(i % 10 != 0);
        t.col[1].valid[i] = (uint8_t)(i % 13 != 0);
    }
    disable = 0;
    write_table(&t, FACTS, 1024);
    brw_file *f = brw_open(FACTS, 0);
    NEED(f, "%s", brw_last_error());
    /* Test filtered/nullable SUM, AVG, SUM(a*b), SUM(a*(1-b)), SUM(x*x), MEDIAN + MEDIAN(x+1), a < b, NOT (a < b), NO_BITPLANE */
    const brw_expr mul_ab[] = { { .op = BRW_X_COL, .col = 0 }, { .op = BRW_X_COL, .col = 1 }, { .op = BRW_X_MUL } };
    const brw_expr mul_a1b[] = { { .op = BRW_X_COL, .col = 0 }, { .op = BRW_X_DEC, .i64 = 10 }, { .op = BRW_X_COL, .col = 1 }, { .op = BRW_X_SUB }, { .op = BRW_X_MUL } };
    const brw_expr sq_a[] = { { .op = BRW_X_COL, .col = 0 }, { .op = BRW_X_COL, .col = 0 }, { .op = BRW_X_MUL } };
    const brw_expr a_plus1[] = { { .op = BRW_X_COL, .col = 0 }, { .op = BRW_X_DEC, .i64 = 1 }, { .op = BRW_X_ADD } };
    const brw_expr cmp_lt[] = { { .op = BRW_X_COL, .col = 0 }, { .op = BRW_X_COL, .col = 1 }, { .op = BRW_X_CMP, .col = BRW_OP_LT } };
    const brw_agg aggs[] = {
        { .kind = BRW_AGG_SUM, .col = 0 },
        { .kind = BRW_AGG_AVG, .col = 0 },
        { .kind = BRW_AGG_SUM, .col = -1, .expr = mul_ab, .nexpr = 3 },
        { .kind = BRW_AGG_SUM, .col = -1, .expr = mul_a1b, .nexpr = 5 },
        { .kind = BRW_AGG_SUM, .col = -1, .expr = sq_a, .nexpr = 3 },
        { .kind = BRW_AGG_MEDIAN, .col = 0 },
        { .kind = BRW_AGG_MEDIAN, .col = -1, .expr = a_plus1, .nexpr = 3 },
    };
    const brw_pred p_not_lt[] = { { .op = BRW_OP_TRUE, .expr = cmp_lt, .nexpr = 3 }, { .op = BRW_OP_NOT, .nvals = 1 } };
    for (int mode = 0; mode < 2; mode++) {
        brw_query q_on = { .file = f, .aggs = aggs, .naggs = 7, .limit = -1, .preds = mode ? p_not_lt : NULL, .npreds = mode ? 2 : 0, .nthreads = 4 };
        brw_query q_off = q_on;
        q_off.flags = BRW_Q_NO_BITPLANE;
        struct ArrowArray a1, a2;
        struct ArrowSchema s1, s2;
        NEED(brw_query_run(&q_on, &a1, &s1, NULL) == 0, "%s", brw_last_error());
        NEED(brw_query_run(&q_off, &a2, &s2, NULL) == 0, "%s", brw_last_error());
        for (int c = 0; c < 7; c++) {
            const struct ArrowArray *k1 = a1.children[c], *k2 = a2.children[c];
            CHECK(k1->null_count == k2->null_count, "mode %d agg %d null_count", mode, c);
            if (k1->null_count == 0) {
                CHECK(memcmp(k1->buffers[1], k2->buffers[1], 8) == 0, "mode %d agg %d value mismatch", mode, c);
            }
        }
        double m0, m1;
        memcpy(&m0, a1.children[5]->buffers[1], 8);
        memcpy(&m1, a1.children[6]->buffers[1], 8);
        CHECK(a1.children[5]->null_count != 0 || m1 == m0 + 1.0, "mode %d median(x+1) != median(x)+1: %.1f vs %.1f", mode, m1, m0);
        a1.release(&a1); s1.release(&s1);
        a2.release(&a2); s2.release(&s2);
    }
    brw_close(f);
    table_free(&t);
}

int main(int argc, char **argv)
{
    snprintf(FACTS, sizeof FACTS, "%s.%d.brw", argv[0], (int)getpid());
    snprintf(DIM, sizeof DIM, "%s.%d.dim.brw", argv[0], (int)getpid());
    snprintf(DIM2, sizeof DIM2, "%s.%d.dim2.brw", argv[0], (int)getpid());
    if (argc > 2) rounds = atoi(argv[2]);
    if (argc > 3) rng_state = strtoull(argv[3], NULL, 10) * 0x9E3779B97F4A7C15u + 1;
    static const struct { const char *name; void (*run)(void); } TESTS[] = {
        { "errors", test_errors }, { "calendar", test_calendar }, { "memory", test_memory }, { "corrupt", test_corrupt }, { "random", test_random }, { "callers", test_callers }, { "large_dim", test_large_dim }, { "frames", test_damaged_frames }, { "groups", test_many_groups },
        { "failures", test_failures }, { "rising", test_rising_text }, { "bitplane", test_bitplane_queries },
    };
    for (size_t i = 0; i < sizeof TESTS / sizeof *TESTS; i++) {
        if (argc > 1 && strcmp(argv[1], TESTS[i].name) != 0 && strcmp(argv[1], "all") != 0) continue;     /* the first argument: one test */
        int before = failures;
        TESTS[i].run();
        printf("%-10s %s\n", TESTS[i].name, failures == before ? "ok" : "FAILED");
        fflush(stdout);
    }
    unlink(FACTS);
    unlink(DIM);
    unlink(DIM2);
    if (argc == 1) CHECK(exact_exprs > 200 && float_exprs > 100 && text_exprs > 50 && time_exprs > 50, "too few expressions: %zu exact, %zu with floats, %zu of text, %zu of times", exact_exprs, float_exprs, text_exprs, time_exprs);
    if (argc == 1) CHECK(tests_made > 200 && wheres_made > 50 && done > 10 * (refused + open_ones), "%zu comparisons, %zu conditions after joins, %zu results, %zu joins refused, %zu numbers that did not fit", tests_made, wheres_made, done, refused, open_ones);
    if (argc == 1) CHECK(zstd_chunks > 5, "only %zu ZSTD chunks in the random tables", zstd_chunks);
    printf("%d failures\n", failures);
    return failures != 0;
}
