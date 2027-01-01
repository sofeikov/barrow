/* Files, column chunks, zone maps and predicates, from Arrow arrays built by hand.
 *
 * Every Arrow buffer is allocated at its exact size, so AddressSanitizer sees any read past it. */
#include "format.h"

#include <glob.h>
#include <math.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>
#include "open_writer.h"

static int failures;
static char PATH[600];         /* a file next to this program */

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
static void *mem(size_t n) { void *p = calloc(n ? n : 1, 1); NEED(p, "memory"); return p; }

/* ---- a column of values, and Arrow arrays of it ---- */

typedef struct {
    const char *name, *format;
    brw_col type;              /* of the stored format */
    size_t n;
    uint64_t *num;             /* integers as int64, uint64 as they are, floats as their bits */
    brw_sv *str;               /* long ones point into `bytes` */
    uint8_t *bytes;
    uint8_t *valid;            /* one byte for each row; NULL: no nulls */
} column;

static bool is_str(const column *c) { return c->type.cls == BRW_CLS_STR; }
static bool is_valid(const column *c, size_t i) { return !c->valid || c->valid[i]; }

/* The value as a node holds it. */
static uint64_t canonical(const column *c, size_t i)
{
    return c->type.xform == BRW_XF_U64 ? c->num[i] ^ UINT64_C(1) << 63 : c->num[i];
}

static const char *stored(const char *format)
{
    if (!strcmp(format, "U") || !strcmp(format, "vu")) return "u";
    if (!strcmp(format, "Z") || !strcmp(format, "vz")) return "z";
    return format;
}

static void column_free(column *c)
{
    free(c->num);
    free(c->str);
    free(c->bytes);
    free(c->valid);
}

enum { KIND_CONST, KIND_SMALL, KIND_WIDE, KIND_SORTED, KIND_RUNS, KIND_SPECIAL, KIND_COUNT };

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
    if (c->type.cls == BRW_CLS_F64) return brw_f64_bits(x);
    float f = (float)x;
    uint32_t b;
    memcpy(&b, &f, 4);
    return b;
}

static uint64_t random_num(const column *c, int kind, size_t i, uint64_t before)
{
    static const double SPECIAL[] = { 0.0, -0.0, INFINITY, -INFINITY, NAN, 1.5, -1.5, 1e-310, 3.25 };
    bool f64 = c->type.cls == BRW_CLS_F64, f32 = c->type.xform == BRW_XF_F32;
    if (kind == KIND_RUNS && i > 0 && below(20)) return before;
    if (f64 || f32) {
        switch (kind) {
        case KIND_CONST: return float_bits(c, 2.5);
        case KIND_SMALL: case KIND_RUNS: return float_bits(c, (double)below(9) / 4 - 1);
        case KIND_SORTED: return float_bits(c, (double)(i / 3) - 20);
        case KIND_SPECIAL: return float_bits(c, SPECIAL[below(sizeof SPECIAL / sizeof *SPECIAL)]);
        default: return f64 ? rnd() : (uint32_t)rnd();        /* any bits, NaNs with payloads too */
        }
    }
    switch (kind) {
    case KIND_CONST: return to_type(c, 7);
    case KIND_SMALL: case KIND_RUNS: return to_type(c, (int64_t)below(9) - (c->type.is_signed ? 4 : 0));
    case KIND_SORTED: return to_type(c, c->type.width == 1 ? 1 : (int64_t)(i / 3));
    case KIND_SPECIAL: {
        static const int64_t EXTREME[] = { INT64_MIN, INT64_MIN + 1, -1, 0, 1, INT64_MAX - 1, INT64_MAX };
        return to_type(c, EXTREME[below(7)]);
    }
    default: return to_type(c, (int64_t)rnd());
    }
}

/* Strings that share prefixes, end in zero bytes, and are short, 8, 12, 13 or more bytes long. */
static size_t random_str(int kind, size_t i, uint8_t *to)
{
    static const char *const STEM[] = { "", "a", "ab", "apple", "watermel", "watermelon", "watermelons and pears" };
    size_t len = 0;
    if (kind == KIND_CONST) { memcpy(to, "constant value", 14); return 14; }
    if (kind == KIND_SORTED) return (size_t)snprintf((char *)to, 48, "%09zu", i / 2);
    if (kind == KIND_WIDE) {
        len = below(40);
        for (size_t k = 0; k < len; k++) to[k] = (uint8_t)rnd();
        return len;
    }
    const char *stem = STEM[below(7)];
    len = strlen(stem);
    memcpy(to, stem, len);
    if (kind == KIND_SPECIAL) for (size_t k = below(3); k > 0; k--) to[len++] = below(2) ? 0 : 0xff;
    return len;
}

/* nulls: 0 none, 1 a few, 2 many, 3 all, 4 blocks of all kinds, 5 only the first rows */
static column random_column(const char *format, const char *name, size_t n, int kind, int nulls)
{
    column c = { .name = name, .format = format, .n = n };
    NEED(brw_col_parse(stored(format), &c.type) == 0, "%s", brw_last_error());
    if (c.type.is_null) nulls = 3;
    if (is_str(&c)) {
        c.str = mem(n * sizeof *c.str);
        c.bytes = mem(n * 48);
        for (size_t i = 0; i < n; i++) {
            if (kind == KIND_RUNS && i > 0 && below(20)) { c.str[i] = c.str[i - 1]; continue; }
            size_t len = random_str(kind, i, c.bytes + i * 48);
            c.str[i] = brw_sv_make(c.bytes + i * 48, len);
        }
    } else {
        c.num = mem(n * 8);
        for (size_t i = 0; i < n; i++) c.num[i] = random_num(&c, kind, i, i ? c.num[i - 1] : 0);
    }
    if (nulls == 0) return c;
    c.valid = mem(n);
    for (size_t i = 0; i < n; i++) {
        size_t block = i / 1024 % 3;
        c.valid[i] = nulls == 1 ? below(50) != 0 : nulls == 2 ? below(3) == 0 : nulls == 3 ? 0
                   : nulls == 4 ? (block == 0 ? 1 : block == 1 ? 0 : below(2)) : i >= brw_min(70, n - 1);
    }
    return c;
}

static void put_bit(uint8_t *bits, size_t i, bool on) { if (on) bits[i / 8] |= (uint8_t)(1u << (i % 8)); }

/* A number as Arrow data of w bytes. Decimals may have more than 8. */
static void put_num(uint8_t *to, size_t w, uint64_t x)
{
    const uint64_t words[4] = { x, (int64_t)x < 0 ? ~UINT64_C(0) : 0, (int64_t)x < 0 ? ~UINT64_C(0) : 0, (int64_t)x < 0 ? ~UINT64_C(0) : 0 };
    memcpy(to, words, w);
}

static void fill_garbage(uint8_t *p, size_t n) { for (size_t i = 0; i < n; i++) p[i] = (uint8_t)rnd(); }

static void array_free(struct ArrowArray *a)
{
    for (int64_t i = 0; i < a->n_buffers; i++) free((void *)a->buffers[i]);
    free(a->buffers);
    for (int64_t i = 0; i < a->n_children; i++) { array_free(a->children[i]); free(a->children[i]); }
    free(a->children);
}

/* Rows [from, from + n) of c as an Arrow array that starts at slot `offset`. The slots before it
 * and those of nulls hold garbage. */
static struct ArrowArray *make_array(const column *c, size_t from, size_t n, size_t offset)
{
    struct ArrowArray *a = mem(sizeof *a);
    size_t slots = offset + n, nulls = 0;
    const char *f = c->format;
    bool views = f[0] == 'v', wide = f[0] == 'U' || f[0] == 'Z';
    a->length = (int64_t)n;
    a->offset = (int64_t)offset;
    if (c->type.is_null) { a->null_count = (int64_t)n; return a; }          /* no buffers at all */
    a->n_buffers = views ? 5 : is_str(c) ? 3 : 2;
    a->buffers = mem((size_t)a->n_buffers * sizeof *a->buffers);
    for (size_t i = 0; i < n; i++) nulls += !is_valid(c, from + i);
    if (nulls || below(3) == 0) {
        uint8_t *bits = mem((slots + 7) / 8);
        for (size_t i = 0; i < offset; i++) put_bit(bits, i, below(2));
        for (size_t i = 0; i < n; i++) put_bit(bits, offset + i, is_valid(c, from + i));
        a->buffers[0] = bits;
        a->null_count = below(2) ? -1 : (int64_t)nulls;
    }
    if (!is_str(c)) {
        size_t w = c->type.width, bytes = w ? slots * w : (slots + 7) / 8;
        uint8_t *data = mem(bytes);
        a->buffers[1] = data;
        if (w) fill_garbage(data, bytes);
        for (size_t i = 0; i < n; i++) {
            if (!w) put_bit(data, offset + i, is_valid(c, from + i) ? c->num[from + i] & 1 : below(2));
            else if (is_valid(c, from + i)) put_num(data + (offset + i) * w, w, c->num[from + i]);
        }
        return a;
    }
    size_t total = 0;
    for (size_t i = 0; i < n; i++) total += c->str[from + i].len;
    if (views) {
        uint8_t *v = mem(slots * 16), *data[2] = { mem(total), mem(total) };
        int64_t *lens = mem(16);
        fill_garbage(v, slots * 16);
        for (size_t i = 0; i < n; i++) {
            const brw_sv *s = &c->str[from + i];
            int32_t raw[4] = { (int32_t)s->len, 0, 0, 0 };
            if (!is_valid(c, from + i)) continue;
            if (s->len <= 12) memcpy(raw + 1, s->prefix, 12);
            else {
                int which = (int)below(2);
                memcpy(raw + 1, s->prefix, 4);
                raw[2] = which;
                raw[3] = (int32_t)lens[which];
                memcpy(data[which] + lens[which], s->ptr, s->len);
                lens[which] += s->len;
            }
            memcpy(v + (offset + i) * 16, raw, 16);
        }
        a->buffers[1] = v;
        a->buffers[4] = lens;
        for (int k = 0; k < 2; k++) {        /* cut to the bytes that are used */
            a->buffers[2 + k] = mem((size_t)lens[k]);
            memcpy((void *)a->buffers[2 + k], data[k], (size_t)lens[k]);
            free(data[k]);
        }
        return a;
    }
    size_t start = below(5), at = start, ow = wide ? 8 : 4;
    uint8_t *offsets = mem((slots + 1) * ow), *data = mem(start + total);
    for (size_t i = 0; i <= slots; i++) {
        int64_t here = (int64_t)at;
        memcpy(offsets + i * ow, &here, ow);       /* little-endian */
        if (i < offset || i == slots) continue;
        const brw_sv *s = &c->str[from + i - offset];
        if (s->len) memcpy(data + at, brw_sv_data(s), s->len);
        at += s->len;
    }
    a->buffers[1] = offsets;
    if (start + total == 0 && below(2)) free(data);
    else a->buffers[2] = data;
    return a;
}

typedef struct {
    struct ArrowSchema root;
    struct ArrowSchema *kids, **ptrs;
} schema;

