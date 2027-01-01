/* Pure C11 / SIMD (ARM64 NEON, x86-64 AVX2) 4-bit LUT and dictionary histogram kernels. */
#include "_lut4.h"

#include <string.h>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#if defined(__x86_64__)
#include <immintrin.h>

static inline int
lut4_has_avx2(void)
{
    static int cached = -1;
    if (cached < 0) {
        cached = __builtin_cpu_supports("avx2") ? 1 : 0;
    }
    return cached;
}
#endif

int lut4_force_portable = 0;

int
lut4_have_simd(void)
{
    if (lut4_force_portable) {
        return 0;
    }
#if defined(__aarch64__)
    return 1;
#elif defined(__x86_64__)
    return lut4_has_avx2();
#else
    return 0;
#endif
}

static inline uint64_t
tail_mask64(size_t rem)
{
    return rem == 0 ? 0 : (rem >= 64 ? ~UINT64_C(0) : ((UINT64_C(1) << rem) - 1));
}

static inline unsigned
swar_popcount64(uint64_t x)
{
    x -= (x >> 1) & UINT64_C(0x5555555555555555);
    x = (x & UINT64_C(0x3333333333333333)) + ((x >> 2) & UINT64_C(0x3333333333333333));
    x = (x + (x >> 4)) & UINT64_C(0x0f0f0f0f0f0f0f0f);
    return (unsigned)((x * UINT64_C(0x0101010101010101)) >> 56);
}

/* ---- Portable scalar implementations ---- */

static void
lut4_eval_u8_scalar(const uint8_t *codes, const uint8_t lut[16], uint8_t *out, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        out[i] = lut[codes[i] & 15];
    }
}

static void
lut4_eval_u16_scalar(const uint8_t *codes, const uint16_t lut[16], uint16_t *out, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        out[i] = lut[codes[i] & 15];
    }
}

static void
lut4_eval_u32_scalar(const uint8_t *codes, const uint32_t lut[16], uint32_t *out, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        out[i] = lut[codes[i] & 15];
    }
}

static void
lut4_eval_u64_scalar(const uint8_t *codes, const uint64_t lut[16], uint64_t *out, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        out[i] = lut[codes[i] & 15];
    }
}

static void
lut4_eval_bitmask_scalar(const uint8_t *codes, const uint8_t bool_lut[16], uint64_t *words, size_t n)
{
    for (size_t base = 0; base < n; base += 64) {
        size_t m = n - base < 64 ? n - base : 64;
        uint64_t w = 0;
        for (size_t i = 0; i < m; i++) {
            w |= (uint64_t)(bool_lut[codes[base + i] & 15] != 0) << i;
        }
        words[base >> 6] = w;
    }
}

static uint64_t
lut4_sum_u8_unmasked_scalar(const uint8_t *codes, const uint8_t lut[16], size_t n)
{
    uint64_t sum = 0;
    for (size_t i = 0; i < n; i++) {
        sum += lut[codes[i] & 15];
    }
    return sum;
}

static uint64_t
lut4_sum_u8_masked_scalar(const uint8_t *codes, const uint8_t lut[16], const uint64_t *mask, size_t n)
{
    if (mask == NULL) {
        return lut4_sum_u8_unmasked_scalar(codes, lut, n);
    }
    uint64_t sum = 0;
    size_t nwords = n >> 6;
    for (size_t wi = 0; wi < nwords; wi++) {
        uint64_t w = mask[wi];
        const uint8_t *p = codes + (wi << 6);
        if (w == 0) {
            continue;
        }
        if (w == ~UINT64_C(0)) {
            for (size_t i = 0; i < 64; i++) {
                sum += lut[p[i] & 15];
            }
            continue;
        }
        while (w) {
            unsigned bit = (unsigned)__builtin_ctzll(w);
            w &= w - 1;
            sum += lut[p[bit] & 15];
        }
    }
    size_t rem = n & 63;
    if (rem) {
        uint64_t w = mask[nwords] & tail_mask64(rem);
        const uint8_t *p = codes + (nwords << 6);
        while (w) {
            unsigned bit = (unsigned)__builtin_ctzll(w);
            w &= w - 1;
            sum += lut[p[bit] & 15];
        }
    }
    return sum;
}

static void
bp256_unpack4_group_scalar(const uint8_t *src, unsigned width, uint8_t out[256])
{
    if (width == 0) {
        memset(out, 0, 256);
        return;
    }
    unsigned wmask = (1u << width) - 1u;
    for (unsigned r = 0; r < 8; r++) {
        unsigned bit = r * width;
        unsigned k = bit >> 3;
        unsigned s = bit & 7;
        const uint8_t *p0 = src + 32u * k;
        uint8_t *dst = out + 32u * r;
        if (s + width <= 8) {
            for (unsigned l = 0; l < 32; l++) {
                dst[l] = (uint8_t)((p0[l] >> s) & wmask);
            }
        } else {
            const uint8_t *p1 = p0 + 32;
            unsigned rsh = 8u - s;
            for (unsigned l = 0; l < 32; l++) {
                dst[l] = (uint8_t)(((unsigned)(p0[l] >> s) | ((unsigned)p1[l] << rsh)) & wmask);
            }
        }
    }
}

static void
lut4_bp256_unpack4_scalar(const uint8_t *src, unsigned width, size_t groups, uint8_t *out)
{
    for (size_t g = 0; g < groups; g++) {
        bp256_unpack4_group_scalar(src + g * 32u * width, width, out + g * 256u);
    }
}

static uint64_t
lut4_bp256_sum_u8_masked_scalar(const uint8_t *src, unsigned width, size_t groups,
                                const uint8_t lut[16], const uint64_t *mask, size_t n)
{
    uint64_t total = 0;
    uint8_t tmp[256];
    for (size_t g = 0; g < groups; g++) {
        size_t base = g * 256u;
        if (base >= n) {
            break;
        }
        size_t take = n - base < 256u ? n - base : 256u;
        bp256_unpack4_group_scalar(src + g * 32u * width, width, tmp);
        total += lut4_sum_u8_masked_scalar(tmp, lut, mask ? mask + g * 4u : NULL, take);
    }
    return total;
}

static void
lut4_bp256_eval_u64_scalar(const uint8_t *src, unsigned width, size_t groups,
                           const uint64_t lut[16], uint64_t *out, size_t n)
{
    uint8_t tmp[256];
    for (size_t g = 0; g < groups; g++) {
        size_t base = g * 256u;
        if (base >= n) {
            break;
        }
        size_t take = n - base < 256u ? n - base : 256u;
        bp256_unpack4_group_scalar(src + g * 32u * width, width, tmp);
        lut4_eval_u64_scalar(tmp, lut, out + base, take);
    }
}

/* ---- ARM64 NEON implementations ---- */
#if defined(__aarch64__)

static const uint8_t LUT4_BIT_OF_BYTE[16] = {
    1, 2, 4, 8, 16, 32, 64, 128, 1, 2, 4, 8, 16, 32, 64, 128
};

static const uint8_t LUT4_BYTE_DUP_LO[16] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1
};

static inline uint8x16_t
neon_u16_to_bytes_lo(const uint16_t lut[16])
{
    uint8_t t[16];
    for (int i = 0; i < 16; i++) t[i] = (uint8_t)(lut[i] & 0xFFu);
    return vld1q_u8(t);
}

static inline uint8x16_t
neon_u16_to_bytes_hi(const uint16_t lut[16])
{
    uint8_t t[16];
    for (int i = 0; i < 16; i++) t[i] = (uint8_t)(lut[i] >> 8);
    return vld1q_u8(t);
}

static inline uint64_t
neon_pack_masks64(uint8x16_t a, uint8x16_t b, uint8x16_t c, uint8x16_t d, uint8x16_t bit)
{
    uint8x16_t ab = vpaddq_u8(vandq_u8(a, bit), vandq_u8(b, bit));
    uint8x16_t cd = vpaddq_u8(vandq_u8(c, bit), vandq_u8(d, bit));
    uint8x16_t all = vpaddq_u8(ab, cd);
    return vgetq_lane_u64(vreinterpretq_u64_u8(vpaddq_u8(all, all)), 0);
}

/* Convert a 64-bit mask word into 4 byte-mask vectors (0xFF or 0x00). */
static inline void
neon_expand_mask64(uint64_t w, uint8x16_t bit, uint8x16_t out[4])
{
    uint8x16_t wb = vreinterpretq_u8_u64(vdupq_n_u64(w));
    uint8x16_t d0 = vld1q_u8(LUT4_BYTE_DUP_LO);
    uint8x16_t k2 = vdupq_n_u8(2);
    uint8x16_t b0 = vqtbl1q_u8(wb, d0);
    uint8x16_t b1 = vqtbl1q_u8(wb, vaddq_u8(d0, k2));
    uint8x16_t b2 = vqtbl1q_u8(wb, vaddq_u8(d0, vdupq_n_u8(4)));
    uint8x16_t b3 = vqtbl1q_u8(wb, vaddq_u8(d0, vdupq_n_u8(6)));
    out[0] = vtstq_u8(b0, bit);
    out[1] = vtstq_u8(b1, bit);
    out[2] = vtstq_u8(b2, bit);
    out[3] = vtstq_u8(b3, bit);
}

