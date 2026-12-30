/* Arrow arrays and schemas, and who frees them. */
#include "arrow_parts.h"

#include <stdio.h>

/* ---- owners ----
 *
 * Every array and schema handed out holds one reference, because a consumer may move a child out
 * of its parent and release the two in any order. */

typedef struct {
    brw_own o;                 /* first, so that a pointer to it is one to this */
    atomic_int refs;
} shared_own;

brw_own *brw_own_new(void)
{
    shared_own *s = calloc(1, sizeof *s);
    if (!s) { brw_fail("out of memory"); return NULL; }
    atomic_init(&s->refs, 1);
    return &s->o;
}

struct brw_kept {              /* in the arena of the owner */
    brw_kept *next;
    const brw_chunk *c;
};

int brw_own_keep(brw_own *o, const brw_chunk *c)
{
    brw_kept *k = brw_alloc_raw(&o->arena, sizeof *k);
    if (!k) return -1;
    *k = (brw_kept){ o->kept, c };
    o->kept = k;
    brw_chunk_retain(c);
    return 0;
}

static void own_ref(brw_own *o) { atomic_fetch_add_explicit(&((shared_own *)o)->refs, 1, memory_order_relaxed); }

void brw_own_free(brw_own *o)
{
    if (!o || atomic_fetch_sub_explicit(&((shared_own *)o)->refs, 1, memory_order_acq_rel) != 1) return;
    for (const brw_kept *k = o->kept; k; k = k->next) brw_chunk_release(k->c);
    brw_arena_free(&o->arena);
    brw_heap_free(&o->heap);
    for (int i = 0; i < 2; i++) brw_close(o->file[i]);
    free(o);
}

void brw_own_pin(brw_own *o, brw_file *f)
{
    if (o->file[0]) return;
    brw_file_retain(f);
    o->file[0] = f;
}

/* ---- arrays ---- */

static void array_release(struct ArrowArray *a)
{
    brw_own *o = a->private_data;
    for (int64_t i = 0; i < a->n_children; i++) if (a->children[i]->release) a->children[i]->release(a->children[i]);
    if (a->dictionary && a->dictionary->release) a->dictionary->release(a->dictionary);
    a->release = NULL;
    brw_own_free(o);
}

/* For an array that is not in a struct yet: its owner still belongs to who builds it. */
static void array_forget(struct ArrowArray *a) { a->release = NULL; }

/* From now on, `a` holds a reference to its owner, and releasing it gives that back. */
static void array_adopt(struct ArrowArray *a)
{
    own_ref(a->private_data);
    a->release = array_release;
    if (a->dictionary) array_adopt(a->dictionary);
}

int brw_arr(brw_own *o, const uint64_t *valid, size_t nulls, size_t n, const void *const *data, size_t ndata, struct ArrowArray *out)
{
    const void **buffers = brw_alloc(&o->arena, (1 + ndata) * sizeof *buffers);
    if (!buffers) return -1;
    if (nulls) buffers[0] = valid;
    if (ndata) memcpy(buffers + 1, data, ndata * sizeof *buffers);
    *out = (struct ArrowArray){
        .length = (int64_t)n, .null_count = (int64_t)nulls, .n_buffers = (int64_t)(1 + ndata), .buffers = buffers,
        .release = array_forget, .private_data = o,
    };
    return 0;
}

int brw_copy_valid(brw_own *o, const uint64_t *valid, size_t n, const uint64_t **out, size_t *nulls)
{
    *out = NULL;
    *nulls = valid ? n - bm_count(valid, n) : 0;
    if (*nulls == 0) return 0;
    uint64_t *copy = brw_alloc_raw(&o->arena, brw_words(n) * 8);
    if (!copy) return -1;
    memcpy(copy, valid, brw_words(n) * 8);
    *out = copy;
    return 0;
}

