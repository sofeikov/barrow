/* Numeric nodes: opening them, and decoding, comparing and adding them up. enc_num.c writes them.
 *
 * A comparison goes through three steps. `prepare` turns a predicate into a `tester`, mostly a few
 * ranges of int64 values. `mask_node` walks the blocks that are still wanted. `mask_span` tests a
 * node where its values are: packed fields, runs, dictionary entries. */
#include "num.h"

#include <float.h>
#include <math.h>
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#define FP_K_NEG_INF  UINT64_C(0x000FFFFFFFFFFFFF)
#define FP_K_NEG_ZERO UINT64_C(0x7FFFFFFFFFFFFFFF)
#define FP_K_POS_ZERO UINT64_C(0x8000000000000000)
#define FP_K_POS_INF  UINT64_C(0xFFF0000000000000)
#define FP_LO48       UINT64_C(0x0000FFFFFFFFFFFF)

/* Bytes of the file or of a buffer, read as numbers. */
typedef uint16_t any16 __attribute__((may_alias));
typedef uint32_t any32 __attribute__((may_alias));
typedef uint64_t any64 __attribute__((may_alias));

#define GROUP_WORDS 4                          /* mask words of a group of 256 values */
#define ONES (~UINT64_C(0))

/* Blocks whose codes are unpacked together, so that a kernel that first looks at the whole
 * dictionary does so once for 16,384 rows. They still fit in the first-level cache. */
#define BATCH 16

static inline size_t rows_of(const brw_node *nd, size_t b0, size_t nb)
{
    return nb ? brw_min(nd->n, (b0 + nb) * BRW_BLOCK) - b0 * BRW_BLOCK : 0;
}

/* The blocks from b0 on, `rows` values, as a column of their own. */
static bp_col bp_view(const bp_col *c, size_t b0, size_t rows)
{
    bp_col v = *c;
    v.n = rows;
    v.bases += b0; v.steps += b0; v.mins += b0; v.maxs += b0;
    v.widths += b0; v.modes += b0; v.offsets += b0; v.patch_ends += b0;
    return v;
}

static dec_col dec_view(const dec_col *c, size_t b0, size_t rows)
{
    dec_col v = *c;
    v.n = rows;
    v.bases += b0; v.q_maxs += b0;
    v.widths += b0; v.modes += b0; v.scales += b0; v.offsets += b0; v.exc_ends += b0;
    return v;
}

/* The values of a RAW node of 8 bytes each: `open_raw` accepts no base there. */
static inline const uint64_t *wide_values(const brw_node *nd) { return (const uint64_t *)(const void *)nd->u.raw.data; }

/* ---- opening ---- */

/* Where the patches of each block end, from their counts. */
static int open_patches(size_t n, const int64_t *counts, uint64_t *ends)
{
    int64_t bad = 0;
    ends[0] = 0;
    for (size_t b = 0; b < brw_blocks(n); b++) {
        bad |= counts[b] < 0 || counts[b] > (int64_t)brw_block_len(n, b);
        ends[b + 1] = ends[b] + (uint64_t)(counts[b] & 0xFFFF);
    }
    return bad ? brw_fail("corrupt node: more patches than values in a block") : 0;
}

/* Positions must rise inside a block and end before it does. */
static int check_positions(size_t n, const uint64_t *ends, const uint16_t *at)
{
    int bad = 0;
    for (size_t b = 0; b < brw_blocks(n); b++) {
        size_t p = ends[b], end = ends[b + 1];
        if (p == end) continue;
        for (size_t i = p + 1; i < end; i++) bad |= at[i] <= at[i - 1];
        bad |= at[end - 1] >= brw_block_len(n, b);
    }
    return bad ? brw_fail("corrupt node: a patch outside its block") : 0;
}

/* The values of an array where they lie, when they are plain 8-byte values, or else widened. */
static const uint64_t *plain_or_copy(const brw_narrow *v, size_t n, brw_arena *a)
{
    if (v->width == 8 && v->base == 0) return (const uint64_t *)(const void *)v->data;
    int64_t *out = brw_alloc_raw(a, n * 8);
    if (out) brw_narrow_copy(v, 0, n, out);
    return (const uint64_t *)out;
}

static int open_raw(brw_node *nd, brw_in *in)
{
    brw_narrow *v = &nd->u.raw;
    if (nd->cls == BRW_CLS_F64) {
        *v = (brw_narrow){ .data = brw_take_bytes(in, (size_t)nd->n * 8), .width = 8 };
        return v->data ? 0 : -1;
    }
    if (brw_get_narrow(in, nd->n, v)) return -1;
    return v->width == 8 && v->base != 0 ? brw_fail("corrupt node: a base for values of 8 bytes") : 0;
}

static int open_bitpack(brw_node *nd, brw_in *in, brw_arena *a)
{
    size_t n = nd->n, nb = brw_blocks(n);
    bp_col *c = &nd->u.bp;
    if (nd->cls != BRW_CLS_I64 || nd->flags > 7) return brw_fail("corrupt node: a bitpack node that is not possible");
    c->n = n;
    c->widths = brw_take_bytes(in, nb);
    int64_t *mins = c->widths ? brw_get_narrow_i64(in, nb, a) : NULL;
    int64_t *maxs = mins ? brw_get_narrow_i64(in, nb, a) : NULL;      /* spans, so far */
    uint64_t *offsets = maxs ? brw_alloc(a, 2 * (nb + 1) * 8) : NULL;
    if (!offsets) return -1;
    uint64_t *zeros = offsets + nb + 1;      /* for the parts that are not present */
    int bad = 0;
    for (size_t b = 0; b < nb; b++) {
        maxs[b] = (int64_t)((uint64_t)mins[b] + (uint64_t)maxs[b]);
        bad |= maxs[b] < mins[b] || c->widths[b] > 64;
        offsets[b + 1] = offsets[b] + bp256_block_bytes(brw_block_len(n, b), c->widths[b]);
    }
    if (bad) return brw_fail("corrupt node: the header of a packed block");
    c->mins = c->bases = mins;
    c->maxs = maxs;
    c->offsets = offsets;
    c->modes = (const uint8_t *)zeros;
    c->steps = (const int64_t *)zeros;
    c->patch_ends = zeros;
    if (nd->flags & BP_FLAG_MODES) {
        if (!(c->modes = brw_take_bytes(in, nb)) || !(c->steps = brw_get_narrow_i64(in, nb, a))) return -1;
        for (size_t b = 0; b < nb; b++) bad |= c->modes[b] > BP_MODE_DELTA;
        if (bad) return brw_fail("corrupt node: an unknown form of block");
    }
    if (nd->flags & BP_FLAG_BASES) {
        int64_t *bases = brw_get_narrow_i64(in, nb, a);
        if (!bases) return -1;
        for (size_t b = 0; b < nb; b++) bases[b] = (int64_t)((uint64_t)bases[b] + (uint64_t)mins[b]);
        c->bases = bases;
    }
    if (nd->flags & BP_FLAG_PATCHES) {
        const int64_t *counts = brw_get_narrow_i64(in, nb, a);
        uint64_t *ends = counts ? brw_alloc_raw(a, (nb + 1) * 8) : NULL;
        if (!ends || open_patches(n, counts, ends)) return -1;
        c->patch_ends = ends;
        brw_narrow values;
        if (!(c->patch_at = (const uint16_t *)(const void *)brw_take_bytes(in, ends[nb] * 2))) return -1;
        if (check_positions(n, ends, c->patch_at) || brw_get_narrow(in, ends[nb], &values)) return -1;
        if (!(c->patch_values = plain_or_copy(&values, ends[nb], a))) return -1;
    }
    c->payload = brw_take_bytes(in, offsets[nb]);
    return c->payload ? 0 : -1;
}

/* What the decimal kernels rely on: a scale they have a power for, and in a packed block scaled
 * integers in their range whose span fits the width. */
static bool decimal_block_ok(const dec_col *c, size_t b)
{
    unsigned mode = c->modes[b], scale = c->scales[b];
    if (mode == DEC_MODE_RAW) return true;
    return c->widths[b] <= 64 && mode < DEC_MODE_RAW && scale <= DEC_MAX_SCALE && (scale > 0 || mode == DEC_MODE_INT)
        && c->bases[b] >= DEC_Q_MIN && c->q_maxs[b] <= DEC_Q_MAX && c->q_maxs[b] >= c->bases[b]
        && (uint64_t)(c->q_maxs[b] - c->bases[b]) <= bp256_mask(c->widths[b]);
}

static int open_decimal(brw_node *nd, brw_in *in, brw_arena *a)
{
    size_t n = nd->n, nb = brw_blocks(n);
    dec_col *c = &nd->u.dec;
    if (nd->cls != BRW_CLS_F64) return brw_fail("corrupt node: a decimal node of integers");
    c->n = n;
    if (!(c->widths = brw_take_bytes(in, nb)) || !(c->modes = brw_take_bytes(in, nb)) || !(c->scales = brw_take_bytes(in, nb)))
        return -1;
    const int64_t *bases = brw_get_narrow_i64(in, nb, a);
    int64_t *q_maxs = bases ? brw_get_narrow_i64(in, nb, a) : NULL;      /* spans, so far */
    const int64_t *counts = q_maxs ? brw_get_narrow_i64(in, nb, a) : NULL;
    uint64_t *offsets = counts ? brw_alloc_raw(a, 2 * (nb + 1) * 8) : NULL;
    if (!offsets) return -1;
    uint64_t *ends = offsets + nb + 1;
    c->bases = bases;
    c->q_maxs = q_maxs;
    c->offsets = offsets;
    c->exc_ends = ends;
    offsets[0] = 0;
    for (size_t b = 0; b < nb; b++) {
        size_t count = brw_block_len(n, b);
        q_maxs[b] = (int64_t)((uint64_t)bases[b] + (uint64_t)q_maxs[b]);
        if (!decimal_block_ok(c, b)) return brw_fail("corrupt node: the header of a decimal block");
        offsets[b + 1] = offsets[b] + (c->modes[b] == DEC_MODE_RAW ? count * 8 : bp256_block_bytes(count, c->widths[b]));
    }
    if (open_patches(n, counts, ends)) return -1;
    if (!(c->exc_pos = (const uint16_t *)(const void *)brw_take_bytes(in, ends[nb] * 2)) || check_positions(n, ends, c->exc_pos)
        || !(c->exc_bits = (const uint64_t *)(const void *)brw_take_bytes(in, ends[nb] * 8)))
        return -1;
    c->payload = brw_take_bytes(in, offsets[nb]);
    return c->payload ? 0 : -1;
}

/* The number at the start of the body of a node with kids. */
static int open_count(brw_in *in, uint64_t most, uint64_t *out)
{
    const uint8_t *p = brw_take_bytes(in, 8);
    if (!p) return -1;
    memcpy(out, p, 8);
    return *out == 0 || *out > most ? brw_fail("corrupt node: a count of %llu", (unsigned long long)*out) : 0;
}

static brw_node *open_kid(brw_in *in, brw_arena *a, int cls, size_t n)
{
    brw_node *kid = brw_kid_open(in, a);
    if (kid && (kid->cls != cls || kid->n != n)) { brw_fail("corrupt node: a kid of the wrong class or length"); return NULL; }
    return kid;
}

/* All values of a node: where they lie, when they are plain, or else in the arena. */
static const uint64_t *all_values(const brw_node *nd, brw_arena *a)
{
    if (nd->enc == BRW_ENC_RAW) return plain_or_copy(&nd->u.raw, nd->n, a);
    uint64_t *out = brw_alloc_raw(a, (size_t)nd->n * 8);
    if (out) brw_num_decode(nd, 0, brw_blocks(nd->n), out);
    return out;
}

/* Positions or run ends: a kid of `count` values that rise and stay below `limit`. */
static const uint32_t *open_rising(const brw_node *kid, size_t count, uint64_t limit, brw_arena *a)
{
    uint32_t *v = brw_alloc_raw(a, count * 4), bad = 0;
    if (!v) return NULL;
    /* Only these low halves are used from here on, so checking them is enough. */
    brw_num_decode_narrow(kid, 0, brw_blocks(count), 4, v);
    for (size_t i = 1; i < count; i++) bad |= v[i] <= v[i - 1];
    if (bad || v[count - 1] >= limit) { brw_fail("corrupt node: positions that do not rise"); return NULL; }
    return v;
}

static int open_dict(brw_node *nd, brw_in *in, brw_arena *a)
{
    uint64_t size;
    if (open_count(in, BRW_MAX_DICT, &size)) return -1;
    if (!(nd->kid[0] = open_kid(in, a, BRW_CLS_I64, nd->n)) || brw_codes_check(nd->kid[0], size)) return -1;
    if (!(nd->kid[1] = open_kid(in, a, nd->cls, size))) return -1;
    nd->u.dict.size = (uint32_t)size;
    nd->u.dict.val = all_values(nd->kid[1], a);
    return nd->u.dict.val ? 0 : -1;
}