static schema make_schema(const column *cols, size_t ncols)
{
    schema s = { .kids = mem(ncols * sizeof *s.kids), .ptrs = mem(ncols * sizeof *s.ptrs) };
    for (size_t i = 0; i < ncols; i++) {
        s.kids[i] = (struct ArrowSchema){ .format = cols[i].format, .name = cols[i].name, .flags = ARROW_FLAG_NULLABLE };
        s.ptrs[i] = &s.kids[i];
    }
    s.root = (struct ArrowSchema){ .format = "+s", .n_children = (int64_t)ncols, .children = s.ptrs };
    return s;
}
static void schema_free(schema *s) { free(s->kids); free(s->ptrs); }

static struct ArrowArray make_batch(const column *cols, size_t ncols, size_t from, size_t n, size_t offset)
{
    struct ArrowArray a = { .length = (int64_t)n, .offset = (int64_t)offset, .n_buffers = 1, .n_children = (int64_t)ncols };
    a.buffers = mem(sizeof *a.buffers);
    a.children = mem(ncols * sizeof *a.children);
    for (size_t i = 0; i < ncols; i++) {
        /* The struct's own offset comes on top of the child's. */
        size_t own = below(3) ? below(80) : 0;
        a.children[i] = make_array(&cols[i], from, n, own + offset);
        a.children[i]->offset = (int64_t)own;
        a.children[i]->length = (int64_t)(offset + n);
        if (offset && a.children[i]->null_count > 0) a.children[i]->null_count = -1;     /* also counts slots before */
    }
    return a;
}

/* Write `n` rows of these columns in groups of `rg_rows`. The writer still has to be closed. */
static brw_writer *write_rows(const char *path, const column *cols, size_t ncols, size_t n, const brw_write_opts *o, bool offsets)
{
    schema s = make_schema(cols, ncols);
    brw_writer *w = open_writer(path, &s.root, o);
    NEED(w, "%s", brw_last_error());
    size_t step = o && o->rg_rows ? o->rg_rows : BRW_DEFAULT_RG;
    for (size_t at = 0; at < n; at += step) {
        struct ArrowArray batch = make_batch(cols, ncols, at, brw_min(step, n - at), offsets ? below(20) : 0);
        NEED(brw_writer_write(w, &batch) == 0, "%s", brw_last_error());
        array_free(&batch);
    }
    schema_free(&s);
    return w;
}

static void write_file(const column *cols, size_t ncols, size_t n, const brw_write_opts *o, bool offsets)
{
    NEED(brw_writer_close(write_rows(PATH, cols, ncols, n, o, offsets)) == 0, "%s", brw_last_error());
}

/* ---- comparison with what was written ---- */

static uint64_t head8(const brw_sv *s)
{
    uint64_t x = 0;
    for (size_t i = 0; i < 8; i++) x = x << 8 | (i < s->len ? brw_sv_data(s)[i] : 0);
    return x;
}

static double as_double(const column *c, size_t i)
{
    return c->type.cls == BRW_CLS_F64 ? brw_bits_f64(c->num[i]) : brw_bits_f32(c->num[i]);
}
static bool is_float(const column *c) { return c->type.cls == BRW_CLS_F64 || c->type.xform == BRW_XF_F32; }

static void check_zone(const column *c, size_t from, size_t n, const brw_zone *z)
{
    size_t nulls = 0, nans = 0, seen = 0;
    bool sorted = true;
    uint64_t mn = 0, mx = 0;
    double dmn = INFINITY, dmx = -INFINITY;
    size_t before = SIZE_MAX;
    for (size_t i = from; i < from + n; i++) {
        if (!is_valid(c, i)) { nulls++; continue; }
        if (is_float(c)) {
            double x = as_double(c, i);
            if (isnan(x)) nans++;
            else { dmn = x < dmn ? x : dmn; dmx = x > dmx ? x : dmx; seen++; }
            if (before != SIZE_MAX && x < as_double(c, before)) sorted = false;
        } else {
            uint64_t key = is_str(c) ? head8(&c->str[i]) : canonical(c, i);
            uint64_t flip = is_str(c) ? 0 : UINT64_C(1) << 63;     /* compare int64 as uint64 */
            if (seen == 0 || (key ^ flip) < (mn ^ flip)) mn = key;
            if (seen == 0 || (key ^ flip) > (mx ^ flip)) mx = key;
            seen++;
            if (before != SIZE_MAX && (is_str(c) ? brw_sv_cmp(&c->str[before], &c->str[i]) > 0
                                                 : (int64_t)canonical(c, before) > (int64_t)key)) sorted = false;
        }
        before = i;
    }
    CHECK(z->nulls == nulls, "%s: %u nulls, not %zu", c->name, z->nulls, nulls);
    CHECK(!(z->flags & BRW_ZONE_VALID) == (seen == 0), "%s: flags %u", c->name, z->flags);
    CHECK(!(z->flags & BRW_ZONE_NAN) == (nans == 0), "%s: flags %u", c->name, z->flags);
    CHECK(!(z->flags & BRW_ZONE_SORTED) == !(sorted && nulls == 0 && nans == 0), "%s: flags %u", c->name, z->flags);
    if (seen == 0) return;
    if (is_float(c)) CHECK(brw_bits_f64(z->min) == dmn && brw_bits_f64(z->max) == dmx, "%s: float bounds", c->name);
    else CHECK(z->min == mn && z->max == mx, "%s: bounds", c->name);
}

static void check_chunk(brw_file *f, uint32_t rg, uint32_t col, const column *c, size_t from, size_t n)
{
    const brw_chunk *ch = brw_file_chunk(f, rg, col);
    CHECK(ch, "%s", brw_last_error());
    if (!ch) return;
    size_t nulls = 0;
    for (size_t i = 0; i < n; i++) nulls += !is_valid(c, from + i);
    CHECK(ch->n == n && ch->nulls == nulls, "%s: %u rows, %u nulls", c->name, ch->n, ch->nulls);
    CHECK((ch->valid != NULL) == (nulls > 0 && nulls < n) && (ch->root != NULL) == (nulls < n), "%s", c->name);
    if (ch->valid) {
        for (size_t i = 0; i < brw_blocks(n) * 1024; i++)
            CHECK((ch->valid[i / 64] >> (i % 64) & 1) == (i < n && is_valid(c, from + i)), "%s: validity of row %zu", c->name, i);
    }
    check_zone(c, from, n, brw_file_zone(f, rg, col));
    if (!ch->root) return;
    if (is_str(c)) {
        brw_sv *out = mem(n * sizeof *out);
        brw_heap heap = { 0 };
        brw_str_decode(ch->root, 0, brw_blocks(n), out, &heap);
        bool text = ch->root->enc == BRW_ENC_STR_RAW || ch->root->enc == BRW_ENC_FSST || ch->root->enc == BRW_ENC_ZSTD;
        for (size_t i = 0; i < n; i++) {
            if (is_valid(c, from + i)) CHECK(brw_sv_eq(&out[i], &c->str[from + i]), "%s: row %zu", c->name, i);
            else if (text) CHECK(out[i].len == 0, "%s: null slot %zu", c->name, i);
            else if (i > 0) CHECK(brw_sv_eq(&out[i], &out[i - 1]), "%s: null slot %zu", c->name, i);
        }
        brw_heap_free(&heap);
        free(out);
    } else {
        uint64_t *out = mem(n * 8);
        brw_num_decode(ch->root, 0, brw_blocks(n), out);
        for (size_t i = 0; i < n; i++) {
            if (is_valid(c, from + i)) CHECK(out[i] == canonical(c, from + i), "%s: row %zu", c->name, i);
            else if (i > 0) CHECK(out[i] == out[i - 1], "%s: null slot %zu", c->name, i);
        }
        free(out);
    }
}

static void check_open(brw_file *f, const column *cols, size_t ncols, size_t n, uint32_t rg_rows)
{
    NEED(f, "%s", brw_last_error());
    CHECK(brw_num_rows(f) == n && brw_num_cols(f) == ncols && brw_rg_size(f) == rg_rows
          && brw_num_rgs(f) == (n + rg_rows - 1) / rg_rows, "shape");
    CHECK(brw_verify(f) == 0, "%s", brw_last_error());
    for (uint32_t c = 0; c < ncols; c++) {
        CHECK(!strcmp(brw_col_name(f, c), cols[c].name) && !strcmp(brw_col_format(f, c), stored(cols[c].format)), "column %u", c);
        CHECK(brw_col_index(f, cols[c].name) == (int)c, "column %u", c);
        for (uint32_t rg = 0; rg < brw_num_rgs(f); rg++) {
            size_t from = (size_t)rg * rg_rows;
            CHECK(brw_rg_rows(f, rg) == brw_min(rg_rows, n - from), "rows of group %u", rg);
            check_chunk(f, rg, c, &cols[c], from, brw_min(rg_rows, n - from));
        }
    }
    brw_close(f);
}

static void check_file(const column *cols, size_t ncols, size_t n, uint32_t rg_rows, int flags)
{
    check_open(brw_open(PATH, flags), cols, ncols, n, rg_rows);
}

static const char *const FORMATS[] = {
    "c", "C", "s", "S", "i", "I", "l", "L", "f", "g", "b", "u", "z", "U", "Z", "vu", "vz", "tdD", "tdm", "tts", "ttm", "ttu", "ttn",
    "tss:", "tsm:UTC", "tsu:Europe/London", "tsn:+02:00", "tDs", "tDm", "tDu", "tDn",
    "d:15,2", "d:38,38", "d:9,4,32", "d:18,0,64", "d:20,3,128", "d:76,10,256", "n",
};
#define NFORMATS (sizeof FORMATS / sizeof *FORMATS)

/* What makes ZSTD nodes of most text, with the profile SMALL. */
#define NO_DICT_OR_FSST (1u << BRW_ENC_DICT | 1u << BRW_ENC_FSST)

static void test_types(void)
{
    static const size_t SIZES[] = { 1, 5, 64, 65, 1023, 1024, 1025, 5000, 7168 };
    column cols[NFORMATS];
    char names[NFORMATS][16];
    for (size_t round = 0; round < 9 * KIND_COUNT * 2; round++) {
        size_t n = SIZES[round % 9];
        for (size_t c = 0; c < NFORMATS; c++) {
            snprintf(names[c], sizeof names[c], "col %zu", c);
            cols[c] = random_column(FORMATS[c], names[c], n, (int)((round + c) % KIND_COUNT), (int)((round / 6 + c * 5) % 6));
        }
        int32_t each[NFORMATS];
        for (size_t c = 0; c < NFORMATS; c++) each[c] = (int32_t)((round + c) % 3);
        brw_write_opts o = { .rg_rows = round % 2 ? 1024 : 4096, .max_depth = (int32_t)(round % 4) - 1, .nthreads = (int32_t)(round % 3),
                             .text = (int32_t)(round / 2 % 3), .disable = round / 6 % 2 ? NO_DICT_OR_FSST : 0, .col_text = round % 5 < 2 ? each : NULL };
        write_file(cols, NFORMATS, n, &o, round % 4 != 0);
        check_file(cols, NFORMATS, n, o.rg_rows, round % 2 ? 0 : BRW_OPEN_NO_VERIFY);
        if (round % 4 == 0) {
            brw_file *f;
            CHECK(brw_writer_table(write_rows(NULL, cols, NFORMATS, n, &o, round % 8 != 0), &f) == 0, "%s", brw_last_error());
            check_open(f, cols, NFORMATS, n, o.rg_rows);
        }
        for (size_t c = 0; c < NFORMATS; c++) column_free(&cols[c]);
    }
}

