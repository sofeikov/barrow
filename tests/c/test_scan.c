/* brw_scan, brw_take, brw_top and the Arrow arrays they make, against plain loops over the data that was
 * written. Every array is read as a consumer would read it, with all bounds checked. */
#include "arrow_parts.h"
#include "frames.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

static int failures;
static char PATH[600];         /* a file next to this program */
static char PART[8][620];      /* and the same table in several files, */
static uint32_t nparts;        /* or 0 */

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

/* ---- data ---- */

typedef struct {
    const char *format;
    char name[16];
    brw_col type;
    size_t n;
    uint64_t *num;             /* the bytes of the Arrow value, extended with zeros */
    brw_sv *str;
    uint8_t *bytes;
    uint8_t *valid;            /* one byte for each row; NULL: no nulls */
} column;

static bool is_str(const column *c) { return c->type.cls == BRW_CLS_STR; }
static bool is_float(const column *c) { return c->type.cls == BRW_CLS_F64 || c->type.xform == BRW_XF_F32; }
static bool is_valid(const column *c, size_t i) { return !c->valid || c->valid[i]; }

enum { KIND_CONST, KIND_SMALL, KIND_WIDE, KIND_SORTED, KIND_RUNS, KIND_RARE, KIND_COUNT };

static uint64_t random_num(const column *c, int kind, size_t i, uint64_t before)
{
    static const double SPECIAL[] = { 0.0, -0.0, INFINITY, -INFINITY, NAN, 1.5, -1.5 };
    if (kind == KIND_RUNS && i > 0 && below(30)) return before;
    if (kind == KIND_RARE && below(40)) kind = KIND_CONST;
    uint64_t x = kind == KIND_CONST ? 1 : kind == KIND_WIDE ? rnd() : kind == KIND_SORTED ? i / 3 : below(200) - 100 * c->type.is_signed;
    if (is_float(c) && kind != KIND_WIDE) {
        double d = (kind == KIND_SMALL && below(20) == 0) || (kind == KIND_RUNS && below(2)) ? SPECIAL[below(7)] : (double)(int64_t)x / 4;
        float f = (float)d;
        uint32_t low;
        memcpy(&low, &f, 4);
        x = c->type.width == 8 ? brw_f64_bits(d) : low;
    }
    unsigned width = c->type.width;
    return width == 0 ? x & 1 : width >= 8 ? x : x & ((UINT64_C(1) << (8 * width)) - 1);
}

#define LONGEST 80
/* Text that a symbol table compresses, random bytes, and few strings that repeat. */
static size_t random_str(int kind, size_t i, char *to)
{
    static const char *const WORD[] = { "", "a", "twelve bytes", "thirteen byte", "https://example.org/a/long/path?q=", "watermelon" };
    if (kind == KIND_RARE && below(40)) kind = KIND_CONST;
    switch (kind) {
    case KIND_CONST: return (size_t)snprintf(to, LONGEST, "constant value");
    case KIND_SORTED: return (size_t)snprintf(to, LONGEST, "http://example.org/item/%07zu", i);
    case KIND_WIDE: {
        size_t len = below(3) ? below(LONGEST) : below(14);
        for (size_t k = 0; k < len; k++) to[k] = (char)rnd();
        return len;
    }
    case KIND_RUNS: return (size_t)snprintf(to, LONGEST, "%s%zu", WORD[below(6)], below(100000));
    default: return (size_t)snprintf(to, LONGEST, "%s%zu", WORD[below(6)], below(3));
    }
}

static column random_column(const char *format, size_t number, size_t n, int kind, int nulls)
{
    column c = { .format = format, .n = n };
    snprintf(c.name, sizeof c.name, "col %zu", number);
    NEED(brw_col_parse(format, &c.type) == 0, "%s", brw_last_error());
    if (c.type.is_null) nulls = 3;
    if (is_str(&c)) {
        c.str = mem(n * sizeof *c.str);
        c.bytes = mem(n * LONGEST);
        for (size_t i = 0; i < n; i++) {
            char *to = (char *)c.bytes + i * LONGEST;
            c.str[i] = brw_sv_make((uint8_t *)to, random_str(kind, i, to));
        }
    } else {
        c.num = mem(n * 8);
        for (size_t i = 0; i < n; i++) c.num[i] = random_num(&c, kind, i, i ? c.num[i - 1] : 0);
    }
    if (nulls == 0) return c;
    c.valid = mem(n);              /* 1 a few, 2 many, 3 all, 4 some row groups or blocks as a whole */
    for (size_t i = 0; i < n; i++) c.valid[i] = nulls == 1 ? below(50) != 0 : nulls == 2 ? below(3) == 0 : nulls == 3 ? 0 : i / 2048 % 2;
    return c;
}

static void column_free(column *c)
{
    free(c->num);
    free(c->str);
    free(c->bytes);
    free(c->valid);
}

/* ---- writing ---- */

static void put_bit(uint8_t *bits, size_t i, bool on) { if (on) bits[i / 8] |= (uint8_t)(1u << (i % 8)); }

/* A number as Arrow data of w bytes. Decimals may have more than 8. */
static void put_num(uint8_t *to, size_t w, uint64_t x)
{
    const uint64_t words[4] = { x, (int64_t)x < 0 ? ~UINT64_C(0) : 0, (int64_t)x < 0 ? ~UINT64_C(0) : 0, (int64_t)x < 0 ? ~UINT64_C(0) : 0 };
    memcpy(to, words, w);
}

static struct ArrowArray make_array(const column *c, size_t from, size_t n, const void **buffers)
{
    if (c->type.is_null) return (struct ArrowArray){ .length = (int64_t)n, .null_count = (int64_t)n };
    uint8_t *bits = mem((n + 7) / 8), *data;
    for (size_t i = 0; i < n; i++) put_bit(bits, i, is_valid(c, from + i));
    if (is_str(c)) {
        int32_t *off = mem((n + 1) * 4);
        data = mem(n * LONGEST);
        for (size_t i = 0; i < n; i++) {
            const brw_sv *s = &c->str[from + i];
            if (s->len) memcpy(data + off[i], brw_sv_data(s), s->len);
            off[i + 1] = off[i] + (int32_t)s->len;
        }
        buffers[1] = off;
        buffers[2] = data;
    } else {
        size_t w = c->type.width;
        data = mem(w ? n * w : (n + 7) / 8);
        for (size_t i = 0; i < n; i++) {
            if (w) put_num(data + i * w, w, c->num[from + i]);
            else put_bit(data, i, c->num[from + i]);
        }
        buffers[1] = data;
    }
    buffers[0] = bits;
    return (struct ArrowArray){ .length = (int64_t)n, .null_count = -1, .n_buffers = is_str(c) ? 3 : 2, .buffers = buffers };
}

static void write_rows(const char *path, const column *cols, size_t ncols, size_t first, size_t n, const brw_write_opts *o)
{
    struct ArrowSchema *kids = mem(ncols * sizeof *kids), **at = mem(ncols * sizeof *at);
    for (size_t i = 0; i < ncols; i++) {
        kids[i] = (struct ArrowSchema){ .format = cols[i].format, .name = cols[i].name, .flags = ARROW_FLAG_NULLABLE };
        at[i] = &kids[i];
    }
    struct ArrowSchema root = { .format = "+s", .n_children = (int64_t)ncols, .children = at };
    brw_writer *w = open_writer(path, &root, o);
    NEED(w, "%s", brw_last_error());
    struct ArrowArray *arrays = mem(ncols * sizeof *arrays), **ptrs = mem(ncols * sizeof *ptrs);
    const void *(*buffers)[3] = mem(ncols * sizeof *buffers), *none = NULL;
    for (size_t from = 0; from < n; from += o->rg_rows) {
        size_t rows = brw_min(n - from, o->rg_rows);
        for (size_t i = 0; i < ncols; i++) { arrays[i] = make_array(&cols[i], first + from, rows, buffers[i]); ptrs[i] = &arrays[i]; }
        struct ArrowArray batch = { .length = (int64_t)rows, .n_buffers = 1, .buffers = &none, .n_children = (int64_t)ncols, .children = ptrs };
        NEED(brw_writer_write(w, &batch) == 0, "%s", brw_last_error());
        for (size_t i = 0; i < ncols; i++) for (int64_t b = 0; b < arrays[i].n_buffers; b++) free((void *)buffers[i][b]);
    }
    NEED(brw_writer_close(w) == 0, "%s", brw_last_error());
    free(kids); free(at); free(arrays); free(ptrs); free(buffers);
}

static void write_file(const column *cols, size_t ncols, size_t n, const brw_write_opts *o)
{
    write_rows(PATH, cols, ncols, 0, n, o);
    nparts = 0;                /* those of the table before */
}

/* The same rows once more, cut anywhere: some files may be empty or have one row, and each has row groups of its own size. */
static void write_parts(const column *cols, size_t ncols, size_t n, const brw_write_opts *o)
{
    uint32_t count = 2 + (uint32_t)below(7);
    size_t at = 0;
    for (nparts = 0; nparts < count; nparts++) {
        brw_write_opts own = *o;
        size_t left = n - at, rows = nparts + 1 == count ? left : below(4) ? below(left / 2 + 2) : brw_min(below(2), left);
        rows = brw_min(rows, left);
        own.rg_rows = below(2) ? o->rg_rows : 1024 * (1 + (uint32_t)below(o->rg_rows / 1024));
        snprintf(PART[nparts], sizeof PART[nparts], "%s.%u", PATH, nparts);
        write_rows(PART[nparts], cols, ncols, at, rows, &own);
        at += rows;
    }
}

