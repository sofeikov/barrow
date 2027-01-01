/* Vertical bit-plane kernels: plan, pack, decode, gather, range, radix median/top-k,
 * hardware-POPCNT filtered SUM, zero-multiply affine dot product, and bit-sliced a < b.
 */
#include "_bitplane.h"
#include "_bitmask.h"

#include <limits.h>
#include <string.h>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#if defined(__x86_64__)
#include <immintrin.h>
#define VP_POPCNT_TARGET __attribute__((target("popcnt")))
#endif

/* ---- 8x8 bit-matrix transpose (self-inverse, Warren's Hacker's Delight) ---- */

static inline uint64_t vp_transpose_8x8(uint64_t x)
{
    uint64_t t;
    t = (x ^ (x >> 7)) & UINT64_C(0x00AA00AA00AA00AA);
    x = x ^ t ^ (t << 7);
    t = (x ^ (x >> 14)) & UINT64_C(0x0000CCCC0000CCCC);
    x = x ^ t ^ (t << 14);
    t = (x ^ (x >> 28)) & UINT64_C(0x00000000F0F0F0F0);
    x = x ^ t ^ (t << 28);
    return x;
}

/* ---- popcount helpers ---- */

static inline uint64_t vp_popcnt_u64(uint64_t x)
{
    return (uint64_t)__builtin_popcountll(x);
}

#if defined(__aarch64__)
static inline uint64_t vp_popcnt_128(const uint64_t *p)
{
    const uint8_t *b = (const uint8_t *)p;
    uint8x16_t acc = vdupq_n_u8(0);
    for (int i = 0; i < 8; i++) acc = vaddq_u8(acc, vcntq_u8(vld1q_u8(b + i * 16)));
    return (uint64_t)vaddlvq_u8(acc);
}

static inline uint64_t vp_popcnt_and_128(const uint64_t *p, const uint8x16_t m[8])
{
    const uint8_t *b = (const uint8_t *)p;
    uint8x16_t acc = vdupq_n_u8(0);
    for (int i = 0; i < 8; i++) acc = vaddq_u8(acc, vcntq_u8(vandq_u8(vld1q_u8(b + i * 16), m[i])));
    return (uint64_t)vaddlvq_u8(acc);
}

static inline uint64_t vp_popcnt_and2_128(const uint64_t *pa, const uint64_t *pb)
{
    const uint8_t *a = (const uint8_t *)pa, *b = (const uint8_t *)pb;
    uint8x16_t acc = vdupq_n_u8(0);
    for (int i = 0; i < 8; i++) acc = vaddq_u8(acc, vcntq_u8(vandq_u8(vld1q_u8(a + i * 16), vld1q_u8(b + i * 16))));
    return (uint64_t)vaddlvq_u8(acc);
}

static inline uint64_t vp_popcnt_and3_128(const uint64_t *pa, const uint64_t *pb, const uint8x16_t m[8])
{
    const uint8_t *a = (const uint8_t *)pa, *b = (const uint8_t *)pb;
    uint8x16_t acc = vdupq_n_u8(0);
    for (int i = 0; i < 8; i++)
        acc = vaddq_u8(acc, vcntq_u8(vandq_u8(vandq_u8(vld1q_u8(a + i * 16), vld1q_u8(b + i * 16)), m[i])));
    return (uint64_t)vaddlvq_u8(acc);
}
#endif

static inline uint64_t vp_popcnt_words(const uint64_t *p, size_t nw)
{
#if defined(__aarch64__)
    if (nw == VP_BLOCK_WORDS) return vp_popcnt_128(p);
#endif
    uint64_t s = 0;
    for (size_t i = 0; i < nw; i++) s += vp_popcnt_u64(p[i]);
    return s;
}

static inline uint64_t vp_popcnt_and_words(const uint64_t *p, const uint64_t *m, size_t nw)
{
    uint64_t s = 0;
    for (size_t i = 0; i < nw; i++) s += vp_popcnt_u64(p[i] & m[i]);
    return s;
}

static inline uint64_t vp_popcnt_and2_words(const uint64_t *pa, const uint64_t *pb, size_t nw)
{
#if defined(__aarch64__)
    if (nw == VP_BLOCK_WORDS) return vp_popcnt_and2_128(pa, pb);
#endif
    uint64_t s = 0;
    for (size_t i = 0; i < nw; i++) s += vp_popcnt_u64(pa[i] & pb[i]);
    return s;
}

static inline uint64_t vp_popcnt_and3_words(const uint64_t *pa, const uint64_t *pb, const uint64_t *m, size_t nw)
{
    uint64_t s = 0;
    for (size_t i = 0; i < nw; i++) s += vp_popcnt_u64(pa[i] & pb[i] & m[i]);
    return s;
}

/* ---- block plane resolution ---- */

void vp_get_block_planes(const vp_col *c, size_t b, vp_block_planes *out)
{
    unsigned w = c->widths[b];
    size_t count = vp_block_len(c->n, b);
    size_t nw = vp_words(count);
    size_t plane_bytes = nw * 8;
    const uint8_t *cur = c->payload + c->offsets[b];
    out->w = w;
    out->count = count;
    out->nw = nw;
    if (!c->tags) {
        for (unsigned p = 0; p < w; p++) {
            out->tag[p] = VP_PLANE_RAW;
            out->plane[p] = (const uint64_t *)(const void *)cur;
            cur += plane_bytes;
        }
        return;
    }
    uint64_t toff = c->tag_offsets[b];
    for (unsigned p = 0; p < w; p++) {
        uint8_t t = vp_tag_at(c->tags, toff, p);
        out->tag[p] = t;
        if (t == VP_PLANE_RAW) {
            out->plane[p] = (const uint64_t *)(const void *)cur;
            cur += plane_bytes;
        } else {
            out->plane[p] = NULL;
        }
    }
}

static inline uint64_t vp_load_word(const vp_block_planes *bp, unsigned p, size_t wi)
{
    uint8_t t = bp->tag[p];
    if (t == VP_PLANE_ZERO) return 0;
    if (t == VP_PLANE_ONE) return ~UINT64_C(0);
    uint64_t v;
    memcpy(&v, bp->plane[p] + wi, 8);
    return v;
}

static inline uint64_t vp_load_word_safe(const vp_block_planes *bp, unsigned bit, size_t wi)
{
    if (bit >= bp->w) return 0;
    return vp_load_word(bp, bp->w - 1u - bit, wi);
}

/* ---- planning ---- */