int brw_out_struct(brw_own *o, struct ArrowArray *kids, int nkids, size_t n, struct ArrowArray *out)
{
    struct ArrowArray *own = brw_alloc_raw(&o->arena, (size_t)nkids * sizeof *own), **at = brw_alloc_raw(&o->arena, (size_t)nkids * sizeof *at);
    if (!own || !at || brw_arr(o, NULL, 0, n, NULL, 0, out)) return -1;
    for (int i = 0; i < nkids; i++) {
        own[i] = kids[i];
        kids[i].release = NULL;
        array_adopt(&own[i]);
        at[i] = &own[i];
    }
    out->n_children = nkids;
    out->children = at;
    out->release = array_release;
    return 0;
}

/* ---- numbers ---- */

static void pack_bits(const uint64_t *restrict v, size_t n, uint64_t *restrict out)
{
    for (size_t i = 0; i < n; i += 64) {
        uint64_t w = 0;
        for (size_t k = 0; k < brw_min(n - i, 64); k++) w |= (v[i + k] & 1) << k;
        out[i / 64] = w;
    }
}

/* Decimals of 128 and 256 bits: the other words repeat the sign. */
static void pack_wide(const uint64_t *restrict v, size_t n, size_t words, uint64_t *restrict out)
{
    for (size_t i = 0; i < n; i++) {
        out[i * words] = v[i];
        for (size_t k = 1; k < words; k++) out[i * words + k] = (uint64_t)((int64_t)v[i] >> 63);
    }
}

void brw_num_pack(const brw_col *c, const uint64_t *restrict v, size_t n, void *restrict out)
{
    switch (c->width) {
    case 0: pack_bits(v, n, out); return;
    case 1: { uint8_t *restrict o = out; for (size_t i = 0; i < n; i++) o[i] = (uint8_t)v[i]; return; }
    case 2: { uint16_t *restrict o = out; for (size_t i = 0; i < n; i++) o[i] = (uint16_t)v[i]; return; }
    case 4: { uint32_t *restrict o = out; for (size_t i = 0; i < n; i++) o[i] = (uint32_t)v[i]; return; }
    case 16: pack_wide(v, n, 2, out); return;
    case 32: pack_wide(v, n, 4, out); return;
    default: {
        uint64_t *restrict o = out, flip = c->xform == BRW_XF_U64 ? UINT64_C(1) << 63 : 0;
        for (size_t i = 0; i < n; i++) o[i] = v[i] ^ flip;
        return;
    }
    }
}

int brw_arr_null(brw_own *o, size_t n, struct ArrowArray *out)
{
    if (brw_arr(o, NULL, n, n, NULL, 0, out)) return -1;
    out->n_buffers = 0;
    return 0;
}

int brw_out_num(brw_own *o, const brw_col *c, const uint64_t *v, const uint64_t *valid, size_t n, struct ArrowArray *out)
{
    const uint64_t *bits;
    size_t nulls;
    if (c->is_null) return brw_arr_null(o, n, out);
    void *data = brw_alloc_raw(&o->arena, brw_max(c->width ? n * c->width : brw_words(n) * 8, 1));
    if (!data || brw_copy_valid(o, valid, n, &bits, &nulls)) return -1;
    brw_num_pack(c, v, n, data);
    return brw_arr(o, bits, nulls, n, (const void *const[]){ data }, 1, out);
}

int brw_out_i128(brw_own *o, const uint64_t *v, const uint64_t *valid, size_t n, struct ArrowArray *out)
{
    const uint64_t *bits;
    size_t nulls;
    void *data = brw_alloc_raw(&o->arena, brw_max(n * 16, 1));
    if (!data || brw_copy_valid(o, valid, n, &bits, &nulls)) return -1;
    if (n) memcpy(data, v, n * 16);
    return brw_arr(o, bits, nulls, n, (const void *const[]){ data }, 1, out);
}

/* ---- strings: views ---- */

/* The two halves of a view: length and prefix, then the rest or the pointer. */
typedef uint64_t half __attribute__((may_alias));

void brw_views_translate(const brw_sv *v, size_t n, const uint8_t *base, size_t first_buffer, brw_sv *out)
{
    const half *from = (const half *)v;
    half *to = (half *)out;
    for (size_t i = 0; i < n; i++) {
        uint64_t head = from[2 * i], tail = from[2 * i + 1], ref = brw_view_ref(first_buffer, tail - (uint64_t)(uintptr_t)base);
        to[2 * i] = head;
        to[2 * i + 1] = (uint32_t)head > 12 ? ref : tail;
    }
}