/* With `col_text`, each column gets the same nodes as in a file where `text` is its profile. The array may go
 * away once the writer is open, and `text` does not count. */
static void test_col_text(void)
{
    enum { N = 6000, COLS = 7 };
    column cols[COLS];
    char names[COLS][16];
    for (int c = 0; c < COLS; c++) {
        snprintf(names[c], sizeof names[c], "col %d", c);
        cols[c] = random_column(c == 3 ? "l" : c % 2 ? "vu" : "z", names[c], N, KIND_SPECIAL, 0);
    }
    char want[3][COLS][2][128], got[128];
    int differ = 0;
    for (int32_t p = 0; p < 3; p++) {
        write_file(cols, COLS, N, &(brw_write_opts){ .rg_rows = 4096, .max_depth = -1, .disable = NO_DICT_OR_FSST, .text = p }, false);
        brw_file *f = brw_open(PATH, 0);
        NEED(f, "%s", brw_last_error());
        for (uint32_t c = 0; c < COLS; c++) for (uint32_t g = 0; g < 2; g++) brw_describe(f, g, c, want[p][c][g], sizeof want[p][c][g]);
        for (uint32_t c = 0; c < COLS; c++) differ += p == BRW_TEXT_SMALL && strcmp(want[0][c][0], want[p][c][0]) != 0;
        brw_close(f);
    }
    CHECK(differ == COLS - 1, "%d columns use zstd with SMALL", differ);
    for (int32_t shift = 0; shift < 3; shift++) {
        int32_t each[COLS];
        for (int c = 0; c < COLS; c++) each[c] = (c + shift) % 3;
        schema s = make_schema(cols, COLS);
        brw_writer *w = open_writer(PATH, &s.root, &(brw_write_opts){ .rg_rows = 4096, .max_depth = -1, .disable = NO_DICT_OR_FSST, .text = shift, .col_text = each });
        NEED(w, "%s", brw_last_error());
        memset(each, 0x7f, sizeof each);
        for (size_t at = 0; at < N; at += 4096) {
            struct ArrowArray batch = make_batch(cols, COLS, at, brw_min(4096, N - at), 0);
            NEED(brw_writer_write(w, &batch) == 0, "%s", brw_last_error());
            array_free(&batch);
        }
        NEED(brw_writer_close(w) == 0, "%s", brw_last_error());
        schema_free(&s);
        check_file(cols, COLS, N, 4096, BRW_OPEN_VERIFY);
        brw_file *f = brw_open(PATH, 0);
        NEED(f, "%s", brw_last_error());
        for (uint32_t c = 0; c < COLS; c++)
            for (uint32_t g = 0; g < 2; g++) {
                brw_describe(f, g, c, got, sizeof got);
                CHECK(!strcmp(got, want[(c + (uint32_t)shift) % 3][c][g]), "column %u, group %u: %s", c, g, got);
            }
        brw_close(f);
    }
    for (int c = 0; c < COLS; c++) column_free(&cols[c]);
}

static void test_shapes(void)
{
    /* No rows. */
    column two[2] = { random_column("l", "a", 1, KIND_SMALL, 0), random_column("vu", "", 1, KIND_SMALL, 0) };
    write_file(two, 2, 0, NULL, false);
    check_file(two, 2, 0, BRW_DEFAULT_RG, BRW_OPEN_VERIFY);
    brw_file *f = brw_open(PATH, 0);
    char text[8];
    CHECK(!brw_file_chunk(f, 0, 0) && brw_describe(f, 0, 0, text, sizeof text) == -1 && brw_chunk_bytes(f, 0, 0) == 0, "no group");
    CHECK(!brw_col_name(f, 2) && !brw_col_format(f, 2) && brw_col_index(f, "b") == -1, "no column");
    brw_close(f);
    /* No columns. */
    write_file(NULL, 0, 1500, &(brw_write_opts){ .rg_rows = 1024, .max_depth = -1 }, false);
    check_file(NULL, 0, 1500, 1024, BRW_OPEN_VERIFY);
    for (int c = 0; c < 2; c++) column_free(&two[c]);

    /* References, the cache, and the description. */
    column nulls = random_column("l", "nulls", 3000, KIND_WIDE, 3), some = random_column("u", "some", 3000, KIND_SMALL, 1);
    column both[2] = { nulls, some };
    write_file(both, 2, 3000, NULL, true);
    f = brw_open(PATH, 0);
    char big[200];
    CHECK(brw_describe(f, 0, 0, big, sizeof big) == 4 && !strcmp(big, "null"), "%s", big);
    int len = brw_describe(f, 0, 1, big, sizeof big);
    CHECK(len > 0 && brw_describe(f, 0, 1, NULL, 0) == len, "%d", len);
    brw_file_retain(f);
    brw_close(f);
    const brw_chunk *c = brw_file_chunk(f, 0, 1);
    CHECK(c && c == brw_file_chunk(f, 0, 1), "opened twice");
    brw_drop_cache(f);
    check_chunk(f, 0, 1, &some, 0, 3000);
    brw_close(f);
    column_free(&nulls);
    column_free(&some);
}

/* ---- refusals ---- */

static uint8_t *load(size_t *size)
{
    FILE *in = fopen(PATH, "rb");
    NEED(in, "%s", PATH);
    fseek(in, 0, SEEK_END);
    *size = (size_t)ftell(in);
    rewind(in);
    uint8_t *p = mem(*size);
    NEED(fread(p, 1, *size, in) == *size, "%s", PATH);
    fclose(in);
    return p;
}

static void store(const uint8_t *p, size_t size)
{
    FILE *out = fopen(PATH, "wb");
    NEED(out && fwrite(p, 1, size, out) == size && fclose(out) == 0, "%s", PATH);
}

static bool error_has(const char *part) { return strstr(brw_last_error(), part) != NULL; }
static bool exists(const char *path) { struct stat st; return stat(path, &st) == 0; }

/* The files that writers for PATH have open now, or left behind. */
static size_t unfinished(void)
{
    char pattern[sizeof PATH + 8];
    snprintf(pattern, sizeof pattern, "%s.*", PATH);
    glob_t g;
    size_t n = glob(pattern, 0, NULL, &g) ? 0 : g.gl_pathc;
    globfree(&g);
    return n;
}

/* Two writers for one path do not see each other, nor touch a file of a similar name. */
static void test_two_writers(void)
{
    char mine[sizeof PATH + 8];
    snprintf(mine, sizeof mine, "%s.tmp", PATH);
    unlink(PATH);
    FILE *f = fopen(mine, "wb");
    NEED(f && fputs("mine", f) >= 0 && fclose(f) == 0, "cannot write %s", mine);
    column a = random_column("l", "n", 5000, KIND_WIDE, 0), b = random_column("l", "n", 5000, KIND_WIDE, 0);
    schema s = make_schema(&a, 1);
    brw_write_opts o = { .rg_rows = 1024, .max_depth = -1 };
    brw_writer *w[2] = { open_writer(PATH, &s.root, &o), open_writer(PATH, &s.root, &o) };
    NEED(w[0] && w[1], "%s", brw_last_error());
    CHECK(unfinished() == 3 && !exists(PATH), "%zu files", unfinished());
    for (size_t at = 0; at < 5000; at += 1024) {
        for (int i = 0; i < 2; i++) {
            struct ArrowArray batch = make_batch(i ? &b : &a, 1, at, brw_min(5000 - at, 1024), 0);
            NEED(brw_writer_write(w[i], &batch) == 0, "%s", brw_last_error());
            array_free(&batch);
        }
    }
    for (int i = 0; i < 2; i++) {
        CHECK(brw_writer_close(w[i]) == 0, "%s", brw_last_error());
        check_file(i ? &b : &a, 1, 5000, 1024, BRW_OPEN_VERIFY);
    }
    struct stat st;
    CHECK(unfinished() == 1 && stat(mine, &st) == 0 && st.st_size == 4, "a file that belongs to somebody else changed");
    unlink(mine);
    schema_free(&s);
    column_free(&a);
    column_free(&b);
}

/* A table in memory. test_types compares its values. */
static void test_memory(void)
{
    unlink(PATH);
    size_t before = unfinished();
    column a = random_column("u", "n", 5000, KIND_WIDE, 1);
    brw_write_opts o = { .rg_rows = 1024, .max_depth = 0, .disable = ~0u };
    brw_file *f = (brw_file *)&f;
    CHECK(brw_writer_table(write_rows(NULL, &a, 1, 0, &o, false), &f) == 0 && brw_num_rows(f) == 0 && brw_num_rgs(f) == 0 && brw_verify(f) == 0, "%s", brw_last_error());
    brw_close(f);
    CHECK(unfinished() == before && !exists(PATH), "a file");

    f = (brw_file *)&f;
    CHECK(brw_writer_table(NULL, &f) == -1 && !f && error_has("no writer"), "%s", brw_last_error());
    CHECK(brw_writer_close(write_rows(NULL, &a, 1, 5000, &o, false)) == -1 && error_has("a table in memory has no file"), "%s", brw_last_error());
    f = (brw_file *)&f;
    CHECK(brw_writer_table(write_rows(PATH, &a, 1, 5000, &o, false), &f) == -1 && !f && error_has("this writer makes a file"), "%s", brw_last_error());
    CHECK(unfinished() == before && !exists(PATH), "the file of a writer that failed is still there");
    brw_writer_abort(write_rows(NULL, &a, 1, 5000, &o, false));

    /* An error in the middle: the table is not made. */
    schema s = make_schema(&a, 1);
    brw_writer *w = open_writer(NULL, &s.root, &o);
    struct ArrowArray batch = make_batch(&a, 1, 0, 5000, 0);
    CHECK(brw_writer_write(w, &batch) == -1, "a row group of 5000 rows, and 1024 are the limit");
    array_free(&batch);
    f = (brw_file *)&f;
    CHECK(brw_writer_table(w, &f) == -1 && !f && error_has("a table in memory was not written"), "%s", brw_last_error());
    schema_free(&s);
    column_free(&a);
}

/* ---- continuing a file ---- */

/* Continue PATH, which has the first `from` rows of n, with the rest, and give the writer back. */
static brw_writer *append_rows(const column *cols, size_t ncols, size_t from, size_t n, const brw_write_opts *o, uint32_t rg_rows, bool offsets)
{
    struct ArrowArray tail;
    struct ArrowSchema tail_schema;
    schema s = make_schema(cols, ncols);
    brw_writer *w;
    CHECK(brw_writer_append(&w, PATH, &s.root, o, &tail, &tail_schema) == (w ? 0 : -1), "the result is wrong");
    schema_free(&s);
    if (!w) return NULL;
    CHECK(brw_writer_rg_size(w) == rg_rows && (size_t)tail.length == from % rg_rows && tail.n_children == (int64_t)ncols && tail_schema.n_children == (int64_t)ncols,
          "%lld rows of %zu are left, in groups of %u", (long long)tail.length, from, brw_writer_rg_size(w));
    tail.release(&tail);
    tail_schema.release(&tail_schema);
    for (size_t at = from - from % rg_rows; at < n; at += rg_rows) {
        struct ArrowArray batch = make_batch(cols, ncols, at, brw_min(rg_rows, n - at), offsets ? below(20) : 0);
        CHECK(brw_writer_write(w, &batch) == 0, "%s", brw_last_error());
        array_free(&batch);
    }
    return w;
}