static int open_rle(brw_node *nd, brw_in *in, brw_arena *a)
{
    uint64_t runs;
    size_t nb = brw_blocks(nd->n);
    if (open_count(in, nd->n, &runs) || !(nd->kid[0] = open_kid(in, a, BRW_CLS_I64, runs))) return -1;
    const uint32_t *end = open_rising(nd->kid[0], runs, (uint64_t)nd->n + 1, a);
    if (!end) return -1;
    if (end[0] == 0 || end[runs - 1] != nd->n) return brw_fail("corrupt node: runs that do not cover the values");
    if (!(nd->kid[1] = open_kid(in, a, nd->cls, runs))) return -1;
    /* One more entry, so that the runs of blocks [b, c) are first[b] to first[c], both included. */
    uint32_t *first = brw_alloc_raw(a, (nb + 1) * 4);
    if (!first) return -1;
    size_t r = 0;
    for (size_t b = 0; b < nb; b++) {
        while (end[r] <= b * BRW_BLOCK) r++;
        first[b] = (uint32_t)r;
    }
    first[nb] = (uint32_t)runs - 1;
    nd->u.rle.runs = (uint32_t)runs;
    nd->u.rle.end = end;
    nd->u.rle.first = first;
    nd->u.rle.val = all_values(nd->kid[1], a);
    return nd->u.rle.val ? 0 : -1;
}

static int open_sparse(brw_node *nd, brw_in *in, brw_arena *a)
{
    uint64_t count;
    size_t nb = brw_blocks(nd->n);
    if (open_count(in, nd->n, &count)) return -1;
    const uint8_t *fill = brw_take_bytes(in, 8);
    if (!fill || !(nd->kid[0] = open_kid(in, a, BRW_CLS_I64, count))) return -1;
    const uint32_t *pos = open_rising(nd->kid[0], count, nd->n, a);
    if (!pos || !(nd->kid[1] = open_kid(in, a, nd->cls, count))) return -1;
    uint32_t *first = brw_alloc_raw(a, (nb + 1) * 4);
    if (!first) return -1;
    size_t e = 0;
    for (size_t b = 0; b <= nb; b++) {
        while (e < count && pos[e] < b * BRW_BLOCK) e++;
        first[b] = (uint32_t)e;
    }
    memcpy(&nd->u.sparse.fill, fill, 8);
    nd->u.sparse.count = (uint32_t)count;
    nd->u.sparse.pos = pos;
    nd->u.sparse.first = first;
    nd->u.sparse.val = all_values(nd->kid[1], a);
    return nd->u.sparse.val ? 0 : -1;
}

/* Whether every value of a RAW or BITPACK node fits uint32, by its bounds. */
static bool fits_u32(const brw_node *nd)
{
    if (nd->enc == BRW_ENC_RAW) return nd->u.raw.width <= 4 && nd->u.raw.base == 0;
    uint64_t any = 0;
    for (size_t b = 0; b < brw_blocks(nd->n); b++) any |= (uint64_t)nd->u.bp.mins[b] | (uint64_t)nd->u.bp.maxs[b];
    return any <= UINT32_MAX;
}

static int open_scale(brw_node *nd, brw_in *in, brw_arena *a)
{
    const uint8_t *p = brw_take_bytes(in, 16);
    if (!p) return -1;
    memcpy(&nd->u.scale.base, p, 8);
    memcpy(&nd->u.scale.factor, p + 8, 8);
    if (nd->cls != BRW_CLS_I64 || nd->u.scale.factor < 2) return brw_fail("corrupt node: a scale that is not possible");
    brw_node *kid = nd->kid[0] = open_kid(in, a, BRW_CLS_I64, nd->n);
    if (!kid) return -1;
    if (kid->enc != BRW_ENC_RAW && kid->enc != BRW_ENC_BITPACK) return brw_fail("corrupt node: scaled values in encoding %u", kid->enc);
    nd->u.scale.small = nd->u.scale.factor <= UINT32_MAX && fits_u32(kid);
    return 0;
}

static int open_fp_split(brw_node *nd, brw_in *in, brw_arena *a)
{
    if (nd->cls != BRW_CLS_F64) return brw_fail("corrupt node: fp_split is for float64 only");
    if (nd->flags & ~BRW_FP_SPLIT_HAS_NAN) return brw_fail("corrupt node: unknown flags %u for fp_split", nd->flags);
    if (!(nd->kid[0] = open_kid(in, a, BRW_CLS_I64, nd->n)) || brw_codes_check(nd->kid[0], 65536)) return -1;
    const uint8_t *s1 = brw_take_bytes(in, (size_t)nd->n * 2);
    const uint8_t *s2 = s1 ? brw_take_bytes(in, (size_t)nd->n * 4) : NULL;
    if (!s2) return -1;
    if (in->p != in->end) return brw_fail("corrupt node: trailing bytes in fp_split");
    nd->u.fp_split.s1 = (const uint16_t *)(const void *)s1;
    nd->u.fp_split.s2 = (const uint32_t *)(const void *)s2;
    return 0;
}

int brw_num_open(brw_node *nd, brw_in *in, brw_arena *a)
{
    const uint8_t *p;
    if (nd->flags && nd->enc != BRW_ENC_BITPACK && nd->enc != BRW_ENC_FP_SPLIT)
        return brw_fail("corrupt node: flags %u for encoding %u", nd->flags, nd->enc);
    switch (nd->enc) {
    case BRW_ENC_CONST:
        if (!(p = brw_take_bytes(in, 8))) return -1;
        memcpy(&nd->u.cst.bits, p, 8);
        return 0;
    case BRW_ENC_RAW: return open_raw(nd, in);
    case BRW_ENC_BITPACK: return open_bitpack(nd, in, a);
    case BRW_ENC_DECIMAL: return open_decimal(nd, in, a);
    case BRW_ENC_DICT: return open_dict(nd, in, a);
    case BRW_ENC_RLE: return open_rle(nd, in, a);
    case BRW_ENC_SPARSE: return open_sparse(nd, in, a);
    case BRW_ENC_SCALE: return open_scale(nd, in, a);
    case BRW_ENC_FP_SPLIT: return open_fp_split(nd, in, a);
    default: return brw_fail("corrupt node: encoding %d does not hold numbers", nd->enc);
    }
}

/* ---- checking codes ---- */

static bool all_below(const uint64_t *v, size_t n, uint64_t size)
{
    uint64_t bad = 0;
    for (size_t i = 0; i < n; i++) bad |= v[i] >= size;
    return !bad;
}

static bool packed_codes_ok(const bp_col *c, size_t b, uint64_t size)
{
    size_t count = brw_block_len(c->n, b), groups = bp256_groups(count);
    unsigned w = c->widths[b];
    if (c->mins[b] < 0 || (uint64_t)c->maxs[b] >= size) return false;
    if (c->modes[b] == BP_MODE_DELTA) {
        uint64_t v[BRW_BLOCK];
        bp_col one = bp_view(c, b, count);
        bp_decode(&one, BP_INT64, v);
        return all_below(v, count, size);
    }
    uint64_t base = (uint64_t)c->bases[b];
    if (base >= size) return false;
    for (size_t p = c->patch_ends[b]; p < c->patch_ends[b + 1]; p++) if (base + c->patch_values[p] >= size) return false;
    if (bp256_mask(w) < size - base) return true;
    /* The width allows more than there is, as for 5 codes in 3 bits, so look at the fields. */
    uint64_t words[BRW_BLOCK_WORDS] = { 0 };
    bp_ctx x = { .thr = size - base - 1, .words = words };
    bp256_run(c->payload + c->offsets[b], w, groups, &x, BP_GT);
    return brw_block_empty(words);
}

static bool codes_ok(const brw_node *nd, uint64_t size)
{
    int64_t lo, hi;
    switch (nd->enc) {
    case BRW_ENC_CONST: return nd->u.cst.bits < size;
    case BRW_ENC_RAW:
        brw_num_bounds(nd, 0, brw_blocks(nd->n), &lo, &hi);
        return lo >= 0 && (uint64_t)hi < size;
    case BRW_ENC_BITPACK:
        for (size_t b = 0; b < brw_blocks(nd->n); b++) if (!packed_codes_ok(&nd->u.bp, b, size)) return false;
        return true;
    case BRW_ENC_DICT: return all_below(nd->u.dict.val, nd->u.dict.size, size);
    case BRW_ENC_RLE: return all_below(nd->u.rle.val, nd->u.rle.runs, size);
    case BRW_ENC_SPARSE: return nd->u.sparse.fill < size && all_below(nd->u.sparse.val, nd->u.sparse.count, size);
    default: return false;
    }
}

int brw_codes_check(const brw_node *codes, uint64_t size)
{
    if (codes->cls != BRW_CLS_I64) return brw_fail("corrupt node: codes that are not integers");
    return codes_ok(codes, size) ? 0 : brw_fail("corrupt node: a code outside its dictionary of %llu", (unsigned long long)size);
}

/* ---- loops over elements of 1, 2, 4 or 8 bytes ----
 *
 * An output has elements of `width` bytes, which take the low bytes of each value. */

#define EACH_WIDTH(X) X(1, uint8_t) X(2, any16) X(4, any32) X(8, any64)

/* out[from .. to) = v */
static void fill(void *out, unsigned width, size_t from, size_t to, uint64_t v)
{
    switch (width) {
#define X(W, T) case W: { T *o = out; for (size_t i = from; i < to; i++) o[i] = (T)v; return; }
    EACH_WIDTH(X)
#undef X
    }
}

static inline void put(void *out, unsigned width, size_t at, uint64_t v)
{
    memcpy((uint8_t *)out + at * width, &v, width);     /* little-endian */
}

/* out[i] = base + rows[i], for unsigned rows of `from` bytes */
#define DEF_ADD(W, S) \
    static void add_##W(const S *restrict s, size_t n, uint64_t base, unsigned width, void *restrict out) \
    { \
        switch (width) { \
        case 1: { uint8_t *restrict o = out; for (size_t i = 0; i < n; i++) o[i] = (uint8_t)(base + s[i]); return; } \
        case 2: { any16 *restrict o = out; for (size_t i = 0; i < n; i++) o[i] = (uint16_t)(base + s[i]); return; } \
        case 4: { any32 *restrict o = out; for (size_t i = 0; i < n; i++) o[i] = (uint32_t)(base + s[i]); return; } \
        default: { any64 *restrict o = out; for (size_t i = 0; i < n; i++) o[i] = base + s[i]; return; } \
        } \
    }
EACH_WIDTH(DEF_ADD)
#undef DEF_ADD

static void add_rows(const void *rows, unsigned from, size_t n, uint64_t base, unsigned width, void *out)
{
    switch (from) {
#define X(W, T) case W: add_##W(rows, n, base, width, out); return;
    EACH_WIDTH(X)
#undef X
    default: fill(out, width, 0, n, base); return;
    }
}

/* out[i] = val[codes[i]] */
static void take_codes(const void *codes, unsigned from, const uint64_t *restrict val, size_t n, unsigned width, void *restrict out)
{
    const uint8_t *c1 = codes;
    const any16 *c2 = codes;
    if (width == 8) {
        if (from == 1) dict_mat_u8_8B(codes, val, out, n);
        else dict_mat_u16_8B(codes, val, out, n);
        return;
    }
    switch (width) {
#define X(W, T) \
    case W: { \
        T *restrict o = out; \
        if (from == 1) for (size_t i = 0; i < n; i++) o[i] = (T)val[c1[i]]; \
        else for (size_t i = 0; i < n; i++) o[i] = (T)val[c2[i]]; \
        return; \
    }
    X(1, uint8_t) X(2, any16) X(4, any32)
#undef X
    }
}

/* Rows [from, to), the first of them in the run at `end` and `val`. Eight elements are written
 * for any run while there is room: a run of three then costs no more than one of eight. */
#define DEF_RUNS(W, T) \
    static void runs_##W(const uint32_t *end, const uint64_t *val, size_t from, size_t to, T *restrict out) \
    { \
        for (size_t at = from; at < to; end++, val++) { \
            T v = (T)*val; \
            size_t stop = brw_min(*end, to), i = at; \
            if (at + 8 <= to) { \
                for (size_t k = 0; k < 8; k++) out[at - from + k] = v; \
                i = at + 8; \
            } \
            for (; i < stop; i++) out[i - from] = v; \
            at = stop; \
        } \
    }
EACH_WIDTH(DEF_RUNS)
#undef DEF_RUNS

static void fill_runs(const brw_node *nd, size_t b0, size_t rows, unsigned width, void *out)
{
    size_t r = nd->u.rle.first[b0], from = b0 * BRW_BLOCK;
    switch (width) {
#define X(W, T) case W: runs_##W(nd->u.rle.end + r, nd->u.rle.val + r, from, from + rows, out); return;
    EACH_WIDTH(X)
#undef X
    }
}

/* ---- decoding ---- */

/* The residuals of a FOR block of at most 32 bits as an array of uint8, uint16 or uint32: the
 * payload itself, where that is one, or `buf`. */
static const void *block_rows(const bp_col *c, size_t b, uint8_t *buf)
{
    unsigned w = c->widths[b];
    const uint8_t *src = c->payload + c->offsets[b];
    if (w == 8 || w == 16 || w == 32) return src;
    bp256_unpack(src, w, bp256_groups(brw_block_len(c->n, b)), buf);
    return buf;
}

/* Packed blocks as elements of fewer than 8 bytes, without the way through int64 where the
 * fields are narrow themselves. */
