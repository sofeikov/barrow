/* Vertical bit-plane encoding (Bit-Weaving, Li & Patel SIGMOD 2013) for 1,024-row blocks.
 *
 * Each block of `count` non-negative residuals of width `w` bits (0..64) is stored as `w`
 * bit-planes in MSB-first order: plane index `p = 0` holds bit `w - 1` (MSB), and plane index
 * `p = w - 1` holds bit `0` (LSB). Each raw plane holds `ceil(count / 64)` little-endian
 * uint64_t words (128 bytes for a full block), with unused tail bits above `count` set to 0.
 *
 * Optional 2-bit plane tags (4 tags per byte, LSB-first, MSB-first plane order) let constant
 * planes take 0 payload bytes: 0 = all-zero, 1 = all-one, 2 = raw, 3 = invalid.
 */
#ifndef HOTKERNELS_LAZY_BITPLANE_H
#define HOTKERNELS_LAZY_BITPLANE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define VP_BLOCK_SIZE    1024
#define VP_BLOCK_WORDS   16
#define VP_PLANE_ZERO    0
#define VP_PLANE_ONE     1
#define VP_PLANE_RAW     2
#define VP_DOT_MAX_PAIRS 96

/* A bit-plane column of `n` int64 values in ceil(n / 1024) blocks. */
typedef struct {
    size_t n;
    const uint8_t *payload;
    const int64_t *mins;         /* serves as base[b] */
    const int64_t *maxs;         /* true maximum of block b */
    const uint8_t *widths;       /* bits per residual, 0..64 */
    const uint8_t *tags;         /* NULL when all planes are VP_PLANE_RAW */
    const uint64_t *tag_offsets; /* byte offset of block b's tags; NULL when tags == NULL */
    const uint64_t *offsets;     /* payload byte offset of each block, plus total at [nblocks] */
} vp_col;

/* Writable header arrays filled by `vp_plan`. */
typedef struct {
    int64_t *mins;
    int64_t *maxs;
    uint8_t *widths;
    uint64_t *tag_offsets;       /* length nblocks + 1 */
    uint64_t *offsets;           /* length nblocks + 1 */
} vp_header;

/* Resolved plane pointers and tags for one block (MSB-first: index 0 is bit w - 1). */
typedef struct {
    const uint64_t *plane[64];   /* NULL for VP_PLANE_ZERO and VP_PLANE_ONE */
    uint8_t tag[64];
    unsigned w;
    size_t count;
    size_t nw;                   /* ceil(count / 64) */
} vp_block_planes;

static inline size_t vp_blocks(size_t n) { return (n + VP_BLOCK_SIZE - 1) / VP_BLOCK_SIZE; }

static inline size_t vp_block_len(size_t n, size_t b)
{
    size_t left = n - b * VP_BLOCK_SIZE;
    return left < VP_BLOCK_SIZE ? left : VP_BLOCK_SIZE;
}

static inline size_t vp_words(size_t count) { return (count + 63) >> 6; }

static inline uint64_t vp_tail_mask(size_t count)
{
    size_t rem = count & 63u;
    return rem ? ((UINT64_C(1) << rem) - 1u) : ~UINT64_C(0);
}

static inline uint64_t vp_mask(unsigned w)
{
    if (w == 0) return 0;
    if (w >= 64) return ~UINT64_C(0);
    return (UINT64_C(1) << w) - 1u;
}

static inline unsigned vp_bit_length(uint64_t v)
{
    return v ? 64u - (unsigned)__builtin_clzll(v) : 0u;
}

static inline size_t vp_tag_bytes_for_width(unsigned w) { return (w + 3u) >> 2; }

static inline uint8_t vp_tag_at(const uint8_t *tags, uint64_t tag_off, unsigned p)
{
    return (uint8_t)((tags[tag_off + (p >> 2)] >> ((p & 3u) << 1)) & 3u);
}

void vp_get_block_planes(const vp_col *c, size_t b, vp_block_planes *out);

/* Plan block bounds, widths, plane tags, tag offsets, and payload offsets.
 * If `tags_out` is non-NULL it must hold sum_b ceil(widths[b] / 4) bytes (at most 16 * nblocks).
 * Sets `*has_const_plane` to 1 if any plane is ZERO or ONE. Returns 1 if `x` never falls. */