static void plan_one_block(const int64_t *x, size_t count, int64_t *min_out, int64_t *max_out,
                           unsigned *w_out, int *falls_inout, uint8_t *tags_out, size_t *raw_planes_out,
                           int *has_const_inout)
{
    int64_t mn = x[0], mx = x[0];
    int falls = *falls_inout;
    for (size_t i = 1; i < count; i++) {
        int64_t v = x[i];
        mn = v < mn ? v : mn;
        mx = v > mx ? v : mx;
        falls |= v < x[i - 1];
    }
    *falls_inout = falls;
    *min_out = mn;
    *max_out = mx;
    uint64_t span = (uint64_t)mx - (uint64_t)mn;
    unsigned w = vp_bit_length(span);
    *w_out = w;
    if (w == 0) {
        *raw_planes_out = 0;
        return;
    }
    uint64_t base = (uint64_t)mn;
    uint64_t or_all = 0;
    for (size_t i = 0; i < count; i++) or_all |= (uint64_t)x[i] - base;
    size_t raw = 0;
    size_t tb = vp_tag_bytes_for_width(w);
    if (tags_out) memset(tags_out, 0, tb);
    for (unsigned p = 0; p < w; p++) {
        unsigned bit = w - 1u - p;
        uint8_t tag = ((or_all >> bit) & 1u) ? VP_PLANE_RAW : VP_PLANE_ZERO;
        if (tag == VP_PLANE_RAW) raw++;
        else *has_const_inout = 1;
        if (tags_out) tags_out[p >> 2] |= (uint8_t)(tag << ((p & 3u) << 1));
    }
    *raw_planes_out = raw;
}

int vp_plan(const int64_t *x, size_t n, const vp_header *h, uint8_t *tags_out, size_t *tag_bytes_out,
            int *has_const_plane)
{
    size_t nb = vp_blocks(n);
    int falls = 0, has_const = 0;
    int64_t prev_last = INT64_MIN;
    size_t tag_pos = 0;
    h->offsets[0] = 0;
    if (h->tag_offsets) h->tag_offsets[0] = 0;
    for (size_t b = 0; b < nb; b++) {
        size_t count = vp_block_len(n, b);
        const int64_t *blk = x + b * VP_BLOCK_SIZE;
        if (b > 0 && blk[0] < prev_last) falls = 1;
        prev_last = blk[count - 1];
        unsigned w = 0;
        size_t raw = 0;
        plan_one_block(blk, count, &h->mins[b], &h->maxs[b], &w, &falls,
                       tags_out ? tags_out + tag_pos : NULL, &raw, &has_const);
        h->widths[b] = (uint8_t)w;
        size_t tb = vp_tag_bytes_for_width(w);
        tag_pos += tb;
        if (h->tag_offsets) h->tag_offsets[b + 1] = tag_pos;
        h->offsets[b + 1] = h->offsets[b] + raw * vp_words(count) * 8;
    }
    if (tag_bytes_out) *tag_bytes_out = tag_pos;
    if (has_const_plane) *has_const_plane = has_const;
    return !falls;
}

double vp_probe_bits(const int64_t *x, size_t n, size_t samples, double *avg_width_out)
{
    size_t nb = vp_blocks(n);
    if (samples > nb) samples = nb;
    size_t pool = nb > samples && vp_block_len(n, nb - 1) < VP_BLOCK_SIZE ? nb - 1 : nb;
    size_t bytes = 0, values = 0, wsum = 0;
    for (size_t k = 0; k < samples; k++) {
        size_t b = samples > 1 ? k * (pool - 1) / (samples - 1) : 0;
        size_t count = vp_block_len(n, b);
        int64_t mn, mx;
        unsigned w = 0;
        size_t raw = 0;
        int falls = 0, has_const = 0;
        plan_one_block(x + b * VP_BLOCK_SIZE, count, &mn, &mx, &w, &falls, NULL, &raw, &has_const);
        bytes += raw * vp_words(count) * 8 + (has_const ? vp_tag_bytes_for_width(w) : 0);
        wsum += w;
        values += count;
    }
    if (avg_width_out) *avg_width_out = samples ? (double)wsum / (double)samples : 0.0;
    return values ? 8.0 * (double)bytes / (double)values : 0.0;
}

/* ---- packing ---- */

static void pack_block(const int64_t *x, size_t count, int64_t min_val, unsigned w,
                       const uint8_t *tags, uint64_t tag_off, uint8_t *dst)
{
    if (w == 0) return;
    size_t nw = vp_words(count);
    size_t plane_bytes = nw * 8;
    uint8_t *plane_ptr[64];
    uint8_t *cur = dst;
    for (unsigned p = 0; p < w; p++) {
        uint8_t tag = tags ? vp_tag_at(tags, tag_off, p) : VP_PLANE_RAW;
        if (tag == VP_PLANE_RAW) {
            plane_ptr[p] = cur;
            cur += plane_bytes;
        } else {
            plane_ptr[p] = NULL;
        }
    }
    uint64_t base = (uint64_t)min_val;
    unsigned nlanes = (w + 7u) >> 3;
    for (size_t wi = 0; wi < nw; wi++) {
        size_t row_base = wi * 64;
        size_t wlen = count - row_base < 64 ? count - row_base : 64;
        for (size_t g = 0; g < 8; g++) {
            size_t gb = g * 8;
            if (gb >= wlen) {
                for (unsigned p = 0; p < w; p++) if (plane_ptr[p]) plane_ptr[p][wi * 8 + g] = 0;
                continue;
            }
            uint64_t rvals[8] = { 0 };
            size_t glen = wlen - gb < 8 ? wlen - gb : 8;
            for (size_t r = 0; r < glen; r++) rvals[r] = (uint64_t)x[row_base + gb + r] - base;
            for (unsigned bl = 0; bl < nlanes; bl++) {
                unsigned shift = bl * 8u;
                uint64_t m = 0;
                for (size_t r = 0; r < 8; r++) m |= ((rvals[r] >> shift) & 0xFFu) << (r * 8u);
                uint64_t mt = vp_transpose_8x8(m);
                unsigned lim = w - shift < 8u ? w - shift : 8u;
                for (unsigned bc = 0; bc < lim; bc++) {
                    unsigned p = w - 1u - (shift + bc);
                    if (plane_ptr[p]) plane_ptr[p][wi * 8 + g] = (uint8_t)(mt >> (bc * 8u));
                }
            }
        }
    }
}