/* A file that grows in steps has the same bytes as one that is written at once. */
static void test_append(void)
{
    static const size_t SIZES[] = { 1, 1024, 3000, 5000, 9000 };
    for (int round = 0; round < 40; round++) {
        size_t n = SIZES[round % 5], ncols = NFORMATS, size[2], from = below(3) ? below(n + 1) : below(n / 1024 + 1) * 1024;
        uint32_t rg_rows = 1024 * (1 + (uint32_t)below(3));
        column cols[NFORMATS];
        for (size_t c = 0; c < ncols; c++) cols[c] = random_column(FORMATS[c], FORMATS[c], n, (int)below(KIND_COUNT), (int)below(5));
        brw_write_opts o = { .rg_rows = rg_rows, .max_depth = -1, .text = (int32_t)below(3), .disable = below(2) ? 0 : NO_DICT_OR_FSST };
        write_file(cols, ncols, n, &o, false);
        uint8_t *once = load(&size[0]);
        write_file(cols, ncols, from, &o, true);
        while (from < n) {
            size_t to = below(3) ? n : from + below(n - from + 1);
            if (below(2)) o.rg_rows = 0;
            brw_file *before = brw_open(PATH, 0);
            brw_writer *w = append_rows(cols, ncols, from, to, &o, rg_rows, below(2));
            NEED(w, "%s", brw_last_error());
            CHECK(unfinished() == 1, "%zu files", unfinished());
            if (below(4) == 0) {                       /* give up: then the old file is still there, and there is no other */
                brw_writer_abort(w);
                CHECK(unfinished() == 0, "%zu files", unfinished());
                check_file(cols, ncols, from, rg_rows, BRW_OPEN_VERIFY);
                brw_close(before);
                continue;
            }
            CHECK(brw_writer_close(w) == 0 && unfinished() == 0, "%s", brw_last_error());
            CHECK(brw_num_rows(before) == from && brw_verify(before) == 0, "an open file changed: %s", brw_last_error());
            brw_close(before);
            from = to;
        }
        check_file(cols, ncols, n, rg_rows, BRW_OPEN_VERIFY);
        uint8_t *steps = load(&size[1]);
        /* The version may be higher than it has to be, when a chunk with zstd was written again without it. */
        uint32_t a, b;
        memcpy(&a, once + 4, 4);
        memcpy(&b, steps + 4, 4);
        if (size[0] == size[1] && a < b) { memcpy(steps + 4, &a, 4); memcpy(steps + size[1] - 8, &a, 4); }
        CHECK(size[0] == size[1] && a <= b && memcmp(once, steps, size[0]) == 0, "%zu bytes and not %zu", size[1], size[0]);
        free(once);
        free(steps);
        for (size_t c = 0; c < ncols; c++) column_free(&cols[c]);
    }
}

static void test_append_errors(void)
{
    column c[3] = { random_column("l", "n", 3000, KIND_WIDE, 0), random_column("u", "s", 3000, KIND_WIDE, 1), random_column("tsu:UTC", "t", 3000, KIND_WIDE, 1) };
    brw_write_opts o = { .rg_rows = 1024, .max_depth = -1 };
    write_file(c, 3, 2500, &o, false);
    size_t size, again;
    uint8_t *old = load(&size);
#define NOT(NCOLS, OPTS, WHY) CHECK(!append_rows(c, NCOLS, 2500, 3000, OPTS, 1024, false) && error_has(WHY), "%s", brw_last_error())
    NOT(2, &o, "2 columns, and ");
    NOT(3, &((brw_write_opts){ .rg_rows = 2048, .max_depth = -1 }), "row groups of 2048 rows, and ");
    const char *name = c[1].name, *format = c[2].format;
    c[1].name = "S";
    NOT(3, &o, "column 1 is 'S', and in ");
    c[1].name = name;
    c[2].format = "tsn:Asia/Tokyo";
    NOT(3, &o, "column 't' is timestamp[ns, tz=Asia/Tokyo], and in ");
    CHECK(error_has("it is timestamp[us, tz=UTC]"), "%s", brw_last_error());
    c[2].format = format;
#undef NOT
    /* Without its last rows, the file would lose them. */
    struct ArrowArray tail;
    struct ArrowSchema tail_schema;
    schema s = make_schema(c, 3);
    brw_writer *w;
    NEED(brw_writer_append(&w, PATH, &s.root, NULL, &tail, &tail_schema) == 0 && tail.length == 452, "%s", brw_last_error());
    tail.release(&tail);
    tail_schema.release(&tail_schema);
    struct ArrowArray batch = make_batch(c, 3, 2500, 100, 0);
    CHECK(brw_writer_write(w, &batch) == 0, "%s", brw_last_error());
    array_free(&batch);
    CHECK(brw_writer_close(w) == -1 && error_has("it had 2500 rows, and now it would have 2148"), "%s", brw_last_error());
    uint8_t *now = load(&again);
    CHECK(size == again && memcmp(old, now, size) == 0 && unfinished() == 0, "the file changed");
    free(now);
    /* Somebody writes a new file meanwhile. That one stays. */
    w = append_rows(c, 3, 2500, 3000, &o, 1024, false);
    write_file(c, 3, 10, &o, false);
    CHECK(w && brw_writer_close(w) == -1 && error_has("another file took its place"), "%s", brw_last_error());
    check_file(c, 3, 10, 1024, BRW_OPEN_VERIFY);
    /* Its data is damaged: in a full row group the damage stays where it is, and in the last one it is an error. */
    for (int last = 0; last < 2; last++) {
        rec_tail t;
        rec_chunk r;
        memcpy(&t, old + size - sizeof t, sizeof t);
        memcpy(&r, old + t.footer_at + sizeof(rec_head) + 3 * sizeof(rec_col) + (last ? 6 : 0) * sizeof r, sizeof r);
        old[r.at + 40] ^= 1;
        store(old, size);
        w = append_rows(c, 3, 2500, 3000, &o, 1024, false);
        CHECK(last ? !w && error_has("column 0 'n', row group 2: the bytes do not match their checksum") : w && brw_writer_close(w) == 0, "%s", brw_last_error());
        if (last) continue;
        brw_file *f = brw_open(PATH, 0);
        CHECK(f && brw_num_rows(f) == 3000 && brw_verify(f) == -1 && error_has("row group 0"), "%s", brw_last_error());
        brw_close(f);
        old[r.at + 40] ^= 1;
    }
    CHECK(unfinished() == 0, "%zu files", unfinished());
    unlink(PATH);
    CHECK(brw_writer_append(&w, PATH, &s.root, NULL, &tail, &tail_schema) == -1 && !w && error_has("No such file"), "%s", brw_last_error());
    CHECK(brw_writer_append(&w, NULL, &s.root, NULL, &tail, &tail_schema) == -1 && !w && error_has("no path"), "%s", brw_last_error());
    schema_free(&s);
    free(old);
    for (int i = 0; i < 3; i++) column_free(&c[i]);
}

/* Several threads add rows to one file. None of them is lost. */
static void add_task(void *ctx, size_t task, int worker)
{
    const column *c = ctx;
    struct ArrowArray tail;
    struct ArrowSchema tail_schema;
    schema s = make_schema(c, 1);
    brw_writer *w;
    NEED(brw_writer_append(&w, PATH, &s.root, &(brw_write_opts){ .max_depth = -1, .nthreads = 1 }, &tail, &tail_schema) == 0, "%s", brw_last_error());
    /* The old rows and one more, a one. */
    int64_t v[1024];
    size_t n = (size_t)tail.length;
    if (n) memcpy(v, (const int64_t *)tail.children[0]->buffers[1] + tail.children[0]->offset, n * 8);
    v[n] = 1;
    tail.release(&tail);
    tail_schema.release(&tail_schema);
    struct ArrowArray kid = { .length = (int64_t)n + 1, .n_buffers = 2, .buffers = (const void *[]){ NULL, v } }, *kids = &kid;
    struct ArrowArray batch = { .length = (int64_t)n + 1, .n_buffers = 1, .buffers = (const void *[]){ NULL }, .n_children = 1, .children = &kids };
    CHECK(brw_writer_write(w, &batch) == 0 && brw_writer_close(w) == 0, "%s", brw_last_error());
    schema_free(&s);
}

static void test_append_race(void)
{
    enum { MANY = 1200 };
    column c = random_column("l", "n", 1, KIND_CONST, 0);
    write_file(&c, 1, 0, &(brw_write_opts){ .rg_rows = 1024, .max_depth = -1 }, false);
    brw_parallel(8, MANY, add_task, &c);
    column_free(&c);
    brw_file *f = brw_open(PATH, 0);
    NEED(f, "%s", brw_last_error());
    struct ArrowArray a;
    struct ArrowSchema s;
    brw_agg sum = { .kind = BRW_AGG_SUM, .col = 0 };
    NEED(brw_query_run(&(brw_query){ .file = f, .aggs = &sum, .naggs = 1, .limit = -1 }, &a, &s, NULL) == 0, "%s", brw_last_error());
    CHECK(brw_num_rows(f) == MANY && *(const int64_t *)a.children[0]->buffers[1] == MANY && unfinished() == 0, "%zu rows", (size_t)brw_num_rows(f));
    a.release(&a);
    s.release(&s);
    brw_close(f);
}