/* Load 8 byte-sliced lookup tables from 16 uint64_t entries. */
static inline void
neon_load_u64_tables(const uint64_t lut[16], uint8x16_t t[8])
{
    uint8_t b[8][16];
    for (int j = 0; j < 16; j++) {
        uint64_t v = lut[j];
        for (int k = 0; k < 8; k++) {
            b[k][j] = (uint8_t)(v >> (8 * k));
        }
    }
    for (int k = 0; k < 8; k++) {
        t[k] = vld1q_u8(b[k]);
    }
}

/* Emit 16 uint64_t outputs from 16 masked 4-bit codes. */
static inline void
neon_eval_u64_16(uint8x16_t c, const uint8x16_t t[8], uint64_t *out)
{
    uint8x16_t r0 = vqtbl1q_u8(t[0], c);
    uint8x16_t r1 = vqtbl1q_u8(t[1], c);
    uint8x16_t r2 = vqtbl1q_u8(t[2], c);
    uint8x16_t r3 = vqtbl1q_u8(t[3], c);
    uint8x16_t r4 = vqtbl1q_u8(t[4], c);
    uint8x16_t r5 = vqtbl1q_u8(t[5], c);
    uint8x16_t r6 = vqtbl1q_u8(t[6], c);
    uint8x16_t r7 = vqtbl1q_u8(t[7], c);

    uint16x8_t p01_l = vreinterpretq_u16_u8(vzip1q_u8(r0, r1));
    uint16x8_t p01_h = vreinterpretq_u16_u8(vzip2q_u8(r0, r1));
    uint16x8_t p23_l = vreinterpretq_u16_u8(vzip1q_u8(r2, r3));
    uint16x8_t p23_h = vreinterpretq_u16_u8(vzip2q_u8(r2, r3));
    uint16x8_t p45_l = vreinterpretq_u16_u8(vzip1q_u8(r4, r5));
    uint16x8_t p45_h = vreinterpretq_u16_u8(vzip2q_u8(r4, r5));
    uint16x8_t p67_l = vreinterpretq_u16_u8(vzip1q_u8(r6, r7));
    uint16x8_t p67_h = vreinterpretq_u16_u8(vzip2q_u8(r6, r7));

    uint32x4_t d03_0 = vreinterpretq_u32_u16(vzip1q_u16(p01_l, p23_l));
    uint32x4_t d03_1 = vreinterpretq_u32_u16(vzip2q_u16(p01_l, p23_l));
    uint32x4_t d03_2 = vreinterpretq_u32_u16(vzip1q_u16(p01_h, p23_h));
    uint32x4_t d03_3 = vreinterpretq_u32_u16(vzip2q_u16(p01_h, p23_h));
    uint32x4_t d47_0 = vreinterpretq_u32_u16(vzip1q_u16(p45_l, p67_l));
    uint32x4_t d47_1 = vreinterpretq_u32_u16(vzip2q_u16(p45_l, p67_l));
    uint32x4_t d47_2 = vreinterpretq_u32_u16(vzip1q_u16(p45_h, p67_h));
    uint32x4_t d47_3 = vreinterpretq_u32_u16(vzip2q_u16(p45_h, p67_h));

    vst1q_u64(out + 0,  vreinterpretq_u64_u32(vzip1q_u32(d03_0, d47_0)));
    vst1q_u64(out + 2,  vreinterpretq_u64_u32(vzip2q_u32(d03_0, d47_0)));
    vst1q_u64(out + 4,  vreinterpretq_u64_u32(vzip1q_u32(d03_1, d47_1)));
    vst1q_u64(out + 6,  vreinterpretq_u64_u32(vzip2q_u32(d03_1, d47_1)));
    vst1q_u64(out + 8,  vreinterpretq_u64_u32(vzip1q_u32(d03_2, d47_2)));
    vst1q_u64(out + 10, vreinterpretq_u64_u32(vzip2q_u32(d03_2, d47_2)));
    vst1q_u64(out + 12, vreinterpretq_u64_u32(vzip1q_u32(d03_3, d47_3)));
    vst1q_u64(out + 14, vreinterpretq_u64_u32(vzip2q_u32(d03_3, d47_3)));
}

static void
lut4_eval_u8_neon(const uint8_t *codes, const uint8_t lut[16], uint8_t *out, size_t n)
{
    const uint8x16_t tbl = vld1q_u8(lut);
    const uint8x16_t m15 = vdupq_n_u8(15);
    size_t i = 0;
    for (; i + 64 <= n; i += 64) {
        uint8x16_t c0 = vandq_u8(vld1q_u8(codes + i), m15);
        uint8x16_t c1 = vandq_u8(vld1q_u8(codes + i + 16), m15);
        uint8x16_t c2 = vandq_u8(vld1q_u8(codes + i + 32), m15);
        uint8x16_t c3 = vandq_u8(vld1q_u8(codes + i + 48), m15);
        vst1q_u8(out + i, vqtbl1q_u8(tbl, c0));
        vst1q_u8(out + i + 16, vqtbl1q_u8(tbl, c1));
        vst1q_u8(out + i + 32, vqtbl1q_u8(tbl, c2));
        vst1q_u8(out + i + 48, vqtbl1q_u8(tbl, c3));
    }
    for (; i + 16 <= n; i += 16) {
        vst1q_u8(out + i, vqtbl1q_u8(tbl, vandq_u8(vld1q_u8(codes + i), m15)));
    }
    lut4_eval_u8_scalar(codes + i, lut, out + i, n - i);
}

static void
lut4_eval_u16_neon(const uint8_t *codes, const uint16_t lut[16], uint16_t *out, size_t n)
{
    const uint8x16_t tlo = neon_u16_to_bytes_lo(lut);
    const uint8x16_t thi = neon_u16_to_bytes_hi(lut);
    const uint8x16_t m15 = vdupq_n_u8(15);
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        uint8x16_t c = vandq_u8(vld1q_u8(codes + i), m15);
        uint8x16x2_t v = {{ vqtbl1q_u8(tlo, c), vqtbl1q_u8(thi, c) }};
        vst2q_u8((uint8_t *)(out + i), v);
    }
    lut4_eval_u16_scalar(codes + i, lut, out + i, n - i);
}

static void
lut4_eval_u32_neon(const uint8_t *codes, const uint32_t lut[16], uint32_t *out, size_t n)
{
    uint8_t b[4][16];
    for (int j = 0; j < 16; j++) {
        uint32_t v = lut[j];
        b[0][j] = (uint8_t)(v);
        b[1][j] = (uint8_t)(v >> 8);
        b[2][j] = (uint8_t)(v >> 16);
        b[3][j] = (uint8_t)(v >> 24);
    }
    const uint8x16_t t0 = vld1q_u8(b[0]), t1 = vld1q_u8(b[1]);
    const uint8x16_t t2 = vld1q_u8(b[2]), t3 = vld1q_u8(b[3]);
    const uint8x16_t m15 = vdupq_n_u8(15);
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        uint8x16_t c = vandq_u8(vld1q_u8(codes + i), m15);
        uint8x16x4_t v = {{
            vqtbl1q_u8(t0, c), vqtbl1q_u8(t1, c),
            vqtbl1q_u8(t2, c), vqtbl1q_u8(t3, c)
        }};
        vst4q_u8((uint8_t *)(out + i), v);
    }
    lut4_eval_u32_scalar(codes + i, lut, out + i, n - i);
}

static void
lut4_eval_u64_neon(const uint8_t *codes, const uint64_t lut[16], uint64_t *out, size_t n)
{
    uint8x16_t t[8];
    neon_load_u64_tables(lut, t);
    const uint8x16_t m15 = vdupq_n_u8(15);
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        neon_eval_u64_16(vandq_u8(vld1q_u8(codes + i), m15), t, out + i);
    }
    lut4_eval_u64_scalar(codes + i, lut, out + i, n - i);
}