void vp_pack(const int64_t *x, const vp_col *c, uint8_t *payload)
{
    size_t nb = vp_blocks(c->n);
    for (size_t b = 0; b < nb; b++) {
        size_t count = vp_block_len(c->n, b);
        pack_block(x + b * VP_BLOCK_SIZE, count, c->mins[b], c->widths[b],
                   c->tags, c->tags ? c->tag_offsets[b] : 0, payload + c->offsets[b]);
    }
}

/* ---- decoding ---- */

static inline uint8_t vp_plane_byte(const vp_block_planes *bp, unsigned bit, size_t byte_idx)
{
    if (bit >= bp->w) return 0;
    unsigned p = bp->w - 1u - bit;
    uint8_t t = bp->tag[p];
    if (t == VP_PLANE_ZERO) return 0;
    if (t == VP_PLANE_ONE) return 0xFFu;
    const uint8_t *raw = (const uint8_t *)bp->plane[p];
    return raw[byte_idx];
}

void vp_decode_block(const vp_col *c, size_t b, uint64_t *out)
{
    vp_block_planes bp;
    vp_get_block_planes(c, b, &bp);
    uint64_t base = (uint64_t)c->mins[b];
    if (bp.w == 0) {
        for (size_t i = 0; i < bp.count; i++) out[i] = base;
        return;
    }
    unsigned nlanes = (bp.w + 7u) >> 3;
    for (size_t wi = 0; wi < bp.nw; wi++) {
        size_t row_base = wi * 64;
        size_t wlen = bp.count - row_base < 64 ? bp.count - row_base : 64;
        for (size_t g = 0; g < 8; g++) {
            size_t gb = g * 8;
            if (gb >= wlen) break;
            size_t byte_idx = wi * 8 + g;
            uint64_t rvals[8] = { 0 };
            for (unsigned bl = 0; bl < nlanes; bl++) {
                unsigned shift = bl * 8u;
                unsigned lim = bp.w - shift < 8u ? bp.w - shift : 8u;
                uint64_t mt = 0;
                for (unsigned bc = 0; bc < lim; bc++)
                    mt |= (uint64_t)vp_plane_byte(&bp, shift + bc, byte_idx) << (bc * 8u);
                uint64_t m = vp_transpose_8x8(mt);
                for (size_t r = 0; r < 8; r++) rvals[r] |= ((m >> (r * 8u)) & 0xFFu) << shift;
            }
            size_t glen = wlen - gb < 8 ? wlen - gb : 8;
            for (size_t r = 0; r < glen; r++) out[row_base + gb + r] = base + rvals[r];
        }
    }
}

void vp_decode_narrow_block(const vp_col *c, size_t b, unsigned width, void *out)
{
    uint64_t tmp[VP_BLOCK_SIZE];
    size_t count = vp_block_len(c->n, b);
    vp_decode_block(c, b, tmp);
    switch (width) {
    case 1: { uint8_t *o = out; for (size_t i = 0; i < count; i++) o[i] = (uint8_t)tmp[i]; return; }
    case 2: { uint16_t *o = out; for (size_t i = 0; i < count; i++) memcpy(&o[i], &tmp[i], 2); return; }
    case 4: { uint32_t *o = out; for (size_t i = 0; i < count; i++) memcpy(&o[i], &tmp[i], 4); return; }
    default: memcpy(out, tmp, count * 8); return;
    }
}

/* ---- gather ---- */

static inline size_t vp_many_fields(unsigned w)
{
    unsigned d = w > 0 ? w : 1u;
    size_t thr = 128u / d;
    return thr < 16u ? 16u : thr;
}

void vp_gather(const vp_col *c, const uint32_t *idx, size_t m, uint64_t *out)
{
    for (size_t i = 0, stop; i < m; i = stop) {
        size_t b = idx[i] / VP_BLOCK_SIZE;
        stop = i + 1;
        while (stop < m && idx[stop] / VP_BLOCK_SIZE == b) stop++;
        unsigned w = c->widths[b];
        if (w == 0) {
            uint64_t base = (uint64_t)c->mins[b];
            for (; i < stop; i++) out[i] = base;
            continue;
        }
        if (stop - i >= vp_many_fields(w)) {
            uint64_t v[VP_BLOCK_SIZE];
            vp_decode_block(c, b, v);
            for (; i < stop; i++) out[i] = v[idx[i] % VP_BLOCK_SIZE];
            continue;
        }
        vp_block_planes bp;
        vp_get_block_planes(c, b, &bp);
        uint64_t base = (uint64_t)c->mins[b];
        uint64_t one_mask = 0;
        for (unsigned p = 0; p < w; p++) {
            if (bp.tag[p] == VP_PLANE_ONE) one_mask |= UINT64_C(1) << (w - 1u - p);
        }
        for (; i < stop; i++) {
            unsigned at = idx[i] % VP_BLOCK_SIZE;
            size_t wi = at >> 6;
            unsigned bi = at & 63u;
            uint64_t r = one_mask;
            for (unsigned p = 0; p < w; p++) {
                if (bp.tag[p] != VP_PLANE_RAW) continue;
                uint64_t word;
                memcpy(&word, bp.plane[p] + wi, 8);
                r |= ((word >> bi) & 1u) << (w - 1u - p);
            }
            out[i] = base + r;
        }
    }
}

/* ---- constant range comparison (early-exit MSB-to-LSB) ---- */

static inline void vp_fill_ones(uint64_t *words, size_t count, size_t nw)
{
    for (size_t wi = 0; wi + 1 < nw; wi++) words[wi] = ~UINT64_C(0);
    if (nw) words[nw - 1] = vp_tail_mask(count);
}