static void unpack_narrow(const bp_col *c, size_t b0, size_t nb, unsigned width, uint8_t *out)
{
    for (size_t b = b0; b < b0 + nb; b++, out += (size_t)BRW_BLOCK * width) {
        size_t count = brw_block_len(c->n, b);
        if (c->modes[b] == BP_MODE_DELTA || c->widths[b] > 32) {
            uint64_t v[BRW_BLOCK];
            bp_col one = bp_view(c, b, count);
            bp_decode(&one, BP_INT64, v);
            add_rows(v, 8, count, 0, width, out);
            continue;
        }
        uint8_t buf[BRW_BLOCK * 4] __attribute__((aligned(64)));
        uint64_t base = (uint64_t)c->bases[b];
        add_rows(block_rows(c, b, buf), bp256_lane_bits(c->widths[b]) / 8, count, base, width, out);
        for (size_t p = c->patch_ends[b]; p < c->patch_ends[b + 1]; p++) put(out, width, c->patch_at[p], base + c->patch_values[p]);
    }
}

static inline unsigned code_width(size_t size) { return size <= 256 ? 1 : 2; }

static void decode(const brw_node *nd, size_t b0, size_t nb, unsigned width, void *out);

static void decode_scaled(const brw_node *nd, size_t b0, size_t nb, unsigned width, uint8_t *out)
{
    uint64_t base = nd->u.scale.base, factor = nd->u.scale.factor;
    for (size_t b = b0; b < b0 + nb; b++, out += (size_t)BRW_BLOCK * width) {
        size_t count = brw_block_len(nd->n, b);
        if (width == 8 && nd->u.scale.small) {      /* vectors can multiply 32 bits, but not 64 */
            uint32_t q[BRW_BLOCK], f = (uint32_t)factor;
            any64 *restrict o = (any64 *)(void *)out;
            decode(nd->kid[0], b, 1, 4, q);
            for (size_t i = 0; i < count; i++) o[i] = base + (uint64_t)q[i] * f;
            continue;
        }
        /* The low bytes of a value depend on the low bytes of its quotient only. */
        decode(nd->kid[0], b, 1, width, out);
        switch (width) {
#define X(W, T) case W: { T *o = (T *)(void *)out, a = (T)base, f = (T)factor; for (size_t i = 0; i < count; i++) o[i] = (T)(a + 1u * f * o[i]); break; }
        EACH_WIDTH(X)
#undef X
        }
    }
}

static void decode_fp_split(const brw_node *nd, size_t b0, size_t nb, uint64_t *out)
{
    const uint16_t *s1 = nd->u.fp_split.s1;
    const uint32_t *s2 = nd->u.fp_split.s2;
    for (size_t b = b0; b < b0 + nb; b++, out += BRW_BLOCK) {
        size_t count = brw_block_len(nd->n, b), row0 = b * BRW_BLOCK, i = 0;
        uint16_t s0[BRW_BLOCK] __attribute__((aligned(16)));
        brw_num_decode_narrow(nd->kid[0], b, 1, 2, s0);
        const uint16_t *m = s1 + row0;
        const uint32_t *l = s2 + row0;
#if defined(__aarch64__) && defined(__ARM_NEON)
        uint64x2_t sign_bit = vdupq_n_u64(UINT64_C(1) << 63);
        for (; i + 8 <= count; i += 8) {
            uint16x8_t a0 = vld1q_u16(s0 + i);
            uint16x8_t a1 = vld1q_u16(m + i);
            uint32x4_t a2_lo = vld1q_u32(l + i);
            uint32x4_t a2_hi = vld1q_u32(l + i + 4);
            uint32x4_t h_lo = vreinterpretq_u32_u16(vzip1q_u16(a1, a0));
            uint32x4_t h_hi = vreinterpretq_u32_u16(vzip2q_u16(a1, a0));
            uint64x2_t u0 = vreinterpretq_u64_u32(vzip1q_u32(a2_lo, h_lo));
            uint64x2_t u1 = vreinterpretq_u64_u32(vzip2q_u32(a2_lo, h_lo));
            uint64x2_t u2 = vreinterpretq_u64_u32(vzip1q_u32(a2_hi, h_hi));
            uint64x2_t u3 = vreinterpretq_u64_u32(vzip2q_u32(a2_hi, h_hi));
#define UNKEY_V(u) \
            veorq_u64((u), vorrq_u64(vreinterpretq_u64_u32(vmvnq_u32(vreinterpretq_u32_u64( \
                vreinterpretq_u64_s64(vshrq_n_s64(vreinterpretq_s64_u64(u), 63))))), sign_bit))
            vst1q_u64(out + i, UNKEY_V(u0));
            vst1q_u64(out + i + 2, UNKEY_V(u1));
            vst1q_u64(out + i + 4, UNKEY_V(u2));
            vst1q_u64(out + i + 6, UNKEY_V(u3));
#undef UNKEY_V
        }
#endif
        for (; i < count; i++) out[i] = brw_fp_unkey(((uint64_t)s0[i] << 48) | ((uint64_t)m[i] << 32) | l[i]);
    }
}

static void decode(const brw_node *nd, size_t b0, size_t nb, unsigned width, void *out)
{
    size_t rows = rows_of(nd, b0, nb), row0 = b0 * BRW_BLOCK;
    if (rows == 0) return;
    switch (nd->enc) {
    case BRW_ENC_CONST:
        fill(out, width, 0, rows, nd->u.cst.bits);
        return;
    case BRW_ENC_RAW: {
        const brw_narrow *v = &nd->u.raw;
        if (v->width == width && v->base == 0) memcpy(out, v->data + row0 * width, rows * width);
        else add_rows(v->data + row0 * v->width, v->width, rows, (uint64_t)v->base, width, out);
        return;
    }
    case BRW_ENC_BITPACK: {
        if (width < 8) { unpack_narrow(&nd->u.bp, b0, nb, width, out); return; }
        bp_col v = bp_view(&nd->u.bp, b0, rows);
        bp_decode(&v, BP_INT64, out);
        return;
    }
    case BRW_ENC_DECIMAL: {
        dec_col v = dec_view(&nd->u.dec, b0, rows);
        dec_decode(&v, out);
        return;
    }
    case BRW_ENC_DICT:
        for (size_t b = b0; b < b0 + nb; b++) {
            unsigned cw = code_width(nd->u.dict.size);
            uint8_t codes[BRW_BLOCK * 2] __attribute__((aligned(64)));
            decode(nd->kid[0], b, 1, cw, codes);
            take_codes(codes, cw, nd->u.dict.val, brw_block_len(nd->n, b), width, (uint8_t *)out + (b - b0) * BRW_BLOCK * width);
        }
        return;
    case BRW_ENC_RLE:
        fill_runs(nd, b0, rows, width, out);
        return;
    case BRW_ENC_SPARSE:
        fill(out, width, 0, rows, nd->u.sparse.fill);
        for (size_t e = nd->u.sparse.first[b0]; e < nd->u.sparse.first[b0 + nb]; e++)
            put(out, width, nd->u.sparse.pos[e] - row0, nd->u.sparse.val[e]);
        return;
    case BRW_ENC_SCALE:
        decode_scaled(nd, b0, nb, width, out);
        return;
    case BRW_ENC_FP_SPLIT:
        decode_fp_split(nd, b0, nb, out);
        return;
    }
}

void brw_num_decode(const brw_node *nd, size_t b0, size_t nb, uint64_t *out) { decode(nd, b0, nb, 8, out); }

void brw_num_decode_narrow(const brw_node *nd, size_t b0, size_t nb, unsigned width, void *out)
{
    decode(nd, b0, nb, width, out);
}

void brw_codes_decode(const brw_node *codes, size_t b0, size_t nb, uint16_t *out) { decode(codes, b0, nb, 2, out); }

/* ---- single rows ---- */

/* A field takes 2.6 ns on an M1 Pro, and a whole block 110 to 360 ns by its width, or about 360 ns
 * for decimals. From so many rows of one block on, unpacking the block is quicker. */
static inline size_t many_fields(unsigned w) { return 40 + 2 * w; }
#define MANY_DECIMALS 150

/* The first i in [lo, hi) with a[i] >= x, or hi, for a rising a. Quick when it is close to lo. */
static size_t seek(const uint32_t *a, size_t lo, size_t hi, uint32_t x)
{
    size_t step = 1;
    for (; lo + step <= hi && a[lo + step - 1] < x; step *= 2) lo += step;
    hi = brw_min(hi, lo + step - 1);
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (a[mid] < x) lo = mid + 1; else hi = mid;
    }
    return lo;
}

/* The end of the rows from i on that lie in the block of idx[i]. */
static inline size_t same_block(const uint32_t *idx, size_t i, size_t m)
{
    uint32_t b = idx[i] / BRW_BLOCK;
    for (i++; i < m && idx[i] / BRW_BLOCK == b; i++) {}
    return i;
}

static inline uint64_t field(const uint8_t *src, unsigned w, unsigned at)
{
    const uint8_t *g = src + at / BP256_GROUP * 32 * w;
    at %= BP256_GROUP;
    if (w == 0) return 0;
    if (w <= 8) return bp256_field(g, 8, w, at);
    if (w <= 16) return bp256_field(g, 16, w, at);
    if (w <= 32) return bp256_field(g, 32, w, at);
    return bp256_field(g, 64, w, at);
}

/* The first patch of [p, end) at position `at` or behind it. */
static inline size_t first_patch(const uint16_t *pos, size_t p, size_t end, unsigned at)
{
    while (p < end) {
        size_t mid = (p + end) / 2;
        if (pos[mid] < at) p = mid + 1; else end = mid;
    }
    return p;
}

/* Decode block b up to position `last` by whole groups, which a DELTA block allows as well: a
 * value depends on those before it only. */
static void decode_until(const bp_col *c, size_t b, unsigned last, uint64_t *out)
{
    size_t rows = (last / BP256_GROUP + 1) * BP256_GROUP;
    uint64_t ends[2] = { c->patch_ends[b], c->patch_ends[b + 1] };
    while (ends[1] > ends[0] && c->patch_at[ends[1] - 1] >= rows) ends[1]--;
    bp_col one = bp_view(c, b, rows);
    one.patch_ends = ends;
    bp_decode(&one, BP_INT64, (int64_t *)out);
}

static void gather_packed(const bp_col *c, const uint32_t *idx, size_t m, uint64_t *out)
{
    for (size_t i = 0, stop; i < m; i = stop) {
        size_t b = idx[i] / BRW_BLOCK;
        stop = same_block(idx, i, m);
        if (c->modes[b] == BP_MODE_DELTA || stop - i >= many_fields(c->widths[b])) {
            uint64_t v[BRW_BLOCK];
            decode_until(c, b, idx[stop - 1] % BRW_BLOCK, v);
            for (; i < stop; i++) out[i] = v[idx[i] % BRW_BLOCK];
            continue;
        }
        const uint8_t *src = c->payload + c->offsets[b];
        size_t end = c->patch_ends[b + 1], p = first_patch(c->patch_at, c->patch_ends[b], end, idx[i] % BRW_BLOCK);
        for (; i < stop; i++) {
            unsigned at = idx[i] % BRW_BLOCK;
            while (p < end && c->patch_at[p] < at) p++;
            bool patched = p < end && c->patch_at[p] == at;
            out[i] = (uint64_t)c->bases[b] + (patched ? c->patch_values[p] : field(src, c->widths[b], at));
        }
    }
}

/* As the decimal kernel decodes one value. The powers are the same literals. */
static inline double decimal_value(int64_t q, unsigned mode, unsigned scale)
{
    static const double POW10[DEC_MAX_SCALE + 1] = {
        1.0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18,
    };
    static const double INV10[DEC_MAX_SCALE + 1] = {
        1.0, 0.1, 0.01, 0.001, 0.0001, 1e-5, 1e-6, 1e-7, 1e-8, 1e-9, 1e-10, 1e-11, 1e-12, 1e-13, 1e-14, 1e-15, 1e-16, 1e-17, 1e-18,
    };
    double x = (double)q;
    return mode == DEC_MODE_DIV ? x / POW10[scale] : mode == DEC_MODE_MUL ? x * INV10[scale] : x * POW10[scale];
}

static void gather_decimal(const dec_col *c, const uint32_t *idx, size_t m, uint64_t *out)
{
    for (size_t i = 0, stop; i < m; i = stop) {
        size_t b = idx[i] / BRW_BLOCK;
        const uint8_t *src = c->payload + c->offsets[b];
        stop = same_block(idx, i, m);
        if (c->modes[b] == DEC_MODE_RAW) {
            for (; i < stop; i++) memcpy(&out[i], src + idx[i] % BRW_BLOCK * 8, 8);
            continue;
        }
        if (stop - i >= MANY_DECIMALS) {
            uint64_t v[BRW_BLOCK];
            dec_col one = dec_view(c, b, brw_block_len(c->n, b));
            dec_decode(&one, (double *)v);
            for (; i < stop; i++) out[i] = v[idx[i] % BRW_BLOCK];
            continue;
        }
        size_t end = c->exc_ends[b + 1], p = first_patch(c->exc_pos, c->exc_ends[b], end, idx[i] % BRW_BLOCK);
        for (; i < stop; i++) {
            unsigned at = idx[i] % BRW_BLOCK;
            while (p < end && c->exc_pos[p] < at) p++;
            bool patched = p < end && c->exc_pos[p] == at;
            int64_t q = (int64_t)((uint64_t)c->bases[b] + field(src, c->widths[b], at));
            out[i] = patched ? c->exc_bits[p] : brw_f64_bits(decimal_value(q, c->modes[b], c->scales[b]));
        }
    }
}

