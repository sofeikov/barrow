/* What the Python tests need to see beside the public functions: every value of a chunk compared
 * with the Arrow data it was written from, and the layout of the structs that ctypes declares.
 * Built as build/tests/libhelper with a copy of the library inside. */
#include "internal.h"

#include <stdio.h>

static bool bit(const void *bits, size_t i) { return ((const uint8_t *)bits)[i / 8] >> (i % 8) & 1; }

/* The string in slot i of an Arrow array with the format `f`. */
static brw_sv string_at(const struct ArrowArray *a, const char *f, size_t i)
{
    const uint8_t *data = a->buffers[2];
    if (f[0] == 'v') {
        const uint8_t *view = (const uint8_t *)a->buffers[1] + 16 * i;
        int32_t v[4];
        memcpy(v, view, 16);
        return v[0] <= 12 ? brw_sv_make(view + 4, (size_t)v[0]) : brw_sv_make((const uint8_t *)a->buffers[2 + v[2]] + v[3], (size_t)v[0]);
    }
    if (f[0] == 'U' || f[0] == 'Z') {
        const int64_t *off = a->buffers[1];
        return brw_sv_make(data + off[i], (size_t)(off[i + 1] - off[i]));
    }
    const int32_t *off = a->buffers[1];
    return brw_sv_make(data + off[i], (size_t)(off[i + 1] - off[i]));
}

static bool number_equal(const struct ArrowArray *a, const char *f, size_t i, uint64_t got)
{
    if (f[0] == 'b') return got == bit(a->buffers[1], i);
    size_t width = strchr("cC", f[0]) ? 1 : strchr("sS", f[0]) ? 2 : strchr("iIf", f[0]) || !strcmp(f, "tdD")
                 || !strcmp(f, "tts") || !strcmp(f, "ttm") ? 4 : 8;
    if (f[0] == 'L') got ^= UINT64_C(1) << 63;
    uint64_t want = 0;
    memcpy(&want, (const uint8_t *)a->buffers[1] + i * width, width);
    unsigned up = 64 - 8 * (unsigned)width;
    /* All 64 bits of the value in the node must be right: extended by its sign, or by zeros. */
    if (strchr("csi", f[0]) || (f[0] == 't' && width == 4)) want = (uint64_t)((int64_t)(want << up) >> up);
    return got == want;
}

/* The first row where chunk (rg, col) differs from the array, -1 when there is none, or -2 when the
 * chunk cannot be read. */
static int64_t compare(brw_file *f, uint32_t rg, uint32_t col, const struct ArrowArray *batch, const char *format)
{
    const struct ArrowArray *a = batch->children[col];
    const brw_chunk *c = brw_file_chunk(f, rg, col);
    if (!c) return -2;
    size_t n = (size_t)batch->length, from = (size_t)(batch->offset + a->offset), nulls = 0;
    if (c->n != n) return 0;
    bool text = brw_file_col(f, col)->cls == BRW_CLS_STR;
    uint64_t *v = malloc(n * (text ? 16 : 8));
    const brw_sv *s = (const brw_sv *)v;
    brw_heap heap = { 0 };
    if (!v) { brw_fail("out of memory"); return -2; }
    if (c->root && text) brw_str_decode(c->root, 0, brw_blocks(n), (brw_sv *)v, &heap);
    else if (c->root) brw_num_decode(c->root, 0, brw_blocks(n), v);
    int64_t bad = -1;
    for (size_t i = 0; i < n && bad < 0; i++) {
        bool want = !a->buffers[0] || bit(a->buffers[0], from + i);
        bool got = c->root && (!c->valid || bit(c->valid, i));
        nulls += !want;
        bool same = want == got;
        if (same && want && text) {
            brw_sv x = string_at(a, format, from + i);
            same = x.len == s[i].len && memcmp(brw_sv_data(&x), brw_sv_data(&s[i]), x.len) == 0;
        } else if (same && want) {
            same = number_equal(a, format, from + i, v[i]);
        }
        if (!same) bad = (int64_t)i;
    }
    if (bad < 0 && nulls != c->nulls) bad = (int64_t)n;
    brw_heap_free(&heap);
    free(v);
    return bad;
}

typedef struct {
    brw_file *f;
    const struct ArrowArray *batch;
    const struct ArrowSchema *schema;
    uint32_t rg;
    int64_t *bad;
} check_job;

static void check_task(void *ctx, size_t col, int worker)
{
    check_job *j = ctx;
    j->bad[col] = compare(j->f, j->rg, (uint32_t)col, j->batch, j->schema->children[col]->format);
}