void vp_range_block(const vp_col *c, size_t b, int64_t lo, int64_t hi, uint64_t *words)
{
    size_t count = vp_block_len(c->n, b);
    size_t nw = vp_words(count);
    int64_t mn = c->mins[b], mx = c->maxs[b];
    if (lo > hi || hi < mn || lo > mx) {
        memset(words, 0, nw * 8);
        return;
    }
    if (lo <= mn && mx <= hi) {
        vp_fill_ones(words, count, nw);
        return;
    }
    vp_block_planes bp;
    vp_get_block_planes(c, b, &bp);
    unsigned w = bp.w;
    uint64_t wmask = vp_mask(w);
    uint64_t r_lo = lo <= mn ? 0 : (uint64_t)lo - (uint64_t)mn;
    uint64_t r_hi = hi >= mx ? wmask : (uint64_t)hi - (uint64_t)mn;

    uint64_t tail = vp_tail_mask(count);
    if (r_lo == r_hi) {
        /* Equality fast path. */
        uint64_t pass[VP_BLOCK_WORDS];
        for (size_t wi = 0; wi < nw; wi++) pass[wi] = wi + 1 < nw ? ~UINT64_C(0) : tail;
        for (unsigned p = 0; p < w; p++) {
            unsigned bit = w - 1u - p;
            bool need1 = ((r_lo >> bit) & 1u) != 0;
            uint8_t tag = bp.tag[p];
            if ((need1 && tag == VP_PLANE_ZERO) || (!need1 && tag == VP_PLANE_ONE)) {
                memset(words, 0, nw * 8);
                return;
            }
            if (tag != VP_PLANE_RAW) continue;
            uint64_t any = 0;
            for (size_t wi = 0; wi < nw; wi++) {
                uint64_t pw;
                memcpy(&pw, bp.plane[p] + wi, 8);
                pass[wi] &= need1 ? pw : ~pw;
                any |= pass[wi];
            }
            if (!any) {
                memset(words, 0, nw * 8);
                return;
            }
        }
        memcpy(words, pass, nw * 8);
        return;
    }

    uint64_t pass[VP_BLOCK_WORDS], eq_lo[VP_BLOCK_WORDS], eq_hi[VP_BLOCK_WORDS];
    bool has_lo = r_lo > 0, has_hi = r_hi < wmask;
    for (size_t wi = 0; wi < nw; wi++) {
        uint64_t init = wi + 1 < nw ? ~UINT64_C(0) : tail;
        pass[wi] = init;
        eq_lo[wi] = has_lo ? init : 0;
        eq_hi[wi] = has_hi ? init : 0;
    }
    for (unsigned p = 0; p < w; p++) {
        unsigned bit = w - 1u - p;
        bool lo1 = has_lo && (((r_lo >> bit) & 1u) != 0);
        bool hi1 = has_hi && (((r_hi >> bit) & 1u) != 0);
        uint8_t tag = bp.tag[p];
        uint64_t undecided = 0;
        if (tag == VP_PLANE_ZERO) {
            if (has_lo) {
                if (lo1) {
                    for (size_t wi = 0; wi < nw; wi++) {
                        pass[wi] &= ~eq_lo[wi];
                        eq_lo[wi] = 0;
                    }
                }
                if (has_hi) {
                    for (size_t wi = 0; wi < nw; wi++) eq_lo[wi] &= pass[wi];
                }
            }
            if (has_hi) {
                if (hi1) {
                    for (size_t wi = 0; wi < nw; wi++) eq_hi[wi] = 0;
                } else if (has_lo) {
                    for (size_t wi = 0; wi < nw; wi++) eq_hi[wi] &= pass[wi];
                }
            }
            for (size_t wi = 0; wi < nw; wi++) undecided |= eq_lo[wi] | eq_hi[wi];
        } else if (tag == VP_PLANE_ONE) {
            if (has_lo && !lo1) {
                for (size_t wi = 0; wi < nw; wi++) eq_lo[wi] = 0;
            }
            if (has_hi) {
                if (!hi1) {
                    for (size_t wi = 0; wi < nw; wi++) {
                        pass[wi] &= ~eq_hi[wi];
                        eq_hi[wi] = 0;
                    }
                }
                if (has_lo && !hi1) {
                    for (size_t wi = 0; wi < nw; wi++) eq_lo[wi] &= pass[wi];
                }
            }
            for (size_t wi = 0; wi < nw; wi++) undecided |= eq_lo[wi] | eq_hi[wi];
        } else {
            const uint64_t *plane = bp.plane[p];
            if (!has_hi) {
                if (lo1) {
                    for (size_t wi = 0; wi < nw; wi++) {
                        uint64_t pw;
                        memcpy(&pw, plane + wi, 8);
                        pass[wi] &= ~(eq_lo[wi] & ~pw);
                        eq_lo[wi] &= pass[wi];
                        undecided |= eq_lo[wi];
                    }
                } else {
                    for (size_t wi = 0; wi < nw; wi++) {
                        uint64_t pw;
                        memcpy(&pw, plane + wi, 8);
                        eq_lo[wi] &= ~pw;
                        undecided |= eq_lo[wi];
                    }
                }
            } else if (!has_lo) {
                if (!hi1) {
                    for (size_t wi = 0; wi < nw; wi++) {
                        uint64_t pw;
                        memcpy(&pw, plane + wi, 8);
                        pass[wi] &= ~(eq_hi[wi] & pw);
                        eq_hi[wi] &= pass[wi];
                        undecided |= eq_hi[wi];
                    }
                } else {
                    for (size_t wi = 0; wi < nw; wi++) {
                        uint64_t pw;
                        memcpy(&pw, plane + wi, 8);
                        eq_hi[wi] &= pw;
                        undecided |= eq_hi[wi];
                    }
                }
            } else {
                for (size_t wi = 0; wi < nw; wi++) {
                    uint64_t pw;
                    memcpy(&pw, plane + wi, 8);
                    uint64_t pa = pass[wi], el = eq_lo[wi], eh = eq_hi[wi];
                    if (lo1) pa &= ~(el & ~pw); else el &= ~pw;
                    if (!hi1) pa &= ~(eh & pw); else eh &= pw;
                    el &= pa;
                    eh &= pa;
                    pass[wi] = pa;
                    eq_lo[wi] = el;
                    eq_hi[wi] = eh;
                    undecided |= el | eh;
                }
            }
        }
        if (!undecided) break;
    }
    memcpy(words, pass, nw * 8);
}

/* ---- median helpers: count <= thr and min > thr ---- */