static void
lut4_eval_bitmask_neon(const uint8_t *codes, const uint8_t bool_lut[16], uint64_t *words, size_t n)
{
    uint8_t bl[16];
    for (int i = 0; i < 16; i++) {
        bl[i] = bool_lut[i] ? 0xFFu : 0x00u;
    }
    const uint8x16_t tbl = vld1q_u8(bl);
    const uint8x16_t m15 = vdupq_n_u8(15);
    const uint8x16_t bit = vld1q_u8(LUT4_BIT_OF_BYTE);
    size_t nwords = n >> 6;
    for (size_t w = 0; w < nwords; w++) {
        const uint8_t *p = codes + (w << 6);
        uint8x16_t r0 = vqtbl1q_u8(tbl, vandq_u8(vld1q_u8(p), m15));
        uint8x16_t r1 = vqtbl1q_u8(tbl, vandq_u8(vld1q_u8(p + 16), m15));
        uint8x16_t r2 = vqtbl1q_u8(tbl, vandq_u8(vld1q_u8(p + 32), m15));
        uint8x16_t r3 = vqtbl1q_u8(tbl, vandq_u8(vld1q_u8(p + 48), m15));
        words[w] = neon_pack_masks64(r0, r1, r2, r3, bit);
    }
    size_t done = nwords << 6;
    if (done < n) {
        lut4_eval_bitmask_scalar(codes + done, bool_lut, words + nwords, n - done);
    }
}

static uint64_t
lut4_sum_u8_masked_neon(const uint8_t *codes, const uint8_t lut[16], const uint64_t *mask, size_t n)
{
    const uint8x16_t tbl = vld1q_u8(lut);
    const uint8x16_t m15 = vdupq_n_u8(15);
    uint64_t total = 0;
    size_t i = 0;

    if (mask == NULL) {
        while (i + 64 <= n) {
            size_t steps = (n - i) >> 6;
            if (steps > 128) steps = 128;
            uint16x8_t a0 = vdupq_n_u16(0), a1 = a0, a2 = a0, a3 = a0;
            for (size_t s = 0; s < steps; s++, i += 64) {
                a0 = vpadalq_u8(a0, vqtbl1q_u8(tbl, vandq_u8(vld1q_u8(codes + i), m15)));
                a1 = vpadalq_u8(a1, vqtbl1q_u8(tbl, vandq_u8(vld1q_u8(codes + i + 16), m15)));
                a2 = vpadalq_u8(a2, vqtbl1q_u8(tbl, vandq_u8(vld1q_u8(codes + i + 32), m15)));
                a3 = vpadalq_u8(a3, vqtbl1q_u8(tbl, vandq_u8(vld1q_u8(codes + i + 48), m15)));
            }
            total += (uint64_t)vaddlvq_u16(a0) + vaddlvq_u16(a1) + vaddlvq_u16(a2) + vaddlvq_u16(a3);
        }
        return total + lut4_sum_u8_unmasked_scalar(codes + i, lut, n - i);
    }

    const uint8x16_t bit = vld1q_u8(LUT4_BIT_OF_BYTE);
    size_t nwords = n >> 6;
    uint16x8_t a0 = vdupq_n_u16(0), a1 = a0, a2 = a0, a3 = a0;
    unsigned pending = 0;
    for (size_t wi = 0; wi < nwords; wi++) {
        uint64_t w = mask[wi];
        if (w == 0) continue;
        const uint8_t *p = codes + (wi << 6);
        uint8x16_t v0 = vqtbl1q_u8(tbl, vandq_u8(vld1q_u8(p), m15));
        uint8x16_t v1 = vqtbl1q_u8(tbl, vandq_u8(vld1q_u8(p + 16), m15));
        uint8x16_t v2 = vqtbl1q_u8(tbl, vandq_u8(vld1q_u8(p + 32), m15));
        uint8x16_t v3 = vqtbl1q_u8(tbl, vandq_u8(vld1q_u8(p + 48), m15));
        if (w != ~UINT64_C(0)) {
            uint8x16_t bm[4];
            neon_expand_mask64(w, bit, bm);
            v0 = vandq_u8(v0, bm[0]);
            v1 = vandq_u8(v1, bm[1]);
            v2 = vandq_u8(v2, bm[2]);
            v3 = vandq_u8(v3, bm[3]);
        }
        a0 = vpadalq_u8(a0, v0);
        a1 = vpadalq_u8(a1, v1);
        a2 = vpadalq_u8(a2, v2);
        a3 = vpadalq_u8(a3, v3);
        if (++pending == 128) {
            total += (uint64_t)vaddlvq_u16(a0) + vaddlvq_u16(a1) + vaddlvq_u16(a2) + vaddlvq_u16(a3);
            a0 = a1 = a2 = a3 = vdupq_n_u16(0);
            pending = 0;
        }
    }
    if (pending) {
        total += (uint64_t)vaddlvq_u16(a0) + vaddlvq_u16(a1) + vaddlvq_u16(a2) + vaddlvq_u16(a3);
    }
    size_t rem = n & 63;
    if (rem) {
        uint64_t w = mask[nwords] & tail_mask64(rem);
        const uint8_t *p = codes + (nwords << 6);
        while (w) {
            unsigned idx = (unsigned)__builtin_ctzll(w);
            w &= w - 1;
            total += lut[p[idx] & 15];
        }
    }
    return total;
}

/* Extract row r (32 codes = two uint8x16_t) from a _bp256 group of width w in 1..4. */
static inline void
neon_bp256_row(const uint8_t *src, unsigned width, unsigned r, uint8x16_t *lo, uint8x16_t *hi)
{
    if (width == 1) {
        uint8x16_t m = vdupq_n_u8(1);
        uint8x16_t w0l = vld1q_u8(src), w0h = vld1q_u8(src + 16);
        *lo = vandq_u8(vshlq_u8(w0l, vdupq_n_s8(-(int8_t)r)), m);
        *hi = vandq_u8(vshlq_u8(w0h, vdupq_n_s8(-(int8_t)r)), m);
    } else if (width == 2) {
        uint8x16_t m = vdupq_n_u8(3);
        const uint8_t *p = src + (r >= 4 ? 32 : 0);
        int8_t sh = -(int8_t)((r & 3u) * 2u);
        *lo = vandq_u8(vshlq_u8(vld1q_u8(p), vdupq_n_s8(sh)), m);
        *hi = vandq_u8(vshlq_u8(vld1q_u8(p + 16), vdupq_n_s8(sh)), m);
    } else if (width == 3) {
        uint8x16_t m = vdupq_n_u8(7);
        unsigned bit = r * 3u, k = bit >> 3, s = bit & 7u;
        const uint8_t *p0 = src + 32u * k;
        uint8x16_t a0 = vshlq_u8(vld1q_u8(p0), vdupq_n_s8(-(int8_t)s));
        uint8x16_t a1 = vshlq_u8(vld1q_u8(p0 + 16), vdupq_n_s8(-(int8_t)s));
        if (s + 3u > 8u) {
            const uint8_t *p1 = p0 + 32;
            int8_t lsh = (int8_t)(8u - s);
            a0 = vorrq_u8(a0, vshlq_u8(vld1q_u8(p1), vdupq_n_s8(lsh)));
            a1 = vorrq_u8(a1, vshlq_u8(vld1q_u8(p1 + 16), vdupq_n_s8(lsh)));
        }
        *lo = vandq_u8(a0, m);
        *hi = vandq_u8(a1, m);
    } else {
        uint8x16_t m = vdupq_n_u8(15);
        const uint8_t *p = src + 32u * (r >> 1);
        uint8x16_t a0 = vld1q_u8(p), a1 = vld1q_u8(p + 16);
        if (r & 1u) {
            *lo = vshrq_n_u8(a0, 4);
            *hi = vshrq_n_u8(a1, 4);
        } else {
            *lo = vandq_u8(a0, m);
            *hi = vandq_u8(a1, m);
        }
    }
}

static void
lut4_bp256_unpack4_neon(const uint8_t *src, unsigned width, size_t groups, uint8_t *out)
{
    if (width == 0) {
        memset(out, 0, groups * 256u);
        return;
    }
    for (size_t g = 0; g < groups; g++, src += 32u * width, out += 256u) {
        for (unsigned r = 0; r < 8; r++) {
            uint8x16_t lo, hi;
            neon_bp256_row(src, width, r, &lo, &hi);
            vst1q_u8(out + 32u * r, lo);
            vst1q_u8(out + 32u * r + 16, hi);
        }
    }
}