static void gather_runs(const brw_node *nd, const uint32_t *idx, size_t m, uint64_t *out)
{
    const uint32_t *end = nd->u.rle.end, *first = nd->u.rle.first;
    size_t r = 0;
    for (size_t i = 0; i < m; i++) {
        size_t b = idx[i] / BRW_BLOCK;
        if (end[r] <= idx[i]) r = seek(end, brw_max(r + 1, first[b]), first[b + 1], idx[i] + 1);
        out[i] = nd->u.rle.val[r];
    }
}

static void gather_sparse(const brw_node *nd, const uint32_t *idx, size_t m, uint64_t *out)
{
    const uint32_t *pos = nd->u.sparse.pos, *first = nd->u.sparse.first;
    size_t e = 0;
    for (size_t i = 0; i < m; i++) {
        size_t b = idx[i] / BRW_BLOCK, stop = first[b + 1];
        e = seek(pos, brw_max(e, first[b]), stop, idx[i]);
        out[i] = e < stop && pos[e] == idx[i] ? nd->u.sparse.val[e] : nd->u.sparse.fill;
    }
}

void brw_num_gather(const brw_node *nd, const uint32_t *idx, size_t m, uint64_t *out)
{
    switch (nd->enc) {
    case BRW_ENC_CONST: fill(out, 8, 0, m, nd->u.cst.bits); return;
    case BRW_ENC_RAW: for (size_t i = 0; i < m; i++) out[i] = (uint64_t)brw_narrow_at(&nd->u.raw, idx[i]); return;
    case BRW_ENC_BITPACK: gather_packed(&nd->u.bp, idx, m, out); return;
    case BRW_ENC_DECIMAL: gather_decimal(&nd->u.dec, idx, m, out); return;
    case BRW_ENC_DICT:
        brw_num_gather(nd->kid[0], idx, m, out);
        for (size_t i = 0; i < m; i++) out[i] = nd->u.dict.val[out[i]];
        return;
    case BRW_ENC_RLE: gather_runs(nd, idx, m, out); return;
    case BRW_ENC_SPARSE: gather_sparse(nd, idx, m, out); return;
    case BRW_ENC_SCALE:
        brw_num_gather(nd->kid[0], idx, m, out);
        for (size_t i = 0; i < m; i++) out[i] = nd->u.scale.base + nd->u.scale.factor * out[i];
        return;
    case BRW_ENC_FP_SPLIT: {
        const uint16_t *s1 = nd->u.fp_split.s1;
        const uint32_t *s2 = nd->u.fp_split.s2;
        brw_num_gather(nd->kid[0], idx, m, out);
        for (size_t i = 0; i < m; i++) {
            uint32_t r = idx[i];
            out[i] = brw_fp_unkey((out[i] << 48) | ((uint64_t)s1[r] << 32) | s2[r]);
        }
        return;
    }
    }
}

/* ---- testers ---- */

/* So many separate ranges, or members of a set, are looked for one after the other. More of them
 * go to a hash table. */
#define MAX_RANGES 24

enum {
    T_ALL,        /* every value */
    T_RANGES,     /* lo[i] <= x <= hi[i] for some i, on the 64 bits as int64 */
    T_CMP,        /* a BRW_P_CMP or BRW_P_CMP2 on doubles */
    T_SET,        /* a large set */
    T_HITS        /* hit[x] != 0, for codes */
};
typedef struct {
    int kind;
    uint64_t inv;                  /* all ones to flip every answer */
    int nr;
    int64_t lo[MAX_RANGES], hi[MAX_RANGES];
    const brw_cpred *p;            /* CMP, SET */
    uint64_t *table;               /* SET: hash table of the bits of its members, or NULL */
    unsigned shift;
    bool has_zero;                 /* 0 marks a free slot, so it is kept apart */
    const uint8_t *hit;            /* HITS */
    size_t size;
} tester;

/* False when there is no room. A range that continues the last one extends it. */
static bool add_range(tester *t, int64_t lo, int64_t hi)
{
    if (lo > hi) return true;
    if (t->nr > 0 && lo > INT64_MIN && t->hi[t->nr - 1] == lo - 1) { t->hi[t->nr - 1] = hi; return true; }
    if (t->nr == MAX_RANGES) return false;
    t->lo[t->nr] = lo;
    t->hi[t->nr++] = hi;
    return true;
}

/* A float as an integer that keeps the order: the bits of its magnitude, negative for a negative
 * float. Both zeros are 0. NaNs lie outside +-F32_INF. A comparison then is a range of these
 * numbers, and that is one or two ranges of bit patterns, which packed blocks can test. */
#define F32_INF 0x7F800000
#define F32_END 0x7FFFFFFF

static double f32_at(int64_t key) { return brw_bits_f32(key < 0 ? 0x80000000u | (uint32_t)-key : (uint32_t)key); }

/* The first float that is not below c, or with `above` the first that is above it. */
static int64_t f32_first(double c, bool above)
{
    int64_t lo = -F32_INF, hi = F32_INF + 1;
    while (lo < hi) {
        int64_t mid = lo + (hi - lo) / 2;
        double x = f32_at(mid);
        if (x < c || (above && x == c)) lo = mid + 1; else hi = mid;
    }
    return lo;
}

typedef struct { int64_t lo, hi; } key_range;

/* The floats with x op c as one or two ranges. The NaNs belong to NE. */
static int f32_keys(int op, double c, key_range out[2])
{
    int64_t ge = isnan(c) ? 0 : f32_first(c, false), gt = isnan(c) ? 0 : f32_first(c, true);
    if (op == BRW_OP_NE) {
        out[0] = (key_range){ -F32_END, ge - 1 };
        out[1] = (key_range){ gt, F32_END };
        return 2;
    }
    if (isnan(c)) return 0;
    out[0] = op == BRW_OP_GT ? (key_range){ gt, F32_INF } : op == BRW_OP_GE ? (key_range){ ge, F32_INF }
           : op == BRW_OP_LT ? (key_range){ -F32_INF, ge - 1 } : op == BRW_OP_LE ? (key_range){ -F32_INF, gt - 1 }
           : (key_range){ ge, gt - 1 };
    return 1;
}

static void prepare_f32(tester *t, const brw_cpred *p)
{
    key_range a[2], b[2] = { { -F32_END, F32_END } };
    bool two = p->kind == BRW_P_CMP2, ne = !two && p->op1 == BRW_OP_NE;     /* one NE is EQ, flipped */
    int na = f32_keys(ne ? BRW_OP_EQ : p->op1, p->c1, a), nb = two ? f32_keys(p->op2, p->c2, b) : 1;
    if (ne) t->inv = ~t->inv;
    for (int i = 0; i < na; i++) {
        for (int j = 0; j < nb; j++) {
            int64_t lo = a[i].lo > b[j].lo ? a[i].lo : b[j].lo, hi = a[i].hi < b[j].hi ? a[i].hi : b[j].hi;
            if (lo > hi) continue;
            /* At most four ranges come of this, so there is room. */
            if (hi >= 0) add_range(t, lo > 0 ? lo : 0, hi);
            if (lo <= 0) add_range(t, INT64_C(0x80000000) + (hi < 0 ? -hi : 0), INT64_C(0x80000000) - lo);
        }
    }
}

/* The bit patterns in a node that are equal to a member of a set: two for a zero, none for a NaN
 * or for a double that no float is equal to. */
static int set_bits_of(int dom, uint64_t member, uint64_t out[2])
{
    out[0] = member;
    if (dom == BRW_DOM_I64) return 1;
    double c = brw_bits_f64(member);
    if (isnan(c)) return 0;
    if (dom == BRW_DOM_F32) {
        if (fabs(c) > FLT_MAX && !isinf(c)) return 0;
        float f = (float)c;
        uint32_t bits;
        if ((double)f != c) return 0;
        memcpy(&bits, &f, 4);
        out[0] = bits;
    }
    if (c != 0) return 1;
    out[0] = 0;
    out[1] = dom == BRW_DOM_F32 ? UINT64_C(1) << 31 : UINT64_C(1) << 63;
    return 2;
}

#define HASH_MUL UINT64_C(0x9E3779B97F4A7C15)

static void table_add(tester *t, uint64_t x)
{
    size_t mask = ((size_t)1 << (64 - t->shift)) - 1, i = x * HASH_MUL >> t->shift;
    if (x == 0) { t->has_zero = true; return; }
    while (t->table[i] && t->table[i] != x) i = (i + 1) & mask;
    t->table[i] = x;
}

static inline bool table_has(const tester *t, uint64_t x)
{
    size_t mask = ((size_t)1 << (64 - t->shift)) - 1, i = x * HASH_MUL >> t->shift;
    if (x == 0) return t->has_zero;
    while (t->table[i] && t->table[i] != x) i = (i + 1) & mask;
    return t->table[i] == x;
}

static bool set_as_ranges(tester *t, const brw_cpred *p)
{
    for (uint32_t i = 0; i < p->nset; i++) {
        uint64_t x[2];
        int k = set_bits_of(p->dom, p->set[i], x);
        for (int j = 0; j < k; j++) if (!add_range(t, (int64_t)x[j], (int64_t)x[j])) return false;
    }
    return true;
}

/* `n`: how many values will be tested. A table pays for itself only when there are enough. */
static void prepare_set(tester *t, const brw_cpred *p, size_t n)
{
    t->kind = T_RANGES;
    if (set_as_ranges(t, p)) return;
    t->kind = T_SET;
    t->p = p;
    if (p->dom == BRW_DOM_I64 && n < p->nset / 4) return;
    /* With many free slots almost every search ends at its first slot, and the processor guesses that well.
     * A table for more members would have more than 4 MB, for each thread. */
    size_t slots = (size_t)p->nset * (p->nset <= 32768 ? 8 : 2) + 4;
    unsigned bits = 6;
    while ((size_t)1 << bits < slots) bits++;
    if (!(t->table = calloc((size_t)1 << bits, 8))) return;      /* then the set itself is searched */
    t->shift = 64 - bits;
    for (uint32_t i = 0; i < p->nset; i++) {
        uint64_t x[2];
        int k = set_bits_of(p->dom, p->set[i], x);
        for (int j = 0; j < k; j++) table_add(t, x[j]);
    }
}

/* Call `release` when done. */
static void prepare(tester *t, const brw_cpred *p, size_t n)
{
    t->nr = 0;
    t->table = NULL;
    t->has_zero = false;
    t->p = p;
    t->inv = p->invert ? ONES : 0;
    switch (p->kind) {
    case BRW_P_RANGE: t->kind = T_RANGES; add_range(t, p->lo, p->hi); return;
    case BRW_P_SET: prepare_set(t, p, n); return;
    case BRW_P_CMP: case BRW_P_CMP2:
        if (p->dom == BRW_DOM_F64) { t->kind = T_CMP; return; }
        t->kind = T_RANGES;
        prepare_f32(t, p);
        return;
    default: t->kind = T_ALL; return;
    }
}

static void release(tester *t) { free(t->table); }

/* ---- testing plain values ---- */

/* The number of members of a sorted set below x. */
static size_t set_rank(const brw_cpred *p, int64_t x)
{
    const int64_t *set = (const int64_t *)p->set;
    size_t lo = 0, n = p->nset;
    while (n > 0) {
        size_t half = n / 2;
        bool below = set[lo + half] < x;
        lo += below ? half + 1 : 0;
        n = below ? n - half - 1 : half;
    }
    return lo;
}

static bool set_has(const tester *t, uint64_t x)
{
    const brw_cpred *p = t->p;
    if (t->table) return table_has(t, x);
    if (p->dom == BRW_DOM_I64) {
        size_t at = set_rank(p, (int64_t)x);
        return at < p->nset && p->set[at] == x;
    }
    for (uint32_t i = 0; i < p->nset; i++) {
        uint64_t bits[2];
        int k = set_bits_of(p->dom, p->set[i], bits);
        for (int j = 0; j < k; j++) if (bits[j] == x) return true;
    }
    return false;
}

/* Bits of the unsigned numbers in [lo, hi] among `groups` groups of w-bit fields, or of plain
 * 64-bit numbers for w = 0. None is above `most`. */
static void mask_unsigned(const void *src, unsigned w, size_t groups, uint64_t lo, uint64_t hi, uint64_t most, uint64_t *words)
{
    bp_ctx x = { .words = words };
    int op = BP_GT;
    if (lo == 0 && hi >= most) { memset(words, 0xFF, groups * GROUP_WORDS * 8); return; }
    if (hi >= most) x.thr = lo - 1;
    else if (lo == 0) { x.thr = hi; x.inv = ONES; }
    else if (lo == hi) { op = BP_EQ; x.thr = lo; }
    else { op = BP_RANGE; x.base = lo; x.thr = hi - lo; }
    if (w == 0) bp256_run_u64(src, groups, &x, op);
    else bp256_run(src, w, groups, &x, op);
}

/* Up to 1,024 plain values against the ranges, by whole groups. */
static void ranges_on_values(const tester *t, const uint64_t *v, size_t n, uint64_t *words)
{
    size_t whole = n / BP256_GROUP, rest = n % BP256_GROUP;
    uint64_t tail[BP256_GROUP], one[BRW_BLOCK_WORDS], last[GROUP_WORDS];
    if (rest) {
        memcpy(tail, v + whole * BP256_GROUP, rest * 8);
        memset(tail + rest, 0, (BP256_GROUP - rest) * 8);
    }
    memset(words, 0, brw_words(n) * 8);
    for (int r = 0; r < t->nr; r++) {
        /* x - lo <= hi - lo as unsigned numbers says lo <= x <= hi for signed ones. */
        uint64_t lo = (uint64_t)t->lo[r], span = (uint64_t)t->hi[r] - lo;
        bp_ctx x = { .base = lo, .thr = span ? span : lo, .words = one };
        if (span == ONES) { memset(words, 0xFF, brw_words(n) * 8); return; }
        bp256_run_u64(v, whole, &x, span ? BP_RANGE : BP_EQ);
        for (size_t i = 0; i < whole * GROUP_WORDS; i++) words[i] |= one[i];
        if (!rest) continue;
        x.words = last;
        bp256_run_u64(tail, 1, &x, span ? BP_RANGE : BP_EQ);
        for (size_t i = 0; i < brw_words(rest); i++) words[whole * GROUP_WORDS + i] |= last[i];
    }
}