size_t vp_count_le_block(const vp_col *c, size_t b, int64_t thr, int64_t lo_known, int64_t hi_known,
                         const uint64_t *cand, uint64_t *le_out)
{
    size_t count = vp_block_len(c->n, b);
    size_t nw = vp_words(count);
    int64_t mn = c->mins[b], mx = c->maxs[b];
    if (thr >= mx) {
        if (cand) {
            if (le_out) memcpy(le_out, cand, nw * 8);
            return (size_t)vp_popcnt_words(cand, nw);
        }
        if (le_out) vp_fill_ones(le_out, count, nw);
        return count;
    }
    if (thr < mn) {
        if (le_out) memset(le_out, 0, nw * 8);
        return 0;
    }
    vp_block_planes bp;
    vp_get_block_planes(c, b, &bp);
    unsigned w = bp.w;
    uint64_t r_thr = (uint64_t)thr - (uint64_t)mn;
    unsigned p_start = 0;
    if (lo_known <= hi_known) {
        uint64_t r_lo = lo_known <= mn ? 0 : (uint64_t)lo_known - (uint64_t)mn;
        uint64_t r_hi = hi_known >= mx ? vp_mask(w) : (uint64_t)hi_known - (uint64_t)mn;
        if (r_lo <= r_hi) {
            uint64_t diff = r_lo ^ r_hi;
            unsigned top_bit = diff ? vp_bit_length(diff) - 1u : 0u;
            if (top_bit + 1u < w) p_start = w - 1u - top_bit;
        }
    }
    uint64_t tail = vp_tail_mask(count);
    uint64_t eq[VP_BLOCK_WORDS], lt[VP_BLOCK_WORDS];
    uint64_t any_eq = 0;
    for (size_t wi = 0; wi < nw; wi++) {
        uint64_t init = cand ? cand[wi] : (wi + 1 < nw ? ~UINT64_C(0) : tail);
        eq[wi] = init;
        lt[wi] = 0;
        any_eq |= init;
    }
    for (unsigned p = p_start; p < w && any_eq; p++) {
        unsigned bit = w - 1u - p;
        bool t1 = ((r_thr >> bit) & 1u) != 0;
        uint8_t tag = bp.tag[p];
        if (tag == VP_PLANE_ZERO) {
            if (t1) {
                for (size_t wi = 0; wi < nw; wi++) { lt[wi] |= eq[wi]; eq[wi] = 0; }
                any_eq = 0;
            }
            continue;
        }
        if (tag == VP_PLANE_ONE) {
            if (!t1) {
                for (size_t wi = 0; wi < nw; wi++) eq[wi] = 0;
                any_eq = 0;
            }
            continue;
        }
        any_eq = 0;
        for (size_t wi = 0; wi < nw; wi++) {
            uint64_t pw;
            memcpy(&pw, bp.plane[p] + wi, 8);
            if (t1) {
                lt[wi] |= eq[wi] & ~pw;
                eq[wi] &= pw;
            } else {
                eq[wi] &= ~pw;
            }
            any_eq |= eq[wi];
        }
    }
    size_t total = 0;
    for (size_t wi = 0; wi < nw; wi++) {
        uint64_t m = lt[wi] | eq[wi];
        if (le_out) le_out[wi] = m;
        total += (size_t)vp_popcnt_u64(m);
    }
    return total;
}

int vp_min_gt_block(const vp_col *c, size_t b, int64_t thr, const uint64_t *sel, int64_t *out_min)
{
    size_t count = vp_block_len(c->n, b);
    size_t nw = vp_words(count);
    int64_t mn = c->mins[b], mx = c->maxs[b];
    if (thr >= mx) return 0;
    uint64_t tail = vp_tail_mask(count);
    uint64_t cand[VP_BLOCK_WORDS];
    if (thr < mn) {
        for (size_t wi = 0; wi < nw; wi++) cand[wi] = sel ? sel[wi] : (wi + 1 < nw ? ~UINT64_C(0) : tail);
    } else {
        uint64_t le[VP_BLOCK_WORDS];
        vp_count_le_block(c, b, thr, mn, mx, sel, le);
        for (size_t wi = 0; wi < nw; wi++) {
            uint64_t s = sel ? sel[wi] : (wi + 1 < nw ? ~UINT64_C(0) : tail);
            cand[wi] = s & ~le[wi];
        }
    }
    uint64_t any = 0;
    for (size_t wi = 0; wi < nw; wi++) any |= cand[wi];
    if (!any) return 0;
    vp_block_planes bp;
    vp_get_block_planes(c, b, &bp);
    uint64_t r_min = 0;
    for (unsigned p = 0; p < bp.w; p++) {
        unsigned bit = bp.w - 1u - p;
        uint8_t tag = bp.tag[p];
        if (tag == VP_PLANE_ZERO) continue;
        if (tag == VP_PLANE_ONE) {
            r_min |= UINT64_C(1) << bit;
            continue;
        }
        uint64_t has0 = 0;
        for (size_t wi = 0; wi < nw; wi++) {
            uint64_t pw;
            memcpy(&pw, bp.plane[p] + wi, 8);
            has0 |= cand[wi] & ~pw;
        }
        if (has0) {
            for (size_t wi = 0; wi < nw; wi++) {
                uint64_t pw;
                memcpy(&pw, bp.plane[p] + wi, 8);
                cand[wi] &= ~pw;
            }
        } else {
            r_min |= UINT64_C(1) << bit;
        }
    }
    *out_min = (int64_t)((uint64_t)mn + r_min);
    return 1;
}

/* ---- hardware-POPCNT filtered and nullable SUM ---- */

static inline bool vp_build_mask(size_t count, size_t nw, const uint64_t *sel,
                                 const uint64_t *valid_a, const uint64_t *valid_b,
                                 uint64_t out[VP_BLOCK_WORDS], uint64_t *cnt_out)
{
    uint64_t tail = vp_tail_mask(count);
    if (!sel && !valid_a && !valid_b) {
        *cnt_out = count;
        return false; /* all-ones */
    }
    uint64_t cnt = 0;
    bool all = true;
    for (size_t wi = 0; wi < nw; wi++) {
        uint64_t full = wi + 1 < nw ? ~UINT64_C(0) : tail;
        uint64_t m = full;
        if (sel) m &= sel[wi];
        if (valid_a) m &= valid_a[wi];
        if (valid_b) m &= valid_b[wi];
        out[wi] = m;
        cnt += vp_popcnt_u64(m);
        if (m != full) all = false;
    }
    *cnt_out = cnt;
    return !all;
}