/* Files that do not fit together, and the name of the right one in messages. */
static void test_many_errors(void)
{
    char other[sizeof PATH + 8];
    snprintf(other, sizeof other, "%s.b", PATH);
    const char *paths[] = { PATH, other, PATH };
    brw_write_opts o = { .rg_rows = 1024, .max_depth = -1 };
    column a[2] = { random_column("l", "n", 3000, KIND_WIDE, 0), random_column("u", "s", 3000, KIND_WIDE, 1) };
    static const struct { const char *name, *format; size_t ncols; const char *why; } OTHERS[] = {
        { "s", "u", 2, NULL }, { "S", "u", 2, "column 1 is 'S', and in " }, { "s", "z", 2, "column 's' is binary, and in " }, { "s", "u", 1, "it has 1 columns, and " },
        { "s", "d:9,2,32", 2, "column 's' is decimal32(9, 2), and in " }, { "s", "tDm", 2, "column 's' is duration[ms], and in " },
    };
    CHECK(brw_same_column(0, "p", "d:15,2,128", "p", "d:15,2", "x") == 0 && brw_same_column(0, "p", "d:9,2", "p", "d:9,2,128", "x") == 0, "%s", brw_last_error());
    CHECK(brw_same_column(0, "p", "d:15,2,64", "p", "d:15,2", "x") && brw_same_column(0, "p", "d:38,128", "p", "d:38", "x"), "other decimals");
    for (size_t i = 0; i < sizeof OTHERS / sizeof *OTHERS; i++) {
        column b[2] = { random_column("l", "n", 2000, KIND_WIDE, 0), random_column(OTHERS[i].format, OTHERS[i].name, 2000, KIND_SMALL, 1) };
        write_file(b, OTHERS[i].ncols, 2000, &o, false);
        rename(PATH, other);
        write_file(a, 2, 3000, &o, false);
        brw_file *f = brw_open_many(paths, 3, 0);
        CHECK(!f == !!OTHERS[i].why, "%s", brw_last_error());
        if (!f) CHECK(error_has(OTHERS[i].why) && error_has(".b: "), "%s", brw_last_error());
        if (f) {
            CHECK(brw_num_rows(f) == 8000 && brw_num_rgs(f) == 8 && brw_num_cols(f) == 2 && brw_rg_rows(f, 4) == 976 && brw_rg_size(f) == 1024, "%zu rows", (size_t)brw_num_rows(f));
            CHECK(brw_verify(f) == 0 && brw_chunk_bytes(f, 3, 0) > 0 && brw_chunk_bytes(f, 8, 0) == 0 && error_has("row group 8, column 0: the table has 8 and 2"), "%s", brw_last_error());
            for (uint32_t rg = 0; rg < 8; rg++) check_chunk(f, rg, 0, rg < 3 || rg > 4 ? &a[0] : &b[0], (rg < 3 ? rg : rg < 5 ? rg - 3 : rg - 5) * 1024, brw_rg_rows(f, rg));
            FILE *file = fopen(other, "r+b");          /* in the second file, which is mapped */
            NEED(file && fseek(file, 100, SEEK_SET) == 0 && fputc(77, file) == 77 && fclose(file) == 0, "cannot change %s", other);
            CHECK(brw_verify(f) == -1 && error_has(".b: column 0 'n', row group 0"), "%s", brw_last_error());
            brw_drop_cache(f);
            CHECK(!brw_file_chunk(f, 3, 0) && error_has(".b: column 0 'n', row group 0") && brw_file_chunk(f, 0, 0) && brw_file_chunk(f, 5, 0), "%s", brw_last_error());
            brw_close(f);
        }
        column_free(&b[0]);
        column_free(&b[1]);
    }
    unlink(other);
    CHECK(!brw_open_many(paths, 3, 0) && error_has(".b: No such file"), "%s", brw_last_error());
    CHECK(!brw_open_many(paths, 0, 0) && error_has("one file or more"), "%s", brw_last_error());
    /* More files than are opened on one thread. The message names the first one that is not there. */
    const char *many[300];
    for (int i = 0; i < 300; i++) many[i] = i == 123 ? "gone.1" : i > 200 ? "gone.2" : PATH;
    CHECK(!brw_open_many(many, 300, 0) && error_has("gone.1: "), "%s", brw_last_error());
    many[123] = PATH;
    brw_file *f = brw_open_many(many, 200, 0);
    CHECK(f && brw_num_rows(f) == 600000, "%s", brw_last_error());
    brw_close(f);
    column_free(&a[0]);
    column_free(&a[1]);
}

/* A file has the lowest version that can read it, at both ends. */
static void test_versions(void)
{
    enum { N = 3000 };
    column c[2] = { random_column("l", "n", N, KIND_WIDE, 0), random_column("u", "s", N, KIND_CONST, 0) };
    for (size_t i = 0; i < N; i++) c[1].str[i] = brw_sv_make(c[1].bytes + i * 48, (size_t)snprintf((char *)c[1].bytes + i * 48, 48, "text %03zu with the same long end for each row", below(300)));
    /* Alone, and as the entries of a dictionary, where they are in another node. */
    static const uint32_t DISABLE[] = { NO_DICT_OR_FSST, 1u << BRW_ENC_FSST | 1u << BRW_ENC_FRONT, 1u << BRW_ENC_FSST, 1u << BRW_ENC_ZSTD };
    static const char *const IS[] = { "zstd(", "dict[", "dict[", "dict[" };
    for (int i = 0; i < 4; i++) {
        for (int text = BRW_TEXT_FAST; text <= BRW_TEXT_SMALL; text++) {
            write_file(c, 2, N, &(brw_write_opts){ .rg_rows = 1024, .max_depth = -1, .disable = DISABLE[i], .text = text }, false);
            check_file(c, 2, N, 1024, BRW_OPEN_VERIFY);
            brw_file *f = brw_open(PATH, 0);
            bool zstd = false;
            char is[300];
            for (uint32_t rg = 0; rg < 3; rg++) {
                brw_describe(f, rg, 1, is, sizeof is);
                zstd |= strstr(is, "zstd") != NULL;
            }
            brw_close(f);
            size_t size;
            uint8_t *p = load(&size);
            uint32_t front, back, want = zstd ? 2 : 1;
            memcpy(&front, p + 4, 4);
            memcpy(&back, p + size - 8, 4);
            CHECK(front == want && back == want, "versions %u and %u for %s", front, back, is);
            if (text == BRW_TEXT_SMALL) CHECK(strncmp(is, IS[i], strlen(IS[i])) == 0 && zstd == (i < 3) && !strstr(is, "front") == (i != 2 && i != 3), "%s", is);
            if (text == BRW_TEXT_FAST) CHECK(!zstd, "%s", is);
            if (text == BRW_TEXT_AUTO && i == 1) CHECK(zstd, "%s", is);
            /* Neither a version of the future nor two different ones. */
            for (uint32_t k = 0; k < 3; k++) {
                uint32_t v[2] = { k == 0 ? 4 : k == 1 ? 3 - want : want, k == 0 ? 4 : k == 1 ? want : 0 };
                memcpy(p + 4, &v[0], 4);
                memcpy(p + size - 8, &v[1], 4);
                store(p, size);
                CHECK(!brw_open(PATH, 0) && error_has("version"), "versions %u and %u: %s", v[0], v[1], brw_last_error());
            }
            free(p);
        }
    }
    /* A library that knows no decimals must not take them for a damaged file. */
    static const char *const NEW[] = { "d:15,2", "n", "d:9,2,32" };
    for (int i = 0; i < 6; i++) {
        column two[2] = { random_column("u", "s", N, KIND_CONST, 0), random_column(NEW[i % 3], "new", N, KIND_SMALL, 0) };
        if (i < 3) memcpy(two[0].str, c[1].str, N * sizeof *two[0].str);       /* text for zstd, which alone needs version 2 */
        write_file(two, 2, i < 3 ? N : 0, &(brw_write_opts){ .rg_rows = 1024, .max_depth = -1, .disable = NO_DICT_OR_FSST, .text = BRW_TEXT_SMALL }, false);
        check_file(two, 2, i < 3 ? N : 0, 1024, BRW_OPEN_VERIFY);
        size_t size;
        uint8_t *p = load(&size);
        uint32_t front, back;
        memcpy(&front, p + 4, 4);
        memcpy(&back, p + size - 8, 4);
        CHECK(front == 3 && back == 3, "versions %u and %u for '%s'", front, back, NEW[i % 3]);
        free(p);
        for (int k = 0; k < 2; k++) column_free(&two[k]);
    }
    /* Without a word on `text`, there is no zstd: not where the options leave it out, and not without options.
     * AUTO takes it for these pairs of long pieces, which come back in many strings. */
    enum { PIECES = 300 };
    char piece[PIECES][24];
    for (size_t i = 0; i < PIECES; i++) snprintf(piece[i], sizeof piece[i], "%016llx%07x", (unsigned long long)rnd(), (unsigned)(rnd() & 0xfffffff));
    for (size_t i = 0; i < N; i++) {
        size_t k = below(1500);
        c[1].str[i] = brw_sv_make(c[1].bytes + i * 48, (size_t)snprintf((char *)c[1].bytes + i * 48, 48, "%s/%s", piece[k % PIECES], piece[k * k % (PIECES - 1)]));
    }
    for (int i = 0; i < 2; i++) {
        char is[300];
        write_file(c, 2, N, i ? NULL : &(brw_write_opts){ .rg_rows = 4096, .max_depth = -1 }, false);
        brw_file *f = brw_open(PATH, 0);
        NEED(f, "%s", brw_last_error());
        for (uint32_t rg = 0; rg < brw_num_rgs(f); rg++) {
            brw_describe(f, rg, 1, is, sizeof is);
            CHECK(!strstr(is, "zstd"), "the default gives %s", is);
        }
        brw_close(f);
    }
    /* A node of a newer version in a file that does not say so. */
    write_file(&c[0], 1, 100, &(brw_write_opts){ .rg_rows = 1024, .max_depth = -1 }, false);
    size_t size;
    uint8_t *p = load(&size);
    p[64 + 16] = 77;           /* behind the head of the file and that of the chunk */
    store(p, size);
    brw_file *f = brw_open(PATH, BRW_OPEN_NO_VERIFY);
    CHECK(f && !brw_file_chunk(f, 0, 0) && error_has("column 0 'n', row group 0") && error_has("unknown encoding 77") && error_has("newer"), "%s", brw_last_error());
    brw_close(f);
    free(p);
    column_free(&c[0]);
    column_free(&c[1]);
}