static uint64_t
lut4_bp256_sum_u8_masked_neon(const uint8_t *src, unsigned width, size_t groups,
                              const uint8_t lut[16], const uint64_t *mask, size_t n)
{
    if (width == 0) {
        if (mask == NULL) {
            return (uint64_t)n * lut[0];
        }
        uint64_t kept = 0;
        size_t nwords = n >> 6;
        for (size_t wi = 0; wi < nwords; wi++) kept += swar_popcount64(mask[wi]);
        size_t rem = n & 63;
        if (rem) kept += swar_popcount64(mask[nwords] & tail_mask64(rem));
        return kept * lut[0];
    }

    const uint8x16_t tbl = vld1q_u8(lut);
    const uint8x16_t bit = vld1q_u8(LUT4_BIT_OF_BYTE);
    uint64_t total = 0;
    size_t whole = n >> 8;
    if (whole > groups) whole = groups;

    uint16x8_t a0 = vdupq_n_u16(0), a1 = a0, a2 = a0, a3 = a0;
    unsigned pending = 0;
    for (size_t g = 0; g < whole; g++) {
        const uint8_t *gs = src + g * 32u * width;
        for (unsigned widx = 0; widx < 4; widx++) {
            uint64_t w = mask ? mask[g * 4u + widx] : ~UINT64_C(0);
            if (w == 0) continue;
            uint8x16_t c0, c1, c2, c3;
            neon_bp256_row(gs, width, widx * 2u, &c0, &c1);
            neon_bp256_row(gs, width, widx * 2u + 1u, &c2, &c3);
            uint8x16_t v0 = vqtbl1q_u8(tbl, c0);
            uint8x16_t v1 = vqtbl1q_u8(tbl, c1);
            uint8x16_t v2 = vqtbl1q_u8(tbl, c2);
            uint8x16_t v3 = vqtbl1q_u8(tbl, c3);
            if (w != ~UINT64_C(0)) {
                uint8x16_t bm[4];
                neon_expand_mask64(w, bit, bm);
                v0 = vandq_u8(v0, bm[0]);
                v1 = vandq_u8(v1, bm[1]);
                v2 = vandq_u8(v2, bm[2]);
                v3 = vandq_u8(v3, bm[3]);
            }
            a0 = vpadalq_u8(a0, v0);
            a1 = vpadalq_u8(a1, v1);
            a2 = vpadalq_u8(a2, v2);
            a3 = vpadalq_u8(a3, v3);
            if (++pending == 128) {
                total += (uint64_t)vaddlvq_u16(a0) + vaddlvq_u16(a1) + vaddlvq_u16(a2) + vaddlvq_u16(a3);
                a0 = a1 = a2 = a3 = vdupq_n_u16(0);
                pending = 0;
            }
        }
    }
    if (pending) {
        total += (uint64_t)vaddlvq_u16(a0) + vaddlvq_u16(a1) + vaddlvq_u16(a2) + vaddlvq_u16(a3);
    }
    if (whole < groups && whole * 256u < n) {
        uint8_t tmp[256];
        size_t take = n - whole * 256u;
        bp256_unpack4_group_scalar(src + whole * 32u * width, width, tmp);
        total += lut4_sum_u8_masked_neon(tmp, lut, mask ? mask + whole * 4u : NULL, take);
    }
    return total;
}

static void
lut4_bp256_eval_u64_neon(const uint8_t *src, unsigned width, size_t groups,
                         const uint64_t lut[16], uint64_t *out, size_t n)
{
    if (width == 0) {
        uint64_t v = lut[0];
        for (size_t i = 0; i < n; i++) out[i] = v;
        return;
    }
    uint8x16_t t[8];
    neon_load_u64_tables(lut, t);
    size_t whole = n >> 8;
    if (whole > groups) whole = groups;
    for (size_t g = 0; g < whole; g++) {
        const uint8_t *gs = src + g * 32u * width;
        uint64_t *go = out + g * 256u;
        for (unsigned r = 0; r < 8; r++) {
            uint8x16_t lo, hi;
            neon_bp256_row(gs, width, r, &lo, &hi);
            neon_eval_u64_16(lo, t, go + r * 32u);
            neon_eval_u64_16(hi, t, go + r * 32u + 16u);
        }
    }
    if (whole < groups && whole * 256u < n) {
        uint8_t tmp[256];
        size_t take = n - whole * 256u;
        bp256_unpack4_group_scalar(src + whole * 32u * width, width, tmp);
        lut4_eval_u64_neon(tmp, lut, out + whole * 256u, take);
    }
}

#endif /* __aarch64__ */

/* ---- x86-64 AVX2 implementations ---- */
#if defined(__x86_64__)

__attribute__((target("avx2")))
static inline __m256i
avx2_expand_mask32(uint32_t m32)
{
    __m256i v = _mm256_set1_epi32((int)m32);
    __m256i byte_idx = _mm256_setr_epi8(
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1,
        2, 2, 2, 2, 2, 2, 2, 2, 3, 3, 3, 3, 3, 3, 3, 3);
    __m256i bit_mask = _mm256_set1_epi64x((long long)UINT64_C(0x8040201008040201));
    __m256i b = _mm256_shuffle_epi8(v, byte_idx);
    return _mm256_cmpeq_epi8(_mm256_and_si256(b, bit_mask), bit_mask);
}

__attribute__((target("avx2")))
static inline void
avx2_load_u64_tables(const uint64_t lut[16], __m256i t[8])
{
    uint8_t b[8][16];
    for (int j = 0; j < 16; j++) {
        uint64_t v = lut[j];
        for (int k = 0; k < 8; k++) {
            b[k][j] = (uint8_t)(v >> (8 * k));
        }
    }
    for (int k = 0; k < 8; k++) {
        t[k] = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)b[k]));
    }
}

/* Emit 32 uint64_t outputs from 32 masked 4-bit codes. */
__attribute__((target("avx2")))
static inline void
avx2_eval_u64_32(__m256i c, const __m256i t[8], uint64_t *out)
{
    __m256i r0 = _mm256_shuffle_epi8(t[0], c);
    __m256i r1 = _mm256_shuffle_epi8(t[1], c);
    __m256i r2 = _mm256_shuffle_epi8(t[2], c);
    __m256i r3 = _mm256_shuffle_epi8(t[3], c);
    __m256i r4 = _mm256_shuffle_epi8(t[4], c);
    __m256i r5 = _mm256_shuffle_epi8(t[5], c);
    __m256i r6 = _mm256_shuffle_epi8(t[6], c);
    __m256i r7 = _mm256_shuffle_epi8(t[7], c);

    __m256i p01_l = _mm256_unpacklo_epi8(r0, r1);
    __m256i p01_h = _mm256_unpackhi_epi8(r0, r1);
    __m256i p23_l = _mm256_unpacklo_epi8(r2, r3);
    __m256i p23_h = _mm256_unpackhi_epi8(r2, r3);
    __m256i p45_l = _mm256_unpacklo_epi8(r4, r5);
    __m256i p45_h = _mm256_unpackhi_epi8(r4, r5);
    __m256i p67_l = _mm256_unpacklo_epi8(r6, r7);
    __m256i p67_h = _mm256_unpackhi_epi8(r6, r7);

    __m256i d03[4] = {
        _mm256_unpacklo_epi16(p01_l, p23_l),
        _mm256_unpackhi_epi16(p01_l, p23_l),
        _mm256_unpacklo_epi16(p01_h, p23_h),
        _mm256_unpackhi_epi16(p01_h, p23_h),
    };
    __m256i d47[4] = {
        _mm256_unpacklo_epi16(p45_l, p67_l),
        _mm256_unpackhi_epi16(p45_l, p67_l),
        _mm256_unpacklo_epi16(p45_h, p67_h),
        _mm256_unpackhi_epi16(p45_h, p67_h),
    };

    for (int m = 0; m < 4; m++) {
        __m256i qlo = _mm256_unpacklo_epi32(d03[m], d47[m]);
        __m256i qhi = _mm256_unpackhi_epi32(d03[m], d47[m]);
        _mm_storeu_si128((__m128i *)(out + 4 * m), _mm256_castsi256_si128(qlo));
        _mm_storeu_si128((__m128i *)(out + 16 + 4 * m), _mm256_extracti128_si256(qlo, 1));
        _mm_storeu_si128((__m128i *)(out + 4 * m + 2), _mm256_castsi256_si128(qhi));
        _mm_storeu_si128((__m128i *)(out + 16 + 4 * m + 2), _mm256_extracti128_si256(qhi, 1));
    }
}