/* Compare every chunk of a row group with the batch it was written from. `bad` gets the first row
 * that differs for each column, or -1. */
int helper_compare(const char *path, uint32_t rg, const struct ArrowArray *batch, const struct ArrowSchema *schema, int64_t *bad)
{
    brw_file *f = brw_open(path, BRW_OPEN_VERIFY);
    if (!f) return -1;
    check_job j = { f, batch, schema, rg, bad };
    int fits = brw_num_cols(f) == (uint64_t)batch->n_children && rg < brw_num_rgs(f);
    if (fits) brw_parallel(0, (size_t)batch->n_children, check_task, &j);
    brw_close(f);
    return fits ? 0 : -1;
}

/* The size of a struct of barrow.h and the offsets of its fields. Returns how many numbers. */
int helper_layout(const char *name, uint32_t *out)
{
#define F(T, field) (uint32_t)offsetof(T, field)
#define LAYOUT(T, ...) if (!strcmp(name, #T)) { const uint32_t v[] = { sizeof(T), __VA_ARGS__ }; memcpy(out, v, sizeof v); return sizeof v / 4; }
    typedef struct ArrowSchema ArrowSchema;
    typedef struct ArrowArray ArrowArray;
    typedef struct ArrowArrayStream ArrowArrayStream;
    LAYOUT(ArrowSchema, F(ArrowSchema, format), F(ArrowSchema, name), F(ArrowSchema, metadata), F(ArrowSchema, flags),
           F(ArrowSchema, n_children), F(ArrowSchema, children), F(ArrowSchema, dictionary), F(ArrowSchema, release),
           F(ArrowSchema, private_data))
    LAYOUT(ArrowArray, F(ArrowArray, length), F(ArrowArray, null_count), F(ArrowArray, offset), F(ArrowArray, n_buffers),
           F(ArrowArray, n_children), F(ArrowArray, buffers), F(ArrowArray, children), F(ArrowArray, dictionary),
           F(ArrowArray, release), F(ArrowArray, private_data))
    LAYOUT(ArrowArrayStream, F(ArrowArrayStream, get_schema), F(ArrowArrayStream, get_next), F(ArrowArrayStream, get_last_error),
           F(ArrowArrayStream, release), F(ArrowArrayStream, private_data))
    LAYOUT(brw_write_opts, F(brw_write_opts, rg_rows), F(brw_write_opts, max_depth), F(brw_write_opts, disable), F(brw_write_opts, nthreads),
           F(brw_write_opts, text), F(brw_write_opts, col_text))
    LAYOUT(brw_bytes, F(brw_bytes, p), F(brw_bytes, len))
    LAYOUT(brw_pred, F(brw_pred, col), F(brw_pred, op), F(brw_pred, nvals), F(brw_pred, nexpr), F(brw_pred, i64), F(brw_pred, f64), F(brw_pred, str),
           F(brw_pred, expr))
    LAYOUT(brw_expr, F(brw_expr, op), F(brw_expr, col), F(brw_expr, value), F(brw_expr, i64), F(brw_expr, str), F(brw_expr, type), F(brw_expr, preds), F(brw_expr, npreds), F(brw_expr, table))
    LAYOUT(brw_agg, F(brw_agg, kind), F(brw_agg, col), F(brw_agg, expr), F(brw_agg, nexpr), F(brw_agg, table))
    LAYOUT(brw_join, F(brw_join, file), F(brw_join, preds), F(brw_join, npreds), F(brw_join, kind), F(brw_join, table), F(brw_join, col), F(brw_join, key),
           F(brw_join, nmore), F(brw_join, more))
    LAYOUT(brw_key, F(brw_key, table), F(brw_key, col), F(brw_key, expr), F(brw_key, nexpr), F(brw_key, pad))
    LAYOUT(brw_query, F(brw_query, file), F(brw_query, preds), F(brw_query, npreds), F(brw_query, nkeys), F(brw_query, keys),
           F(brw_query, aggs), F(brw_query, naggs), F(brw_query, norder), F(brw_query, order),
           F(brw_query, limit), F(brw_query, joins), F(brw_query, njoins), F(brw_query, nthreads), F(brw_query, flags),
           F(brw_query, nwhere), F(brw_query, where))
    LAYOUT(brw_query_stats, F(brw_query_stats, rows_scanned), F(brw_query_stats, rows_passed), F(brw_query_stats, rgs_total),
           F(brw_query_stats, rgs_pruned), F(brw_query_stats, bytes_touched))
#undef LAYOUT
#undef F
    return 0;
}