static void test_refusals(void)
{
    unlink(PATH);
    static const char *const BAD[] = { "e", "w:16", "d", "d:", "d:10", "d:10,", "d:,2", "d:10,2,", "d:10,2,16", "d:10,2,1280", "d:10,2 ", "d:0,0",
                                         "d:39,2", "d:10,2,32", "d:19,2,64", "d:77,2,256", "d:50,39,256", "d:10,-2", "d:-1,2", "d:4294967306,2", "nn", "+l", "+s", "tiM", "tsx:", "ts", "ts:", "tsu", "", "ll", "td", "v", "vx" };
    for (size_t i = 0; i < sizeof BAD / sizeof *BAD; i++) {
        column c = { .name = "odd one", .format = BAD[i] };
        schema s = make_schema(&c, 1);
        CHECK(!open_writer(PATH, &s.root, NULL) && error_has("odd one"), "'%s': %s", BAD[i], brw_last_error());
        schema_free(&s);
    }
    column c = random_column("vu", "text", 3000, KIND_SPECIAL, 0);
    schema s = make_schema(&c, 1);
    CHECK(!open_writer(PATH, &s.kids[0], NULL), "not a struct");
    CHECK(!open_writer(PATH, &s.root, &(brw_write_opts){ .rg_rows = 1000 }), "group size");
    CHECK(!open_writer(PATH, &s.root, &(brw_write_opts){ .max_depth = 99 }), "depth");
    for (int32_t text = -1; text <= 3; text += 4)
        CHECK(!open_writer(PATH, &s.root, &(brw_write_opts){ .text = text }) && error_has("profile"), "profile %d", text);
    schema two = make_schema((column[]){ { .name = "number", .format = "l" }, c }, 2);
    for (int i = 0; i < 4; i++) {
        int32_t each[2] = { BRW_TEXT_SMALL, BRW_TEXT_SMALL };
        each[i % 2] = i / 2 ? -1 : 3;
        CHECK(!open_writer(PATH, &two.root, &(brw_write_opts){ .col_text = each }) && error_has(i % 2 ? "column 'text': unknown profile" : "column 'number': unknown profile"),
              "column %d: %s", i % 2, brw_last_error());
    }
    schema_free(&two);
    CHECK(unfinished() == 0, "a file from a refused option");
    CHECK(!open_writer("/nonexistent directory/x", &s.root, NULL) && error_has("nonexistent"), "%s", brw_last_error());
    struct ArrowSchema dict = { .format = "u" };
    s.kids[0].dictionary = &dict;
    CHECK(!open_writer(PATH, &s.root, NULL) && error_has("text"), "dictionary");
    s.kids[0].dictionary = NULL;

    /* Decimals that need more than 64 bits, right at the limit. In the slot of a null they do no harm. */
    static const char *const WIDE[] = { "d:38,2", "d:76,0,256" };
    for (int i = 0; i < 16; i++) {
        enum { ROWS = 1500 };
        size_t w = i % 2 ? 32 : 16, row = i / 8 ? 1477 : 3;
        column d = { .name = "money", .format = WIDE[i % 2], .n = ROWS };
        schema one = make_schema(&d, 1);
        brw_i128 v = (i / 2 % 2 ? INT64_MAX : INT64_MIN) + (brw_i128)(i / 4 % 2 ? 0 : i / 2 % 2 ? 1 : -1);
        uint8_t *data = mem(ROWS * w), bits[ROWS / 8 + 1];
        memcpy(data + row * w, &v, 16);
        if (w == 32) memset(data + row * w + 16, v < 0 ? 0xff : 0, 16);
        memset(bits, 0xff, sizeof bits);
        for (int null = 0; null < 2; null++) {
            if (null) bits[row / 8] &= (uint8_t)~(1u << (row % 8));
            struct ArrowArray kid = { .length = ROWS, .null_count = null, .n_buffers = 2, .buffers = (const void *[]){ null ? bits : NULL, data } };
            struct ArrowArray batch = { .length = ROWS, .n_buffers = 1, .buffers = (const void *[]){ NULL }, .n_children = 1, .children = (struct ArrowArray *[]){ &kid } };
            brw_writer *t = open_writer(PATH, &one.root, NULL);
            NEED(t, "%s", brw_last_error());
            bool fits = brw_writer_write(t, &batch) == 0;
            CHECK(fits == (null || i / 4 % 2), "%d, null %d: %s", i, null, brw_last_error());
            char where[40];
            snprintf(where, sizeof where, "'money': the decimal in row %zu ", row);
            if (!fits) CHECK(error_has(where) && error_has("18 digits"), "%s", brw_last_error());
            brw_writer_abort(t);
        }
        free(data);
        schema_free(&one);
    }

    /* Batches that do not fit. Each spoils its file, and the old one stays. */
    column keep = random_column("l", "keep", 10, KIND_SMALL, 0);
    write_file(&keep, 1, 10, NULL, false);
    for (int i = 0; i < 8; i++) {
        brw_writer *w = open_writer(PATH, &s.root, &(brw_write_opts){ .rg_rows = 1024, .max_depth = -1 });
        NEED(w && unfinished() == 1, "%s", brw_last_error());
        struct ArrowArray batch = make_batch(&c, 1, 0, i == 1 ? 1025 : 100, 0);
        const char *why = "";
        uint8_t hole[13];
        memset(hole, 0xff, sizeof hole);
        hole[12] = 0;
        const void *bytes = NULL;
        switch (i) {
        case 0: batch.length = 0; why = "0 rows"; break;
        case 1: why = "1025 rows"; break;
        case 2: batch.n_children = 0; why = "0 columns"; break;
        case 3: batch.buffers[0] = hole; batch.null_count = -1; why = "row 96"; break;
        case 4: batch.children[0]->length = 99; why = "text"; break;
        case 5: NEED(brw_writer_write(w, &batch) == 0, "%s", brw_last_error()); why = "last row group"; break;
        case 6: batch.children[0]->n_buffers = 2; why = "text"; break;
        default: bytes = batch.children[0]->buffers[1]; batch.children[0]->buffers[1] = NULL; why = "text"; break;
        }
        CHECK(brw_writer_write(w, &batch) == -1 && error_has(why), "case %d: %s", i, brw_last_error());
        CHECK(brw_writer_write(w, &batch) == -1 && error_has("earlier"), "case %d: %s", i, brw_last_error());
        CHECK(brw_writer_close(w) == -1 && error_has(why), "case %d: %s", i, brw_last_error());
        CHECK(unfinished() == 0, "the temporary file stays");
        batch.n_children = 1;
        if (i == 3) batch.buffers[0] = NULL;
        if (i == 6) batch.children[0]->n_buffers = 5;
        if (i == 7) batch.children[0]->buffers[1] = bytes;
        array_free(&batch);
        check_file(&keep, 1, 10, BRW_DEFAULT_RG, BRW_OPEN_VERIFY);
    }
    /* Given up after a good row group: nothing is left of it either. */
    brw_writer *half = open_writer(PATH, &s.root, NULL);
    struct ArrowArray good = make_batch(&c, 1, 0, 100, 0);
    NEED(half && brw_writer_write(half, &good) == 0, "%s", brw_last_error());
    brw_writer_abort(half);
    CHECK(unfinished() == 0, "the temporary file stays");
    array_free(&good);
    check_file(&keep, 1, 10, BRW_DEFAULT_RG, BRW_OPEN_VERIFY);
    schema_free(&s);
    column_free(&c);
    column_free(&keep);

    /* An error inside a worker thread reaches this one, and names the column. */
    column many[40];
    for (int i = 0; i < 40; i++) many[i] = random_column("vz", i == 33 ? "broken" : "fine", 1000, KIND_CONST, 0);
    s = make_schema(many, 40);
    brw_writer *w = open_writer(PATH, &s.root, &(brw_write_opts){ .max_depth = -1, .nthreads = 8 });
    struct ArrowArray batch = make_batch(many, 40, 0, 1000, 0);
    int32_t far = 1 << 30;
    memcpy((uint8_t *)batch.children[33]->buffers[1] + (size_t)(batch.children[33]->offset + 500) * 16 + 12, &far, 4);
    CHECK(brw_writer_write(w, &batch) == -1 && error_has("broken"), "%s", brw_last_error());
    CHECK(brw_writer_close(w) == -1, "closed");
    array_free(&batch);
    schema_free(&s);
    for (int i = 0; i < 40; i++) column_free(&many[i]);
}

/* ---- predicates ---- */

/* A predicate on one column with its constants, and whether a row satisfies it by definition. */
typedef struct {
    brw_pred p;
    int64_t i64[6];
    double f64[6];
    brw_bytes str[6];
    uint8_t bytes[6][64];
    bool not;                   /* the opposite is asked */
} question;

static bool cmp_ok(int op, int order) /* order: <0, 0, >0 */
{
    return op == BRW_OP_GT ? order > 0 : op == BRW_OP_GE ? order >= 0 : op == BRW_OP_LT ? order < 0
         : op == BRW_OP_LE ? order <= 0 : op == BRW_OP_EQ ? order == 0 : order != 0;
}

static int order_bytes(const brw_sv *x, const brw_bytes *y)
{
    int c = memcmp(brw_sv_data(x), y->p, brw_min(x->len, y->len));
    return c ? c : (x->len > y->len) - (x->len < y->len);
}

/* The value of row i against constant k. */
static bool compare(const column *c, size_t i, const question *q, int op, int k)
{
    if (is_str(c)) return cmp_ok(op, order_bytes(&c->str[i], &q->str[k]));
    if (is_float(c)) {
        double x = as_double(c, i), y = q->f64[k];
        if (isnan(x) || isnan(y)) return op == BRW_OP_NE;
        return cmp_ok(op, (x > y) - (x < y));
    }
    if (c->type.xform == BRW_XF_U64) {
        uint64_t x = c->num[i], y = (uint64_t)q->i64[k];
        return cmp_ok(op, (x > y) - (x < y));
    }
    int64_t x = (int64_t)c->num[i], y = q->i64[k];
    return cmp_ok(op, (x > y) - (x < y));
}

static bool holds(const column *c, size_t i, const question *q)
{
    int op = q->p.op;
    if (op == BRW_OP_BETWEEN) return compare(c, i, q, BRW_OP_GE, 0) && compare(c, i, q, BRW_OP_LE, 1);
    if (op == BRW_OP_IN) {
        for (int k = 0; k < q->p.nvals; k++) if (compare(c, i, q, BRW_OP_EQ, k)) return true;
        return false;
    }
    if (op < BRW_OP_PREFIX) return compare(c, i, q, op, 0);
    const brw_sv *x = &c->str[i];
    const brw_bytes *s = &q->str[0];
    if (op == BRW_OP_PREFIX) return x->len >= s->len && memcmp(brw_sv_data(x), s->p, s->len) == 0;
    bool found = false;
    for (size_t at = 0; at + s->len <= x->len && !found; at++) found = memcmp(brw_sv_data(x) + at, s->p, s->len) == 0;
    return found == (op == BRW_OP_CONTAINS);
}

static bool satisfies(const column *c, size_t i, const question *q)
{
    if (q->p.op == BRW_OP_IS_NULL) return is_valid(c, i) == q->not;
    if (q->p.op == BRW_OP_NOT_NULL) return is_valid(c, i) != q->not;
    return is_valid(c, i) && holds(c, i, q) != q->not;
}

/* Constants near the values of the column, so that bounds are often met exactly. */
static void random_question(const column *c, int32_t col, question *q)
{
    static const double ODD[] = { NAN, INFINITY, -INFINITY, 0.0, -0.0, 0.1, 1e300 };
    int op = (int)below(is_str(c) ? 13 : 10);
    if (!is_str(c) && op >= BRW_OP_PREFIX) op += 3;      /* IS_NULL, NOT_NULL */
    int n = op == BRW_OP_IN ? (int)below(7) : op == BRW_OP_BETWEEN ? 2 : op >= BRW_OP_IS_NULL ? 0 : 1;
    if (op > BRW_OP_NOT_NULL) { op = BRW_OP_EQ; n = 1; }
    memset(q, 0, sizeof *q);
    q->p = (brw_pred){ .col = col, .op = op, .nvals = n };
    q->not = below(2);
    for (int k = 0; k < n; k++) {
        size_t i = below(c->n);
        if (is_str(c)) {
            size_t len = c->str[i].len;
            memcpy(q->bytes[k], brw_sv_data(&c->str[i]), len);
            switch (below(5)) {
            case 0: len = below(len + 1); break;                              /* a prefix */
            case 1: q->bytes[k][len++] = below(2) ? 0 : 'x'; break;
            case 2: if (len) q->bytes[k][below(len)] ^= 1; break;
            case 3: if (len) { size_t cut = below(len); len -= cut; memmove(q->bytes[k], q->bytes[k] + cut, len); } break;
            default: break;
            }
            q->str[k] = (brw_bytes){ q->bytes[k], len };
        } else if (is_float(c)) {
            q->f64[k] = below(4) ? as_double(c, i) : ODD[below(7)];
            if (below(4) == 0) q->f64[k] = nextafter(q->f64[k], below(2) ? 1e308 : -1e308);
        } else {
            q->i64[k] = (int64_t)(c->num[i] + (below(2) ? 0 : below(3) - 1));
            if (below(8) == 0) q->i64[k] = below(2) ? INT64_MAX : INT64_MIN;
            if (op == BRW_OP_IN && k > 0 && below(2)) q->i64[k] = (int64_t)((uint64_t)q->i64[k - 1] + 1);
        }
    }
    if (is_str(c)) q->p.str = q->str;
    else if (is_float(c)) q->p.f64 = q->f64;
    else q->p.i64 = q->i64;
}