__attribute__((target("avx2")))
static inline __m256i
avx2_bp256_row(const uint8_t *src, unsigned width, unsigned r)
{
    if (width == 1) {
        __m256i v = _mm256_loadu_si256((const __m256i *)src);
        if (r) v = _mm256_srli_epi16(v, (int)r);
        return _mm256_and_si256(v, _mm256_set1_epi8(1));
    }
    if (width == 2) {
        const uint8_t *p = src + (r >= 4 ? 32 : 0);
        unsigned sh = (r & 3u) * 2u;
        __m256i v = _mm256_loadu_si256((const __m256i *)p);
        if (sh) v = _mm256_srli_epi16(v, (int)sh);
        return _mm256_and_si256(v, _mm256_set1_epi8(3));
    }
    if (width == 3) {
        unsigned bit = r * 3u, k = bit >> 3, s = bit & 7u;
        const uint8_t *p0 = src + 32u * k;
        __m256i v = _mm256_loadu_si256((const __m256i *)p0);
        if (s) v = _mm256_srli_epi16(v, (int)s);
        if (s + 3u <= 8u) {
            return _mm256_and_si256(v, _mm256_set1_epi8(7));
        }
        unsigned lo_mask = (1u << (8u - s)) - 1u;
        unsigned hi_mask = 7u & ~lo_mask;
        __m256i v1 = _mm256_slli_epi16(_mm256_loadu_si256((const __m256i *)(p0 + 32)), (int)(8u - s));
        return _mm256_or_si256(_mm256_and_si256(v, _mm256_set1_epi8((char)lo_mask)),
                               _mm256_and_si256(v1, _mm256_set1_epi8((char)hi_mask)));
    }
    /* width == 4 */
    __m256i v = _mm256_loadu_si256((const __m256i *)(src + 32u * (r >> 1)));
    if (r & 1u) v = _mm256_srli_epi16(v, 4);
    return _mm256_and_si256(v, _mm256_set1_epi8(15));
}

__attribute__((target("avx2")))
static void
lut4_eval_u8_avx2(const uint8_t *codes, const uint8_t lut[16], uint8_t *out, size_t n)
{
    const __m256i tbl = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)lut));
    const __m256i m15 = _mm256_set1_epi8(15);
    size_t i = 0;
    for (; i + 64 <= n; i += 64) {
        __m256i c0 = _mm256_and_si256(_mm256_loadu_si256((const __m256i *)(codes + i)), m15);
        __m256i c1 = _mm256_and_si256(_mm256_loadu_si256((const __m256i *)(codes + i + 32)), m15);
        _mm256_storeu_si256((__m256i *)(out + i), _mm256_shuffle_epi8(tbl, c0));
        _mm256_storeu_si256((__m256i *)(out + i + 32), _mm256_shuffle_epi8(tbl, c1));
    }
    for (; i + 32 <= n; i += 32) {
        __m256i c = _mm256_and_si256(_mm256_loadu_si256((const __m256i *)(codes + i)), m15);
        _mm256_storeu_si256((__m256i *)(out + i), _mm256_shuffle_epi8(tbl, c));
    }
    lut4_eval_u8_scalar(codes + i, lut, out + i, n - i);
}

__attribute__((target("avx2")))
static void
lut4_eval_u16_avx2(const uint8_t *codes, const uint16_t lut[16], uint16_t *out, size_t n)
{
    uint8_t lo[16], hi[16];
    for (int j = 0; j < 16; j++) {
        lo[j] = (uint8_t)(lut[j] & 0xFFu);
        hi[j] = (uint8_t)(lut[j] >> 8);
    }
    const __m256i tlo = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)lo));
    const __m256i thi = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)hi));
    const __m256i m15 = _mm256_set1_epi8(15);
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        __m256i c = _mm256_and_si256(_mm256_loadu_si256((const __m256i *)(codes + i)), m15);
        __m256i l = _mm256_shuffle_epi8(tlo, c);
        __m256i h = _mm256_shuffle_epi8(thi, c);
        __m256i a = _mm256_unpacklo_epi8(l, h);
        __m256i b = _mm256_unpackhi_epi8(l, h);
        _mm256_storeu_si256((__m256i *)(out + i), _mm256_permute2x128_si256(a, b, 0x20));
        _mm256_storeu_si256((__m256i *)(out + i + 16), _mm256_permute2x128_si256(a, b, 0x31));
    }
    lut4_eval_u16_scalar(codes + i, lut, out + i, n - i);
}

__attribute__((target("avx2")))
static void
lut4_eval_u32_avx2(const uint8_t *codes, const uint32_t lut[16], uint32_t *out, size_t n)
{
    const __m256i tlo = _mm256_loadu_si256((const __m256i *)lut);
    const __m256i thi = _mm256_loadu_si256((const __m256i *)(lut + 8));
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        __m256i idx = _mm256_and_si256(_mm256_cvtepu8_epi32(_mm_loadl_epi64((const __m128i *)(codes + i))),
                                       _mm256_set1_epi32(15));
        __m256i a = _mm256_permutevar8x32_epi32(tlo, idx);
        __m256i b = _mm256_permutevar8x32_epi32(thi, idx);
        __m256 ps = _mm256_blendv_ps(_mm256_castsi256_ps(a), _mm256_castsi256_ps(b),
                                     _mm256_castsi256_ps(_mm256_slli_epi32(idx, 28)));
        _mm256_storeu_si256((__m256i *)(out + i), _mm256_castps_si256(ps));
    }
    lut4_eval_u32_scalar(codes + i, lut, out + i, n - i);
}

__attribute__((target("avx2")))
static void
lut4_eval_u64_avx2(const uint8_t *codes, const uint64_t lut[16], uint64_t *out, size_t n)
{
    __m256i t[8];
    avx2_load_u64_tables(lut, t);
    const __m256i m15 = _mm256_set1_epi8(15);
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        __m256i c = _mm256_and_si256(_mm256_loadu_si256((const __m256i *)(codes + i)), m15);
        avx2_eval_u64_32(c, t, out + i);
    }
    lut4_eval_u64_scalar(codes + i, lut, out + i, n - i);
}

__attribute__((target("avx2")))
static void
lut4_eval_bitmask_avx2(const uint8_t *codes, const uint8_t bool_lut[16], uint64_t *words, size_t n)
{
    uint8_t bl[16];
    for (int i = 0; i < 16; i++) {
        bl[i] = bool_lut[i] ? 0xFFu : 0x00u;
    }
    const __m256i tbl = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)bl));
    const __m256i m15 = _mm256_set1_epi8(15);
    size_t nwords = n >> 6;
    for (size_t w = 0; w < nwords; w++) {
        const uint8_t *p = codes + (w << 6);
        __m256i c0 = _mm256_and_si256(_mm256_loadu_si256((const __m256i *)p), m15);
        __m256i c1 = _mm256_and_si256(_mm256_loadu_si256((const __m256i *)(p + 32)), m15);
        uint32_t m0 = (uint32_t)_mm256_movemask_epi8(_mm256_shuffle_epi8(tbl, c0));
        uint32_t m1 = (uint32_t)_mm256_movemask_epi8(_mm256_shuffle_epi8(tbl, c1));
        words[w] = (uint64_t)m0 | ((uint64_t)m1 << 32);
    }
    size_t done = nwords << 6;
    if (done < n) {
        lut4_eval_bitmask_scalar(codes + done, bool_lut, words + nwords, n - done);
    }
}

__attribute__((target("avx2")))
static uint64_t
lut4_sum_u8_masked_avx2(const uint8_t *codes, const uint8_t lut[16], const uint64_t *mask, size_t n)
{
    const __m256i tbl = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)lut));
    const __m256i m15 = _mm256_set1_epi8(15);
    const __m256i zero = _mm256_setzero_si256();
    __m256i acc0 = zero, acc1 = zero;
    size_t i = 0;

    if (mask == NULL) {
        for (; i + 64 <= n; i += 64) {
            __m256i c0 = _mm256_and_si256(_mm256_loadu_si256((const __m256i *)(codes + i)), m15);
            __m256i c1 = _mm256_and_si256(_mm256_loadu_si256((const __m256i *)(codes + i + 32)), m15);
            acc0 = _mm256_add_epi64(acc0, _mm256_sad_epu8(_mm256_shuffle_epi8(tbl, c0), zero));
            acc1 = _mm256_add_epi64(acc1, _mm256_sad_epu8(_mm256_shuffle_epi8(tbl, c1), zero));
        }
        uint64_t lanes[4];
        _mm256_storeu_si256((__m256i *)lanes, _mm256_add_epi64(acc0, acc1));
        return lanes[0] + lanes[1] + lanes[2] + lanes[3] + lut4_sum_u8_unmasked_scalar(codes + i, lut, n - i);
    }

    size_t nwords = n >> 6;
    for (size_t wi = 0; wi < nwords; wi++) {
        uint64_t w = mask[wi];
        if (w == 0) continue;
        const uint8_t *p = codes + (wi << 6);
        __m256i c0 = _mm256_and_si256(_mm256_loadu_si256((const __m256i *)p), m15);
        __m256i c1 = _mm256_and_si256(_mm256_loadu_si256((const __m256i *)(p + 32)), m15);
        __m256i v0 = _mm256_shuffle_epi8(tbl, c0);
        __m256i v1 = _mm256_shuffle_epi8(tbl, c1);
        if (w != ~UINT64_C(0)) {
            v0 = _mm256_and_si256(v0, avx2_expand_mask32((uint32_t)w));
            v1 = _mm256_and_si256(v1, avx2_expand_mask32((uint32_t)(w >> 32)));
        }
        acc0 = _mm256_add_epi64(acc0, _mm256_sad_epu8(v0, zero));
        acc1 = _mm256_add_epi64(acc1, _mm256_sad_epu8(v1, zero));
    }
    uint64_t lanes[4];
    _mm256_storeu_si256((__m256i *)lanes, _mm256_add_epi64(acc0, acc1));
    uint64_t total = lanes[0] + lanes[1] + lanes[2] + lanes[3];
    size_t rem = n & 63;
    if (rem) {
        uint64_t w = mask[nwords] & tail_mask64(rem);
        const uint8_t *p = codes + (nwords << 6);
        while (w) {
            unsigned idx = (unsigned)__builtin_ctzll(w);
            w &= w - 1;
            total += lut[p[idx] & 15];
        }
    }
    return total;
}