static inline void clear_tail(uint64_t *words, size_t n)
{
    if (n % 64) words[n / 64] &= ONES >> (64 - n % 64);
}

/* Up to 1,024 plain values. Zeros above n. */
static void test_values(const tester *t, const uint64_t *v, size_t n, uint64_t *words)
{
    size_t nw = brw_words(n);
    switch (t->kind) {
    case T_ALL: memset(words, 0xFF, nw * 8); break;
    case T_RANGES: ranges_on_values(t, v, n, words); break;
    case T_CMP:
        if (t->p->kind == BRW_P_CMP) bm_cmp_scalar_f64((const double *)v, words, n, t->p->op1, t->p->c1);
        else bm_cmp_range_f64((const double *)v, words, n, t->p->op1, t->p->c1, t->p->op2, t->p->c2, BM_OP_AND);
        break;
    default:
        for (size_t i = 0; i < nw; i++) {
            uint64_t w = 0;
            size_t k = brw_min(n - i * 64, 64);
            if (t->kind == T_HITS) for (size_t j = 0; j < k; j++) w |= (uint64_t)(t->hit[v[i * 64 + j]] != 0) << j;
            else for (size_t j = 0; j < k; j++) w |= (uint64_t)set_has(t, v[i * 64 + j]) << j;
            words[i] = w;
        }
    }
    if (t->inv) for (size_t i = 0; i < nw; i++) words[i] = ~words[i];
    clear_tail(words, n);
}

static bool test_one(const tester *t, uint64_t v)
{
    uint64_t w;
    test_values(t, &v, 1, &w);
    return w;
}

void brw_num_test(const brw_cpred *p, const uint64_t *v, size_t n, uint64_t *words)
{
    tester t;
    prepare(&t, p, n);
    for (size_t i = 0; i < n; i += BRW_BLOCK) test_values(&t, v + i, brw_min(n - i, BRW_BLOCK), words + i / 64);
    release(&t);
}

/* ---- testing nodes ---- */

static void set_all(uint64_t *words, size_t rows, bool on)
{
    memset(words, on ? 0xFF : 0, brw_words(rows) * 8);
    clear_tail(words, rows);
}

/* By bytes: neighbours in one word would wait for each other's store. */
static inline void put_bit(uint64_t *words, size_t at, bool on)
{
    uint8_t *byte = (uint8_t *)words + at / 8;
    *byte = (uint8_t)((*byte & ~(1u << at % 8)) | (unsigned)on << at % 8);
}

static inline bool in_ranges(const tester *t, int64_t x)
{
    bool in = false;
    for (int r = 0; r < t->nr; r++) in |= t->lo[r] <= x && x <= t->hi[r];
    return in;
}

/* Bits of the values base + field that lie in [lo, hi]. */
static void mask_fields(const uint8_t *src, unsigned w, size_t groups, int64_t base, int64_t lo, int64_t hi, uint64_t *words)
{
    uint64_t most = bp256_mask(w), from = lo <= base ? 0 : (uint64_t)lo - (uint64_t)base;
    if (hi < base || from > most) { memset(words, 0, groups * GROUP_WORDS * 8); return; }
    mask_unsigned(src, w, groups, from, (uint64_t)hi - (uint64_t)base, most, words);
}

/* One packed block against the ranges, without `inv`. The bounds of the block decide a range when
 * they can. Writes whole groups, with any bits past the last row. A DELTA block has to be decoded,
 * and one with wide fields is, when that saves unpacking them once for each range. */
static void ranges_on_block(const tester *t, const bp_col *c, size_t b, uint64_t *words)
{
    size_t count = brw_block_len(c->n, b), groups = bp256_groups(count);
    int64_t mn = c->mins[b], mx = c->maxs[b], base = c->bases[b];
    bool plain = c->modes[b] == BP_MODE_DELTA || (c->widths[b] > 32 && t->nr > 1);
    uint64_t above[BRW_BLOCK], other[BRW_BLOCK_WORDS];
    int done = 0;
    for (int r = 0; r < t->nr; r++) {
        int64_t lo = t->lo[r], hi = t->hi[r];
        if (hi < mn || lo > mx) continue;
        if (lo <= mn && mx <= hi) { memset(words, 0xFF, groups * GROUP_WORDS * 8); return; }
        if (hi >= mx) hi = INT64_MAX;        /* one bound is quicker to test than two */
        uint64_t *to = done ? other : words;
        if (plain) {
            /* Values minus the block's minimum are unsigned numbers in the order of the values. */
            if (!done) {
                int64_t shifted = (int64_t)((uint64_t)base - (uint64_t)mn);
                bp_col one = bp_view(c, b, count);
                one.bases = &shifted;
                bp_decode(&one, BP_INT64, above);
                memset(above + count, 0, (groups * BP256_GROUP - count) * 8);
            }
            mask_unsigned(above, 0, groups, lo <= mn ? 0 : (uint64_t)lo - (uint64_t)mn, (uint64_t)hi - (uint64_t)mn,
                          (uint64_t)mx - (uint64_t)mn, to);
        } else {
            mask_fields(c->payload + c->offsets[b], c->widths[b], groups, base, lo, hi, to);
        }
        if (done) for (size_t i = 0; i < groups * GROUP_WORDS; i++) words[i] |= other[i];
        done++;
    }
    if (!done) { memset(words, 0, groups * GROUP_WORDS * 8); return; }
    if (plain) return;
    for (size_t p = c->patch_ends[b]; p < c->patch_ends[b + 1]; p++)
        put_bit(words, c->patch_at[p], in_ranges(t, (int64_t)((uint64_t)base + c->patch_values[p])));
}

/* A block against a large set. When it is sorted, the bounds of the block may leave few members
 * of it, or none. */
static void set_on_block(const tester *t, const bp_col *c, size_t b, uint64_t *words)
{
    size_t count = brw_block_len(c->n, b);
    if (t->p->dom == BRW_DOM_I64) {
        size_t from = set_rank(t->p, c->mins[b]), to = from;
        while (to < t->p->nset && to - from <= MAX_RANGES && (int64_t)t->p->set[to] <= c->maxs[b]) to++;
        if (to - from <= MAX_RANGES) {
            tester few = { .kind = T_RANGES };
            for (size_t i = from; i < to; i++) add_range(&few, (int64_t)t->p->set[i], (int64_t)t->p->set[i]);
            ranges_on_block(&few, c, b, words);
            return;
        }
    }
    uint64_t v[BRW_BLOCK];
    bp_col one = bp_view(c, b, count);
    bp_decode(&one, BP_INT64, v);
    tester plain = *t;
    plain.inv = 0;
    test_values(&plain, v, count, words);
}

static void mask_packed(const tester *t, const bp_col *c, size_t b0, size_t nb, uint64_t *words)
{
    for (size_t b = b0; b < b0 + nb; b++, words += BRW_BLOCK_WORDS) {
        size_t count = brw_block_len(c->n, b), nw = brw_words(count);
        uint64_t part[BRW_BLOCK_WORDS], *to = count == BRW_BLOCK ? words : part;
        if (t->kind == T_RANGES) ranges_on_block(t, c, b, to);
        else set_on_block(t, c, b, to);
        if (t->inv) for (size_t i = 0; i < nw; i++) to[i] = ~to[i];
        clear_tail(to, count);
        if (to == part) memcpy(words, part, nw * 8);
    }
}

/* An array of offsets of 1, 2 or 4 bytes is a FOR block of any length, except that its last group
 * may stop short. */
static void ranges_on_offsets(const tester *t, const brw_narrow *v, size_t from, size_t rows, uint64_t *words)
{
    unsigned w = v->width * 8;
    const uint8_t *src = v->data + from * v->width;
    size_t whole = rows / BP256_GROUP, rest = rows % BP256_GROUP;
    uint64_t tail[BP256_GROUP / 2] = { 0 }, one[BRW_BLOCK_WORDS];
    if (rest) memcpy(tail, src + whole * BP256_GROUP * v->width, rest * v->width);
    memset(words, 0, brw_words(rows) * 8);
    for (int r = 0; r < t->nr; r++) {
        for (size_t g = 0; g < whole; g += 4) {
            size_t k = brw_min(whole - g, 4);
            mask_fields(src + g * 32 * w, w, k, v->base, t->lo[r], t->hi[r], one);
            for (size_t i = 0; i < k * GROUP_WORDS; i++) words[g * GROUP_WORDS + i] |= one[i];
        }
        if (!rest) continue;
        mask_fields((const uint8_t *)tail, w, 1, v->base, t->lo[r], t->hi[r], one);
        for (size_t i = 0; i < brw_words(rest); i++) words[whole * GROUP_WORDS + i] |= one[i];
    }
    if (t->inv) for (size_t i = 0; i < brw_words(rows); i++) words[i] = ~words[i];
    clear_tail(words, rows);
}

/* Decode, then test: for what the packed form does not help with. */
static void mask_decoded(const brw_node *nd, const tester *t, size_t b0, size_t nb, uint64_t *words)
{
    for (size_t b = b0; b < b0 + nb; b++, words += BRW_BLOCK_WORDS) {
        uint64_t v[BRW_BLOCK];
        brw_num_decode(nd, b, 1, v);
        test_values(t, v, brw_block_len(nd->n, b), words);
    }
}

/* Entries that the kernel for uint16 codes can look up with vector instructions. For a larger
 * dictionary it is quicker to fetch a byte for each row and pack those. */
#define KERNEL_ENTRIES 1024

static void codes_against_hits(const uint8_t *codes, const tester *t, size_t rows, uint64_t *words)
{
    const uint16_t *wide = (const uint16_t *)(const void *)codes;
    if (code_width(t->size) == 1) dict_cmp_bitmask_u8(codes, t->hit, t->size, words, rows);
    else if (t->size <= KERNEL_ENTRIES) dict_cmp_bitmask_u16(wide, t->hit, t->size, words, rows);
    else {
        uint8_t bytes[BATCH * BRW_BLOCK];
        dict_mat_u16_1B(wide, t->hit, bytes, rows);
        bm_pack(bytes, words, rows);
    }
}

/* Codes that match by a table: unpacked to uint8 or uint16 for the dictionary kernels. */
static void mask_hits(const brw_node *nd, const tester *t, size_t b0, size_t nb, uint64_t *words)
{
    for (size_t b = b0; b < b0 + nb; b += BATCH, words += BATCH * BRW_BLOCK_WORDS) {
        size_t k = brw_min(b0 + nb - b, BATCH), rows = rows_of(nd, b, k);
        uint8_t codes[BATCH * BRW_BLOCK * 2] __attribute__((aligned(64)));
        decode(nd, b, k, code_width(t->size), codes);
        codes_against_hits(codes, t, rows, words);
        if (t->inv) for (size_t i = 0; i < brw_words(rows); i++) words[i] = ~words[i];
        clear_tail(words, rows);
    }
}

static void mask_decimal(const brw_node *nd, const tester *t, size_t b0, size_t nb, uint64_t *words)
{
    size_t rows = rows_of(nd, b0, nb);
    if (t->kind == T_CMP) {
        dec_col v = dec_view(&nd->u.dec, b0, rows);
        const brw_cpred *p = t->p;
        if (p->kind == BRW_P_CMP) dec_cmp_bitmask_f64(&v, p->op1, p->c1, words);
        else dec_cmp_range_f64(&v, p->op1, p->c1, p->op2, p->c2, BM_OP_AND, words);
        if (t->inv) for (size_t i = 0; i < brw_words(rows); i++) words[i] = ~words[i];
        if (t->inv) clear_tail(words, rows);
        return;
    }
    mask_decoded(nd, t, b0, nb, words);
}

/* The runs from the first of block b0 to the last of block b0 + nb - 1. */
static void mask_runs(const brw_node *nd, const tester *t, size_t b0, size_t nb, uint64_t *words)
{
    const uint32_t *end = nd->u.rle.end;
    size_t rows = rows_of(nd, b0, nb), from = b0 * BRW_BLOCK, r = nd->u.rle.first[b0], stop = nd->u.rle.first[b0 + nb] + 1;
    memset(words, 0, brw_words(rows) * 8);
    for (size_t k; r < stop; r += k) {
        uint64_t hit[BRW_BLOCK_WORDS + 1] = { 0 };      /* one more word ends the last run of ones */
        k = brw_min(stop - r, BRW_BLOCK);
        test_values(t, nd->u.rle.val + r, k, hit);
        for (size_t i = 0; i < k;) {
            uint64_t w = hit[i / 64] >> i % 64;
            if (w == 0) { i = (i / 64 + 1) * 64; continue; }
            i += (size_t)__builtin_ctzll(w);
            /* Runs that follow each other and all match are one range of rows. */
            size_t j = i;
            while ((w = ~(hit[j / 64] >> j % 64)) << j % 64 == 0) j = (j / 64 + 1) * 64;
            j += (size_t)__builtin_ctzll(w);
            size_t a = r + i > 0 ? end[r + i - 1] : 0, z = end[r + j - 1];
            brw_set_bits(words, brw_max(a, from) - from, brw_min(z, from + rows) - from);
            i = j;
        }
    }
}