int brw_arr_views(brw_own *o, const brw_sv *views, const uint64_t *valid, size_t nulls, size_t n,
                  const brw_region *r, size_t nr, struct ArrowArray *out)
{
    size_t nbuf = 0, longest = 0;
    for (size_t i = 0; i < nr; i++) { nbuf += brw_region_buffers(r[i].len); longest = brw_max(longest, r[i].len); }
    if (nbuf > INT32_MAX) return brw_fail("too many buffers for one array of string views");
    if (longest > INT32_MAX) {
        for (size_t i = 0; i < n; i++)
            if (views[i].len > INT32_MAX) return brw_fail("a string of %u bytes; an Arrow view has at most 2 GB", views[i].len);
    }
    const void **data = brw_alloc_raw(&o->arena, (nbuf + 2) * sizeof *data);
    int64_t *sizes = brw_alloc_raw(&o->arena, brw_max(nbuf, 1) * 8);
    if (!data || !sizes) return -1;
    size_t k = 0;
    data[0] = views;
    for (size_t i = 0; i < nr; i++) {
        for (size_t b = 0; b < brw_region_buffers(r[i].len); b++, k++) {
            size_t skip = b << BRW_SPAN_BITS;
            data[1 + k] = r[i].p + skip;
            sizes[k] = (int64_t)(r[i].len - skip);
        }
    }
    data[1 + nbuf] = sizes;
    return brw_arr(o, valid, nulls, n, data, nbuf + 2, out);
}

/* ---- strings: copies ----
 *
 * The bytes of n strings one after another, with offsets or views to them. Two passes over parts of
 * the rows, one that measures and one that copies, so that threads can share the work. */

#define PART 16384

typedef struct {
    const brw_sv *v;
    const uint64_t *valid;
    size_t n;
    bool views;                /* strings of up to 12 bytes stay in their view */
    size_t *at;                /* bytes before each part, and in all */
    uint8_t *bytes;
    void *out;                 /* brw_sv[n], or int32_t[n + 1] */
} copy_job;

static inline bool is_null(const uint64_t *valid, size_t i) { return valid && !(valid[i / 64] >> (i % 64) & 1); }

static void measure_part(void *ctx, size_t part, int worker)
{
    copy_job *j = ctx;
    size_t sum = 0;
    for (size_t i = part * PART; i < brw_min(j->n, (part + 1) * PART); i++) {
        uint32_t len = j->v[i].len;
        sum += is_null(j->valid, i) || (j->views && len <= 12) ? 0 : len;
    }
    j->at[part + 1] = sum;
}

static void copy_part(void *ctx, size_t part, int worker)
{
    static const brw_sv EMPTY;
    copy_job *j = ctx;
    size_t at = j->at[part], end = j->at[part + 1];
    for (size_t i = part * PART; i < brw_min(j->n, (part + 1) * PART); i++) {
        const brw_sv *s = is_null(j->valid, i) ? &EMPTY : &j->v[i];
        if (j->views) {
            brw_sv view = *s;
            if (s->len > 12) {
                uint64_t ref = brw_view_ref(0, at);
                memcpy(view.rest, &ref, 8);
            }
            ((brw_sv *)j->out)[i] = view;
            if (s->len <= 12) continue;
        } else {
            ((int32_t *)j->out)[i] = (int32_t)at;
        }
        if (s->len <= 12 && end - at >= 12) memcpy(j->bytes + at, s->prefix, 12);     /* without a call */
        else memcpy(j->bytes + at, brw_sv_data(s), s->len);
        at += s->len;
    }
}