__attribute__((target("avx2")))
static void
lut4_bp256_unpack4_avx2(const uint8_t *src, unsigned width, size_t groups, uint8_t *out)
{
    if (width == 0) {
        memset(out, 0, groups * 256u);
        return;
    }
    for (size_t g = 0; g < groups; g++, src += 32u * width, out += 256u) {
        for (unsigned r = 0; r < 8; r++) {
            _mm256_storeu_si256((__m256i *)(out + 32u * r), avx2_bp256_row(src, width, r));
        }
    }
}

__attribute__((target("avx2")))
static uint64_t
lut4_bp256_sum_u8_masked_avx2(const uint8_t *src, unsigned width, size_t groups,
                              const uint8_t lut[16], const uint64_t *mask, size_t n)
{
    if (width == 0) {
        if (mask == NULL) {
            return (uint64_t)n * lut[0];
        }
        uint64_t kept = 0;
        size_t nwords = n >> 6;
        for (size_t wi = 0; wi < nwords; wi++) kept += swar_popcount64(mask[wi]);
        size_t rem = n & 63;
        if (rem) kept += swar_popcount64(mask[nwords] & tail_mask64(rem));
        return kept * lut[0];
    }

    const __m256i tbl = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)lut));
    const __m256i zero = _mm256_setzero_si256();
    __m256i acc0 = zero, acc1 = zero;
    size_t whole = n >> 8;
    if (whole > groups) whole = groups;

    for (size_t g = 0; g < whole; g++) {
        const uint8_t *gs = src + g * 32u * width;
        for (unsigned widx = 0; widx < 4; widx++) {
            uint64_t w = mask ? mask[g * 4u + widx] : ~UINT64_C(0);
            if (w == 0) continue;
            __m256i v0 = _mm256_shuffle_epi8(tbl, avx2_bp256_row(gs, width, widx * 2u));
            __m256i v1 = _mm256_shuffle_epi8(tbl, avx2_bp256_row(gs, width, widx * 2u + 1u));
            if (w != ~UINT64_C(0)) {
                v0 = _mm256_and_si256(v0, avx2_expand_mask32((uint32_t)w));
                v1 = _mm256_and_si256(v1, avx2_expand_mask32((uint32_t)(w >> 32)));
            }
            acc0 = _mm256_add_epi64(acc0, _mm256_sad_epu8(v0, zero));
            acc1 = _mm256_add_epi64(acc1, _mm256_sad_epu8(v1, zero));
        }
    }
    uint64_t lanes[4];
    _mm256_storeu_si256((__m256i *)lanes, _mm256_add_epi64(acc0, acc1));
    uint64_t total = lanes[0] + lanes[1] + lanes[2] + lanes[3];
    if (whole < groups && whole * 256u < n) {
        uint8_t tmp[256];
        size_t take = n - whole * 256u;
        bp256_unpack4_group_scalar(src + whole * 32u * width, width, tmp);
        total += lut4_sum_u8_masked_avx2(tmp, lut, mask ? mask + whole * 4u : NULL, take);
    }
    return total;
}

__attribute__((target("avx2")))
static void
lut4_bp256_eval_u64_avx2(const uint8_t *src, unsigned width, size_t groups,
                         const uint64_t lut[16], uint64_t *out, size_t n)
{
    if (width == 0) {
        uint64_t v = lut[0];
        for (size_t i = 0; i < n; i++) out[i] = v;
        return;
    }
    __m256i t[8];
    avx2_load_u64_tables(lut, t);
    size_t whole = n >> 8;
    if (whole > groups) whole = groups;
    for (size_t g = 0; g < whole; g++) {
        const uint8_t *gs = src + g * 32u * width;
        uint64_t *go = out + g * 256u;
        for (unsigned r = 0; r < 8; r++) {
            avx2_eval_u64_32(avx2_bp256_row(gs, width, r), t, go + r * 32u);
        }
    }
    if (whole < groups && whole * 256u < n) {
        uint8_t tmp[256];
        size_t take = n - whole * 256u;
        bp256_unpack4_group_scalar(src + whole * 32u * width, width, tmp);
        lut4_eval_u64_avx2(tmp, lut, out + whole * 256u, take);
    }
}

#endif /* __x86_64__ */

/* ---- Public lut4 dispatchers ---- */

void
lut4_eval_u8(const uint8_t *codes, const uint8_t lut[16], uint8_t *out, size_t n)
{
    if (n == 0) return;
#if defined(__aarch64__)
    if (!lut4_force_portable) { lut4_eval_u8_neon(codes, lut, out, n); return; }
#elif defined(__x86_64__)
    if (!lut4_force_portable && lut4_has_avx2()) { lut4_eval_u8_avx2(codes, lut, out, n); return; }
#endif
    lut4_eval_u8_scalar(codes, lut, out, n);
}

void
lut4_eval_u16(const uint8_t *codes, const uint16_t lut[16], uint16_t *out, size_t n)
{
    if (n == 0) return;
#if defined(__aarch64__)
    if (!lut4_force_portable) { lut4_eval_u16_neon(codes, lut, out, n); return; }
#elif defined(__x86_64__)
    if (!lut4_force_portable && lut4_has_avx2()) { lut4_eval_u16_avx2(codes, lut, out, n); return; }
#endif
    lut4_eval_u16_scalar(codes, lut, out, n);
}

void
lut4_eval_u32(const uint8_t *codes, const uint32_t lut[16], uint32_t *out, size_t n)
{
    if (n == 0) return;
#if defined(__aarch64__)
    if (!lut4_force_portable) { lut4_eval_u32_neon(codes, lut, out, n); return; }
#elif defined(__x86_64__)
    if (!lut4_force_portable && lut4_has_avx2()) { lut4_eval_u32_avx2(codes, lut, out, n); return; }
#endif
    lut4_eval_u32_scalar(codes, lut, out, n);
}

void
lut4_eval_u64(const uint8_t *codes, const uint64_t lut[16], uint64_t *out, size_t n)
{
    if (n == 0) return;
#if defined(__aarch64__)
    if (!lut4_force_portable) { lut4_eval_u64_neon(codes, lut, out, n); return; }
#elif defined(__x86_64__)
    if (!lut4_force_portable && lut4_has_avx2()) { lut4_eval_u64_avx2(codes, lut, out, n); return; }
#endif
    lut4_eval_u64_scalar(codes, lut, out, n);
}

void
lut4_eval_bitmask(const uint8_t *codes, const uint8_t bool_lut[16], uint64_t *words, size_t n)
{
    if (n == 0) return;
#if defined(__aarch64__)
    if (!lut4_force_portable) { lut4_eval_bitmask_neon(codes, bool_lut, words, n); return; }
#elif defined(__x86_64__)
    if (!lut4_force_portable && lut4_has_avx2()) { lut4_eval_bitmask_avx2(codes, bool_lut, words, n); return; }
#endif
    lut4_eval_bitmask_scalar(codes, bool_lut, words, n);
}

uint64_t
lut4_sum_u8_masked(const uint8_t *codes, const uint8_t lut[16], const uint64_t *mask, size_t n)
{
    if (n == 0) return 0;
#if defined(__aarch64__)
    if (!lut4_force_portable) { return lut4_sum_u8_masked_neon(codes, lut, mask, n); }
#elif defined(__x86_64__)
    if (!lut4_force_portable && lut4_has_avx2()) { return lut4_sum_u8_masked_avx2(codes, lut, mask, n); }
#endif
    return lut4_sum_u8_masked_scalar(codes, lut, mask, n);
}

void
lut4_bp256_unpack4(const uint8_t *src, unsigned width, size_t groups, uint8_t *out)
{
    if (groups == 0) return;
#if defined(__aarch64__)
    if (!lut4_force_portable) { lut4_bp256_unpack4_neon(src, width, groups, out); return; }
#elif defined(__x86_64__)
    if (!lut4_force_portable && lut4_has_avx2()) { lut4_bp256_unpack4_avx2(src, width, groups, out); return; }
#endif
    lut4_bp256_unpack4_scalar(src, width, groups, out);
}