static void mask_sparse(const brw_node *nd, const tester *t, size_t b0, size_t nb, uint64_t *words)
{
    size_t from = b0 * BRW_BLOCK, e = nd->u.sparse.first[b0], stop = nd->u.sparse.first[b0 + nb];
    set_all(words, rows_of(nd, b0, nb), test_one(t, nd->u.sparse.fill));
    for (size_t k; e < stop; e += k) {
        uint64_t hit[BRW_BLOCK_WORDS];
        k = brw_min(stop - e, BRW_BLOCK);
        test_values(t, nd->u.sparse.val + e, k, hit);
        for (size_t i = 0; i < k; i++) put_bit(words, nd->u.sparse.pos[e + i] - from, hit[i / 64] >> i % 64 & 1);
    }
}

/* Blocks that are all wanted. */
static void mask_span(const brw_node *nd, const tester *t, size_t b0, size_t nb, uint64_t *words)
{
    size_t rows = rows_of(nd, b0, nb);
    if (t->kind == T_ALL || (t->kind == T_RANGES && t->nr == 0)) {
        set_all(words, rows, (t->kind == T_ALL) != (t->inv != 0));
        return;
    }
    switch (nd->enc) {
    case BRW_ENC_CONST: set_all(words, rows, test_one(t, nd->u.cst.bits)); return;
    case BRW_ENC_RAW:
        if (t->kind == T_HITS) mask_hits(nd, t, b0, nb, words);
        else if (t->kind == T_RANGES && nd->u.raw.width > 0 && nd->u.raw.width < 8)
            ranges_on_offsets(t, &nd->u.raw, b0 * BRW_BLOCK, rows, words);
        else if (nd->u.raw.width == 8) {
            const uint64_t *v = wide_values(nd) + b0 * BRW_BLOCK;
            for (size_t i = 0; i < rows; i += BRW_BLOCK) test_values(t, v + i, brw_min(rows - i, BRW_BLOCK), words + i / 64);
        } else mask_decoded(nd, t, b0, nb, words);
        return;
    case BRW_ENC_BITPACK:
        if (t->kind == T_HITS) mask_hits(nd, t, b0, nb, words);
        else mask_packed(t, &nd->u.bp, b0, nb, words);
        return;
    case BRW_ENC_DECIMAL: mask_decimal(nd, t, b0, nb, words); return;
    case BRW_ENC_RLE: mask_runs(nd, t, b0, nb, words); return;
    case BRW_ENC_SPARSE: mask_sparse(nd, t, b0, nb, words); return;
    /* A large set on a SCALE, or a DICT when mask_dict had no memory. */
    default: mask_decoded(nd, t, b0, nb, words); return;
    }
}

/* Each call of a decimal comparison first turns the constant into a scaled integer, which takes as
 * long as some blocks do. So a gap of fewer blocks than this is compared as well. */
#define DECIMAL_GAP 8

static inline bool wanted(const uint64_t *sel, size_t rows, size_t b)
{
    uint64_t any = 0;
    for (size_t i = b * BRW_BLOCK_WORDS; i < brw_min(brw_words(rows), (b + 1) * BRW_BLOCK_WORDS); i++) any |= sel[i];
    return any != 0;
}

static bool mask_dict(const brw_node *nd, const tester *t, size_t b0, size_t nb, const uint64_t *sel, uint64_t *words);

/* The quotients of the values in the ranges. No value is below the base, and none wraps around. */
static void scaled_ranges(const brw_node *nd, const tester *t, tester *out)
{
    int64_t base = (int64_t)nd->u.scale.base;
    uint64_t f = nd->u.scale.factor;
    *out = (tester){ .kind = T_RANGES, .inv = t->inv };
    for (int r = 0; r < t->nr; r++) {
        if (t->hi[r] < base) continue;
        uint64_t from = t->lo[r] <= base ? 0 : (uint64_t)t->lo[r] - (uint64_t)base, to = (uint64_t)t->hi[r] - (uint64_t)base;
        from = from / f + (from % f != 0);
        to /= f;
        if (from <= to) add_range(out, (int64_t)from, (int64_t)to);      /* never more ranges than before */
    }
}

static void mask_fp_split(const brw_node *nd, const tester *t, size_t b0, size_t nb, const uint64_t *sel, uint64_t *words);

static void mask_node(const brw_node *nd, const tester *t, size_t b0, size_t nb, const uint64_t *sel, uint64_t *words)
{
    if (nd->enc == BRW_ENC_FP_SPLIT && t->kind != T_ALL) {
        mask_fp_split(nd, t, b0, nb, sel, words);
        return;
    }
    if (nd->enc == BRW_ENC_DICT && t->kind != T_ALL && mask_dict(nd, t, b0, nb, sel, words)) return;
    if (nd->enc == BRW_ENC_SCALE && t->kind == T_RANGES) {
        tester quotients;
        scaled_ranges(nd, t, &quotients);
        mask_node(nd->kid[0], &quotients, b0, nb, sel, words);
        return;
    }
    if (!sel) { mask_span(nd, t, b0, nb, words); return; }
    size_t rows = rows_of(nd, b0, nb), gap = nd->enc == BRW_ENC_DECIMAL ? DECIMAL_GAP : 1;
    memset(words, 0, brw_words(rows) * 8);
    for (size_t b = 0, end; b < nb; b = end) {
        end = b + 1;
        if (!wanted(sel, rows, b)) continue;
        for (size_t i = end; i < nb && i < end + gap; i++) if (wanted(sel, rows, i)) end = i + 1;
        mask_span(nd, t, b0 + b, end - b, words + b * BRW_BLOCK_WORDS);
        for (size_t i = b + 1; gap > 1 && i < end; i++)
            if (!wanted(sel, rows, i)) memset(words + i * BRW_BLOCK_WORDS, 0, BRW_BLOCK_WORDS * 8);
    }
}

/* ---- testing fp_split nodes ---- */

static void fp_split_key_span(double c, uint64_t *lo, uint64_t *hi)
{
    if (c == 0.0) { *lo = FP_K_NEG_ZERO; *hi = FP_K_POS_ZERO; }
    else { *lo = *hi = brw_fp_key(brw_f64_bits(c)); }
}

static void fp_split_interval(const brw_cpred *p, uint64_t *lo, uint64_t *hi, bool *inv)
{
    if (p->kind == BRW_P_CMP2) {
        uint64_t a_lo, a_hi, b_lo, b_hi;
        fp_split_key_span(p->c1, &a_lo, &a_hi);
        fp_split_key_span(p->c2, &b_lo, &b_hi);
        *lo = a_lo;
        *hi = b_hi;
        *inv = p->invert != 0;
        return;
    }
    uint64_t c_lo, c_hi;
    fp_split_key_span(p->c1, &c_lo, &c_hi);
    *inv = (p->op1 == BRW_OP_NE) ^ (p->invert != 0);
    switch (p->op1) {
    case BRW_OP_GT: *lo = c_hi + 1; *hi = FP_K_POS_INF; break;
    case BRW_OP_GE: *lo = c_lo; *hi = FP_K_POS_INF; break;
    case BRW_OP_LT: *lo = FP_K_NEG_INF; *hi = c_lo - 1; break;
    case BRW_OP_LE: *lo = FP_K_NEG_INF; *hi = c_hi; break;
    default: *lo = c_lo; *hi = c_hi; break;
    }
}

static void fp_split_linear_block(const brw_node *nd, size_t b, uint64_t lo, uint64_t hi, uint64_t *out)
{
    size_t count = brw_block_len(nd->n, b), row0 = b * BRW_BLOCK, nw = brw_words(count);
    uint16_t s0[BRW_BLOCK];
    const uint16_t *s1 = nd->u.fp_split.s1 + row0;
    const uint32_t *s2 = nd->u.fp_split.s2 + row0;
    uint64_t span = hi - lo;
    brw_num_decode_narrow(nd->kid[0], b, 1, 2, s0);
    for (size_t i = 0; i < nw; i++) {
        uint64_t w = 0;
        size_t k = brw_min(count - i * 64, 64);
        for (size_t j = 0; j < k; j++) {
            size_t r = i * 64 + j;
            uint64_t u = ((uint64_t)s0[r] << 48) | ((uint64_t)s1[r] << 32) | s2[r];
            w |= (uint64_t)(u - lo <= span) << j;
        }
        out[i] = w;
    }
}

/* mode 0: same bucket (lo <= u <= hi), mode 1: lo bucket (u >= lo), mode 2: hi bucket (u <= hi). */
static void fp_split_resolve_ties(const brw_node *nd, size_t b, const uint64_t *ties, int mode,
                                  uint16_t lo_mid, uint32_t lo_low, uint16_t hi_mid, uint32_t hi_low, uint64_t *dst)
{
    size_t count = brw_block_len(nd->n, b), row0 = b * BRW_BLOCK, nw = brw_words(count);
    const uint16_t *s1 = nd->u.fp_split.s1 + row0;
    const uint32_t *s2 = nd->u.fp_split.s2 + row0;
    for (size_t i = 0; i < nw; i++) {
        uint64_t m = ties[i], hit = 0;
        for (; m; m &= m - 1) {
            size_t bit = (size_t)__builtin_ctzll(m), r = i * 64 + bit;
            uint16_t mid = s1[r];
            bool ok;
            if (mode == 1) ok = mid > lo_mid || (mid == lo_mid && s2[r] >= lo_low);
            else if (mode == 2) ok = mid < hi_mid || (mid == hi_mid && s2[r] <= hi_low);
            else {
                if (mid < lo_mid || mid > hi_mid) ok = false;
                else if (mid > lo_mid && mid < hi_mid) ok = true;
                else {
                    uint32_t low = s2[r];
                    ok = (mid > lo_mid || low >= lo_low) && (mid < hi_mid || low <= hi_low);
                }
            }
            hit |= (uint64_t)ok << bit;
        }
        dst[i] |= hit;
    }
}

static void fp_split_invert_batch(uint64_t *words, size_t nb, size_t total_rows, size_t b0, size_t n, const uint64_t *sel)
{
    for (size_t b = 0; b < nb; b++) {
        if (sel && !wanted(sel, total_rows, b)) continue;
        size_t count = brw_block_len(n, b0 + b), nw = brw_words(count);
        uint64_t *w = words + b * BRW_BLOCK_WORDS;
        for (size_t i = 0; i < nw; i++) w[i] = ~w[i];
        clear_tail(w, count);
    }
}