__int128 vp_sum_masked(const vp_col *c, size_t b0, size_t nb, const uint64_t *sel,
                       const uint64_t *valid, uint64_t *cnt_out)
{
    __int128 total = 0;
    uint64_t total_cnt = 0;
    for (size_t off = 0; off < nb; off++) {
        size_t b = b0 + off;
        size_t count = vp_block_len(c->n, b);
        size_t nw = vp_words(count);
        size_t woff = off * VP_BLOCK_WORDS;
        uint64_t mask[VP_BLOCK_WORDS];
        uint64_t cnt = 0;
        bool masked = vp_build_mask(count, nw, sel ? sel + woff : NULL,
                                    valid ? valid + woff : NULL, NULL, mask, &cnt);
        if (cnt == 0) continue;
        total_cnt += cnt;
        total += (__int128)cnt * (__int128)c->mins[b];
        if (c->widths[b] == 0) continue;
        vp_block_planes bp;
        vp_get_block_planes(c, b, &bp);
        unsigned __int128 res = 0;
#if defined(__aarch64__)
        uint8x16_t nm[8];
        if (masked && nw == VP_BLOCK_WORDS) {
            const uint8_t *mb = (const uint8_t *)mask;
            for (int i = 0; i < 8; i++) nm[i] = vld1q_u8(mb + i * 16);
        }
#endif
        for (unsigned p = 0; p < bp.w; p++) {
            uint8_t tag = bp.tag[p];
            if (tag == VP_PLANE_ZERO) continue;
            uint64_t pc;
            if (tag == VP_PLANE_ONE) {
                pc = cnt;
            } else if (!masked) {
                pc = vp_popcnt_words(bp.plane[p], nw);
            } else {
#if defined(__aarch64__)
                pc = nw == VP_BLOCK_WORDS ? vp_popcnt_and_128(bp.plane[p], nm)
                                          : vp_popcnt_and_words(bp.plane[p], mask, nw);
#else
                pc = vp_popcnt_and_words(bp.plane[p], mask, nw);
#endif
            }
            res += (unsigned __int128)pc << (bp.w - 1u - p);
        }
        total += (__int128)res;
    }
    if (cnt_out) *cnt_out = total_cnt;
    return total;
}

/* ---- zero-multiply affine dot product ---- */

__int128 vp_dot_masked(const vp_col *ca, const uint64_t *valid_a, __int128 a_off, __int128 a_mul,
                       const vp_col *cb, const uint64_t *valid_b, __int128 b_off, __int128 b_mul,
                       bool same_col, size_t b0, size_t nb, const uint64_t *sel, uint64_t *cnt_out)
{
    __int128 total = 0;
    uint64_t total_cnt = 0;
    bool self_sym = same_col && a_off == b_off && a_mul == b_mul;
    for (size_t off = 0; off < nb; off++) {
        size_t b = b0 + off;
        size_t count = vp_block_len(ca->n, b);
        size_t nw = vp_words(count);
        size_t woff = off * VP_BLOCK_WORDS;
        uint64_t mask[VP_BLOCK_WORDS];
        uint64_t cnt = 0;
        bool masked = vp_build_mask(count, nw, sel ? sel + woff : NULL,
                                    valid_a ? valid_a + woff : NULL,
                                    valid_b ? valid_b + woff : NULL, mask, &cnt);
        if (cnt == 0) continue;
        total_cnt += cnt;

        vp_block_planes bpa, bpb;
        vp_get_block_planes(ca, b, &bpa);
        if (same_col) bpb = bpa;
        else vp_get_block_planes(cb, b, &bpb);

        unsigned raw_a_bits[64], raw_b_bits[64];
        const uint64_t *raw_a_ptr[64], *raw_b_ptr[64];
        unsigned na = 0, nb_raw = 0;
        uint64_t one_a = 0, one_b = 0;
        for (unsigned p = 0; p < bpa.w; p++) {
            unsigned bit = bpa.w - 1u - p;
            if (bpa.tag[p] == VP_PLANE_ONE) one_a |= UINT64_C(1) << bit;
            else if (bpa.tag[p] == VP_PLANE_RAW) { raw_a_bits[na] = bit; raw_a_ptr[na++] = bpa.plane[p]; }
        }
        for (unsigned p = 0; p < bpb.w; p++) {
            unsigned bit = bpb.w - 1u - p;
            if (bpb.tag[p] == VP_PLANE_ONE) one_b |= UINT64_C(1) << bit;
            else if (bpb.tag[p] == VP_PLANE_RAW) { raw_b_bits[nb_raw] = bit; raw_b_ptr[nb_raw++] = bpb.plane[p]; }
        }

        size_t pairs = self_sym ? (size_t)na * ((size_t)na + 1u) / 2u : (size_t)na * (size_t)nb_raw;
        if (pairs > VP_DOT_MAX_PAIRS || bpa.w + bpb.w > 96u) {
            /* Decode fallback for wide columns where quadratic plane pairing loses. */
            uint64_t va[VP_BLOCK_SIZE], vb[VP_BLOCK_SIZE];
            vp_decode_block(ca, b, va);
            if (same_col) memcpy(vb, va, count * 8);
            else vp_decode_block(cb, b, vb);
            if (!masked) {
                for (size_t i = 0; i < count; i++) {
                    __int128 av = a_off + a_mul * (__int128)(int64_t)va[i];
                    __int128 bv = b_off + b_mul * (__int128)(int64_t)vb[i];
                    total += av * bv;
                }
            } else {
                for (size_t wi = 0; wi < nw; wi++) {
                    for (uint64_t m = mask[wi]; m; m &= m - 1u) {
                        size_t i = wi * 64 + (size_t)__builtin_ctzll(m);
                        __int128 av = a_off + a_mul * (__int128)(int64_t)va[i];
                        __int128 bv = b_off + b_mul * (__int128)(int64_t)vb[i];
                        total += av * bv;
                    }
                }
            }
            continue;
        }

        __int128 alpha = a_off + a_mul * ((__int128)ca->mins[b] + (__int128)one_a);
        __int128 beta = b_off + b_mul * ((__int128)cb->mins[b] + (__int128)one_b);
        total += (__int128)cnt * alpha * beta;
        if (na == 0 && nb_raw == 0) continue;

#if defined(__aarch64__)
        uint8x16_t nm[8];
        if (masked && nw == VP_BLOCK_WORDS) {
            const uint8_t *mb = (const uint8_t *)mask;
            for (int i = 0; i < 8; i++) nm[i] = vld1q_u8(mb + i * 16);
        }
#endif
        unsigned __int128 sum_ra = 0, sum_rb = 0, sum_rab = 0;
        if (self_sym) {
            unsigned __int128 diag = 0, off_diag = 0;
            for (unsigned i = 0; i < na; i++) {
                uint64_t ci;
                if (!masked) ci = vp_popcnt_words(raw_a_ptr[i], nw);
#if defined(__aarch64__)
                else if (nw == VP_BLOCK_WORDS) ci = vp_popcnt_and_128(raw_a_ptr[i], nm);
#endif
                else ci = vp_popcnt_and_words(raw_a_ptr[i], mask, nw);
                sum_ra += (unsigned __int128)ci << raw_a_bits[i];
                diag += (unsigned __int128)ci << (2u * raw_a_bits[i]);
                for (unsigned j = i + 1u; j < na; j++) {
                    uint64_t cij;
                    if (!masked) cij = vp_popcnt_and2_words(raw_a_ptr[i], raw_a_ptr[j], nw);
#if defined(__aarch64__)
                    else if (nw == VP_BLOCK_WORDS) cij = vp_popcnt_and3_128(raw_a_ptr[i], raw_a_ptr[j], nm);
#endif
                    else cij = vp_popcnt_and3_words(raw_a_ptr[i], raw_a_ptr[j], mask, nw);
                    off_diag += (unsigned __int128)cij << (raw_a_bits[i] + raw_a_bits[j]);
                }
            }
            sum_rb = sum_ra;
            sum_rab = diag + (off_diag << 1);
        } else {
            for (unsigned i = 0; i < na; i++) {
                uint64_t ci;
                if (!masked) ci = vp_popcnt_words(raw_a_ptr[i], nw);
#if defined(__aarch64__)
                else if (nw == VP_BLOCK_WORDS) ci = vp_popcnt_and_128(raw_a_ptr[i], nm);
#endif
                else ci = vp_popcnt_and_words(raw_a_ptr[i], mask, nw);
                sum_ra += (unsigned __int128)ci << raw_a_bits[i];
                for (unsigned j = 0; j < nb_raw; j++) {
                    uint64_t cij;
                    if (!masked) cij = vp_popcnt_and2_words(raw_a_ptr[i], raw_b_ptr[j], nw);
#if defined(__aarch64__)
                    else if (nw == VP_BLOCK_WORDS) cij = vp_popcnt_and3_128(raw_a_ptr[i], raw_b_ptr[j], nm);
#endif
                    else cij = vp_popcnt_and3_words(raw_a_ptr[i], raw_b_ptr[j], mask, nw);
                    sum_rab += (unsigned __int128)cij << (raw_a_bits[i] + raw_b_bits[j]);
                }
            }
            for (unsigned j = 0; j < nb_raw; j++) {
                uint64_t cj;
                if (!masked) cj = vp_popcnt_words(raw_b_ptr[j], nw);
#if defined(__aarch64__)
                else if (nw == VP_BLOCK_WORDS) cj = vp_popcnt_and_128(raw_b_ptr[j], nm);
#endif
                else cj = vp_popcnt_and_words(raw_b_ptr[j], mask, nw);
                sum_rb += (unsigned __int128)cj << raw_b_bits[j];
            }
        }
        total += alpha * b_mul * (__int128)sum_rb
               + beta * a_mul * (__int128)sum_ra
               + a_mul * b_mul * (__int128)sum_rab;
    }
    if (cnt_out) *cnt_out = total_cnt;
    return total;
}