static brw_file *open_parts(void)
{
    const char *paths[8];
    for (uint32_t i = 0; i < nparts; i++) paths[i] = PART[i];
    brw_file *f = brw_open_many(paths, nparts, 0);
    NEED(f, "%s", brw_last_error());
    return f;
}

/* ---- reading Arrow arrays ---- */

static bool bit_at(const void *bits, size_t i) { return ((const uint8_t *)bits)[i / 8] >> (i % 8) & 1; }

/* The string in slot i, or false when a view or an offset is wrong. */
static bool read_string(const struct ArrowArray *a, const char *format, size_t i, brw_sv *out)
{
    if (format[0] != 'v') {
        const int32_t *off = a->buffers[1];
        if (off[0] < 0 || off[i] < off[0] || off[i + 1] < off[i] || off[a->length] < off[i + 1]) return false;
        *out = brw_sv_make((const uint8_t *)a->buffers[2] + off[i], (size_t)(off[i + 1] - off[i]));
        return true;
    }
    struct { int32_t len; uint8_t prefix[4]; int32_t buffer, offset; } v;
    memcpy(&v, (const uint8_t *)a->buffers[1] + 16 * i, 16);
    if (v.len < 0) return false;
    if (v.len <= 12) {
        *out = brw_sv_make((const uint8_t *)a->buffers[1] + 16 * i + 4, (size_t)v.len);
        return memcmp(out, (const uint8_t *)a->buffers[1] + 16 * i, 16) == 0;      /* zeros after the bytes */
    }
    const int64_t *sizes = a->buffers[a->n_buffers - 1];
    if (v.buffer < 0 || v.buffer >= a->n_buffers - 3 || v.offset < 0 || (int64_t)v.offset + v.len > sizes[v.buffer]) return false;
    *out = brw_sv_make((const uint8_t *)a->buffers[2 + v.buffer] + v.offset, (size_t)v.len);
    return memcmp(out->prefix, v.prefix, 4) == 0;
}

/* Slot i of `a` holds row `row` of the column. */
static bool same_value(const struct ArrowArray *a, const struct ArrowSchema *s, size_t i, const column *c, size_t row)
{
    if (c->type.is_null) return a->n_buffers == 0 && a->null_count == a->length;
    if ((!a->buffers[0] || bit_at(a->buffers[0], i)) != is_valid(c, row)) return false;
    if (!is_valid(c, row)) return true;
    if (is_str(c)) {
        brw_sv got;
        if (!s->dictionary) return read_string(a, s->format, i, &got) && brw_sv_eq(&got, &c->str[row]);
        uint32_t code = ((const uint32_t *)a->buffers[1])[i];
        return code < a->dictionary->length && read_string(a->dictionary, s->dictionary->format, code, &got) && brw_sv_eq(&got, &c->str[row]);
    }
    uint64_t got = 0;
    if (c->type.width > 8) {
        uint8_t want[32];
        put_num(want, c->type.width, c->num[row]);
        return memcmp((const uint8_t *)a->buffers[1] + i * c->type.width, want, c->type.width) == 0;
    }
    if (c->type.is_bool) got = bit_at(a->buffers[1], i);
    else memcpy(&got, (const uint8_t *)a->buffers[1] + i * c->type.width, c->type.width);
    return got == c->num[row];
}

static void check_array(const struct ArrowArray *a, const struct ArrowSchema *s, const column *c, const size_t *rows, size_t n)
{
    CHECK(a->release && a->length == (int64_t)n && a->offset == 0 && a->n_children == 0, "%s: %lld rows, not %zu", c->name, (long long)a->length, n);
    CHECK(!a->dictionary == !s->dictionary, "%s", c->name);
    size_t nulls = 0, wrong = 0, first = 0;
    for (size_t i = 0; i < n; i++) {
        nulls += !is_valid(c, rows[i]);
        if (!same_value(a, s, i, c, rows[i]) && wrong++ == 0) first = i;
    }
    CHECK(wrong == 0, "%s '%s': %zu rows of %zu are wrong, the first is %zu (row %zu)", c->name, s->format, wrong, n, first, rows[first]);
    CHECK(a->null_count == (int64_t)nulls && (nulls == 0 || c->type.is_null || a->buffers[0]), "%s: %lld nulls, not %zu", c->name, (long long)a->null_count, nulls);
}

static size_t auto_layouts[2];  /* columns that AUTO gave as views, and as dictionaries */

static void check_schema(const struct ArrowSchema *s, const column *cols, const int32_t *which, size_t ncols, int layout)
{
    CHECK(s->release && !strcmp(s->format, "+s") && s->n_children == (int64_t)ncols, "schema");
    for (size_t i = 0; i < ncols; i++) {
        const struct ArrowSchema *k = s->children[i];
        const column *c = &cols[which[i]];
        int strings = layout != BRW_STR_AUTO ? layout : k->dictionary ? BRW_STR_DICT : BRW_STR_VIEW;
        if (is_str(c) && layout == BRW_STR_AUTO) auto_layouts[strings == BRW_STR_DICT]++;
        const char *want = !is_str(c) || strings == BRW_STR_UTF8 ? c->format : strings == BRW_STR_DICT ? "I" : c->type.is_utf8 ? "vu" : "vz";
        CHECK(!strcmp(k->format, want) && !strcmp(k->name, c->name) && k->flags == ARROW_FLAG_NULLABLE, "%s: %s", c->name, k->format);
        CHECK((k->dictionary != NULL) == (is_str(c) && strings == BRW_STR_DICT), "%s", c->name);
        if (k->dictionary) CHECK(!strcmp(k->dictionary->format, c->format), "%s", c->name);
    }
}

/* ---- predicates ---- */

typedef struct {
    brw_pred p;
    int64_t i64[4];
    double f64[4];
    brw_bytes str[4];
    uint8_t bytes[4][LONGEST];
} pred;

static double as_double(const column *c, uint64_t x) { return c->type.cls == BRW_CLS_F64 ? brw_bits_f64(x) : brw_bits_f32(x); }
static int64_t as_int(const column *c, uint64_t x)
{
    unsigned up = c->type.is_signed && c->type.width < 8 ? 64 - 8 * c->type.width : 0;
    return (int64_t)(x << up) >> up;
}

/* A condition with constants from the data, so that it holds for some rows. */
static void random_pred(pred *p, const column *cols, size_t ncols)
{
    memset(p, 0, sizeof *p);
    p->p.col = (int32_t)below(ncols);
    const column *c = &cols[p->p.col];
    do p->p.op = (int32_t)below(BRW_OP_NOT_NULL + 1); while (!is_str(c) && p->p.op >= BRW_OP_PREFIX && p->p.op <= BRW_OP_NOT_CONTAINS);
    p->p.nvals = p->p.op >= BRW_OP_IS_NULL ? 0 : p->p.op == BRW_OP_BETWEEN ? 2 : p->p.op == BRW_OP_IN ? 4 : 1;
    for (int i = 0; i < 4; i++) {
        size_t row = below(c->n);
        if (!is_str(c)) {
            if (is_float(c)) p->f64[i] = as_double(c, c->num[row]);
            else p->i64[i] = as_int(c, c->num[row]);
            continue;
        }
        size_t len = c->str[row].len, from = p->p.op == BRW_OP_CONTAINS || p->p.op == BRW_OP_NOT_CONTAINS ? len / 3 : 0;
        if (p->p.op >= BRW_OP_PREFIX) len = brw_min(len, from + 1 + below(6));
        if (len > from) memcpy(p->bytes[i], brw_sv_data(&c->str[row]) + from, len - from);
        p->str[i] = (brw_bytes){ p->bytes[i], len - from };
    }
    p->p.i64 = p->i64;
    p->p.f64 = p->f64;
    p->p.str = p->str;
}

/* -1, 0, 1, or 2 when a NaN has no order. */
static int compare(const column *c, size_t row, const pred *p, int i)
{
    if (is_str(c)) {
        brw_sv x = brw_sv_make(p->str[i].p, p->str[i].len);
        int r = brw_sv_cmp(&c->str[row], &x);
        return (r > 0) - (r < 0);
    }
    if (is_float(c)) {
        double x = as_double(c, c->num[row]), y = p->f64[i];
        return isnan(x) || isnan(y) ? 2 : (x > y) - (x < y);
    }
    int64_t x = as_int(c, c->num[row]), y = p->i64[i];
    return c->type.xform == BRW_XF_U64 ? ((uint64_t)x > (uint64_t)y) - ((uint64_t)x < (uint64_t)y) : (x > y) - (x < y);
}

static bool contains(const brw_sv *s, const brw_bytes *x)
{
    const uint8_t *p = brw_sv_data(s);
    for (size_t i = 0; i + x->len <= s->len; i++) if (memcmp(p + i, x->p, x->len) == 0) return true;
    return false;
}