static void mask_fp_split_interval(const brw_node *nd, uint64_t lo, uint64_t hi, bool inv,
                                   size_t b0, size_t nb, const uint64_t *sel, uint64_t *words)
{
    size_t rows = rows_of(nd, b0, nb);
    if (lo > hi) {
        for (size_t b = 0; b < nb; b++) {
            uint64_t *dst = words + b * BRW_BLOCK_WORDS;
            size_t count = brw_block_len(nd->n, b0 + b);
            if (sel && !wanted(sel, rows, b)) { memset(dst, 0, brw_words(count) * 8); continue; }
            set_all(dst, count, inv);
        }
        return;
    }
    uint32_t lo_hi = (uint32_t)(lo >> 48), hi_hi = (uint32_t)(hi >> 48);
    uint16_t lo_mid = (uint16_t)(lo >> 32), hi_mid = (uint16_t)(hi >> 32);
    uint32_t lo_low = (uint32_t)lo, hi_low = (uint32_t)hi;
    int32_t pass_lo = (lo & FP_LO48) == 0 ? (int32_t)lo_hi : (int32_t)lo_hi + 1;
    int32_t pass_hi = (hi & FP_LO48) == FP_LO48 ? (int32_t)hi_hi : (int32_t)hi_hi - 1;
    bool has_pass = pass_lo <= pass_hi;
    bool same_bucket = lo_hi == hi_hi;
    bool need_lo = same_bucket ? !has_pass : (lo & FP_LO48) != 0;
    bool need_hi = !same_bucket && (hi & FP_LO48) != FP_LO48;

    brw_cpred pass_p = { .dom = BRW_DOM_I64, .kind = BRW_P_RANGE, .lo = pass_lo, .hi = pass_hi };
    brw_cpred lo_p = { .dom = BRW_DOM_I64, .kind = BRW_P_RANGE, .lo = (int64_t)lo_hi, .hi = (int64_t)lo_hi };
    brw_cpred hi_p = { .dom = BRW_DOM_I64, .kind = BRW_P_RANGE, .lo = (int64_t)hi_hi, .hi = (int64_t)hi_hi };

    for (size_t off = 0; off < nb; off += BATCH) {
        size_t k = brw_min(nb - off, BATCH), blk = b0 + off;
        size_t batch_rows = rows_of(nd, blk, k);
        const uint64_t *bsel = sel ? sel + off * BRW_BLOCK_WORDS : NULL;
        uint64_t *bw = words + off * BRW_BLOCK_WORDS;
        int64_t s0_min, s0_max;
        brw_num_bounds(nd->kid[0], blk, k, &s0_min, &s0_max);
        if (s0_max < (int64_t)lo_hi || s0_min > (int64_t)hi_hi) {
            for (size_t b = 0; b < k; b++) {
                uint64_t *dst = bw + b * BRW_BLOCK_WORDS;
                size_t count = brw_block_len(nd->n, blk + b);
                if (bsel && !wanted(bsel, batch_rows, b)) { memset(dst, 0, brw_words(count) * 8); continue; }
                set_all(dst, count, inv);
            }
            continue;
        }
        if (has_pass && s0_min >= pass_lo && s0_max <= pass_hi) {
            for (size_t b = 0; b < k; b++) {
                uint64_t *dst = bw + b * BRW_BLOCK_WORDS;
                size_t count = brw_block_len(nd->n, blk + b);
                if (bsel && !wanted(bsel, batch_rows, b)) { memset(dst, 0, brw_words(count) * 8); continue; }
                set_all(dst, count, !inv);
            }
            continue;
        }

        if (has_pass) brw_num_mask(nd->kid[0], &pass_p, blk, k, bsel, bw);
        else memset(bw, 0, brw_words(batch_rows) * 8);

        bool check_lo = need_lo && s0_min <= (int64_t)lo_hi && s0_max >= (int64_t)lo_hi;
        bool check_hi = need_hi && s0_min <= (int64_t)hi_hi && s0_max >= (int64_t)hi_hi;
        if (check_lo || check_hi) {
            uint64_t ties[BATCH * BRW_BLOCK_WORDS], ties2[BATCH * BRW_BLOCK_WORDS];
            if (check_lo) brw_num_mask(nd->kid[0], &lo_p, blk, k, bsel, ties);
            if (check_hi) brw_num_mask(nd->kid[0], &hi_p, blk, k, bsel, ties2);
            for (size_t b = 0; b < k; b++) {
                if (bsel && !wanted(bsel, batch_rows, b)) continue;
                size_t count = brw_block_len(nd->n, blk + b);
                uint64_t *dst = bw + b * BRW_BLOCK_WORDS;
                uint64_t *t1 = ties + b * BRW_BLOCK_WORDS, *t2 = ties2 + b * BRW_BLOCK_WORDS;
                size_t n1 = check_lo ? bm_count(t1, count) : 0;
                size_t n2 = check_hi ? bm_count(t2, count) : 0;
                if (n1 == 0 && n2 == 0) continue;
                if (n1 + n2 >= count / 4) {
                    fp_split_linear_block(nd, blk + b, lo, hi, dst);
                    continue;
                }
                if (n1) fp_split_resolve_ties(nd, blk + b, t1, same_bucket ? 0 : 1, lo_mid, lo_low, hi_mid, hi_low, dst);
                if (n2) fp_split_resolve_ties(nd, blk + b, t2, 2, lo_mid, lo_low, hi_mid, hi_low, dst);
            }
        }
        if (inv) fp_split_invert_batch(bw, k, batch_rows, blk, nd->n, bsel);
    }
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static bool u64_sorted_has(const uint64_t *keys, size_t n, uint64_t x)
{
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (keys[mid] < x) lo = mid + 1;
        else if (keys[mid] > x) hi = mid;
        else return true;
    }
    return false;
}

static bool u64_sorted_has_top32(const uint64_t *keys, size_t n, uint32_t top32)
{
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        uint32_t k = (uint32_t)(keys[mid] >> 32);
        if (k < top32) lo = mid + 1;
        else if (k > top32) hi = mid;
        else return true;
    }
    return false;
}

static void mask_fp_split_set(const brw_node *nd, const tester *t, size_t b0, size_t nb, const uint64_t *sel, uint64_t *words)
{
    const brw_cpred *p = t->p;
    size_t rows = rows_of(nd, b0, nb);
    size_t cap = (size_t)p->nset * 2;
    uint64_t kbuf[64], hbuf[64];
    uint64_t *keys = cap <= 64 ? kbuf : malloc(cap * 8);
    uint64_t *heads = cap <= 64 ? hbuf : malloc(cap * 8);
    if (!keys || !heads) {
        if (keys != kbuf) free(keys);
        if (heads != hbuf) free(heads);
        mask_decoded(nd, t, b0, nb, words);
        return;
    }
    size_t nkeys = 0;
    for (uint32_t i = 0; i < p->nset; i++) {
        double c = brw_bits_f64(p->set[i]);
        if (isnan(c)) continue;
        if (c == 0.0) { keys[nkeys++] = FP_K_NEG_ZERO; keys[nkeys++] = FP_K_POS_ZERO; }
        else keys[nkeys++] = brw_fp_key(p->set[i]);
    }
    if (nkeys == 0) {
        if (keys != kbuf) free(keys);
        if (heads != hbuf) free(heads);
        for (size_t b = 0; b < nb; b++) {
            uint64_t *dst = words + b * BRW_BLOCK_WORDS;
            size_t count = brw_block_len(nd->n, b0 + b);
            if (sel && !wanted(sel, rows, b)) { memset(dst, 0, brw_words(count) * 8); continue; }
            set_all(dst, count, t->inv != 0);
        }
        return;
    }
    qsort(keys, nkeys, 8, cmp_u64);
    size_t u = 1;
    for (size_t i = 1; i < nkeys; i++) if (keys[i] != keys[u - 1]) keys[u++] = keys[i];
    nkeys = u;

    size_t nheads = 0;
    for (size_t i = 0; i < nkeys; i++) {
        uint64_t h = keys[i] >> 48;
        if (nheads == 0 || h != heads[nheads - 1]) heads[nheads++] = h;
    }
    brw_cpred head_p = { .dom = BRW_DOM_I64 };
    if (heads[nheads - 1] - heads[0] == nheads - 1) {
        head_p.kind = BRW_P_RANGE;
        head_p.lo = (int64_t)heads[0];
        head_p.hi = (int64_t)heads[nheads - 1];
    } else {
        head_p.kind = BRW_P_SET;
        head_p.nset = (uint32_t)nheads;
        head_p.set = heads;
    }
    brw_num_mask(nd->kid[0], &head_p, b0, nb, sel, words);

    const uint16_t *s1 = nd->u.fp_split.s1;
    const uint32_t *s2 = nd->u.fp_split.s2;
    for (size_t b = 0; b < nb; b++) {
        if (sel && !wanted(sel, rows, b)) continue;
        size_t blk = b0 + b, count = brw_block_len(nd->n, blk), nw = brw_words(count), row0 = blk * BRW_BLOCK;
        uint64_t *dst = words + b * BRW_BLOCK_WORDS;
        if (bm_any(dst, count)) {
            uint16_t s0[BRW_BLOCK];
            if (nheads > 1) brw_num_decode_narrow(nd->kid[0], blk, 1, 2, s0);
            uint16_t only = (uint16_t)heads[0];
            for (size_t i = 0; i < nw; i++) {
                uint64_t m = dst[i], hit = 0;
                for (; m; m &= m - 1) {
                    size_t bit = (size_t)__builtin_ctzll(m), at = i * 64 + bit, r = row0 + at;
                    uint32_t top32 = ((uint32_t)(nheads > 1 ? s0[at] : only) << 16) | s1[r];
                    if (!u64_sorted_has_top32(keys, nkeys, top32)) continue;
                    uint64_t key = ((uint64_t)top32 << 32) | s2[r];
                    if (u64_sorted_has(keys, nkeys, key)) hit |= UINT64_C(1) << bit;
                }
                dst[i] = hit;
            }
        }
        if (t->inv) {
            for (size_t i = 0; i < nw; i++) dst[i] = ~dst[i];
            clear_tail(dst, count);
        }
    }
    if (keys != kbuf) free(keys);
    if (heads != hbuf) free(heads);
}

static void mask_fp_split(const brw_node *nd, const tester *t, size_t b0, size_t nb, const uint64_t *sel, uint64_t *words)
{
    const brw_cpred *p = t->p;
    if (p->kind == BRW_P_SET) {
        mask_fp_split_set(nd, t, b0, nb, sel, words);
        return;
    }
    if (p->kind == BRW_P_CMP && isnan(p->c1)) {
        mask_fp_split_interval(nd, 1, 0, (p->op1 == BRW_OP_NE) ^ (p->invert != 0), b0, nb, sel, words);
        return;
    }
    if (p->kind == BRW_P_CMP2 && (p->op1 != BRW_OP_GE || p->op2 != BRW_OP_LE || isnan(p->c1) || isnan(p->c2))) {
        size_t rows = rows_of(nd, b0, nb);
        if (!sel) { mask_decoded(nd, t, b0, nb, words); return; }
        memset(words, 0, brw_words(rows) * 8);
        for (size_t b = 0; b < nb; b++)
            if (wanted(sel, rows, b)) mask_decoded(nd, t, b0 + b, 1, words + b * BRW_BLOCK_WORDS);
        return;
    }
    uint64_t lo, hi;
    bool inv;
    fp_split_interval(p, &lo, &hi, &inv);
    mask_fp_split_interval(nd, lo, hi, inv, b0, nb, sel, words);
}

/* ---- testing dictionaries ---- */

/* The number of entries of a sorted dictionary below x. */
static size_t dict_rank(const brw_node *nd, uint64_t x)
{
    uint64_t sign = nd->cls == BRW_CLS_I64 ? UINT64_C(1) << 63 : 0;      /* int64 or the bits of doubles */
    size_t lo = 0, n = nd->u.dict.size;
    while (n > 0) {
        size_t half = n / 2;
        bool below = (nd->u.dict.val[lo + half] ^ sign) < (x ^ sign);
        lo += below ? half + 1 : 0;
        n = below ? n - half - 1 : half;
    }
    return lo;
}

/* Codes of the entries in the ranges. */
static void code_ranges(const brw_node *nd, const tester *t, tester *codes)
{
    const uint64_t *val = nd->u.dict.val;
    *codes = (tester){ .kind = T_RANGES, .inv = t->inv };
    for (int r = 0; r < t->nr; r++) {
        size_t from = dict_rank(nd, (uint64_t)t->lo[r]), to = dict_rank(nd, (uint64_t)t->hi[r]);
        if (to < nd->u.dict.size && val[to] == (uint64_t)t->hi[r]) to++;
        add_range(codes, (int64_t)from, (int64_t)to - 1);       /* never more ranges than before */
    }
}

/* Unpacking the codes and looking them up takes about as long as testing so many ranges: 10 us
 * for a row group of uint8 codes, and 30 to 48 us for uint16. */
static inline int few_ranges(size_t size) { return size <= 256 ? 2 : 4; }

/* False when there is no memory. Large answers are not kept on the stack, because the codes of a
 * dictionary may be a dictionary again. */
static bool mask_dict(const brw_node *nd, const tester *t, size_t b0, size_t nb, const uint64_t *sel, uint64_t *words)
{
    uint8_t few[4096], *hit = few;
    size_t size = nd->u.dict.size;
    tester codes;
    if (t->kind == T_RANGES) {
        code_ranges(nd, t, &codes);
        if (codes.nr <= few_ranges(size)) { mask_node(nd->kid[0], &codes, b0, nb, sel, words); return true; }
    }
    if (size > sizeof few && !(hit = malloc(size))) return false;
    if (t->kind == T_RANGES) {
        memset(hit, codes.inv != 0, size);
        for (int r = 0; r < codes.nr; r++) memset(hit + codes.lo[r], codes.inv == 0, (size_t)(codes.hi[r] - codes.lo[r]) + 1);
    } else {
        uint64_t bits[BRW_BLOCK_WORDS];
        for (size_t i = 0; i < size; i += BRW_BLOCK) {
            size_t k = brw_min(size - i, BRW_BLOCK);
            test_values(t, nd->u.dict.val + i, k, bits);
            bm_unpack(bits, hit + i, k);
        }
    }
    brw_codes_mask(nd->kid[0], hit, size, b0, nb, sel, words);
    if (hit != few) free(hit);
    return true;
}

/* Whether the set bits are neighbours, and which they are. No bit at all is a run of length 0. */
static bool one_run(const uint64_t *bits, size_t n, size_t *from, size_t *to)
{
    size_t i = 0, j = brw_words(n);
    *from = *to = 0;
    while (i < j && bits[i] == 0) i++;
    if (i == j) return true;
    while (bits[j - 1] == 0) j--;
    *from = i * 64 + (size_t)__builtin_ctzll(bits[i]);
    *to = j * 64 - (size_t)__builtin_clzll(bits[j - 1]);
    return bm_count(bits, n) == *to - *from;
}

void brw_codes_mask(const brw_node *codes, const uint8_t *hit, size_t size, size_t b0, size_t nb,
                    const uint64_t *sel, uint64_t *words)
{
    size_t from, to;
    uint64_t bits[BRW_MAX_DICT / 64];
    tester t = { .kind = T_HITS, .hit = hit, .size = size };
    bm_pack(hit, bits, size);
    if (one_run(bits, size, &from, &to)) {
        t.kind = T_RANGES;
    } else {
        bm_not(bits, bits, size);
        if (one_run(bits, size, &from, &to)) { t.kind = T_RANGES; t.inv = ONES; }
    }
    if (t.kind == T_RANGES) add_range(&t, (int64_t)from, (int64_t)to - 1);
    mask_node(codes, &t, b0, nb, sel, words);
}

void brw_num_mask(const brw_node *nd, const brw_cpred *p, size_t b0, size_t nb, const uint64_t *sel, uint64_t *words)
{
    tester t;
    size_t rows = rows_of(nd, b0, nb);
    if (rows == 0) return;
    if (sel && !bm_any(sel, rows)) { memset(words, 0, brw_words(rows) * 8); return; }
    prepare(&t, p, nd->enc == BRW_ENC_DICT ? nd->u.dict.size : nd->enc == BRW_ENC_RLE ? nd->u.rle.runs : rows);
    mask_node(nd, &t, b0, nb, sel, words);
    release(&t);
}