/* The mask of blocks [b0, b0 + nb) against the definition, with and without a selection. */
static void check_mask(const column *c, size_t from, size_t n, const brw_chunk *ch, const brw_fpred *fp, const question *q)
{
    size_t blocks = brw_blocks(n), b0 = below(blocks), nb = 1 + below(blocks - b0);
    if (below(2)) { b0 = 0; nb = blocks; }
    size_t rows = brw_min(n - b0 * 1024, nb * 1024), nw = brw_words(rows);
    uint64_t *words = mem(nw * 8), *sel = mem(nb * 128);
    bool with_sel = below(2);
    for (size_t b = 0; with_sel && b < nb; b++)
        for (size_t w = b * 16; w < brw_min(nw, b * 16 + 16) && below(3); w++) sel[w] = below(2) ? rnd() & rnd() : ~UINT64_C(0);
    if (rows % 64) sel[nw - 1] &= ~UINT64_C(0) >> (64 - rows % 64);       /* a mask has zeros above the last row */
    for (size_t w = 0; w < nw; w++) words[w] = rnd();
    brw_chunk_mask(ch, fp, b0, nb, with_sel ? sel : NULL, words);
    char tree[120] = "null";
    if (ch->root) brw_node_describe(ch->root, tree, sizeof tree);
    for (size_t i = 0; i < nw * 64; i++) {
        bool got = words[i / 64] >> (i % 64) & 1;
        if (i >= rows) { CHECK(!got, "'%s' %s: op %d: bit %zu, above the last row", c->format, tree, q->p.op, i); continue; }
        if (with_sel && !(sel[i / 64] >> (i % 64) & 1)) continue;
        CHECK(got == satisfies(c, from + b0 * 1024 + i, q), "'%s' %s: op %d, not %d, row %zu of %zu", c->format, tree, q->p.op, q->not, b0 * 1024 + i, n);
    }
    free(words);
    free(sel);
}

static size_t zone_answers[3];

static void check_question(brw_file *f, uint32_t rg, const column *c, size_t from, size_t n, const question *q)
{
    brw_arena arena = { 0 };
    brw_filter flt;
    const brw_pred steps[2] = { q->p, { .op = BRW_OP_NOT, .nvals = 1 } };
    NEED(brw_filter_compile(&flt, f, steps, 1 + q->not, &arena) == 0 && flt.ntests == 1, "%s", brw_last_error());
    const brw_fpred fp = flt.test[0];
    size_t hits = 0;
    for (size_t i = 0; i < n; i++) hits += satisfies(c, from + i, q);
    int z = brw_zone_test(f, rg, &fp);
    zone_answers[z]++;
    CHECK(z == 1 || (z == 0 ? hits == 0 : hits == n), "%s '%s': op %d, not %d: zone says %d, %zu of %zu rows", c->name, c->format, q->p.op, q->not, z, hits, n);
    const brw_chunk *ch = brw_file_chunk(f, rg, (uint32_t)q->p.col);
    NEED(ch, "%s", brw_last_error());
    check_mask(c, from, n, ch, &fp, q);
    brw_arena_free(&arena);
}

static void test_predicates(void)
{
    enum { NCOLS = 60 };
    column cols[NCOLS];
    question *q = mem(sizeof *q);
    for (int round = 0; round < 60; round++) {
        size_t n = round < 40 ? 1 + below(12) : 1 + below(6000);
        for (int c = 0; c < NCOLS; c++)
            cols[c] = random_column(FORMATS[below(NFORMATS)], "x", n, (int)below(KIND_COUNT), below(2) ? 0 : (int)below(6));
        write_file(cols, NCOLS, n, &(brw_write_opts){ .rg_rows = 4096, .max_depth = -1, .text = (int32_t)(round % 3) }, false);
        brw_file *f = brw_open(PATH, 0);
        NEED(f, "%s", brw_last_error());
        for (int c = 0; c < NCOLS; c++)
            for (int k = 0; k < (round < 40 ? 60 : 8); k++)
                for (uint32_t rg = 0; rg < brw_num_rgs(f); rg++) {
                    if (rg == 0) random_question(&cols[c], c, q);
                    check_question(f, rg, &cols[c], rg * 4096ull, brw_rg_rows(f, rg), q);
                }
        brw_close(f);
        for (int c = 0; c < NCOLS; c++) column_free(&cols[c]);
    }
    free(q);
    CHECK(zone_answers[0] > 1000 && zone_answers[2] > 1000, "zone maps decide too little");
}

/* What a predicate compiles to, and what is refused. */
static void test_compile(void)
{
    column cols[5] = { random_column("l", "i", 10, KIND_SMALL, 0), random_column("L", "u", 10, KIND_SMALL, 0),
                       random_column("g", "d", 10, KIND_SMALL, 0), random_column("f", "f", 10, KIND_SMALL, 0),
                       random_column("u", "s", 10, KIND_SMALL, 0) };
    write_file(cols, 5, 10, NULL, false);
    brw_file *f = brw_open(PATH, 0);
    brw_arena a = { 0 };
    brw_fpred fp;
    int64_t i[4] = { INT64_MAX, 5, 5, 7 };
    double d[2] = { NAN, 1 };
    brw_bytes s[2] = { { (const uint8_t *)"b", 1 }, { (const uint8_t *)"a", 1 } }, broken = { NULL, 3 };
#define GOOD(...) (brw_pred_compile(f, &(brw_pred){ __VA_ARGS__ }, &fp, &a) == 0)
#define KIND(k, inv) (fp.p.kind == (k) && fp.p.invert == (inv))
    CHECK(GOOD(.col = 0, .op = BRW_OP_GT, .nvals = 1, .i64 = i) && KIND(BRW_P_ALL, 1), "x > INT64_MAX");
    CHECK(GOOD(.col = 0, .op = BRW_OP_LE, .nvals = 1, .i64 = i) && KIND(BRW_P_ALL, 0), "x <= INT64_MAX");
    CHECK(GOOD(.col = 0, .op = BRW_OP_NE, .nvals = 1, .i64 = i + 1) && KIND(BRW_P_RANGE, 1) && fp.p.lo == 5 && fp.p.hi == 5, "x != 5");
    CHECK(GOOD(.col = 0, .op = BRW_OP_BETWEEN, .nvals = 2, .i64 = i) && KIND(BRW_P_ALL, 1), "an empty range");
    CHECK(GOOD(.col = 0, .op = BRW_OP_IN, .nvals = 4, .i64 = i) && KIND(BRW_P_SET, 0) && fp.p.nset == 3 && fp.p.set[0] == 5, "a set");
    CHECK(GOOD(.col = 0, .op = BRW_OP_IN, .nvals = 0) && KIND(BRW_P_ALL, 1), "an empty set");
    CHECK(GOOD(.col = 1, .op = BRW_OP_LT, .nvals = 1, .i64 = i + 1) && KIND(BRW_P_RANGE, 0) && fp.p.lo == INT64_MIN
          && fp.p.hi == INT64_MIN + 4, "a biased range");
    CHECK(GOOD(.col = 2, .op = BRW_OP_GE, .nvals = 1, .f64 = d) && KIND(BRW_P_ALL, 1), "x >= NaN");
    CHECK(GOOD(.col = 3, .op = BRW_OP_NE, .nvals = 1, .f64 = d) && KIND(BRW_P_ALL, 0), "x != NaN");
    CHECK(GOOD(.col = 4, .op = BRW_OP_BETWEEN, .nvals = 2, .str = s) && KIND(BRW_P_ALL, 1), "an empty range of strings");
    CHECK(GOOD(.col = 4, .op = BRW_OP_NOT_CONTAINS, .nvals = 1, .str = s) && KIND(BRW_P_STR, 1) && fp.p.op1 == BRW_OP_CONTAINS, "not like");
#define REFUSED(why, ...) CHECK(!GOOD(__VA_ARGS__) && error_has(why), "%s", brw_last_error())
    REFUSED("column 5", .col = 5, .op = BRW_OP_EQ, .nvals = 1, .i64 = i);
    REFUSED("column -1", .col = -1, .op = BRW_OP_EQ, .nvals = 1, .i64 = i);
    REFUSED("'i'", .col = 0, .op = BRW_OP_PREFIX, .nvals = 1, .str = s);
    REFUSED("'d'", .col = 2, .op = BRW_OP_CONTAINS, .nvals = 1, .str = s);
    REFUSED("integer", .col = 0, .op = BRW_OP_EQ, .nvals = 1, .f64 = d);
    REFUSED("float", .col = 3, .op = BRW_OP_EQ, .nvals = 1, .i64 = i);
    REFUSED("string", .col = 4, .op = BRW_OP_IN, .nvals = 2, .i64 = i);
    REFUSED("'i'", .col = 0, .op = BRW_OP_EQ, .nvals = 0, .i64 = i);
    REFUSED("'i'", .col = 0, .op = BRW_OP_BETWEEN, .nvals = 1, .i64 = i);
    REFUSED("'i'", .col = 0, .op = BRW_OP_IN, .nvals = -1, .i64 = i);
    REFUSED("unknown", .col = 0, .op = 17, .nvals = 1, .i64 = i);
    REFUSED("without the steps", .col = 0, .op = BRW_OP_TRUE, .nvals = 1, .i64 = i);
    const brw_expr less[] = { { .op = BRW_X_COL }, { .op = BRW_X_COL, .col = 2 }, { .op = BRW_X_CMP, .col = BRW_OP_LT } };
    CHECK(GOOD(.op = BRW_OP_TRUE, .expr = less, .nexpr = 3) && fp.calc, "a comparison of two columns");
    REFUSED("does not end with a comparison", .op = BRW_OP_TRUE, .expr = less, .nexpr = 2);
    REFUSED("bytes", .col = 4, .op = BRW_OP_EQ, .nvals = 1, .str = &broken);
    brw_arena_free(&a);
    brw_close(f);
    for (int c = 0; c < 5; c++) column_free(&cols[c]);
}

/* ---- corrupt files ---- */

/* Use everything in a file that may be corrupt. Returns 0 when nothing reported an error. */
static int use_everything(int flags)
{
    brw_file *f = brw_open(PATH, flags);
    if (!f) { CHECK(brw_last_error()[0], "an error without a message"); return -1; }
    int bad = 0;
    brw_arena a = { 0 };
    uint32_t ncols = brw_num_cols(f), nrgs = brw_num_rgs(f);
    for (uint32_t c = 0; c < ncols; c++) {
        CHECK(strlen(brw_col_name(f, c)) < 1000 && strlen(brw_col_format(f, c)) < 1000, "text");
        int64_t zero[2] = { 0, 3 };
        double fzero[2] = { 0, 3 };
        brw_bytes text[2] = { { (const uint8_t *)"a", 1 }, { (const uint8_t *)"b", 1 } };
        for (uint32_t rg = 0; rg < nrgs; rg++) {
            const brw_chunk *ch = brw_file_chunk(f, rg, c);
            if (!ch) { bad = -1; continue; }
            char tree[100];
            brw_describe(f, rg, c, tree, sizeof tree);
            uint64_t *words = mem(brw_words(ch->n) * 8);
            for (int op = 0; op <= BRW_OP_NOT_NULL; op++) {
                brw_fpred fp;
                brw_pred p = { .col = (int32_t)c, .op = op, .nvals = op == BRW_OP_BETWEEN || op == BRW_OP_IN ? 2 : 1,
                               .i64 = zero, .f64 = fzero, .str = text };
                if (brw_pred_compile(f, &p, &fp, &a)) continue;
                brw_zone_test(f, rg, &fp);
                brw_chunk_mask(ch, &fp, 0, brw_blocks(ch->n), NULL, words);
            }
            free(words);
            if (!ch->root) continue;
            uint32_t idx[3] = { 0, ch->n / 2, ch->n - 1 };
            if (ch->root->cls == BRW_CLS_STR) {
                brw_sv *out = mem(ch->n * sizeof *out), few[3];
                brw_heap heap = { 0 };
                brw_str_decode(ch->root, 0, brw_blocks(ch->n), out, &heap);
                uint64_t sum = 0;
                for (uint32_t i = 0; i < ch->n; i++) sum += brw_sv_hash(&out[i]);     /* reads every byte */
                brw_str_gather(ch->root, idx, 3, few, &heap);
                CHECK(sum != 1, "used");
                brw_heap_free(&heap);
                free(out);
            } else {
                uint64_t *out = mem(ch->n * 8ull), few[3];
                brw_num_decode(ch->root, 0, brw_blocks(ch->n), out);
                brw_num_gather(ch->root, idx, 3, few);
                free(out);
            }
            if (brw_chunk_check(f, rg, c, ch)) bad = -1;
        }
    }
    brw_arena_free(&a);
    brw_close(f);
    return bad;
}