static bool satisfies(const column *cols, size_t row, const pred *p)
{
    const column *c = &cols[p->p.col];
    if (p->p.op == BRW_OP_IS_NULL) return !is_valid(c, row);
    if (!is_valid(c, row)) return false;
    int r = p->p.nvals ? compare(c, row, p, 0) : 0;
    switch (p->p.op) {
    case BRW_OP_GT: return r == 1;
    case BRW_OP_GE: return r == 1 || r == 0;
    case BRW_OP_LT: return r == -1;
    case BRW_OP_LE: return r == -1 || r == 0;
    case BRW_OP_EQ: return r == 0;
    case BRW_OP_NE: return r != 0;
    case BRW_OP_BETWEEN: { int q = compare(c, row, p, 1); return (r == 0 || r == 1) && (q == 0 || q == -1); }
    case BRW_OP_IN: return r == 0 || compare(c, row, p, 1) == 0 || compare(c, row, p, 2) == 0 || compare(c, row, p, 3) == 0;
    case BRW_OP_PREFIX: return c->str[row].len >= p->str[0].len && memcmp(brw_sv_data(&c->str[row]), p->str[0].p, p->str[0].len) == 0;
    case BRW_OP_CONTAINS: return contains(&c->str[row], &p->str[0]);
    case BRW_OP_NOT_CONTAINS: return !contains(&c->str[row], &p->str[0]);
    default: return true;
    }
}

/* ---- scans ---- */

static const char *const FORMATS[] = {
    "c", "C", "s", "S", "i", "I", "l", "L", "f", "g", "b", "u", "z", "tdD", "tdm", "tts", "ttu", "tsm:UTC", "tDn", "u", "u", "g", "l",
    "d:15,2", "d:9,4,32", "d:18,0,64", "d:76,10,256", "n",
};
#define NFORMATS (sizeof FORMATS / sizeof *FORMATS)

typedef struct {
    column *cols;
    size_t ncols, n;
    uint32_t rg_rows;
} table;

static size_t zstd_chunks;      /* in the files of random_table */

static void count_zstd(size_t ncols)
{
    brw_file *f = brw_open(PATH, 0);
    NEED(f, "%s", brw_last_error());
    for (uint32_t rg = 0; rg < brw_num_rgs(f); rg++) {
        for (uint32_t c = 0; c < ncols; c++) {
            const brw_chunk *ch = brw_file_chunk(f, rg, c);
            NEED(ch, "%s", brw_last_error());
            zstd_chunks += ch->root && ch->root->enc == BRW_ENC_ZSTD;
        }
    }
    brw_close(f);
}

static table random_table(size_t ncols, size_t n, uint32_t rg_rows)
{
    table t = { mem(ncols * sizeof *t.cols), ncols, n, rg_rows };
    for (size_t i = 0; i < ncols; i++) {
        size_t f = ncols == NFORMATS ? i : below(NFORMATS);
        t.cols[i] = random_column(FORMATS[f], i, n, (int)below(KIND_COUNT), below(2) ? 0 : 1 + (int)below(4));
    }
    /* Dictionaries fit most of these strings, so forbid them now and then. */
    uint32_t disable = below(2) ? 0 : 1u << BRW_ENC_DICT | (below(2) ? 1u << BRW_ENC_FSST : 0) | (below(2) ? 1u << BRW_ENC_BITPACK : 0);
    /* Without FSST as well, SMALL makes ZSTD nodes of most text. The other two make none of rows. */
    int32_t text = below(2) ? BRW_TEXT_SMALL : (int32_t)below(3);
    brw_write_opts o = { .rg_rows = rg_rows, .max_depth = -1, .disable = disable, .nthreads = 1, .text = text };
    write_file(t.cols, ncols, n, &o);
    write_parts(t.cols, ncols, n, &o);
    count_zstd(ncols);
    return t;
}

static void table_free(table *t)
{
    for (size_t i = 0; i < t->ncols; i++) column_free(&t->cols[i]);
    free(t->cols);
}

typedef struct {
    int32_t cols[40];
    int32_t ncols;             /* as given to brw_scan: -1 for all */
    size_t nout;
    int strings, nthreads;
} request;

static request random_request(const table *t)
{
    static const int THREADS[] = { 1, 1, 3, 8 };
    request q = { .strings = (int)below(4), .nthreads = THREADS[below(4)] };
    q.ncols = below(4) == 0 ? -1 : (int32_t)below(8);
    q.nout = q.ncols < 0 ? t->ncols : (size_t)q.ncols;
    for (size_t i = 0; i < q.nout; i++) q.cols[i] = q.ncols < 0 ? (int32_t)i : (int32_t)below(t->ncols);
    return q;
}

#define MOST_PREDS 16

/* All rows that a scan should deliver. */
static size_t expected_rows(const table *t, const pred *p, size_t np, size_t *rows)
{
    size_t m = 0;
    for (size_t i = 0; i < t->n; i++) {
        bool ok = true;
        int value[MOST_PREDS], depth = 0;
        for (size_t k = 0; k < np; k++) {
            if (p[k].p.op >= BRW_OP_AND) { depth = join_values(&p[k].p, value, depth); continue; }
            bool unknown = !is_valid(&t->cols[p[k].p.col], i) && p[k].p.op != BRW_OP_IS_NULL && p[k].p.op != BRW_OP_NOT_NULL;
            value[depth++] = unknown ? 1 : 2 * satisfies(t->cols, i, &p[k]);
        }
        for (int k = 0; k < depth; k++) ok &= value[k] == 2;
        if (ok) rows[m++] = i;
    }
    return m;
}

static void open_scan(brw_file *f, const request *q, const pred *p, size_t np, struct ArrowArrayStream *st)
{
    brw_pred *preds = mem(np * sizeof *preds);
    pred *copy = mem(np * sizeof *copy);
    for (size_t i = 0; i < np; i++) {      /* the stream must not need the caller's memory */
        copy[i] = p[i];
        for (int k = 0; k < 4; k++) if (p[i].str[k].p) copy[i].str[k].p = copy[i].bytes[k];
        preds[i] = p[i].p;
        preds[i].i64 = copy[i].i64;
        preds[i].f64 = copy[i].f64;
        preds[i].str = copy[i].str;
    }
    int32_t *cols = mem(q->nout * 4);
    memcpy(cols, q->cols, q->nout * 4);
    NEED(brw_scan(f, cols, q->ncols, preds, (int32_t)np, q->strings, q->nthreads, st) == 0, "%s", brw_last_error());
    memset(copy, 0xee, np * sizeof *copy);
    memset(cols, 0xee, q->nout * 4);
    free(preds); free(copy); free(cols);
}

static void check_batch(const table *t, const request *q, const struct ArrowArray *a, const struct ArrowSchema *s, const size_t *rows, size_t n)
{
    CHECK(a->n_children == (int64_t)q->nout && a->n_buffers == 1 && a->null_count == 0 && a->length == (int64_t)n, "batch");
    for (size_t i = 0; i < q->nout; i++) check_array(a->children[i], s->children[i], &t->cols[q->cols[i]], rows, n);
}

#define MAX_BATCHES 64

/* The table of random_table, in one file or in several. */
static brw_file *open_file(void)
{
    brw_file *f = nparts && below(2) ? open_parts() : brw_open(PATH, 0);
    NEED(f, "%s", brw_last_error());
    /* Without room for text, a chunk with frames is for a single use. */
    if (below(2)) brw_file_keep_text(f, below(2) ? 0 : 200000);
    return f;
}

/* The row group of every row. */
static uint32_t *groups_of(const brw_file *f, size_t n)
{
    uint32_t *group = mem(n * sizeof *group);
    size_t at = 0;
    CHECK(brw_num_rows(f) == n && brw_rg_rows(f, brw_num_rgs(f)) == 0, "%zu rows", (size_t)brw_num_rows(f));
    for (uint32_t rg = 0; rg < brw_num_rgs(f); rg++) {
        CHECK(brw_rg_first(brw_file_map(f), rg) == at && brw_rg_rows(f, rg) <= brw_rg_size(f), "row group %u", rg);
        for (uint32_t i = 0; i < brw_rg_rows(f, rg); i++, at++) {
            group[at] = rg;
            CHECK(brw_rg_of(brw_file_map(f), at) == rg, "row %zu is in row group %u", at, rg);
        }
    }
    CHECK(at == n, "the row groups have %zu rows", at);
    return group;
}