/* ---- two-column comparison (a op b) ---- */

static inline uint64_t vp_apply_op(int op, uint64_t lt, uint64_t eq, uint64_t active)
{
    switch (op) {
    case BM_CMP_GT: return active & ~(lt | eq);
    case BM_CMP_GE: return active & ~lt;
    case BM_CMP_LT: return lt & active;
    case BM_CMP_LE: return (lt | eq) & active;
    case BM_CMP_EQ: return eq & active;
    default:        return active & ~eq; /* BM_CMP_NE */
    }
}

static inline int vp_flip_op(int op)
{
    switch (op) {
    case BM_CMP_GT: return BM_CMP_LT;
    case BM_CMP_GE: return BM_CMP_LE;
    case BM_CMP_LT: return BM_CMP_GT;
    case BM_CMP_LE: return BM_CMP_GE;
    default:        return op;
    }
}

void vp_cmp_col_block(const vp_col *ca, const vp_col *cb, size_t b, int op,
                      const uint64_t *sel, uint64_t *out)
{
    size_t count = vp_block_len(ca->n, b);
    size_t nw = vp_words(count);
    uint64_t tail = vp_tail_mask(count);
    uint64_t active[VP_BLOCK_WORDS];
    uint64_t any = 0;
    for (size_t wi = 0; wi < nw; wi++) {
        uint64_t full = wi + 1 < nw ? ~UINT64_C(0) : tail;
        active[wi] = sel ? (sel[wi] & full) : full;
        any |= active[wi];
    }
    if (!any) {
        memset(out, 0, nw * 8);
        return;
    }
    int64_t min_a = ca->mins[b], max_a = ca->maxs[b];
    int64_t min_b = cb->mins[b], max_b = cb->maxs[b];
    if (max_a < min_b) {
        for (size_t wi = 0; wi < nw; wi++) out[wi] = vp_apply_op(op, active[wi], 0, active[wi]);
        return;
    }
    if (min_a > max_b) {
        for (size_t wi = 0; wi < nw; wi++) out[wi] = vp_apply_op(op, 0, 0, active[wi]);
        return;
    }
    if (min_a == max_a && min_b == max_b && min_a == min_b) {
        for (size_t wi = 0; wi < nw; wi++) out[wi] = vp_apply_op(op, 0, active[wi], active[wi]);
        return;
    }

    int64_t base_a = min_a, base_b = min_b;
    if (base_a < base_b) {
        const vp_col *tmp = ca; ca = cb; cb = tmp;
        base_a = min_b; base_b = min_a;
        op = vp_flip_op(op);
    }
    vp_block_planes bpa, bpb;
    vp_get_block_planes(ca, b, &bpa);
    vp_get_block_planes(cb, b, &bpb);
    unsigned W = bpa.w > bpb.w ? bpa.w : bpb.w;

    if (base_a == base_b) {
        /* MSB-to-LSB early-exit comparison. */
        uint64_t eq[VP_BLOCK_WORDS], lt[VP_BLOCK_WORDS];
        for (size_t wi = 0; wi < nw; wi++) { eq[wi] = active[wi]; lt[wi] = 0; }
        for (unsigned i = 0; i < W; i++) {
            unsigned bit = W - 1u - i;
            uint64_t any_eq = 0;
            for (size_t wi = 0; wi < nw; wi++) {
                uint64_t pa = vp_load_word_safe(&bpa, bit, wi);
                uint64_t pb = vp_load_word_safe(&bpb, bit, wi);
                lt[wi] |= eq[wi] & (~pa & pb);
                eq[wi] &= ~(pa ^ pb);
                any_eq |= eq[wi];
            }
            if (!any_eq) break;
        }
        for (size_t wi = 0; wi < nw; wi++) out[wi] = vp_apply_op(op, lt[wi], eq[wi], active[wi]);
        return;
    }

    /* base_a > base_b and base_a <= max_b, so 0 < D <= span_b < 2^{w_b} <= 2^W. */
    uint64_t D = (uint64_t)base_a - (uint64_t)base_b;
    for (size_t wi = 0; wi < nw; wi++) {
        uint64_t act = active[wi];
        if (!act) { out[wi] = 0; continue; }
        uint64_t carry = 0, lt = 0, eq = act;
        for (unsigned bit = 0; bit < W; bit++) {
            uint64_t pa = vp_load_word_safe(&bpa, bit, wi);
            uint64_t pb = vp_load_word_safe(&bpb, bit, wi);
            uint64_t da = ((D >> bit) & 1u) ? ~UINT64_C(0) : 0;
            uint64_t axb = pa ^ da;
            uint64_t s = axb ^ carry;
            carry = (pa & da) | (carry & axb);
            uint64_t eq_k = ~(s ^ pb);
            lt = (~s & pb) | (eq_k & lt);
            eq &= eq_k;
        }
        /* If carry out of bit W-1, r_a + D >= 2^W > r_b strictly. */
        lt &= ~carry;
        eq &= ~carry;
        out[wi] = vp_apply_op(op, lt, eq, act);
    }
}