/* ---- sums ---- */

/* The exact sum of int64 values, as sums of their halves. Fewer than 2^31 values fit. */
static brw_i128 sum_values(const uint64_t *v, size_t n)
{
    uint64_t low = 0;
    int64_t high = 0;
    for (size_t i = 0; i < n; i++) {
        low += (uint32_t)v[i];
        high += (int64_t)v[i] >> 32;
    }
    return ((brw_i128)high * ((brw_i128)1 << 32)) + low;
}

static brw_i128 sum_offsets(const brw_narrow *v, size_t from, size_t rows)
{
    brw_i128 total = (brw_i128)v->base * (int64_t)rows;
    if (v->width == 0) return total;
    size_t whole = rows / BP256_GROUP * BP256_GROUP;
    bp_ctx x = { 0 };
    bp256_run(v->data + from * v->width, v->width * 8, whole / BP256_GROUP, &x, BP_SUM);
    for (size_t i = whole; i < rows; i++) x.result += (uint64_t)brw_narrow_at(v, from + i) - (uint64_t)v->base;
    return total + x.result;
}

static inline uint64_t magnitude(int64_t v) { return v < 0 ? -(uint64_t)v : (uint64_t)v; }

/* The kernel adds modulo 2^64. That is exact for all the blocks at once when no value is large. */
static brw_i128 sum_packed(const bp_col *c, size_t b0, size_t nb)
{
    size_t rows = brw_min(c->n, (b0 + nb) * BRW_BLOCK) - b0 * BRW_BLOCK;
    uint64_t largest = 0;
    for (size_t b = b0; b < b0 + nb; b++) {
        largest = brw_max(largest, magnitude(c->mins[b]));
        largest = brw_max(largest, magnitude(c->maxs[b]));
    }
    if (largest <= (uint64_t)INT64_MAX / rows) {
        bp_col v = bp_view(c, b0, rows);
        return bp_sum_i64(&v);
    }
    brw_i128 total = 0;
    for (size_t b = b0; b < b0 + nb; b++) {
        size_t count = brw_block_len(c->n, b);
        bp_col one = bp_view(c, b, count);
        if ((uint64_t)c->maxs[b] - (uint64_t)c->mins[b] <= UINT64_MAX / BRW_BLOCK) {
            /* What the values exceed the minimum by cannot overflow. */
            int64_t base = (int64_t)((uint64_t)c->bases[b] - (uint64_t)c->mins[b]);
            one.bases = &base;
            total += (brw_i128)c->mins[b] * (int64_t)count + (uint64_t)bp_sum_i64(&one);
        } else {
            uint64_t v[BRW_BLOCK];
            bp_decode(&one, BP_INT64, v);
            total += sum_values(v, count);
        }
    }
    return total;
}

static brw_i128 sum_runs(const uint32_t *end, const uint64_t *val, const uint64_t *map, size_t from, size_t to)
{
    brw_i128 total = 0;
    for (size_t at = from; at < to; end++, val++) {
        size_t stop = brw_min(*end, to);
        total += (brw_i128)(int64_t)(map ? map[*val] : *val) * (int64_t)(stop - at);
        at = stop;
    }
    return total;
}

static brw_i128 sum_sparse(const brw_node *nd, const uint64_t *map, size_t b0, size_t nb)
{
    size_t e = nd->u.sparse.first[b0], stop = nd->u.sparse.first[b0 + nb];
    uint64_t f = nd->u.sparse.fill;
    brw_i128 total = (brw_i128)(int64_t)(map ? map[f] : f) * (int64_t)(rows_of(nd, b0, nb) - (stop - e));
    if (!map) return total + sum_values(nd->u.sparse.val + e, stop - e);
    for (; e < stop; e++) total += (int64_t)map[nd->u.sparse.val[e]];
    return total;
}

/* The sum of val[codes[i]] modulo 2^64. */
#define DEF_LOOKUP_SUM(T) \
    static uint64_t lookup_sum_##T(const T *codes, const uint64_t *val, size_t n) \
    { \
        uint64_t a = 0, b = 0, c = 0, d = 0; \
        size_t i = 0; \
        for (; i + 4 <= n; i += 4) { a += val[codes[i]]; b += val[codes[i + 1]]; c += val[codes[i + 2]]; d += val[codes[i + 3]]; } \
        for (; i < n; i++) a += val[codes[i]]; \
        return a + b + c + d; \
    }
DEF_LOOKUP_SUM(uint8_t)
DEF_LOOKUP_SUM(any16)
#undef DEF_LOOKUP_SUM

/* Looking up every row takes 32 us for a row group. Counting the codes and multiplying, as
 * `dict_bincount_u8` allows, takes 41 to 88 us: a counter waits for itself when its code repeats. */
static brw_i128 sum_dict(const brw_node *nd, size_t b0, size_t nb)
{
    const brw_node *codes = nd->kid[0];
    const uint64_t *val = nd->u.dict.val;
    size_t size = nd->u.dict.size, from = b0 * BRW_BLOCK;
    unsigned cw = code_width(size);
    if (codes->enc == BRW_ENC_SPARSE) return sum_sparse(codes, val, b0, nb);
    if (codes->enc == BRW_ENC_RLE) {
        size_t r = codes->u.rle.first[b0];
        return sum_runs(codes->u.rle.end + r, codes->u.rle.val + r, val, from, from + rows_of(nd, b0, nb));
    }
    /* The entries are sorted, so the first and the last one bound the sum of a block. */
    bool small = brw_max(magnitude((int64_t)val[0]), magnitude((int64_t)val[size - 1])) <= INT64_MAX / BRW_BLOCK;
    brw_i128 total = 0;
    for (size_t b = b0; b < b0 + nb; b++) {
        size_t count = brw_block_len(nd->n, b);
        uint64_t v[BRW_BLOCK];       /* values, or codes in its first bytes */
        if (small) {
            decode(codes, b, 1, cw, v);
            total += (int64_t)(cw == 1 ? lookup_sum_uint8_t((const uint8_t *)v, val, count) : lookup_sum_any16((const any16 *)v, val, count));
        } else {
            decode(nd, b, 1, 8, v);
            total += sum_values(v, count);
        }
    }
    return total;
}

brw_i128 brw_num_sum(const brw_node *nd, size_t b0, size_t nb)
{
    size_t rows = rows_of(nd, b0, nb), from = b0 * BRW_BLOCK;
    if (rows == 0) return 0;
    switch (nd->enc) {
    case BRW_ENC_CONST: return (brw_i128)(int64_t)nd->u.cst.bits * (int64_t)rows;
    case BRW_ENC_RAW:
        if (nd->u.raw.width < 8) return sum_offsets(&nd->u.raw, from, rows);
        return sum_values(wide_values(nd) + from, rows);
    case BRW_ENC_BITPACK: return sum_packed(&nd->u.bp, b0, nb);
    case BRW_ENC_DICT: return sum_dict(nd, b0, nb);
    case BRW_ENC_RLE: {
        size_t r = nd->u.rle.first[b0];
        return sum_runs(nd->u.rle.end + r, nd->u.rle.val + r, NULL, from, from + rows);
    }
    case BRW_ENC_SPARSE: return sum_sparse(nd, NULL, b0, nb);
    case BRW_ENC_SCALE: {
        /* Without a sign, because a corrupt factor may overflow. */
        unsigned __int128 q = (unsigned __int128)brw_num_sum(nd->kid[0], b0, nb), base = (unsigned __int128)(int64_t)nd->u.scale.base;
        return (brw_i128)(q * nd->u.scale.factor + base * rows);
    }
    default: return 0;
    }
}

/* ---- bounds ---- */

typedef struct { int64_t min, max; } bounds;

static bounds bounds_of(const uint64_t *v, size_t n)
{
    int64_t mn = INT64_MAX, mx = INT64_MIN;
    for (size_t i = 0; i < n; i++) {
        int64_t x = (int64_t)v[i];
        mn = x < mn ? x : mn;
        mx = x > mx ? x : mx;
    }
    return (bounds){ mn, mx };
}

static bounds bounds_of_offsets(const brw_narrow *v, size_t from, size_t rows)
{
    const uint8_t *data = v->data + from * v->width;
    uint64_t mn = UINT64_MAX, mx = 0;
    switch (v->width) {
#define X(W, T) \
    case W: { \
        const T *s = (const T *)(const void *)data; \
        T lo = (T)ONES, hi = 0; \
        for (size_t i = 0; i < rows; i++) { lo = s[i] < lo ? s[i] : lo; hi = s[i] > hi ? s[i] : hi; } \
        mn = lo; \
        mx = hi; \
        break; \
    }
    X(1, uint8_t) X(2, any16) X(4, any32)
#undef X
    default: mn = 0; break;
    }
    return (bounds){ (int64_t)((uint64_t)v->base + mn), (int64_t)((uint64_t)v->base + mx) };
}

static bounds bounds_in(const brw_node *nd, size_t b0, size_t nb)
{
    size_t rows = rows_of(nd, b0, nb), from = b0 * BRW_BLOCK;
    switch (nd->enc) {
    case BRW_ENC_RAW:
        if (nd->u.raw.width < 8) return bounds_of_offsets(&nd->u.raw, from, rows);
        return bounds_of(wide_values(nd) + from, rows);
    case BRW_ENC_BITPACK: {
        bounds a = bounds_of((const uint64_t *)nd->u.bp.mins + b0, nb), z = bounds_of((const uint64_t *)nd->u.bp.maxs + b0, nb);
        return (bounds){ a.min, z.max };
    }
    case BRW_ENC_DICT: {
        bounds c = bounds_in(nd->kid[0], b0, nb);        /* the entries are sorted */
        return (bounds){ (int64_t)nd->u.dict.val[c.min], (int64_t)nd->u.dict.val[c.max] };
    }
    case BRW_ENC_RLE: {
        size_t r = nd->u.rle.first[b0], stop = nd->u.rle.first[b0 + nb] + 1;
        if (stop - r > 1 && nd->u.rle.end[stop - 2] >= from + rows) stop--;     /* it starts behind these blocks */
        return bounds_of(nd->u.rle.val + r, stop - r);
    }
    case BRW_ENC_SPARSE: {
        size_t e = nd->u.sparse.first[b0], count = nd->u.sparse.first[b0 + nb] - e;
        bounds v = bounds_of(nd->u.sparse.val + e, count);
        int64_t f = (int64_t)nd->u.sparse.fill;
        if (count == rows) return v;
        return (bounds){ f < v.min ? f : v.min, f > v.max ? f : v.max };
    }
    case BRW_ENC_SCALE: {
        bounds q = bounds_in(nd->kid[0], b0, nb);
        uint64_t base = nd->u.scale.base, f = nd->u.scale.factor;
        return (bounds){ (int64_t)(base + f * (uint64_t)q.min), (int64_t)(base + f * (uint64_t)q.max) };
    }
    default: return (bounds){ (int64_t)nd->u.cst.bits, (int64_t)nd->u.cst.bits };
    }
}

void brw_num_bounds(const brw_node *nd, size_t b0, size_t nb, int64_t *min, int64_t *max)
{
    bounds r = bounds_in(nd, b0, nb);
    *min = r.min;
    *max = r.max;
}

int brw_num_ends(const brw_node *nd, size_t b, uint64_t end[4])
{
    bounds r;
    int n = 0;
    if (nd->cls == BRW_CLS_F64 && nd->enc == BRW_ENC_RAW) return 0;
    if (nd->enc == BRW_ENC_FP_SPLIT) {
        int64_t s0_min, s0_max;
        brw_num_bounds(nd->kid[0], b, 1, &s0_min, &s0_max);
        uint64_t u_lo = (uint64_t)s0_min << 48;
        uint64_t u_hi = ((uint64_t)s0_max << 48) | FP_LO48;
        bool has_nan = u_lo < FP_K_NEG_INF || u_hi > FP_K_POS_INF;
        if (u_lo < FP_K_NEG_INF) u_lo = FP_K_NEG_INF;
        if (u_hi > FP_K_POS_INF) u_hi = FP_K_POS_INF;
        if (u_lo <= u_hi) {
            end[n++] = brw_fp_unkey(u_lo);
            end[n++] = brw_fp_unkey(u_hi);
        }
        if (has_nan) end[n++] = UINT64_C(0x7FF8000000000000);
        return n;
    }
    if (nd->enc != BRW_ENC_DECIMAL) {
        r = bounds_in(nd, b, 1);
    } else if (nd->u.dec.modes[b] == DEC_MODE_RAW) {
        uint64_t v[BRW_BLOCK];
        decode(nd, b, 1, 8, v);
        r = bounds_of(v, brw_block_len(nd->n, b));
    } else {
        const dec_col *c = &nd->u.dec;
        size_t e = c->exc_ends[b], count = c->exc_ends[b + 1] - e;
        end[n++] = brw_f64_bits(decimal_value(c->bases[b], c->modes[b], c->scales[b]));
        end[n++] = brw_f64_bits(decimal_value(c->q_maxs[b], c->modes[b], c->scales[b]));
        if (!count) return n;
        r = bounds_of(c->exc_bits + e, count);
    }
    end[n++] = (uint64_t)r.min;
    end[n++] = (uint64_t)r.max;
    return n;
}