/* One stream from start to end. The file is closed and the stream is released at some point. */
static void check_scan(const table *t, const request *q, const pred *p, size_t np, size_t *rows)
{
    struct ArrowArrayStream st;
    struct ArrowSchema schema, again;
    struct ArrowArray batch[MAX_BATCHES];
    size_t want = expected_rows(t, p, np, rows), nb = 0, at = 0;
    brw_file *f = open_file();
    uint32_t *group = groups_of(f, t->n);
    open_scan(f, q, p, np, &st);
    bool early = below(2);
    if (early) brw_close(f);
    CHECK(st.get_schema(&st, &schema) == 0 && st.get_last_error(&st) == NULL, "schema");
    check_schema(&schema, t->cols, q->cols, q->nout, q->strings);
    for (;; nb++) {
        NEED(nb < MAX_BATCHES && st.get_next(&st, &batch[nb]) == 0, "%s", st.get_last_error(&st));
        if (!batch[nb].release) break;
        CHECK(batch[nb].length > 0, "an empty batch");
        if (!early && below(4) == 0) brw_drop_cache(f);       /* the batches stay valid */
    }
    CHECK(st.get_next(&st, &batch[nb]) == 0 && !batch[nb].release, "after the end");
    CHECK(st.get_schema(&st, &again) == 0, "schema after the end");
    check_schema(&again, t->cols, q->cols, q->nout, q->strings);
    again.release(&again);
    CHECK(!again.release, "a schema that is released");
    st.release(&st);
    CHECK(!st.release, "a stream that is released");
    if (!early) brw_close(f);
    for (size_t b = 0; b < nb; b++) {
        size_t n = (size_t)batch[b].length;
        NEED(at + n <= want, "%zu rows, not %zu", at + n, want);
        CHECK(group[rows[at]] == group[rows[at + n - 1]] && (at + n == want || group[rows[at + n]] > group[rows[at]]),
              "a batch is not one row group");
        check_batch(t, q, &batch[b], &schema, rows + at, n);
        at += n;
        batch[b].release(&batch[b]);
        CHECK(!batch[b].release, "an array that is released");
    }
    CHECK(at == want, "%zu rows, not %zu", at, want);
    free(group);
    schema.release(&schema);
}

/* Some conditions, joined now and then. Returns how many entries of p they take. */
static size_t random_conditions(pred *p, const table *t, bool join)
{
    size_t np = 0, tests = below(4);
    for (int depth = 0; tests > 0; tests--) {
        random_pred(&p[np++], t->cols, t->ncols);
        depth++;
        while (join && below(2) && np < MOST_PREDS - 3) {
            p[np] = (pred){ .p = random_join(depth) };
            depth -= p[np++].p.nvals - 1;
        }
    }
    return np;
}

static void test_scans(void)
{
    static const size_t SIZES[] = { 1, 63, 1024, 3000, 4096, 5121, 9000, 14336 };
    for (int round = 0; round < 48; round++) {
        uint32_t rg_rows = 1024 * (1 + (uint32_t)below(5));
        table t = random_table(round % 4 ? 1 + below(12) : NFORMATS, SIZES[round % 8], rg_rows);
        size_t *rows = mem(t.n * sizeof *rows);
        for (int i = 0; i < 24; i++) {
            pred p[MOST_PREDS];
            size_t np = random_conditions(p, &t, i % 2);
            request q = random_request(&t);
            check_scan(&t, &q, p, np, rows);
        }
        free(rows);
        table_free(&t);
    }
}

/* Selections of every density, spread out and in runs, for every column type and string mode. */
static void test_density(void)
{
    static const size_t PASS[] = { 1, 10, 60, 130, 300, 512, 900, 1023 };
    size_t n = 20 * 1024 + 77;
    table t = random_table(NFORMATS + 1, n, 16 * 1024);
    size_t *rows = mem(n * sizeof *rows);
    for (int shape = 0; shape < 2; shape++) {
        for (size_t d = 0; d < 8; d++) {
            column *c = &t.cols[NFORMATS];
            column_free(c);
            *c = random_column("s", NFORMATS, n, KIND_CONST, 0);
            for (size_t i = 0; i < n; i++) c->num[i] = shape ? i % 1024 : below(1024);
            write_file(t.cols, t.ncols, n, &(brw_write_opts){ .rg_rows = t.rg_rows, .max_depth = -1, .disable = d % 2 ? 0 : 1u << BRW_ENC_DICT | (d % 4 ? 1u << BRW_ENC_FSST : 0), .text = shape ? BRW_TEXT_SMALL : BRW_TEXT_AUTO });
            pred p = { .p = { .col = NFORMATS, .op = BRW_OP_LT, .nvals = 1 }, .i64 = { (int64_t)PASS[d] } };
            for (int strings = 0; strings < 3; strings++) {
                request q = { .ncols = -1, .nout = t.ncols, .strings = strings, .nthreads = 1 };
                for (size_t i = 0; i < t.ncols; i++) q.cols[i] = (int32_t)i;
                check_scan(&t, &q, &p, 1, rows);
            }
        }
    }
    free(rows);
    table_free(&t);
}

/* ---- lifetimes ---- */

static void test_lifetimes(void)
{
    table t = random_table(NFORMATS, 9000, 2048);
    size_t *rows = mem(t.n * sizeof *rows);
    for (size_t i = 0; i < t.n; i++) rows[i] = i;
    for (int round = 0; round < 12; round++) {
        struct ArrowArrayStream st;
        struct ArrowSchema schema, kid_schema;
        struct ArrowArray batch, kid[NFORMATS];
        request q = { .ncols = -1, .nout = t.ncols, .strings = round % 3, .nthreads = round % 2 ? 8 : 1 };
        for (size_t i = 0; i < t.ncols; i++) q.cols[i] = (int32_t)i;
        brw_file *f = round / 6 ? open_parts() : brw_open(PATH, 0);
        NEED(f, "%s", brw_last_error());
        open_scan(f, &q, NULL, 0, &st);
        brw_close(f);
        NEED(st.get_schema(&st, &schema) == 0 && st.get_next(&st, &batch) == 0 && batch.release, "%s", brw_last_error());
        st.release(&st);                   /* with other batches still in its window */
        kid_schema = *schema.children[11];
        schema.children[11]->release = NULL;
        for (size_t i = 0; i < t.ncols; i += 2) {
            kid[i] = *batch.children[i];
            batch.children[i]->release = NULL;
        }
        batch.release(&batch);             /* the parent first */
        for (size_t i = 0; i < t.ncols; i += 2) {
            const struct ArrowSchema *s = schema.children[i];
            if (kid[i].dictionary && round % 2) {
                struct ArrowArray dict = *kid[i].dictionary;
                kid[i].dictionary->release = NULL;
                kid[i].release(&kid[i]);
                brw_sv x;
                for (size_t k = 0; k < (size_t)dict.length; k++) CHECK(read_string(&dict, s->dictionary->format, k, &x), "entry %zu", k);
                dict.release(&dict);
                continue;
            }
            check_array(&kid[i], s, &t.cols[i], rows, (size_t)batch.length);
            kid[i].release(&kid[i]);
        }
        schema.release(&schema);
        CHECK(!strcmp(kid_schema.name, t.cols[11].name), "a schema that was moved");
        kid_schema.release(&kid_schema);
    }
    free(rows);
    table_free(&t);
}

static bool is_kept(brw_file *f, uint32_t rg, uint32_t col)
{
    const brw_chunk *a = brw_file_chunk_once(f, rg, col), *b = brw_file_chunk_once(f, rg, col);
    NEED(a && b, "%s", brw_last_error());
    brw_chunk_release(a);
    brw_chunk_release(b);
    return a == b;
}

/* A stream keeps the chunks of its filter in the file, and no others: the dictionaries of a whole
 * file may take several times its size. */
static void test_kept(void)
{
    table t = random_table(NFORMATS, 9000, 2048);
    brw_file *f = open_parts();
    for (int round = 0; round < 6; round++) {
        struct ArrowArrayStream st;
        struct ArrowArray batch;
        request q = { .ncols = -1, .nout = t.ncols, .strings = round % 3, .nthreads = round < 3 ? 8 : 1 };
        brw_pred p = { .col = round, .op = BRW_OP_NOT_NULL };
        for (size_t i = 0; i < t.ncols; i++) q.cols[i] = (int32_t)i;
        NEED(brw_scan(f, q.cols, q.ncols, &p, 1, q.strings, q.nthreads, &st) == 0, "%s", brw_last_error());
        while (st.get_next(&st, &batch) == 0 && batch.release) batch.release(&batch);
        st.release(&st);
        for (uint32_t rg = 0; rg < brw_num_rgs(f); rg++)
            for (uint32_t c = 0; c < t.ncols; c++) CHECK((int)c == round || !is_kept(f, rg, c), "column %u of row group %u is kept", c, rg);
        brw_drop_cache(f);
    }
    brw_close(f);
    table_free(&t);
}

/* ---- take ---- */