uint64_t
lut4_bp256_sum_u8_masked(const uint8_t *src, unsigned width, size_t groups,
                         const uint8_t lut[16], const uint64_t *mask, size_t n)
{
    if (n == 0 || groups == 0) return 0;
#if defined(__aarch64__)
    if (!lut4_force_portable) { return lut4_bp256_sum_u8_masked_neon(src, width, groups, lut, mask, n); }
#elif defined(__x86_64__)
    if (!lut4_force_portable && lut4_has_avx2()) { return lut4_bp256_sum_u8_masked_avx2(src, width, groups, lut, mask, n); }
#endif
    return lut4_bp256_sum_u8_masked_scalar(src, width, groups, lut, mask, n);
}

void
lut4_bp256_eval_u64(const uint8_t *src, unsigned width, size_t groups,
                    const uint64_t lut[16], uint64_t *out, size_t n)
{
    if (n == 0 || groups == 0) return;
#if defined(__aarch64__)
    if (!lut4_force_portable) { lut4_bp256_eval_u64_neon(src, width, groups, lut, out, n); return; }
#elif defined(__x86_64__)
    if (!lut4_force_portable && lut4_has_avx2()) { lut4_bp256_eval_u64_avx2(src, width, groups, lut, out, n); return; }
#endif
    lut4_bp256_eval_u64_scalar(src, width, groups, lut, out, n);
}

/* ---- 4-way banked dictionary histograms ---- */

/* Bank sizes B are only worthwhile when n is large enough to amortize zeroing + merging 4 * B
 * uint32_t counters (for a single 1,024-row block, 4 * 1024 = 16 KB costs ~30x more than direct
 * increments). */
#define DEF_DICT_HIST_BANKED(name, T, B, NEED_CHECK)                                            \
    static void name(const T *codes, size_t n, uint32_t *hist, size_t n_codes)                  \
    {                                                                                           \
        uint32_t b0[B] = {0}, b1[B] = {0}, b2[B] = {0}, b3[B] = {0};                            \
        size_t i = 0;                                                                           \
        for (; i + 4 <= n; i += 4) {                                                            \
            T c0 = codes[i], c1 = codes[i + 1], c2 = codes[i + 2], c3 = codes[i + 3];           \
            if (!NEED_CHECK || c0 < B) b0[c0]++;                                                \
            if (!NEED_CHECK || c1 < B) b1[c1]++;                                                \
            if (!NEED_CHECK || c2 < B) b2[c2]++;                                                \
            if (!NEED_CHECK || c3 < B) b3[c3]++;                                                \
        }                                                                                       \
        for (; i < n; i++) {                                                                    \
            T c = codes[i];                                                                     \
            if (!NEED_CHECK || c < B) b0[c]++;                                                  \
        }                                                                                       \
        size_t limit = n_codes < (B) ? n_codes : (B);                                           \
        for (size_t k = 0; k < limit; k++) {                                                    \
            hist[k] += b0[k] + b1[k] + b2[k] + b3[k];                                           \
        }                                                                                       \
    }

#define DEF_DICT_HIST_MASKED_BANKED(name, T, B, NEED_CHECK)                                     \
    static void name(const T *codes, const uint64_t *mask, size_t n, uint32_t *hist, size_t n_codes) \
    {                                                                                           \
        uint32_t b0[B] = {0}, b1[B] = {0}, b2[B] = {0}, b3[B] = {0};                            \
        size_t nwords = n >> 6;                                                                 \
        for (size_t wi = 0; wi < nwords; wi++) {                                                \
            uint64_t w = mask[wi];                                                              \
            if (w == 0) continue;                                                               \
            const T *p = codes + (wi << 6);                                                     \
            if (w == ~UINT64_C(0)) {                                                            \
                for (size_t i = 0; i < 64; i += 4) {                                            \
                    T c0 = p[i], c1 = p[i + 1], c2 = p[i + 2], c3 = p[i + 3];                   \
                    if (!NEED_CHECK || c0 < B) b0[c0]++;                                        \
                    if (!NEED_CHECK || c1 < B) b1[c1]++;                                        \
                    if (!NEED_CHECK || c2 < B) b2[c2]++;                                        \
                    if (!NEED_CHECK || c3 < B) b3[c3]++;                                        \
                }                                                                               \
            } else if (swar_popcount64(w) > 20) {                                               \
                for (size_t i = 0; i < 64; i += 4) {                                            \
                    T c0 = p[i], c1 = p[i + 1], c2 = p[i + 2], c3 = p[i + 3];                   \
                    if (!NEED_CHECK || c0 < B) b0[c0] += (uint32_t)((w >> i) & 1u);             \
                    if (!NEED_CHECK || c1 < B) b1[c1] += (uint32_t)((w >> (i + 1)) & 1u);       \
                    if (!NEED_CHECK || c2 < B) b2[c2] += (uint32_t)((w >> (i + 2)) & 1u);       \
                    if (!NEED_CHECK || c3 < B) b3[c3] += (uint32_t)((w >> (i + 3)) & 1u);       \
                }                                                                               \
            } else {                                                                            \
                while (w) {                                                                     \
                    unsigned bit = (unsigned)__builtin_ctzll(w);                                \
                    w &= w - 1;                                                                 \
                    T c = p[bit];                                                               \
                    if (!NEED_CHECK || c < B) b0[c]++;                                          \
                }                                                                               \
            }                                                                                   \
        }                                                                                       \
        size_t rem = n & 63;                                                                    \
        if (rem) {                                                                              \
            uint64_t w = mask[nwords] & tail_mask64(rem);                                       \
            const T *p = codes + (nwords << 6);                                                 \
            while (w) {                                                                         \
                unsigned bit = (unsigned)__builtin_ctzll(w);                                    \
                w &= w - 1;                                                                     \
                T c = p[bit];                                                                   \
                if (!NEED_CHECK || c < B) b0[c]++;                                              \
            }                                                                                   \
        }                                                                                       \
        size_t limit = n_codes < (B) ? n_codes : (B);                                           \
        for (size_t k = 0; k < limit; k++) {                                                    \
            hist[k] += b0[k] + b1[k] + b2[k] + b3[k];                                           \
        }                                                                                       \
    }

DEF_DICT_HIST_BANKED(hist_u8_b16, uint8_t, 16, 1)
DEF_DICT_HIST_BANKED(hist_u8_b64, uint8_t, 64, 1)
DEF_DICT_HIST_BANKED(hist_u8_b256, uint8_t, 256, 0)
DEF_DICT_HIST_BANKED(hist_u16_b16, uint16_t, 16, 1)
DEF_DICT_HIST_BANKED(hist_u16_b64, uint16_t, 64, 1)
DEF_DICT_HIST_BANKED(hist_u16_b256, uint16_t, 256, 1)
DEF_DICT_HIST_BANKED(hist_u16_b1024, uint16_t, 1024, 1)
DEF_DICT_HIST_BANKED(hist_u32_b256, uint32_t, 256, 1)
DEF_DICT_HIST_BANKED(hist_u32_b1024, uint32_t, 1024, 1)

DEF_DICT_HIST_MASKED_BANKED(hist_u8m_b16, uint8_t, 16, 1)
DEF_DICT_HIST_MASKED_BANKED(hist_u8m_b64, uint8_t, 64, 1)
DEF_DICT_HIST_MASKED_BANKED(hist_u8m_b256, uint8_t, 256, 0)
DEF_DICT_HIST_MASKED_BANKED(hist_u16m_b16, uint16_t, 16, 1)
DEF_DICT_HIST_MASKED_BANKED(hist_u16m_b64, uint16_t, 64, 1)
DEF_DICT_HIST_MASKED_BANKED(hist_u16m_b256, uint16_t, 256, 1)
DEF_DICT_HIST_MASKED_BANKED(hist_u16m_b1024, uint16_t, 1024, 1)

void
dict_hist_u8(const uint8_t *codes, size_t n, uint32_t *hist, size_t n_codes)
{
    if (n == 0 || n_codes == 0) return;
    if (n_codes <= 16 && n >= 128) { hist_u8_b16(codes, n, hist, n_codes); return; }
    if (n_codes <= 64 && n >= 256) { hist_u8_b64(codes, n, hist, n_codes); return; }
    if (n_codes <= 256 && n >= 2048) { hist_u8_b256(codes, n, hist, n_codes); return; }
    size_t i = 0;
    if (n_codes >= 256) {
        for (; i + 4 <= n; i += 4) {
            hist[codes[i]]++;
            hist[codes[i + 1]]++;
            hist[codes[i + 2]]++;
            hist[codes[i + 3]]++;
        }
        for (; i < n; i++) hist[codes[i]]++;
        return;
    }
    for (; i + 4 <= n; i += 4) {
        uint8_t c0 = codes[i], c1 = codes[i + 1], c2 = codes[i + 2], c3 = codes[i + 3];
        if (c0 < n_codes) hist[c0]++;
        if (c1 < n_codes) hist[c1]++;
        if (c2 < n_codes) hist[c2]++;
        if (c3 < n_codes) hist[c3]++;
    }
    for (; i < n; i++) {
        uint8_t c = codes[i];
        if (c < n_codes) hist[c]++;
    }
}