/* Fills in j->out, which the caller allocated, and j->bytes. */
static int copy_strings(brw_own *o, const brw_col *c, copy_job *j, int nthreads, size_t *total)
{
    size_t parts = (j->n + PART - 1) / PART, few[9];
    j->at = parts < 9 ? few : malloc((parts + 1) * sizeof *j->at);
    if (!j->at) return brw_fail("out of memory");
    j->at[0] = 0;
    brw_parallel(nthreads, parts, measure_part, j);
    for (size_t p = 0; p < parts; p++) j->at[p + 1] += j->at[p];
    *total = j->at[parts];
    int bad = 0;
    if (!j->views && *total > INT32_MAX)
        bad = brw_fail("column '%.80s': one batch has %zu bytes of strings, and utf8 has 32-bit offsets for 2 GB; use string views", c->name ? c->name : "", *total);
    else if (!(j->bytes = brw_alloc_raw(&o->arena, brw_max(*total, 1)))) bad = -1;
    else brw_parallel(nthreads, parts, copy_part, j);
    if (!bad && !j->views) ((int32_t *)j->out)[j->n] = (int32_t)*total;
    if (j->at != few) free(j->at);
    return bad;
}

static int out_text(brw_own *o, const brw_col *c, const brw_sv *v, const uint64_t *valid, size_t nulls, size_t n,
                    int nthreads, struct ArrowArray *out)
{
    size_t total;
    copy_job j = { .v = v, .valid = valid, .n = n, .out = brw_alloc_raw(&o->arena, (n + 1) * 4) };
    if (!j.out || copy_strings(o, c, &j, nthreads, &total)) return -1;
    return brw_arr(o, valid, nulls, n, (const void *const[]){ j.out, j.bytes }, 2, out);
}

static int out_views(brw_own *o, const brw_col *c, const brw_sv *v, const uint64_t *valid, size_t nulls, size_t n,
                     int nthreads, struct ArrowArray *out)
{
    size_t total;
    copy_job j = { .v = v, .valid = valid, .n = n, .views = true, .out = brw_alloc_raw(&o->arena, brw_max(n, 1) * 16) };
    if (!j.out || copy_strings(o, c, &j, nthreads, &total)) return -1;
    brw_region r = { j.bytes, total };
    return brw_arr_views(o, j.out, valid, nulls, n, &r, total > 0, out);
}

/* ---- strings: dictionaries ---- */

int brw_arr_dict(brw_own *o, const brw_col *c, const uint32_t *codes, const uint64_t *valid, size_t nulls, size_t n,
                 const brw_sv *dict, size_t size, struct ArrowArray *out)
{
    struct ArrowArray *d = brw_alloc_raw(&o->arena, sizeof *d);
    if (!d || out_text(o, c, dict, NULL, 0, size, 1, d) || brw_arr(o, valid, nulls, n, (const void *const[]){ codes }, 1, out)) return -1;
    out->dictionary = d;
    return 0;
}

/* The distinct strings among v[0 .. n), in the order of their first row, and the code of each row.
 * `table` has a power of two of slots, more than n of them, each a code + 1 or 0. */
static size_t find_distinct(const brw_sv *v, const uint64_t *valid, size_t n, uint32_t *table, size_t slots, brw_sv *dict, uint32_t *codes)
{
    size_t size = 0;
    for (size_t i = 0; i < n; i++) {
        codes[i] = i ? codes[i - 1] : 0;
        if (is_null(valid, i) || (size && brw_sv_eq(&v[i], &dict[codes[i]]))) continue;
        size_t at = brw_sv_hash(&v[i]) & (slots - 1);
        while (table[at] && !brw_sv_eq(&v[i], &dict[table[at] - 1])) at = (at + 1) & (slots - 1);
        if (!table[at]) {
            dict[size] = v[i];
            table[at] = (uint32_t)++size;
        }
        codes[i] = table[at] - 1;
    }
    /* Some readers look up the code of a null as well, so it must be in range. */
    if (size == 0 && n > 0) dict[size++] = (brw_sv){ 0 };
    return size;
}

static int out_distinct(brw_own *o, const brw_col *c, const brw_sv *v, const uint64_t *valid, size_t nulls, size_t n, struct ArrowArray *out)
{
    if (n > UINT32_MAX / 4) return brw_fail("column '%.80s': a dictionary for %zu rows", c->name ? c->name : "", n);
    size_t slots = 16;
    while (slots < 2 * n) slots *= 2;
    uint32_t *codes = brw_alloc_raw(&o->arena, brw_max(n, 1) * 4), *table = calloc(slots, sizeof *table);
    brw_sv *dict = malloc(brw_max(n, 1) * sizeof *dict);
    int bad = codes ? 0 : -1;
    if (!table || !dict) bad = brw_fail("out of memory");
    if (!bad) bad = brw_arr_dict(o, c, codes, valid, nulls, n, dict, find_distinct(v, valid, n, table, slots, dict, codes), out);
    free(table);
    free(dict);
    return bad;
}