static int by_value(const void *a, const void *b)
{
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

/* 0 random, 1 rising, 2 falling, 3 a few rows again and again, 4 a run in the middle */
static void random_rows(int64_t *rows, size_t m, size_t n, int shape)
{
    size_t few = 1 + below(5), start = below(n);
    for (size_t i = 0; i < m; i++) rows[i] = (int64_t)(shape == 3 ? (start + below(few)) % n : shape == 4 ? (start + i) % n : below(n));
    if (shape == 1 || shape == 2) qsort(rows, m, sizeof *rows, by_value);
    if (shape == 2) for (size_t i = 0; i < m / 2; i++) { int64_t x = rows[i]; rows[i] = rows[m - 1 - i]; rows[m - 1 - i] = x; }
}

static void check_take(brw_file **f, const table *t, const request *q, const int64_t *rows, size_t m)
{
    struct ArrowArray a;
    struct ArrowSchema s;
    size_t *want = mem(m * sizeof *want);
    for (size_t i = 0; i < m; i++) want[i] = (size_t)rows[i];
    NEED(brw_take(*f, q->cols, q->ncols, rows, m, q->strings, q->nthreads, &a, &s) == 0, "%s", brw_last_error());
    if (below(4) == 0) {                   /* the arrays outlive the file */
        brw_close(*f);
        *f = open_file();
    }
    check_schema(&s, t->cols, q->cols, q->nout, q->strings);
    check_batch(t, q, &a, &s, want, m);
    a.release(&a);
    s.release(&s);
    free(want);
}

static void test_takes(void)
{
    static const size_t COUNTS[] = { 0, 1, 2, 30, 48, 49, 300, 4096, 4097, 20000 };
    for (int round = 0; round < 12; round++) {
        table t = random_table(round % 3 ? 1 + below(8) : NFORMATS, 1 + below(20000), 1024 * (1 + (uint32_t)below(6)));
        brw_file *f = open_file();
        for (int i = 0; i < 40; i++) {
            size_t m = COUNTS[i % 10];
            int64_t *rows = mem(m * sizeof *rows);
            random_rows(rows, m, t.n, (int)below(5));
            request q = random_request(&t);
            brw_help_ns = i % 2 ? 0 : 100000;      /* for 0, threads share everything */
            check_take(&f, &t, &q, rows, m);
            brw_help_ns = 100000;
            free(rows);
        }
        brw_close(f);
        table_free(&t);
    }
}

/* Enough rows of one row group that several threads share it. */
static void test_large_take(void)
{
    table t = random_table(6, 5000, 4096);
    brw_file *f = brw_open(PATH, 0);
    size_t m = 200000;
    int64_t *rows = mem(m * sizeof *rows);
    for (int shape = 0; shape < 3; shape++) {
        request q = { .ncols = -1, .nout = 6, .cols = { 0, 1, 2, 3, 4, 5 }, .strings = shape, .nthreads = 8 };
        random_rows(rows, m, t.n, shape);
        check_take(&f, &t, &q, rows, m);
    }
    free(rows);
    brw_close(f);
    table_free(&t);
}

/* ---- the first rows ---- */

static struct { const table *t; const brw_order *by; int32_t n; } sorting;

/* By the columns that `sorting` names, and then by the place in the file. */
static int by_order(const void *a, const void *b)
{
    size_t x = *(const size_t *)a, y = *(const size_t *)b;
    for (int32_t k = 0; k < sorting.n; k++) {
        const column *c = &sorting.t->cols[sorting.by[k].col];
        int32_t flags = sorting.by[k].flags;
        bool p = is_valid(c, x), q = is_valid(c, y);
        int r;
        if (!p && !q) continue;
        if (p != q) return p == !(flags & BRW_ORDER_NULLS_FIRST) ? -1 : 1;
        if (is_str(c)) {
            r = brw_sv_cmp(&c->str[x], &c->str[y]);
        } else if (is_float(c)) {
            double u = as_double(c, c->num[x]), v = as_double(c, c->num[y]);
            r = isnan(u) || isnan(v) ? !!isnan(u) - !!isnan(v) : (u > v) - (u < v);
        } else {
            uint64_t bias = c->type.xform == BRW_XF_U64 ? UINT64_C(1) << 63 : 0;
            int64_t u = (int64_t)((uint64_t)as_int(c, c->num[x]) ^ bias), v = (int64_t)((uint64_t)as_int(c, c->num[y]) ^ bias);
            r = (u > v) - (u < v);
        }
        if (r) return (r < 0) != !!(flags & BRW_ORDER_DESC) ? -1 : 1;
    }
    return (x > y) - (x < y);
}

static void check_top(brw_file *f, const table *t, const pred *p, size_t np, size_t *rows)
{
    static const int64_t COUNTS[] = { 0, 1, 2, 10, 10, 100, 700, 3000, INT64_MAX };
    brw_pred preds[MOST_PREDS];
    brw_order by[3];
    int32_t nby = (int32_t)below(4);
    int64_t n = COUNTS[below(9)];
    int threads = below(2) ? 1 : 4;
    for (size_t i = 0; i < np; i++) preds[i] = p[i].p;
    for (int32_t i = 0; i < nby; i++) by[i] = (brw_order){ (int32_t)below(t->ncols), (int32_t)below(4) };
    size_t all = expected_rows(t, p, np, rows), want = brw_min(all, (size_t)n);
    sorting.t = t;
    sorting.by = by;
    sorting.n = nby;
    qsort(rows, all, sizeof *rows, by_order);
    int64_t *got = mem(brw_min((size_t)n, t->n) * sizeof *got), found = brw_top(f, preds, (int32_t)np, by, nby, n, threads, got);
    CHECK(found == (int64_t)want, "%lld rows and not %zu: %s", (long long)found, want, found < 0 ? brw_last_error() : "");
    for (size_t i = 0; i < want && found == (int64_t)want; i++) {
        if ((size_t)got[i] == rows[i]) continue;
        CHECK(false, "row %zu of %zu is %lld and not %zu; the first of %d orders is by a column of type %s, flags %d", i, want, (long long)got[i], rows[i], nby,
              nby ? t->cols[by[0].col].format : "none", nby ? by[0].flags : 0);
        break;
    }
    free(got);
}

static void test_top(void)
{
    for (int round = 0; round < 98; round++) {
        /* Row groups of many blocks, where a few of them come first, and files of many row groups, where threads finish
         * in any order. */
        bool blocks = round % 7 == 5, groups = round % 7 == 6;
        table t = random_table(round % 4 ? 1 + below(6) : NFORMATS, 1 + below(blocks || groups ? 100000 : 20000), blocks ? 32768 + 1024 * (uint32_t)below(64) : groups ? 1024 : 1024 * (1 + (uint32_t)below(6)));
        size_t *rows = mem(t.n * sizeof *rows);
        brw_file *f = open_file();
        for (int i = 0; i < 30; i++) {
            pred p[MOST_PREDS];
            brw_help_ns = i % 2 ? 0 : 100000;      /* for 0, threads share everything */
            check_top(f, &t, p, random_conditions(p, &t, i % 3 == 0), rows);
            brw_help_ns = 100000;
        }
        brw_close(f);
        free(rows);
        table_free(&t);
    }
}

/* Without an order, the first rows are those of the first row groups, whichever thread is done first. */
static void test_top_race(void)
{
    enum { ROWS = 200000, WANT = 50000, THREADS = 8 };
    int64_t *got = mem(WANT * sizeof *got);
    size_t *rows = mem(ROWS * sizeof *rows), np, all = 0;
    pred p[MOST_PREDS];
    brw_pred preds[MOST_PREDS];
    table t = { 0 };
    for (int i = 0; all < ROWS / 10 || all > ROWS - ROWS / 10; i++) {      /* some rows satisfy the conditions, and others do not */
        if (i % 5 == 0) {
            if (i) table_free(&t);
            t = random_table(1, ROWS, 1024);
        }
        np = random_conditions(p, &t, false);
        all = expected_rows(&t, p, np, rows);
    }
    for (size_t i = 0; i < np; i++) preds[i] = p[i].p;
    brw_file *f = open_file();
    size_t want = brw_min(all / 2, WANT);
    brw_help_ns = 0;
    for (int i = 0, wrong = 0; i < 300 && !wrong; i++) {
        int64_t n = brw_top(f, preds, (int32_t)np, NULL, 0, (int64_t)want, THREADS, got);
        for (size_t k = 0; k < want; k++) wrong += n != (int64_t)want || (size_t)got[k] != rows[k];
        CHECK(!wrong, "%d of %zu rows are wrong in call %d", wrong, want, i);
    }
    brw_help_ns = 100000;
    free(got);
    free(rows);
    brw_close(f);
    table_free(&t);
}

static double cpu_time(clockid_t clock)
{
    struct timespec t;
    clock_gettime(clock, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/* Other threads take a part of the work, whether there are more columns or more parts of the rows. */
static void test_take_help(void)
{
    table t = random_table(6, 5000, 4096);
    brw_file *f = brw_open(PATH, 0);
    size_t m = 200000;
    int64_t *rows = mem(m * sizeof *rows);
    random_rows(rows, m, t.n, 0);
    for (int columns = 0; columns < 2; columns++) {
        double most = 0;
        for (int i = 0; i < 40 && most < 0.1; i++) {        /* a busy computer may give no thread for a while */
            struct ArrowArray a;
            struct ArrowSchema s;
            double all = cpu_time(CLOCK_PROCESS_CPUTIME_ID), own = cpu_time(CLOCK_THREAD_CPUTIME_ID);
            NEED(brw_take(f, (int32_t[]){ 0 }, columns ? -1 : 1, rows, columns ? m / 2 : m, 0, 8, &a, &s) == 0, "%s", brw_last_error());
            all = cpu_time(CLOCK_PROCESS_CPUTIME_ID) - all;
            own = cpu_time(CLOCK_THREAD_CPUTIME_ID) - own;
            most = fmax(most, 1 - own / all);
            a.release(&a);
            s.release(&s);
        }
        CHECK(most >= 0.1, "%s: others did %.0f%% of the work", columns ? "columns" : "rows", most * 100);
    }
    free(rows);
    brw_close(f);
    table_free(&t);
}

/* ---- errors ---- */

static void expect_error(int result, const char *part)
{
    CHECK(result == -1 && strstr(brw_last_error(), part), "'%s' does not say '%s'", brw_last_error(), part);
}

static void test_bad_requests(void)
{
    table t = random_table(3, 5000, 2048);
    brw_file *f = brw_open(PATH, 0);
    struct ArrowArrayStream st;
    struct ArrowArray a;
    struct ArrowSchema s;
    int32_t cols[] = { 0, 3, -1 };
    int64_t rows[] = { 1, 4999, 5000, -7 };
    expect_error(brw_scan(f, cols, 2, NULL, 0, 0, 1, &st), "column 3; the file has 3 columns");
    expect_error(brw_scan(f, cols + 2, 1, NULL, 0, 0, 1, &st), "column -1");
    expect_error(brw_scan(f, cols, 1, NULL, 0, 4, 1, &st), "layout 4");
    expect_error(brw_scan(f, cols, 1, NULL, -1, 0, 1, &st), "-1 predicates");
    expect_error(brw_scan(f, cols, 1, &(brw_pred){ .col = 9, .op = BRW_OP_IS_NULL }, 1, 0, 1, &st), "column 9");
    expect_error(brw_take(f, cols, 2, rows, 1, 0, 1, &a, &s), "column 3");
    expect_error(brw_take(f, cols, 1, rows, 3, 0, 1, &a, &s), "row 5000 is not in the file, which has 5000 rows");
    expect_error(brw_take(f, cols, 1, rows + 3, 1, 0, 1, &a, &s), "row -7");
    expect_error((int)brw_top(f, NULL, 0, &(brw_order){ 3, 0 }, 1, 2, 1, rows), "column 3; the file has 3 columns");
    expect_error((int)brw_top(f, NULL, 0, &(brw_order){ 0, 4 }, 1, 2, 1, rows), "flags 4");
    expect_error((int)brw_top(f, NULL, 0, NULL, -1, 2, 1, rows), "-1 columns");
    expect_error((int)brw_top(f, NULL, -1, NULL, 0, 2, 1, rows), "-1 predicates");
    expect_error((int)brw_top(f, NULL, 0, NULL, 0, -2, 1, rows), "the first -2 rows");
    expect_error((int)brw_top(f, &(brw_pred){ .col = 9, .op = BRW_OP_IS_NULL }, 1, NULL, 0, 0, 1, rows), "column 9");
    brw_close(f);
    table_free(&t);

    column none = random_column("u", 0, 0, KIND_CONST, 0);
    write_file(&none, 1, 0, &(brw_write_opts){ .rg_rows = 1024, .max_depth = -1 });
    f = brw_open(PATH, 0);
    expect_error(brw_take(f, cols, 1, rows, 1, 0, 1, &a, &s), "row 1 is not in the file, which has 0 rows");
    CHECK(brw_take(f, cols, 1, rows, 0, 0, 8, &a, &s) == 0 && a.length == 0 && a.children[0]->length == 0, "%s", brw_last_error());
    a.release(&a);
    s.release(&s);
    CHECK(brw_scan(f, cols, 1, NULL, 0, 0, 8, &st) == 0 && st.get_next(&st, &a) == 0 && !a.release, "%s", brw_last_error());
    st.release(&st);
    brw_close(f);
    column_free(&none);
}

static uint8_t *read_all(size_t *n)
{
    FILE *in = fopen(PATH, "rb");
    NEED(in, "%s", PATH);
    fseek(in, 0, SEEK_END);
    *n = (size_t)ftell(in);
    rewind(in);
    uint8_t *p = mem(*n);
    NEED(fread(p, 1, *n, in) == *n, "%s", PATH);
    fclose(in);
    return p;
}

static void write_all(const uint8_t *p, size_t n)
{
    FILE *out = fopen(PATH, "wb");
    NEED(out && fwrite(p, 1, n, out) == n && fclose(out) == 0, "%s", PATH);
}

/* The third row group is damaged: two batches, then the error, on any number of threads. */
static void test_damage(void)
{
    column c = random_column("l", 0, 5 * 2048, KIND_WIDE, 0);
    write_file(&c, 1, c.n, &(brw_write_opts){ .rg_rows = 2048, .max_depth = -1 });
    size_t size;
    uint8_t *bytes = read_all(&size);
    bytes[2 * (size / 5) + 1000] ^= 1;
    write_all(bytes, size);
    for (int round = 0; round < 4; round++) {
        struct ArrowArrayStream st;
        struct ArrowArray a;
        struct ArrowSchema s;
        brw_file *f = brw_open(PATH, BRW_OPEN_VERIFY);
        int64_t zero = 0;
        brw_pred all = { .col = 0, .op = BRW_OP_NE, .nvals = 1, .i64 = &zero };
        NEED(f && brw_scan(f, NULL, -1, &all, round / 2, 0, round % 2 ? 8 : 1, &st) == 0, "%s", brw_last_error());
        for (int i = 0; i < 2; i++) {
            CHECK(st.get_next(&st, &a) == 0 && a.release && a.length == 2048, "batch %d", i);
            if (a.release) a.release(&a);
        }
        for (int i = 0; i < 2; i++) {
            CHECK(st.get_next(&st, &a) == EIO && !a.release, "the error");
            const char *why = st.get_last_error(&st);
            CHECK(why && strstr(why, "column 0 'col 0', row group 2") && strstr(why, "checksum"), "%s", why ? why : "no message");
        }
        st.release(&st);
        int64_t rows[] = { 9000, 1, 5000, 3 };
        expect_error(brw_take(f, NULL, -1, rows, 4, 0, round % 2 ? 8 : 1, &a, &s), "row group 2");
        CHECK(brw_take(f, NULL, -1, rows, 2, 0, 1, &a, &s) == 0, "%s", brw_last_error());
        a.release(&a);
        s.release(&s);
        brw_close(f);
    }
    free(bytes);
    column_free(&c);
}

/* Read everything an array points to. */
static uint64_t touch(const struct ArrowArray *a, const struct ArrowSchema *s)
{
    uint64_t sum = 0;
    brw_col type;
    if (a->dictionary) {
        for (int64_t i = 0; i < a->length; i++) CHECK(((const uint32_t *)a->buffers[1])[i] < a->dictionary->length, "code %lld", (long long)i);
        return touch(a->dictionary, s->dictionary);
    }
    if (strchr("uzv", s->format[0])) {
        for (int64_t i = 0; i < a->length; i++) {
            brw_sv x = { 0 };
            CHECK(read_string(a, s->format, (size_t)i, &x), "string %lld of %lld", (long long)i, (long long)a->length);
            for (size_t k = 0; k < x.len; k++) sum += brw_sv_data(&x)[k];
        }
        return sum;
    }
    brw_col_parse(s->format, &type);
    size_t bytes = type.is_bool ? ((size_t)a->length + 7) / 8 : (size_t)a->length * type.width;
    for (size_t i = 0; i < bytes; i++) sum += ((const uint8_t *)a->buffers[1])[i];
    return sum;
}

/* Bytes changed at random, and no checksum tested: any values or an error may come out, but every
 * array must be sound. */
static void test_garbage(void)
{
    uint64_t sum = 0;
    for (int round = 0; round < 60; round++) {
        table t = random_table(4, 5000, 2048);
        size_t size;
        uint8_t *bytes = read_all(&size);
        size_t footer;
        memcpy(&footer, bytes + size - 32, 8);
        for (int hit = 0; hit < 6; hit++) {
            for (int i = 0; i < 4; i++) bytes[64 + below(footer - 64)] = (uint8_t)rnd();
            write_all(bytes, size);
            brw_file *f = brw_open(PATH, BRW_OPEN_NO_VERIFY);
            NEED(f, "%s", brw_last_error());
            struct ArrowArrayStream st;
            struct ArrowSchema s;
            struct ArrowArray a;
            pred p;
            random_pred(&p, t.cols, t.ncols);
            request q = { .ncols = -1, .strings = hit % 3, .nthreads = 1 };
            open_scan(f, &q, &p, hit % 2, &st);
            NEED(st.get_schema(&st, &s) == 0, "schema");
            while (st.get_next(&st, &a) == 0 && a.release) {
                for (int64_t i = 0; i < a.n_children; i++) sum += touch(a.children[i], s.children[i]);
                a.release(&a);
            }
            st.release(&st);
            s.release(&s);
            int64_t rows[100];
            random_rows(rows, 100, t.n, hit % 5);
            if (brw_take(f, NULL, -1, rows, 100, hit % 3, 1, &a, &s) == 0) {
                for (int64_t i = 0; i < a.n_children; i++) sum += touch(a.children[i], s.children[i]);
                a.release(&a);
                s.release(&s);
            }
            brw_close(f);
        }
        free(bytes);
        table_free(&t);
    }
    if (sum == 1) puts("");        /* so that the reads are not optimized away */
}

/* ---- zstd frames ---- */

/* Text that zstd makes much smaller than FSST does: parts that come back far apart. */
static column phrase_column(const char *format, size_t number, size_t n, int nulls)
{
    column c = random_column(format, number, n, KIND_CONST, nulls);
    for (size_t i = 0; i < n; i++) {
        char *to = (char *)c.bytes + i * LONGEST;
        size_t len = (size_t)snprintf(to, LONGEST, "%05zu ", i * 7919 % 100003), phrase = below(500);
        for (size_t k = 0; k < 4; k++) len += (size_t)snprintf(to + len, LONGEST - len, "%016llx", (unsigned long long)brw_mix(phrase * 4 + k));
        c.str[i] = brw_sv_make((uint8_t *)to, len);
    }
    return c;
}

/* Column 0 has the number of the row; 1 and 2 have several frames in each of three row groups. */
static table phrase_table(void)
{
    enum { N = 80 * 1024 + 1, RG = 32 * 1024 };
    table t = { mem(3 * sizeof(column)), 3, N, RG };
    t.cols[0] = random_column("l", 0, N, KIND_CONST, 0);
    for (size_t i = 0; i < N; i++) t.cols[0].num[i] = i;
    t.cols[1] = phrase_column("u", 1, N, 0);
    t.cols[2] = phrase_column("z", 2, N, 1);
    write_file(t.cols, 3, N, &(brw_write_opts){ .rg_rows = RG, .max_depth = -1, .text = BRW_TEXT_SMALL });
    return t;
}

static brw_frames *frames_of(brw_file *f, uint32_t rg, uint32_t col)
{
    const brw_chunk *ch = brw_file_chunk(f, rg, col);
    NEED(ch && ch->root && ch->root->enc == BRW_ENC_ZSTD, "a chunk that is not ZSTD");
    return ch->root->u.str.frames;
}

static size_t frames_done(const brw_frames *fr)
{
    size_t k = 0;
    for (uint32_t i = 0; i < fr->n; i++) k += atomic_load(&fr->f[i].done);
    return k;
}

/* Bytes in the buffers that the views of a column point into. */
static int64_t view_bytes(const struct ArrowArray *a)
{
    const int64_t *sizes = a->buffers[a->n_buffers - 1];
    int64_t sum = 0;
    for (int64_t i = 0; i < a->n_buffers - 3; i++) sum += sizes[i];
    return sum;
}

static void test_frames(void)
{
    table t = phrase_table();
    size_t *rows = mem(t.n * sizeof *rows);
    brw_file *f = brw_open(PATH, 0);
    NEED(f, "%s", brw_last_error());
    brw_frames *fr = frames_of(f, 0, 1);
    CHECK(fr->n >= 7 && frames_of(f, 1, 2)->n >= 7 && frames_of(f, 2, 1)->n >= 3 && frames_done(fr) == 0, "%u frames", fr->n);

    /* All rows; a few frames, all of their rows and some; rows here and there; rows of a filter on the
     * text itself, whose chunk all threads share. */
    pred p[7] = { { .p = { .col = 0, .op = BRW_OP_BETWEEN, .nvals = 2 }, .i64 = { 5000, 14000 } },
                  { .p = { .col = 0, .op = BRW_OP_BETWEEN, .nvals = 2 }, .i64 = { 40000, 72345 } },
                  { .p = { .col = 0, .op = BRW_OP_IN, .nvals = 4 }, .i64 = { 3, 20000, 32768, 81920 } },
                  { .p = { .col = 1, .op = BRW_OP_LT, .nvals = 1 } }, { .p = { .col = 1, .op = BRW_OP_PREFIX, .nvals = 1 } },
                  { .p = { .col = 2, .op = BRW_OP_NOT_CONTAINS, .nvals = 1 } }, { .p = { .col = 1, .op = BRW_OP_EQ, .nvals = 1 } } };
    static const char *const TEXT[] = { "60000", "00", "7" };
    for (int i = 0; i < 4; i++) {
        size_t len = i < 3 ? strlen(TEXT[i]) : t.cols[1].str[50000].len;
        memcpy(p[3 + i].bytes[0], i < 3 ? (const uint8_t *)TEXT[i] : brw_sv_data(&t.cols[1].str[50000]), len);
        p[3 + i].str[0] = (brw_bytes){ p[3 + i].bytes[0], len };
    }
    for (int i = -1; i < 7; i++) {
        for (int strings = 0; strings < 3; strings++) {
            for (int threads = 1; threads <= 8; threads += 7) {
                request q = { .ncols = -1, .nout = 3, .cols = { 0, 1, 2 }, .strings = strings, .nthreads = threads };
                check_scan(&t, &q, i < 0 ? NULL : &p[i], i >= 0, rows);
            }
        }
    }

    /* Views do not keep more text than the frames that were read, and a few strings are copied. */
    size_t text = fr->f[fr->n - 1].to, frame = fr->f[0].to;
    static const struct { int pred; int64_t rows; } TRY[] = { { -1, 32768 }, { 0, 9001 }, { 2, 2 } };
    for (size_t i = 0; i < 3; i++) {
        struct ArrowArrayStream st;
        struct ArrowArray a;
        request q = { .ncols = 1, .nout = 1, .cols = { 1 }, .nthreads = 1 };
        open_scan(f, &q, TRY[i].pred < 0 ? NULL : &p[TRY[i].pred], TRY[i].pred >= 0, &st);
        NEED(st.get_next(&st, &a) == 0 && a.release && a.length == TRY[i].rows, "%s", brw_last_error());
        size_t has = (size_t)view_bytes(a.children[0]);
        CHECK(i == 0 ? has >= text && has < text + fr->n * 64 && a.children[0]->n_buffers == 4 : i == 1 ? has < 4 * frame + 200 : has == t.cols[1].str[3].len + t.cols[1].str[20000].len,
              "scan %zu keeps %zu bytes of %zu", i, has, text);
        a.release(&a);
        st.release(&st);
    }
    /* `take` reads one frame for a row, and the lengths of a wrong string none. */
    brw_drop_cache(f);
    struct ArrowArray a;
    struct ArrowSchema s;
    int64_t row = 20000;
    NEED(brw_take(f, (int32_t[]){ 1 }, 1, &row, 1, 0, 1, &a, &s) == 0, "%s", brw_last_error());
    a.release(&a);
    s.release(&s);
    CHECK(frames_done(frames_of(f, 0, 1)) == 1, "%zu frames for one row", frames_done(frames_of(f, 0, 1)));
    brw_close(f);
    free(rows);
    table_free(&t);
}

/* A file keeps the text of its frames up to a limit. */
static void test_text_limit(void)
{
    table t = phrase_table();
    brw_file *f = brw_open(PATH, 0);
    NEED(f, "%s", brw_last_error());
    uint64_t one = frames_of(f, 0, 1)->f[frames_of(f, 0, 1)->n - 1].to;
    brw_drop_cache(f);
    brw_bytes seven = { (const uint8_t *)"7", 1 };
    const brw_pred p[2] = { { .col = 1, .op = BRW_OP_CONTAINS, .nvals = 1, .str = &seven }, { .col = 2, .op = BRW_OP_CONTAINS, .nvals = 1, .str = &seven } };
    static const int LEAST[] = { 0, 1, 4 }, MOST[] = { 0, 3, 6 };      /* the two of the last row group are half as large */
    for (int i = 0; i < 3; i++) {
        brw_file_keep_text(f, i == 0 ? 0 : i == 1 ? one + one / 2 : UINT64_MAX);
        for (int again = 0; again < 3; again++) {
            struct ArrowArrayStream st;
            struct ArrowArray a;
            struct ArrowSchema s;
            NEED(brw_scan(f, (int32_t[]){ 0 }, 1, p, 2, 0, again ? 8 : 1, &st) == 0, "%s", brw_last_error());
            while (st.get_next(&st, &a) == 0 && a.release) a.release(&a);
            st.release(&st);
            NEED(brw_take(f, NULL, -1, (int64_t[]){ 70000, 5, 40000 }, 3, 0, 1, &a, &s) == 0, "%s", brw_last_error());
            a.release(&a);
            s.release(&s);
        }
        int kept = 0;
        for (uint32_t rg = 0; rg < 3; rg++) {
            CHECK(is_kept(f, rg, 0), "numbers are kept in any case");
            for (uint32_t c = 1; c < 3; c++) kept += is_kept(f, rg, c);
        }
        CHECK(kept >= LEAST[i] && kept <= MOST[i], "%d chunks of text are kept with limit %d", kept, i);
        brw_drop_cache(f);              /* and the count starts again */
    }

    /* While a stream lives, dropped chunks stay in memory, and so they count. */
    const uint64_t limit = one + one / 2;
    struct ArrowArrayStream live;
    NEED(brw_scan(f, (int32_t[]){ 0 }, 1, NULL, 0, 0, 1, &live) == 0, "%s", brw_last_error());
    brw_file_keep_text(f, limit);
    uint64_t in_memory = 0;
    for (int round = 0; round < 4; round++) {
        if (round == 3) { live.release(&live); brw_drop_cache(f); in_memory = 0; }
        struct ArrowArrayStream st;
        struct ArrowArray a;
        NEED(brw_scan(f, (int32_t[]){ 0 }, 1, p, 2, 0, 1, &st) == 0, "%s", brw_last_error());
        while (st.get_next(&st, &a) == 0 && a.release) a.release(&a);
        st.release(&st);
        for (uint32_t rg = 0; rg < 3; rg++) {
            for (uint32_t c = 1; c < 3; c++) {
                const brw_chunk *ch = brw_file_chunk_once(f, rg, c);
                if (ch->kept) in_memory += ch->root->u.str.len;
                brw_chunk_release(ch);
            }
        }
        CHECK(in_memory > 0 && in_memory <= limit, "%llu bytes of text after round %d, and the limit is %llu", (unsigned long long)in_memory, round, (unsigned long long)limit);
        brw_drop_cache(f);
    }
    brw_close(f);
    table_free(&t);
}

/* A frame that does not decompress. The file still opens, and whoever reads the frame gets an error
 * that says where it is. */
static void test_damaged_frame(void)
{
    table t = phrase_table();
    brw_file *f = brw_open(PATH, 0);
    NEED(f, "%s", brw_last_error());
    const brw_frames *fr = frames_of(f, 1, 1);
    size_t size, at = 0, k = fr->n - 1, len = fr->f[k].size;
    int64_t first = t.rg_rows + (int64_t)fr->f[k].row;
    uint8_t *bytes = read_all(&size);
    while (at + len < size && memcmp(bytes + at, fr->f[k].packed, len)) at++;
    NEED(at + len < size, "the frame was not found");
    brw_close(f);
    memset(bytes + at + 9, 0xff, 3);       /* the header of the first block, which now has a type that does not exist */
    write_all(bytes, size);
    for (int round = 0; round < 24; round++) {
        bool verify = round >= 12;
        const char *WHY = verify ? "checksum" : "column 1 'col 1', row group 1: corrupt node: a frame of text that does not decompress";
        struct ArrowArrayStream st;
        struct ArrowArray a;
        struct ArrowSchema s;
        int threads = round % 2 ? 8 : 1;
        f = brw_open(PATH, verify ? 0 : BRW_OPEN_NO_VERIFY);
        NEED(f, "%s", brw_last_error());
        brw_bytes seven = { (const uint8_t *)"7", 1 };
        brw_pred p = { .col = 1, .op = BRW_OP_CONTAINS, .nvals = 1, .str = &seven };
        NEED(brw_scan(f, (int32_t[]){ 0, 1 }, round % 12 < 6 ? 2 : 1, &p, round % 12 >= 6, round / 2 % 3, threads, &st) == 0, "%s", brw_last_error());
        CHECK(st.get_next(&st, &a) == 0 && a.release, "the first batch");
        if (a.release) a.release(&a);
        CHECK(st.get_next(&st, &a) == EIO && !a.release && strstr(st.get_last_error(&st), WHY), "the damaged one");
        st.release(&st);
        /* Without the check, only the rows of the damaged frame are lost. */
        int64_t good[] = { verify ? 70001 : first - 1, 3, verify ? 4 : t.rg_rows, 70000 }, bad[] = { 3, first, 70000 };
        brw_drop_cache(f);
        CHECK(brw_take(f, NULL, -1, good, 4, round % 3, threads, &a, &s) == 0, "%s", brw_last_error());
        a.release(&a);
        s.release(&s);
        expect_error(brw_take(f, NULL, -1, bad, 3, round % 3, threads, &a, &s), WHY);
        brw_close(f);
    }
    free(bytes);
    table_free(&t);
}

/* ---- the functions of arrow_out.h ---- */

static void test_arrow_out(void)
{
    size_t n = 1000, *rows = mem(n * sizeof *rows);
    uint64_t *v = mem(n * 8), bits[16];
    for (size_t i = 0; i < n; i++) rows[i] = i;
    for (int round = 0; round < 4; round++) {
        struct ArrowArray kids[NFORMATS], a;
        struct ArrowSchema s;
        column cols[NFORMATS];
        const brw_col *types[NFORMATS];
        const char *names[NFORMATS];
        int32_t which[NFORMATS];
        int strings = round % 2 ? BRW_STR_UTF8 : BRW_STR_VIEW;
        uint8_t layouts[NFORMATS];
        memset(layouts, strings, sizeof layouts);
        brw_own *o = brw_own_new();
        for (size_t i = 0; i < NFORMATS; i++) {
            column *c = &cols[i];
            *c = random_column(FORMATS[i], i, n, (int)below(KIND_COUNT), round / 2 ? 1 + (int)below(3) : 0);
            types[i] = &c->type;
            names[i] = c->name;
            which[i] = (int32_t)i;
            memset(bits, 0, sizeof bits);
            for (size_t k = 0; k < n; k++) bits[k / 64] |= (uint64_t)is_valid(c, k) << (k % 64);
            for (size_t k = 0; c->num && k < n; k++) v[k] = c->type.xform == BRW_XF_U64 ? c->num[k] ^ UINT64_C(1) << 63 : (uint64_t)as_int(c, c->num[k]);
            int bad = is_str(c) ? brw_out_str(o, &c->type, c->str, c->valid ? bits : NULL, n, strings, below(2) ? 8 : 1, &kids[i])
                                : brw_out_num(o, &c->type, v, c->valid ? bits : NULL, n, &kids[i]);
            NEED(bad == 0, "%s", brw_last_error());
        }
        memset(v, 0xee, n * 8);
        NEED(brw_out_struct(o, kids, NFORMATS, n, &a) == 0 && brw_out_schema(types, names, NFORMATS, layouts, &s) == 0, "%s", brw_last_error());
        check_schema(&s, cols, which, NFORMATS, strings);
        for (size_t i = 0; i < NFORMATS; i++) {
            CHECK(!kids[i].release, "a kid that was moved");
            check_array(a.children[i], s.children[i], &cols[i], rows, n);
        }
        a.release(&a);
        s.release(&s);
        for (size_t i = 0; i < NFORMATS; i++) column_free(&cols[i]);
    }
    free(v);
    free(rows);
}

/* Lengths beyond 1 and 2 GB, with pointers that nobody follows. */
static void test_huge_strings(void)
{
    static const uint8_t base[16];
    brw_col text;
    brw_own *o = brw_own_new();
    struct ArrowArray a;
    uint64_t offsets[] = { 0, 5, (UINT64_C(1) << 30) - 1, UINT64_C(1) << 30, UINT64_C(5) << 30 | 77 };
    size_t n = sizeof offsets / sizeof *offsets, len = offsets[n - 1] + 100;
    brw_sv v[5];
    brw_col_parse("u", &text);
    text.name = "huge";
    for (size_t i = 0; i < n; i++) v[i] = (brw_sv){ .len = 100, .ptr = (const uint8_t *)((uintptr_t)base + offsets[i]) };
    brw_views_translate(v, n, base, 3, v);
    for (size_t i = 0; i < n; i++) {
        int32_t raw[4];
        memcpy(raw, &v[i], 16);
        CHECK(raw[2] >= 3 && raw[3] >= 0 && ((uint64_t)(raw[2] - 3) << 30) + (uint64_t)raw[3] == offsets[i], "view %zu: buffer %d, offset %d", i, raw[2], raw[3]);
    }
    brw_region r = { base, len };
    NEED(brw_arr_views(o, v, NULL, 0, n, &r, 1, &a) == 0, "%s", brw_last_error());
    const int64_t *sizes = a.buffers[a.n_buffers - 1];
    CHECK(a.n_buffers == 3 + 6, "%lld buffers", (long long)a.n_buffers);
    for (int64_t i = 0; i < 6; i++)
        CHECK((uintptr_t)a.buffers[2 + i] == (uintptr_t)base + ((uintptr_t)i << 30) && sizes[i] == (int64_t)len - (i << 30), "buffer %lld", (long long)i);
    v[1].len = UINT32_C(3) << 30;
    expect_error(brw_arr_views(o, v, NULL, 0, n, &r, 1, &a), "at most 2 GB");
    for (size_t i = 0; i < n; i++) v[i] = (brw_sv){ .len = 1u << 29, .ptr = base };
    expect_error(brw_out_str(o, &text, v, NULL, n, BRW_STR_UTF8, 1, &a), "column 'huge': one batch has 2684354560 bytes");
    brw_own_free(o);
    brw_own_free(NULL);
}

int main(int argc, char **argv)
{
    static const struct { const char *name; void (*run)(void); } TESTS[] = {
        { "arrow_out", test_arrow_out }, { "huge", test_huge_strings }, { "scans", test_scans }, { "density", test_density },
        { "lifetimes", test_lifetimes }, { "kept", test_kept }, { "takes", test_takes }, { "large_take", test_large_take }, { "top", test_top }, { "top_race", test_top_race }, { "take_help", test_take_help },
        { "requests", test_bad_requests }, { "damage", test_damage }, { "garbage", test_garbage }, { "frames", test_frames }, { "text_limit", test_text_limit }, { "damaged_frame", test_damaged_frame },
    };
    /* test_scan [name | all] [seed] */
    if (argc > 2) rng_state ^= strtoull(argv[2], NULL, 10) * UINT64_C(0x9E3779B97F4A7C15);
    snprintf(PATH, sizeof PATH, "%s.%d.brw", argv[0], (int)getpid());
    for (size_t i = 0; i < sizeof TESTS / sizeof *TESTS; i++) {
        if (argc > 1 && strcmp(argv[1], "all") != 0 && strcmp(argv[1], TESTS[i].name) != 0) continue;
        TESTS[i].run();
        printf("%s: %d failures\n", TESTS[i].name, failures);
        fflush(stdout);
    }
    unlink(PATH);
    for (size_t i = 0; i < sizeof PART / sizeof *PART; i++) if (PART[i][0]) unlink(PART[i]);
    if (argc == 1) CHECK(zstd_chunks > 50, "only %zu ZSTD chunks in the random tables", zstd_chunks);
    if (argc == 1) CHECK(auto_layouts[0] > 50 && auto_layouts[1] > 50, "AUTO gave %zu columns as views and %zu as dictionaries", auto_layouts[0], auto_layouts[1]);
    return failures != 0;
}