void
dict_hist_u16(const uint16_t *codes, size_t n, uint32_t *hist, size_t n_codes)
{
    if (n == 0 || n_codes == 0) return;
    if (n_codes <= 16 && n >= 128) { hist_u16_b16(codes, n, hist, n_codes); return; }
    if (n_codes <= 64 && n >= 256) { hist_u16_b64(codes, n, hist, n_codes); return; }
    if (n_codes <= 256 && n >= 2048) { hist_u16_b256(codes, n, hist, n_codes); return; }
    if (n_codes <= 1024 && n >= 8192) { hist_u16_b1024(codes, n, hist, n_codes); return; }
    size_t i = 0;
    for (; i + 4 <= n; i += 4) {
        uint16_t c0 = codes[i], c1 = codes[i + 1], c2 = codes[i + 2], c3 = codes[i + 3];
        if (c0 < n_codes) hist[c0]++;
        if (c1 < n_codes) hist[c1]++;
        if (c2 < n_codes) hist[c2]++;
        if (c3 < n_codes) hist[c3]++;
    }
    for (; i < n; i++) {
        uint16_t c = codes[i];
        if (c < n_codes) hist[c]++;
    }
}

void
dict_hist_u32(const uint32_t *codes, size_t n, uint32_t *hist, size_t n_codes)
{
    if (n == 0 || n_codes == 0) return;
    if (n_codes <= 256 && n >= 2048) { hist_u32_b256(codes, n, hist, n_codes); return; }
    if (n_codes <= 1024 && n >= 8192) { hist_u32_b1024(codes, n, hist, n_codes); return; }
    size_t i = 0;
    for (; i + 4 <= n; i += 4) {
        uint32_t c0 = codes[i], c1 = codes[i + 1], c2 = codes[i + 2], c3 = codes[i + 3];
        if (c0 < n_codes) hist[c0]++;
        if (c1 < n_codes) hist[c1]++;
        if (c2 < n_codes) hist[c2]++;
        if (c3 < n_codes) hist[c3]++;
    }
    for (; i < n; i++) {
        uint32_t c = codes[i];
        if (c < n_codes) hist[c]++;
    }
}

void
dict_hist_u8_masked(const uint8_t *codes, const uint64_t *mask, size_t n,
                    uint32_t *hist, size_t n_codes)
{
    if (n == 0 || n_codes == 0) return;
    if (mask == NULL) {
        dict_hist_u8(codes, n, hist, n_codes);
        return;
    }
    if (n_codes <= 16 && n >= 128) { hist_u8m_b16(codes, mask, n, hist, n_codes); return; }
    if (n_codes <= 64 && n >= 256) { hist_u8m_b64(codes, mask, n, hist, n_codes); return; }
    if (n_codes <= 256 && n >= 2048) { hist_u8m_b256(codes, mask, n, hist, n_codes); return; }
    size_t nwords = n >> 6;
    for (size_t wi = 0; wi < nwords; wi++) {
        uint64_t w = mask[wi];
        if (w == 0) continue;
        const uint8_t *p = codes + (wi << 6);
        if (w == ~UINT64_C(0)) {
            if (n_codes >= 256) {
                for (size_t i = 0; i < 64; i += 4) {
                    hist[p[i]]++;
                    hist[p[i + 1]]++;
                    hist[p[i + 2]]++;
                    hist[p[i + 3]]++;
                }
            } else {
                for (size_t i = 0; i < 64; i += 4) {
                    uint8_t c0 = p[i], c1 = p[i + 1], c2 = p[i + 2], c3 = p[i + 3];
                    if (c0 < n_codes) hist[c0]++;
                    if (c1 < n_codes) hist[c1]++;
                    if (c2 < n_codes) hist[c2]++;
                    if (c3 < n_codes) hist[c3]++;
                }
            }
        } else if (swar_popcount64(w) > 20) {
            if (n_codes >= 256) {
                for (size_t i = 0; i < 64; i += 4) {
                    hist[p[i]] += (uint32_t)((w >> i) & 1u);
                    hist[p[i + 1]] += (uint32_t)((w >> (i + 1)) & 1u);
                    hist[p[i + 2]] += (uint32_t)((w >> (i + 2)) & 1u);
                    hist[p[i + 3]] += (uint32_t)((w >> (i + 3)) & 1u);
                }
            } else {
                for (size_t i = 0; i < 64; i += 4) {
                    uint8_t c0 = p[i], c1 = p[i + 1], c2 = p[i + 2], c3 = p[i + 3];
                    if (c0 < n_codes) hist[c0] += (uint32_t)((w >> i) & 1u);
                    if (c1 < n_codes) hist[c1] += (uint32_t)((w >> (i + 1)) & 1u);
                    if (c2 < n_codes) hist[c2] += (uint32_t)((w >> (i + 2)) & 1u);
                    if (c3 < n_codes) hist[c3] += (uint32_t)((w >> (i + 3)) & 1u);
                }
            }
        } else {
            while (w) {
                unsigned bit = (unsigned)__builtin_ctzll(w);
                w &= w - 1;
                uint8_t c = p[bit];
                if (c < n_codes) hist[c]++;
            }
        }
    }
    size_t rem = n & 63;
    if (rem) {
        uint64_t w = mask[nwords] & tail_mask64(rem);
        const uint8_t *p = codes + (nwords << 6);
        while (w) {
            unsigned bit = (unsigned)__builtin_ctzll(w);
            w &= w - 1;
            uint8_t c = p[bit];
            if (c < n_codes) hist[c]++;
        }
    }
}

void
dict_hist_u16_masked(const uint16_t *codes, const uint64_t *mask, size_t n,
                     uint32_t *hist, size_t n_codes)
{
    if (n == 0 || n_codes == 0) return;
    if (mask == NULL) {
        dict_hist_u16(codes, n, hist, n_codes);
        return;
    }
    if (n_codes <= 16 && n >= 128) { hist_u16m_b16(codes, mask, n, hist, n_codes); return; }
    if (n_codes <= 64 && n >= 256) { hist_u16m_b64(codes, mask, n, hist, n_codes); return; }
    if (n_codes <= 256 && n >= 2048) { hist_u16m_b256(codes, mask, n, hist, n_codes); return; }
    if (n_codes <= 1024 && n >= 8192) { hist_u16m_b1024(codes, mask, n, hist, n_codes); return; }
    size_t nwords = n >> 6;
    for (size_t wi = 0; wi < nwords; wi++) {
        uint64_t w = mask[wi];
        if (w == 0) continue;
        const uint16_t *p = codes + (wi << 6);
        if (w == ~UINT64_C(0)) {
            for (size_t i = 0; i < 64; i += 4) {
                uint16_t c0 = p[i], c1 = p[i + 1], c2 = p[i + 2], c3 = p[i + 3];
                if (c0 < n_codes) hist[c0]++;
                if (c1 < n_codes) hist[c1]++;
                if (c2 < n_codes) hist[c2]++;
                if (c3 < n_codes) hist[c3]++;
            }
        } else if (swar_popcount64(w) > 20) {
            for (size_t i = 0; i < 64; i += 4) {
                uint16_t c0 = p[i], c1 = p[i + 1], c2 = p[i + 2], c3 = p[i + 3];
                if (c0 < n_codes) hist[c0] += (uint32_t)((w >> i) & 1u);
                if (c1 < n_codes) hist[c1] += (uint32_t)((w >> (i + 1)) & 1u);
                if (c2 < n_codes) hist[c2] += (uint32_t)((w >> (i + 2)) & 1u);
                if (c3 < n_codes) hist[c3] += (uint32_t)((w >> (i + 3)) & 1u);
            }
        } else {
            while (w) {
                unsigned bit = (unsigned)__builtin_ctzll(w);
                w &= w - 1;
                uint16_t c = p[bit];
                if (c < n_codes) hist[c]++;
            }
        }
    }
    size_t rem = n & 63;
    if (rem) {
        uint64_t w = mask[nwords] & tail_mask64(rem);
        const uint16_t *p = codes + (nwords << 6);
        while (w) {
            unsigned bit = (unsigned)__builtin_ctzll(w);
            w &= w - 1;
            uint16_t c = p[bit];
            if (c < n_codes) hist[c]++;
        }
    }
}