#define CORRUPT_COLS 10

/* A file of all classes; returns its bytes. */
static uint8_t *sample_file(size_t *size, size_t n)
{
    static const char *const F[CORRUPT_COLS] = { "l", "g", "u", "f", "L", "b", "z", "tdD", "g", "u" };
    static const char *const N[CORRUPT_COLS] = { "a", "bb", "ccc", "d", "e", "f", "g", "h", "i", "j" };
    column cols[CORRUPT_COLS];
    for (int c = 0; c < CORRUPT_COLS; c++) cols[c] = random_column(F[c], N[c], n, (int)below(KIND_COUNT), (int)below(6));
    uint32_t disable = below(2) ? NO_DICT_OR_FSST : 0;
    write_file(cols, CORRUPT_COLS, n, &(brw_write_opts){ .rg_rows = 2048, .max_depth = -1, .nthreads = 1, .disable = disable, .text = BRW_TEXT_SMALL }, false);
    for (int c = 0; c < CORRUPT_COLS; c++) column_free(&cols[c]);
    return load(size);
}

/* Overwrite 1 to 8 bytes at `at` with a value that is likely to do harm. */
static void damage(uint8_t *p, size_t size, size_t at)
{
    static const uint64_t EVIL[] = { 0, 1, 255, 65535, UINT32_MAX, INT64_MAX, UINT64_MAX, UINT64_C(1) << 63 };
    size_t len = brw_min((size_t)1 << below(4), size - at);
    uint64_t v = below(3) ? EVIL[below(8)] : rnd();
    if (below(2)) p[at] ^= (uint8_t)(1u << below(8));
    else memcpy(p + at, &v, len);
}

static int rounds = 12;        /* of random damage; the second argument of the program */

static void test_corrupt(void)
{
    for (int round = 0; round < rounds; round++) {
        size_t size;
        uint8_t *good = sample_file(&size, round < 2 ? 30 : 1 + below(round % 4 ? 400 : 4000)), *bad = mem(size + 8);
        uint64_t tail[4];
        memcpy(tail, good + size - 32, 32);
        size_t foot = tail[0], chunks = foot + 40 + 16 * CORRUPT_COLS;
        CHECK(use_everything(0) == 0, "%s", brw_last_error());

        if (round < 2) {
            for (size_t len = 0; len < size; len++) {
                store(good, len);
                CHECK(use_everything(0) == -1, "a file cut to %zu of %zu bytes", len, size);
            }
            memcpy(bad, good, size);
            store(bad, size + 8);
            CHECK(use_everything(0) == -1, "a file with bytes behind its end");
            /* A wrong bit in any byte. Only zeros between the parts of the file may change unnoticed, and brw_verify
             * notices that as well. Without the checks for chunks, the rest of the file is still checked. */
            uint8_t *covered = mem(size);
            memset(covered, 1, 8);
            memset(covered + foot, 1, size - foot);
            for (size_t c = 0; c < CORRUPT_COLS; c++) {
                uint64_t at, len;
                memcpy(&at, good + chunks + 64 * c, 8);
                memcpy(&len, good + chunks + 64 * c + 8, 8);
                memset(covered + at, 2, len);
            }
            for (size_t at = 0; at < size; at++) {
                memcpy(bad, good, size);
                bad[at] ^= (uint8_t)(1u << below(8));
                store(bad, size);
                CHECK(use_everything(0) == (covered[at] ? -1 : 0), "a wrong bit in byte %zu", at);
                if (covered[at] == 1) CHECK(use_everything(BRW_OPEN_NO_VERIFY) == -1, "a wrong bit in byte %zu", at);
                brw_file *f = brw_open(PATH, BRW_OPEN_NO_VERIFY);
                CHECK((f != NULL) == (covered[at] != 1) && (!f || brw_verify(f) == -1), "a wrong bit in byte %zu", at);
                brw_close(f);
            }
            free(covered);
        }
        for (size_t rec = chunks; rec < chunks + (size - 32 - chunks) / 64 * 64; rec += 64) {
            uint64_t at, len;
            memcpy(&at, good + rec, 8);
            memcpy(&len, good + rec + 8, 8);
            if (at < 64 || at >= foot) break;            /* the names */
            for (int k = 0; k < 6; k++) {
                memcpy(bad, good, size);
                bad[at + below(len)] ^= (uint8_t)(1u << below(8));
                store(bad, size);
                CHECK(use_everything(0) == -1, "a wrong bit in the chunk at %zu", (size_t)at);
                brw_file *f = brw_open(PATH, 0);
                CHECK(f && brw_verify(f) == -1 && error_has("checksum") && error_has(PATH), "%s", brw_last_error());
                brw_close(f);
            }
            for (int k = 0; k < 40; k++) {               /* nobody checks: it must not crash */
                memcpy(bad, good, size);
                for (size_t m = 1 + below(3); m > 0; m--) damage(bad, foot, at + below(below(2) ? len : brw_min(len, 64)));
                store(bad, size);
                use_everything(BRW_OPEN_NO_VERIFY);
            }
        }
        for (int k = 0; k < 400; k++) {                  /* a wrong footer with the right checksum */
            memcpy(bad, good, size);
            for (size_t m = 1 + below(3); m > 0; m--) damage(bad, size - 32, foot + below(size - 32 - foot));
            uint64_t sum = brw_xxh64(bad + foot, size - 32 - foot, 0);
            memcpy(bad + size - 16, &sum, 8);
            store(bad, size);
            use_everything(k % 2 ? 0 : BRW_OPEN_NO_VERIFY);
        }
        free(good);
        free(bad);
    }
}

static void test_checksum(void)
{
    static const char TEXT[] = "Nobody inspects the spammish repetition";
    CHECK(brw_xxh64("", 0, 0) == UINT64_C(0xEF46DB3751D8E999), "empty");
    CHECK(brw_xxh64("abc", 3, 0) == UINT64_C(0x44BC2CF5AD770999), "short");
    CHECK(brw_xxh64(TEXT, sizeof TEXT - 1, 0) == UINT64_C(0xFBCEA83C8A378BF1), "long");
}

/* ---- threads ---- */

typedef struct {
    brw_file *f;
    const column *cols;
    size_t ncols;
    _Atomic(const brw_chunk *) *seen;
    atomic_int wrong;
} race;

static void race_task(void *ctx, size_t task, int worker)
{
    race *r = ctx;
    size_t n = (size_t)brw_num_rgs(r->f) * r->ncols, k = brw_mix(task) % n;
    uint32_t rg = (uint32_t)(k / r->ncols), col = (uint32_t)(k % r->ncols);
    const brw_chunk *c = brw_file_chunk(r->f, rg, col), *none = NULL;
    if (!c || strcmp(brw_col_name(r->f, col), r->cols[col].name) != 0) { atomic_fetch_add(&r->wrong, 1); return; }
    if (!atomic_compare_exchange_strong(&r->seen[k], &none, c) && none != c) atomic_fetch_add(&r->wrong, 1);
    if (!c->root || task % 8) return;
    size_t from = (size_t)rg * 1024;
    if (is_str(&r->cols[col])) {
        brw_sv out[1024];
        brw_heap heap = { 0 };
        brw_str_decode(c->root, 0, 1, out, &heap);
        for (size_t i = 0; i < c->n; i++)
            if (is_valid(&r->cols[col], from + i) && !brw_sv_eq(&out[i], &r->cols[col].str[from + i])) atomic_fetch_add(&r->wrong, 1);
        brw_heap_free(&heap);
    } else {
        uint64_t out[1024];
        brw_num_decode(c->root, 0, 1, out);
        for (size_t i = 0; i < c->n; i++)
            if (is_valid(&r->cols[col], from + i) && out[i] != canonical(&r->cols[col], from + i)) atomic_fetch_add(&r->wrong, 1);
    }
}

static void test_threads(void)
{
    enum { NCOLS = 12, N = 9000 };
    static const char *const NAME[NCOLS] = { "c0", "c1", "c2", "c3", "c4", "c5", "c6", "c7", "c8", "c9", "c10", "c11" };
    column cols[NCOLS];
    for (int c = 0; c < NCOLS; c++) cols[c] = random_column(FORMATS[(size_t)c * 7 % NFORMATS], NAME[c], N, c % KIND_COUNT, c % 6);
    write_file(cols, NCOLS, N, &(brw_write_opts){ .rg_rows = 1024, .max_depth = -1, .text = BRW_TEXT_AUTO }, true);
    for (int round = 0; round < 20; round++) {
        race r = { .cols = cols, .ncols = NCOLS };
        r.f = brw_open(PATH, round % 2 ? 0 : BRW_OPEN_NO_VERIFY);
        NEED(r.f, "%s", brw_last_error());
        for (int again = 0; again < 2; again++) {
            r.seen = mem((size_t)brw_num_rgs(r.f) * NCOLS * sizeof *r.seen);
            brw_parallel(8, 3000, race_task, &r);
            CHECK(atomic_load(&r.wrong) == 0, "%d wrong", atomic_load(&r.wrong));
            free(r.seen);
            brw_drop_cache(r.f);
        }
        brw_close(r.f);
    }
    for (int c = 0; c < NCOLS; c++) column_free(&cols[c]);
}

int main(int argc, char **argv)
{
    snprintf(PATH, sizeof PATH, "%s.%d.brw", argv[0], (int)getpid());
    if (argc > 2) rounds = atoi(argv[2]);
    static const struct { const char *name; void (*run)(void); } TESTS[] = {
        { "checksum", test_checksum }, { "types", test_types },           { "col text", test_col_text },
        { "shapes", test_shapes },     { "refusals", test_refusals },
        { "two writers", test_two_writers }, { "memory", test_memory }, { "versions", test_versions },
        { "append", test_append },     { "append errors", test_append_errors }, { "append race", test_append_race }, { "many errors", test_many_errors },
        { "compile", test_compile },   { "predicates", test_predicates }, { "threads", test_threads }, { "corrupt", test_corrupt },
    };
    for (size_t i = 0; i < sizeof TESTS / sizeof *TESTS; i++) {
        if (argc > 1 && strcmp(argv[1], TESTS[i].name) != 0) continue;     /* the first argument: one test */
        int before = failures;
        TESTS[i].run();
        printf("%-10s %s\n", TESTS[i].name, failures == before ? "ok" : "FAILED");
        fflush(stdout);
    }
    unlink(PATH);
    printf("zone maps: %zu never, %zu unknown, %zu always; %d failures\n", zone_answers[0], zone_answers[1], zone_answers[2], failures);
    return failures != 0;
}