int brw_arr_strings(brw_own *o, const brw_col *c, const brw_sv *v, const uint64_t *valid, size_t nulls, size_t n, int strings,
                    int nthreads, struct ArrowArray *out)
{
    if (strings == BRW_STR_UTF8) return out_text(o, c, v, valid, nulls, n, nthreads, out);
    if (strings == BRW_STR_DICT) return out_distinct(o, c, v, valid, nulls, n, out);
    return out_views(o, c, v, valid, nulls, n, nthreads, out);
}

/* The bytes are copied: they may lie in any number of places, and a result has few of them. */
int brw_out_str(brw_own *o, const brw_col *c, const brw_sv *v, const uint64_t *valid, size_t n, int strings, int nthreads,
                struct ArrowArray *out)
{
    const uint64_t *bits;
    size_t nulls;
    if (brw_copy_valid(o, valid, n, &bits, &nulls)) return -1;
    return brw_arr_strings(o, c, v, bits, nulls, n, strings, nthreads, out);
}

/* ---- schemas ---- */

static void schema_release(struct ArrowSchema *s)
{
    brw_own *o = s->private_data;
    for (int64_t i = 0; i < s->n_children; i++) if (s->children[i]->release) s->children[i]->release(s->children[i]);
    if (s->dictionary && s->dictionary->release) s->dictionary->release(s->dictionary);
    s->release = NULL;
    brw_own_free(o);
}

/* A field without its reference to `o`. The strings are copied. */
static int schema_field(brw_own *o, const char *format, const char *name, struct ArrowSchema *out)
{
    size_t a = strlen(format) + 1, b = strlen(name) + 1;
    char *text = brw_alloc_raw(&o->arena, a + b);
    if (!text) return -1;
    memcpy(text, format, a);
    memcpy(text + a, name, b);
    *out = (struct ArrowSchema){ .format = text, .name = text + a, .flags = ARROW_FLAG_NULLABLE, .release = schema_release, .private_data = o };
    return 0;
}

static const char *string_format(const brw_col *c, int strings)
{
    if (strings == BRW_STR_VIEW) return c->is_utf8 ? "vu" : "vz";
    return strings == BRW_STR_DICT ? "I" : c->format;
}

static int fill_schema(brw_own *o, const brw_col *const *cols, const char *const *names, int ncols, const uint8_t *strings, struct ArrowSchema *out)
{
    size_t n = (size_t)ncols;
    struct ArrowSchema *kids = brw_alloc(&o->arena, n * sizeof *kids), **at = brw_alloc_raw(&o->arena, n * sizeof *at);
    if (!kids || !at || schema_field(o, "+s", "", out)) return -1;
    for (size_t i = 0; i < n; i++) {
        bool text = cols[i]->cls == BRW_CLS_STR;
        int layout = strings ? strings[i] : BRW_STR_UTF8;
        at[i] = &kids[i];
        if (schema_field(o, text ? string_format(cols[i], layout) : cols[i]->format, names[i], &kids[i])) return -1;
        if (!text || layout != BRW_STR_DICT) continue;
        kids[i].dictionary = brw_alloc_raw(&o->arena, sizeof *kids);
        if (!kids[i].dictionary || schema_field(o, cols[i]->format, "", kids[i].dictionary)) return -1;
    }
    out->flags = 0;
    out->n_children = ncols;
    out->children = at;
    return 0;
}

int brw_out_schema(const brw_col *const *cols, const char *const *names, int ncols, const uint8_t *strings, struct ArrowSchema *out)
{
    struct ArrowSchema s;
    brw_own *o = brw_own_new();
    if (!o) return -1;
    if (fill_schema(o, cols, names, ncols, strings, &s)) { brw_own_free(o); return -1; }
    for (int i = 0; i < ncols; i++) {
        own_ref(o);
        if (s.children[i]->dictionary) own_ref(o);
    }
    *out = s;
    return 0;
}