int vp_plan(const int64_t *x, size_t n, const vp_header *h, uint8_t *tags_out, size_t *tag_bytes_out,
            int *has_const_plane);

/* Pack `x` into `payload` (h->offsets[nblocks] bytes) using the plan in `c`. */
void vp_pack(const int64_t *x, const vp_col *c, uint8_t *payload);

/* Estimate bits per value (including tags when present) over `samples` evenly spaced blocks.
 * If `avg_width_out` is non-NULL, stores the mean raw block width. */
double vp_probe_bits(const int64_t *x, size_t n, size_t samples, double *avg_width_out);

/* Decode one block to 64-bit values or narrow elements of `width` bytes (1, 2, or 4). */
void vp_decode_block(const vp_col *c, size_t b, uint64_t *out);
void vp_decode_narrow_block(const vp_col *c, size_t b, unsigned width, void *out);

/* Gather `m` sorted row indices `idx[0..m)` into `out`. */
void vp_gather(const vp_col *c, const uint32_t *idx, size_t m, uint64_t *out);

/* Evaluate lo <= x <= hi (lo <= hi) for block `b`. Writes `nw` words with tail bits zeroed. */
void vp_range_block(const vp_col *c, size_t b, int64_t lo, int64_t hi, uint64_t *words);

/* Count rows in `cand` (or all rows in block `b` when NULL) with x <= thr.
 * `lo_known`/`hi_known` give a known value bracket for all rows in `cand` (pass INT64_MIN/INT64_MAX
 * if unknown). If `le_out` is non-NULL, writes the mask of matching rows (`nw` words). */
size_t vp_count_le_block(const vp_col *c, size_t b, int64_t thr, int64_t lo_known, int64_t hi_known,
                         const uint64_t *cand, uint64_t *le_out);

/* Find the minimum value strictly > thr among `sel` (or all rows if NULL) in block `b`.
 * Returns 1 and sets `*out_min` if found, 0 if no row exceeds thr. */
int vp_min_gt_block(const vp_col *c, size_t b, int64_t thr, const uint64_t *sel, int64_t *out_min);

/* Exact filtered & nullable SUM over blocks [b0, b0 + nb).
 * `sel` and `valid` (either or both may be NULL) start at block `b0` (word 0 = row b0 * 1024).
 * If `cnt_out` is non-NULL, stores the number of surviving rows summed. */
__int128 vp_sum_masked(const vp_col *c, size_t b0, size_t nb, const uint64_t *sel,
                       const uint64_t *valid, uint64_t *cnt_out);

/* Exact affine dot product SUM((a_off + a_mul * a) * (b_off + b_mul * b)) over blocks [b0, b0 + nb).
 * `sel`, `valid_a`, `valid_b` start at block `b0`. Set `same_col = true` for self-products (x^2).
 * Falls back per block to decode+multiply when raw_a * raw_b > VP_DOT_MAX_PAIRS or w_a + w_b > 96. */
__int128 vp_dot_masked(const vp_col *ca, const uint64_t *valid_a, __int128 a_off, __int128 a_mul,
                       const vp_col *cb, const uint64_t *valid_b, __int128 b_off, __int128 b_mul,
                       bool same_col, size_t b0, size_t nb, const uint64_t *sel, uint64_t *cnt_out);

/* Compare two columns `a op b` (op: BM_CMP_GT..BM_CMP_NE) on block `b` over `sel` (or all if NULL).
 * `sel` is block-local (`nw` words). Writes `nw` words with tail bits zeroed; cleared where sel == 0. */
void vp_cmp_col_block(const vp_col *ca, const vp_col *cb, size_t b, int op,
                      const uint64_t *sel, uint64_t *out);

/* O(w) radix selection of top-K rows (largest when `desc`, smallest otherwise) in block `b`.
 * `sel` is block-local (or NULL for all rows). Writes `nw` words to `winners_out`.
 * When `include_ties` is true, keeps all rows tied with `*kth_val_out`. Returns count of winners. */
size_t vp_select_topk_block(const vp_col *c, size_t b, const uint64_t *sel, size_t k, bool desc,
                            bool include_ties, uint64_t *winners_out, int64_t *kth_val_out);

#endif /* HOTKERNELS_LAZY_BITPLANE_H */