/* ---- single-block O(w) radix TOP-K selection ---- */

size_t vp_select_topk_block(const vp_col *c, size_t b, const uint64_t *sel, size_t k, bool desc,
                            bool include_ties, uint64_t *winners_out, int64_t *kth_val_out)
{
    size_t count = vp_block_len(c->n, b);
    size_t nw = vp_words(count);
    uint64_t tail = vp_tail_mask(count);
    if (k == 0) {
        memset(winners_out, 0, nw * 8);
        return 0;
    }
    uint64_t cand[VP_BLOCK_WORDS];
    size_t total = 0;
    for (size_t wi = 0; wi < nw; wi++) {
        uint64_t full = wi + 1 < nw ? ~UINT64_C(0) : tail;
        cand[wi] = sel ? (sel[wi] & full) : full;
        total += (size_t)vp_popcnt_u64(cand[wi]);
    }
    if (total == 0) {
        memset(winners_out, 0, nw * 8);
        return 0;
    }
    int64_t mn = c->mins[b], mx = c->maxs[b];
    if (k >= total) {
        memcpy(winners_out, cand, nw * 8);
        if (kth_val_out) {
            if (!sel) {
                *kth_val_out = desc ? mn : mx;
            } else {
                vp_block_planes bp;
                vp_get_block_planes(c, b, &bp);
                uint64_t r = 0;
                for (unsigned p = 0; p < bp.w; p++) {
                    unsigned bit = bp.w - 1u - p;
                    bool want_bit1 = !desc;
                    uint8_t tag = bp.tag[p];
                    if (tag == VP_PLANE_ZERO) continue;
                    if (tag == VP_PLANE_ONE) { r |= UINT64_C(1) << bit; continue; }
                    uint64_t any_pref = 0;
                    for (size_t wi = 0; wi < nw; wi++) {
                        uint64_t pw;
                        memcpy(&pw, bp.plane[p] + wi, 8);
                        any_pref |= cand[wi] & (want_bit1 ? pw : ~pw);
                    }
                    if (any_pref) {
                        if (want_bit1) r |= UINT64_C(1) << bit;
                        for (size_t wi = 0; wi < nw; wi++) {
                            uint64_t pw;
                            memcpy(&pw, bp.plane[p] + wi, 8);
                            cand[wi] &= want_bit1 ? pw : ~pw;
                        }
                    } else if (!want_bit1) {
                        r |= UINT64_C(1) << bit;
                    }
                }
                *kth_val_out = (int64_t)((uint64_t)mn + r);
            }
        }
        return total;
    }

    vp_block_planes bp;
    vp_get_block_planes(c, b, &bp);
    uint64_t winners[VP_BLOCK_WORDS] = { 0 };
    uint64_t r_kth = 0;
    size_t rem = k, emitted = 0;
    for (unsigned p = 0; p < bp.w; p++) {
        unsigned bit = bp.w - 1u - p;
        uint8_t tag = bp.tag[p];
        if (tag == VP_PLANE_ZERO) {
            /* All candidates have bit 0; nothing splits. */
            continue;
        }
        if (tag == VP_PLANE_ONE) {
            r_kth |= UINT64_C(1) << bit;
            continue;
        }
        uint64_t cnt = 0;
        for (size_t wi = 0; wi < nw; wi++) {
            uint64_t pw;
            memcpy(&pw, bp.plane[p] + wi, 8);
            uint64_t pref = desc ? pw : ~pw;
            cnt += vp_popcnt_u64(cand[wi] & pref);
        }
        if (cnt >= rem) {
            if (desc) r_kth |= UINT64_C(1) << bit;
            for (size_t wi = 0; wi < nw; wi++) {
                uint64_t pw;
                memcpy(&pw, bp.plane[p] + wi, 8);
                cand[wi] &= desc ? pw : ~pw;
            }
        } else {
            if (!desc) r_kth |= UINT64_C(1) << bit;
            for (size_t wi = 0; wi < nw; wi++) {
                uint64_t pw;
                memcpy(&pw, bp.plane[p] + wi, 8);
                uint64_t pref = desc ? pw : ~pw;
                winners[wi] |= cand[wi] & pref;
                cand[wi] &= ~pref;
            }
            emitted += (size_t)cnt;
            rem -= (size_t)cnt;
        }
    }
    if (kth_val_out) *kth_val_out = (int64_t)((uint64_t)mn + r_kth);
    if (include_ties) {
        for (size_t wi = 0; wi < nw; wi++) {
            winners[wi] |= cand[wi];
            emitted += (size_t)vp_popcnt_u64(cand[wi]);
        }
    } else {
        for (size_t wi = 0; wi < nw && rem > 0; wi++) {
            uint64_t m = cand[wi];
            while (m && rem > 0) {
                uint64_t low = m & (~m + 1u);
                winners[wi] |= low;
                m ^= low;
                emitted++;
                rem--;
            }
        }
    }
    memcpy(winners_out, winners, nw * 8);
    return emitted;
}
