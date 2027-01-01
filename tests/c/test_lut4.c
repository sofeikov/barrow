/* Parity tests and microbenchmarks for src/kernels/_lut4.{h,c}. */
#include "kernels/_bp256.h"
#include "kernels/_lut4.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint64_t
rng_next(uint64_t *s)
{
    uint64_t x = *s;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    *s = x;
    return x * UINT64_C(2685821657736338717);
}

static const size_t SIZES[] = {
    0, 1, 7, 15, 16, 31, 32, 63, 64, 65, 255, 256, 513, 1023, 1024
};
static const size_t N_SIZES = sizeof(SIZES) / sizeof(SIZES[0]);

static void
fail(const char *msg)
{
    fprintf(stderr, "FAIL: %s\n", msg);
    exit(1);
}

static void
fill_mask(uint64_t *mask, size_t nwords, int kind, uint64_t *rng)
{
    for (size_t i = 0; i < nwords; i++) {
        switch (kind) {
        case 0: mask[i] = 0; break;
        case 1: mask[i] = ~UINT64_C(0); break;
        case 2: mask[i] = UINT64_C(0x5555555555555555); break;
        case 3: mask[i] = UINT64_C(0xAAAAAAAAAAAAAAAA); break;
        case 4: {
            uint64_t w = 0;
            for (int k = 0; k < 4; k++) {
                w |= UINT64_C(1) << (rng_next(rng) & 63);
            }
            mask[i] = w;
            break;
        }
        default: mask[i] = rng_next(rng); break;
        }
    }
}

static void
test_lut4_eval(uint64_t *rng)
{
    uint8_t lut8[16], bool_lut[16];
    uint16_t lut16[16];
    uint32_t lut32[16];
    uint64_t lut64[16];
    for (int i = 0; i < 16; i++) {
        lut8[i] = (uint8_t)(i == 0 ? 0 : (i == 15 ? 255 : rng_next(rng)));
        bool_lut[i] = (uint8_t)(rng_next(rng) & 1 ? (1 + (rng_next(rng) & 0x7f)) : 0);
        lut16[i] = (uint16_t)rng_next(rng);
        lut32[i] = (uint32_t)rng_next(rng);
        lut64[i] = rng_next(rng);
    }

    uint8_t codes[1024];
    uint8_t out8_s[1024], out8_p[1024];
    uint16_t out16_s[1024], out16_p[1024];
    uint32_t out32_s[1024], out32_p[1024];
    uint64_t out64_s[1024], out64_p[1024];
    uint64_t bm_s[16], bm_p[16];
    uint64_t mask[16];

    for (size_t si = 0; si < N_SIZES; si++) {
        size_t n = SIZES[si];
        size_t nw = (n + 63) / 64;
        for (int pat = 0; pat < 4; pat++) {
            for (size_t i = 0; i < n; i++) {
                if (pat == 0) codes[i] = 0;
                else if (pat == 1) codes[i] = 15;
                else if (pat == 2) codes[i] = (uint8_t)(rng_next(rng) & 15);
                else codes[i] = (uint8_t)rng_next(rng); /* includes high bits >= 16 */
            }

            /* u8 */
            memset(out8_s, 0xCC, sizeof(out8_s));
            memset(out8_p, 0xCC, sizeof(out8_p));
            lut4_force_portable = 0; lut4_eval_u8(codes, lut8, out8_s, n);
            lut4_force_portable = 1; lut4_eval_u8(codes, lut8, out8_p, n);
            if (memcmp(out8_s, out8_p, sizeof(out8_s)) != 0) fail("lut4_eval_u8 mismatch");

            /* u16 */
            memset(out16_s, 0xCC, sizeof(out16_s));
            memset(out16_p, 0xCC, sizeof(out16_p));
            lut4_force_portable = 0; lut4_eval_u16(codes, lut16, out16_s, n);
            lut4_force_portable = 1; lut4_eval_u16(codes, lut16, out16_p, n);
            if (memcmp(out16_s, out16_p, sizeof(out16_s)) != 0) fail("lut4_eval_u16 mismatch");

            /* u32 */
            memset(out32_s, 0xCC, sizeof(out32_s));
            memset(out32_p, 0xCC, sizeof(out32_p));
            lut4_force_portable = 0; lut4_eval_u32(codes, lut32, out32_s, n);
            lut4_force_portable = 1; lut4_eval_u32(codes, lut32, out32_p, n);
            if (memcmp(out32_s, out32_p, sizeof(out32_s)) != 0) fail("lut4_eval_u32 mismatch");

            /* u64 */
            memset(out64_s, 0xCC, sizeof(out64_s));
            memset(out64_p, 0xCC, sizeof(out64_p));
            lut4_force_portable = 0; lut4_eval_u64(codes, lut64, out64_s, n);
            lut4_force_portable = 1; lut4_eval_u64(codes, lut64, out64_p, n);
            if (memcmp(out64_s, out64_p, sizeof(out64_s)) != 0) fail("lut4_eval_u64 mismatch");

            /* bitmask */
            memset(bm_s, 0xAA, sizeof(bm_s));
            memset(bm_p, 0xAA, sizeof(bm_p));
            lut4_force_portable = 0; lut4_eval_bitmask(codes, bool_lut, bm_s, n);
            lut4_force_portable = 1; lut4_eval_bitmask(codes, bool_lut, bm_p, n);
            if (memcmp(bm_s, bm_p, sizeof(bm_s)) != 0) fail("lut4_eval_bitmask mismatch");
            for (size_t i = 0; i < n; i++) {
                if (out8_s[i] != lut8[codes[i] & 15]) fail("lut4_eval_u8 ref mismatch");
                if (out16_s[i] != lut16[codes[i] & 15]) fail("lut4_eval_u16 ref mismatch");
                if (out32_s[i] != lut32[codes[i] & 15]) fail("lut4_eval_u32 ref mismatch");
                if (out64_s[i] != lut64[codes[i] & 15]) fail("lut4_eval_u64 ref mismatch");
                unsigned exp_b = bool_lut[codes[i] & 15] != 0;
                unsigned got_b = (unsigned)((bm_s[i >> 6] >> (i & 63)) & 1u);
                if (got_b != exp_b) fail("lut4_eval_bitmask ref mismatch");
            }
            if ((n & 63) != 0) {
                if ((bm_s[n >> 6] >> (n & 63)) != 0) fail("lut4_eval_bitmask tail not zero");
            }

            /* Verify exact reference for bitmask and sum_u8_masked */
            for (int mk = -1; mk < 6; mk++) {
                const uint64_t *mp = NULL;
                if (mk >= 0) {
                    fill_mask(mask, nw, mk, rng);
                    mp = mask;
                }
                uint64_t ref = 0;
                for (size_t i = 0; i < n; i++) {
                    if (!mp || ((mp[i >> 6] >> (i & 63)) & 1u)) {
                        ref += lut8[codes[i] & 15];
                    }
                }
                lut4_force_portable = 0;
                uint64_t got_s = lut4_sum_u8_masked(codes, lut8, mp, n);
                lut4_force_portable = 1;
                uint64_t got_p = lut4_sum_u8_masked(codes, lut8, mp, n);
                if (got_s != ref || got_p != ref) {
                    fprintf(stderr, "sum_u8_masked n=%zu pat=%d mk=%d got_s=%" PRIu64 " got_p=%" PRIu64 " ref=%" PRIu64 "\n",
                            n, pat, mk, got_s, got_p, ref);
                    fail("lut4_sum_u8_masked mismatch");
                }
            }
        }
    }

    /* Check NEON/AVX2 accumulator flush boundary (> 128 * 64 = 8192 elements) */
    const size_t big_n = 20000;
    uint8_t *big_codes = (uint8_t *)malloc(big_n);
    uint64_t *big_mask = (uint64_t *)malloc(((big_n + 63) / 64) * sizeof(uint64_t));
    if (!big_codes || !big_mask) fail("malloc big");
    memset(lut8, 255, sizeof(lut8));
    for (size_t i = 0; i < big_n; i++) big_codes[i] = (uint8_t)(i & 15);
    fill_mask(big_mask, (big_n + 63) / 64, 5, rng);
    uint64_t ref_unmasked = (uint64_t)big_n * 255u;
    lut4_force_portable = 0;
    if (lut4_sum_u8_masked(big_codes, lut8, NULL, big_n) != ref_unmasked) {
        fail("lut4_sum_u8_masked big unmasked mismatch");
    }
    uint64_t sum_s = lut4_sum_u8_masked(big_codes, lut8, big_mask, big_n);
    lut4_force_portable = 1;
    uint64_t sum_p = lut4_sum_u8_masked(big_codes, lut8, big_mask, big_n);
    if (sum_s != sum_p) fail("lut4_sum_u8_masked big masked mismatch");
    free(big_codes);
    free(big_mask);

    lut4_force_portable = 0;
}

static void
test_bp256_kernels(uint64_t *rng)
{
    uint8_t lut8[16];
    uint64_t lut64[16];
    for (int i = 0; i < 16; i++) {
        lut8[i] = (uint8_t)(i == 15 ? 255 : rng_next(rng));
        lut64[i] = rng_next(rng);
    }

    uint64_t residuals[1024];
    uint8_t packed[1024];
    uint8_t unpacked_s[1024], unpacked_p[1024];
    uint64_t out64_s[1024], out64_p[1024];
    uint64_t mask[16];

    for (unsigned w = 0; w <= 4; w++) {
        unsigned rmax = (1u << w) - 1u;
        for (size_t si = 0; si < N_SIZES; si++) {
            size_t n = SIZES[si];
            size_t groups = n == 0 ? 0 : (n + 255) / 256;
            size_t nw = (n + 63) / 64;
            for (size_t i = 0; i < n; i++) {
                residuals[i] = w == 0 ? 0 : (rng_next(rng) & rmax);
            }
            if (w > 0 && n > 0) {
                bp256_pack(residuals, n, w, packed);
            } else {
                memset(packed, 0, sizeof(packed));
            }

            /* unpack4 */
            memset(unpacked_s, 0xCC, sizeof(unpacked_s));
            memset(unpacked_p, 0xCC, sizeof(unpacked_p));
            lut4_force_portable = 0; lut4_bp256_unpack4(packed, w, groups, unpacked_s);
            lut4_force_portable = 1; lut4_bp256_unpack4(packed, w, groups, unpacked_p);
            if (memcmp(unpacked_s, unpacked_p, sizeof(unpacked_s)) != 0) fail("bp256_unpack4 mismatch");
            for (size_t i = 0; i < n; i++) {
                if (unpacked_s[i] != (uint8_t)residuals[i]) {
                    fprintf(stderr, "unpack4 w=%u n=%zu i=%zu got=%u exp=%" PRIu64 "\n",
                            w, n, i, unpacked_s[i], residuals[i]);
                    fail("bp256_unpack4 value mismatch");
                }
            }

            /* eval_u64: allocate exact-sized buffer to verify no write past n under ASan */
            if (n > 0) {
                uint64_t *exact_s = (uint64_t *)malloc(n * sizeof(uint64_t));
                uint64_t *exact_p = (uint64_t *)malloc(n * sizeof(uint64_t));
                if (!exact_s || !exact_p) fail("malloc exact");
                lut4_force_portable = 0; lut4_bp256_eval_u64(packed, w, groups, lut64, exact_s, n);
                lut4_force_portable = 1; lut4_bp256_eval_u64(packed, w, groups, lut64, exact_p, n);
                for (size_t i = 0; i < n; i++) {
                    uint64_t ref = lut64[residuals[i]];
                    if (exact_s[i] != ref || exact_p[i] != ref) fail("bp256_eval_u64 mismatch");
                }
                free(exact_s);
                free(exact_p);
            }
            memset(out64_s, 0xCC, sizeof(out64_s));
            memset(out64_p, 0xCC, sizeof(out64_p));
            lut4_force_portable = 0; lut4_bp256_eval_u64(packed, w, groups, lut64, out64_s, n);
            lut4_force_portable = 1; lut4_bp256_eval_u64(packed, w, groups, lut64, out64_p, n);
            if (memcmp(out64_s, out64_p, sizeof(out64_s)) != 0) fail("bp256_eval_u64 tail mismatch");

            /* sum_u8_masked: allocate exact-sized mask to verify no read past brw_words(n) under ASan */
            for (int mk = -1; mk < 6; mk++) {
                uint64_t *exact_mask = NULL;
                if (mk >= 0 && nw > 0) {
                    exact_mask = (uint64_t *)malloc(nw * sizeof(uint64_t));
                    if (!exact_mask) fail("malloc exact_mask");
                    fill_mask(exact_mask, nw, mk, rng);
                } else if (mk >= 0) {
                    fill_mask(mask, 0, mk, rng);
                }
                uint64_t ref = 0;
                for (size_t i = 0; i < n; i++) {
                    if (!exact_mask || ((exact_mask[i >> 6] >> (i & 63)) & 1u)) {
                        ref += lut8[residuals[i]];
                    }
                }
                lut4_force_portable = 0;
                uint64_t got_s = lut4_bp256_sum_u8_masked(packed, w, groups, lut8, exact_mask, n);
                lut4_force_portable = 1;
                uint64_t got_p = lut4_bp256_sum_u8_masked(packed, w, groups, lut8, exact_mask, n);
                if (got_s != ref || got_p != ref) {
                    fprintf(stderr, "bp256_sum w=%u n=%zu mk=%d got_s=%" PRIu64 " got_p=%" PRIu64 " ref=%" PRIu64 "\n",
                            w, n, mk, got_s, got_p, ref);
                    fail("bp256_sum_u8_masked mismatch");
                }
                free(exact_mask);
            }
        }
    }
    lut4_force_portable = 0;
}

static void
test_dict_hist(uint64_t *rng)
{
    static const size_t CARDS[] = { 1, 2, 16, 100, 255, 256, 257, 1024, 1025, 4096 };
    const size_t n_cards = sizeof(CARDS) / sizeof(CARDS[0]);
    uint8_t c8[1024];
    uint16_t c16[1024];
    uint32_t c32[1024];
    uint64_t mask[16];
    uint32_t *h_got = (uint32_t *)calloc(4096, sizeof(uint32_t));
    uint32_t *h_ref = (uint32_t *)calloc(4096, sizeof(uint32_t));
    if (!h_got || !h_ref) fail("calloc hist");

    for (size_t ci = 0; ci < n_cards; ci++) {
        size_t nc = CARDS[ci];
        for (size_t si = 0; si < N_SIZES; si++) {
            size_t n = SIZES[si];
            size_t nw = (n + 63) / 64;
            for (size_t i = 0; i < n; i++) {
                /* Occasionally inject out-of-range codes to verify bounds safety. */
                uint64_t r = rng_next(rng);
                size_t mod = (r & 31) == 0 ? nc + 5 : nc;
                c8[i] = (uint8_t)(r % (mod < 256 ? mod : 256));
                c16[i] = (uint16_t)(r % (mod < 65536 ? mod : 65536));
                c32[i] = (uint32_t)(r % mod);
            }

            /* u8 */
            memset(h_got, 0, nc * sizeof(uint32_t));
            memset(h_ref, 0, nc * sizeof(uint32_t));
            for (size_t i = 0; i < n; i++) if (c8[i] < nc) h_ref[c8[i]]++;
            dict_hist_u8(c8, n, h_got, nc);
            if (memcmp(h_got, h_ref, nc * sizeof(uint32_t)) != 0) fail("dict_hist_u8 mismatch");

            /* u16 */
            memset(h_got, 0, nc * sizeof(uint32_t));
            memset(h_ref, 0, nc * sizeof(uint32_t));
            for (size_t i = 0; i < n; i++) if (c16[i] < nc) h_ref[c16[i]]++;
            dict_hist_u16(c16, n, h_got, nc);
            if (memcmp(h_got, h_ref, nc * sizeof(uint32_t)) != 0) fail("dict_hist_u16 mismatch");

            /* u32 */
            memset(h_got, 0, nc * sizeof(uint32_t));
            memset(h_ref, 0, nc * sizeof(uint32_t));
            for (size_t i = 0; i < n; i++) if (c32[i] < nc) h_ref[c32[i]]++;
            dict_hist_u32(c32, n, h_got, nc);
            if (memcmp(h_got, h_ref, nc * sizeof(uint32_t)) != 0) fail("dict_hist_u32 mismatch");

            /* masked u8 & u16 */
            for (int mk = -1; mk < 6; mk++) {
                const uint64_t *mp = NULL;
                if (mk >= 0) {
                    fill_mask(mask, nw, mk, rng);
                    mp = mask;
                }
                memset(h_got, 0, nc * sizeof(uint32_t));
                memset(h_ref, 0, nc * sizeof(uint32_t));
                for (size_t i = 0; i < n; i++) {
                    if (!mp || ((mp[i >> 6] >> (i & 63)) & 1u)) {
                        if (c8[i] < nc) h_ref[c8[i]]++;
                    }
                }
                dict_hist_u8_masked(c8, mp, n, h_got, nc);
                if (memcmp(h_got, h_ref, nc * sizeof(uint32_t)) != 0) fail("dict_hist_u8_masked mismatch");

                memset(h_got, 0, nc * sizeof(uint32_t));
                memset(h_ref, 0, nc * sizeof(uint32_t));
                for (size_t i = 0; i < n; i++) {
                    if (!mp || ((mp[i >> 6] >> (i & 63)) & 1u)) {
                        if (c16[i] < nc) h_ref[c16[i]]++;
                    }
                }
                dict_hist_u16_masked(c16, mp, n, h_got, nc);
                if (memcmp(h_got, h_ref, nc * sizeof(uint32_t)) != 0) fail("dict_hist_u16_masked mismatch");
            }
        }
    }

    /* Check banking thresholds (n = 2048, 8192) */
    {
        const size_t bn = 8192;
        uint8_t *bc8 = (uint8_t *)malloc(bn);
        uint16_t *bc16 = (uint16_t *)malloc(bn * sizeof(uint16_t));
        uint32_t *bc32 = (uint32_t *)malloc(bn * sizeof(uint32_t));
        uint64_t *bmask = (uint64_t *)malloc((bn / 64) * sizeof(uint64_t));
        if (!bc8 || !bc16 || !bc32 || !bmask) fail("malloc hist big");
        fill_mask(bmask, bn / 64, 5, rng);
        static const size_t BCARDS[] = { 16, 64, 256, 597, 1024, 3104 };
        for (size_t ci = 0; ci < sizeof(BCARDS) / sizeof(BCARDS[0]); ci++) {
            size_t nc = BCARDS[ci];
            for (size_t i = 0; i < bn; i++) {
                uint64_t r = rng_next(rng);
                bc8[i] = (uint8_t)(r % (nc < 256 ? nc : 256));
                bc16[i] = (uint16_t)(r % nc);
                bc32[i] = (uint32_t)(r % nc);
            }
            memset(h_got, 0, nc * sizeof(uint32_t));
            memset(h_ref, 0, nc * sizeof(uint32_t));
            for (size_t i = 0; i < bn; i++) if (bc8[i] < nc) h_ref[bc8[i]]++;
            dict_hist_u8(bc8, bn, h_got, nc);
            if (memcmp(h_got, h_ref, nc * sizeof(uint32_t)) != 0) fail("dict_hist_u8 big mismatch");

            memset(h_got, 0, nc * sizeof(uint32_t));
            memset(h_ref, 0, nc * sizeof(uint32_t));
            for (size_t i = 0; i < bn; i++) if (bc16[i] < nc) h_ref[bc16[i]]++;
            dict_hist_u16(bc16, bn, h_got, nc);
            if (memcmp(h_got, h_ref, nc * sizeof(uint32_t)) != 0) fail("dict_hist_u16 big mismatch");

            memset(h_got, 0, nc * sizeof(uint32_t));
            memset(h_ref, 0, nc * sizeof(uint32_t));
            for (size_t i = 0; i < bn; i++) if (bc32[i] < nc) h_ref[bc32[i]]++;
            dict_hist_u32(bc32, bn, h_got, nc);
            if (memcmp(h_got, h_ref, nc * sizeof(uint32_t)) != 0) fail("dict_hist_u32 big mismatch");

            memset(h_got, 0, nc * sizeof(uint32_t));
            memset(h_ref, 0, nc * sizeof(uint32_t));
            for (size_t i = 0; i < bn; i++) {
                if ((bmask[i >> 6] >> (i & 63)) & 1u) {
                    if (bc16[i] < nc) h_ref[bc16[i]]++;
                }
            }
            dict_hist_u16_masked(bc16, bmask, bn, h_got, nc);
            if (memcmp(h_got, h_ref, nc * sizeof(uint32_t)) != 0) fail("dict_hist_u16_masked big mismatch");

            memset(h_got, 0, nc * sizeof(uint32_t));
            memset(h_ref, 0, nc * sizeof(uint32_t));
            for (size_t i = 0; i < bn; i++) {
                if ((bmask[i >> 6] >> (i & 63)) & 1u) {
                    if (bc8[i] < nc) h_ref[bc8[i]]++;
                }
            }
            dict_hist_u8_masked(bc8, bmask, bn, h_got, nc);
            if (memcmp(h_got, h_ref, nc * sizeof(uint32_t)) != 0) fail("dict_hist_u8_masked big mismatch");
        }
        free(bc8); free(bc16); free(bc32); free(bmask);
    }

    /* Verify accumulation into non-zero hist */
    memset(h_got, 0, 16 * sizeof(uint32_t));
    h_got[3] = 42;
    for (size_t i = 0; i < 100; i++) c8[i] = 3;
    dict_hist_u8(c8, 100, h_got, 16);
    if (h_got[3] != 142) fail("dict_hist_u8 accumulate mismatch");

    free(h_got);
    free(h_ref);
}

static double
now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
}

static void
run_bench(void)
{
    const size_t n = 1024;
    const size_t groups = 4;
    const int iters = 200000;
    uint64_t rng = UINT64_C(0x123456789ABCDEF0);

    uint8_t codes[1024], lut8[16], bool_lut[16], out8[1024], packed[512];
    uint16_t lut16[16], out16[1024];
    uint32_t lut32[16], out32[1024];
    uint64_t lut64[16], out64[1024], bm[16], mask[16], residuals[1024];
    uint32_t hist256[256] = {0};

    for (int i = 0; i < 16; i++) {
        lut8[i] = (uint8_t)(rng_next(&rng) & 255);
        bool_lut[i] = (uint8_t)(i & 1);
        lut16[i] = (uint16_t)rng_next(&rng);
        lut32[i] = (uint32_t)rng_next(&rng);
        lut64[i] = rng_next(&rng);
    }
    for (size_t i = 0; i < n; i++) {
        codes[i] = (uint8_t)(rng_next(&rng) & 15);
        residuals[i] = codes[i];
    }
    fill_mask(mask, 16, 5, &rng);
    bp256_pack(residuals, n, 4, packed);

    volatile uint64_t sink = 0;
    printf("lut4 microbenchmark (n=%zu, iters=%d, have_simd=%d)\n", n, iters, lut4_have_simd());
    printf("%-28s %10s %10s %8s\n", "kernel", "simd_gb_s", "scal_gb_s", "speedup");

#define BENCH_ONE(name, bytes_per_call, stmt)                                    \
    do {                                                                         \
        double t0, t1, t_simd, t_scal;                                           \
        lut4_force_portable = 0;                                                 \
        for (int w = 0; w < 1000; w++) { stmt; }                                 \
        t0 = now_ns();                                                           \
        for (int it = 0; it < iters; it++) { stmt; }                             \
        t1 = now_ns();                                                           \
        t_simd = (t1 - t0) / iters;                                              \
        lut4_force_portable = 1;                                                 \
        for (int w = 0; w < 1000; w++) { stmt; }                                 \
        t0 = now_ns();                                                           \
        for (int it = 0; it < iters; it++) { stmt; }                             \
        t1 = now_ns();                                                           \
        t_scal = (t1 - t0) / iters;                                              \
        double gbs_simd = (double)(bytes_per_call) / t_simd;                     \
        double gbs_scal = (double)(bytes_per_call) / t_scal;                     \
        printf("%-28s %10.2f %10.2f %7.2fx\n", name, gbs_simd, gbs_scal, t_scal / t_simd); \
    } while (0)

    BENCH_ONE("lut4_eval_u8", n * 2, { lut4_eval_u8(codes, lut8, out8, n); sink += out8[0]; });
    BENCH_ONE("lut4_eval_u16", n * 3, { lut4_eval_u16(codes, lut16, out16, n); sink += out16[0]; });
    BENCH_ONE("lut4_eval_u32", n * 5, { lut4_eval_u32(codes, lut32, out32, n); sink += out32[0]; });
    BENCH_ONE("lut4_eval_u64", n * 9, { lut4_eval_u64(codes, lut64, out64, n); sink += out64[0]; });
    BENCH_ONE("lut4_eval_bitmask", n + 128, { lut4_eval_bitmask(codes, bool_lut, bm, n); sink += bm[0]; });
    BENCH_ONE("lut4_sum_u8_unmasked", n, { sink += lut4_sum_u8_masked(codes, lut8, NULL, n); });
    BENCH_ONE("lut4_sum_u8_masked_50pct", n + 128, { sink += lut4_sum_u8_masked(codes, lut8, mask, n); });
    BENCH_ONE("lut4_bp256_unpack4_w4", 512 + n, { lut4_bp256_unpack4(packed, 4, groups, out8); sink += out8[0]; });
    BENCH_ONE("lut4_bp256_sum_u8_w4_unmask", 512, { sink += lut4_bp256_sum_u8_masked(packed, 4, groups, lut8, NULL, n); });
    BENCH_ONE("lut4_bp256_sum_u8_w4_50pct", 512 + 128, { sink += lut4_bp256_sum_u8_masked(packed, 4, groups, lut8, mask, n); });
    BENCH_ONE("lut4_bp256_eval_u64_w4", 512 + n * 8, { lut4_bp256_eval_u64(packed, 4, groups, lut64, out64, n); sink += out64[0]; });
    (void)sink;

    /* Also measure histogram throughput at block size n=1024 */
    uint16_t codes16[1024];
    uint32_t hist1024[1024] = {0};
    for (size_t i = 0; i < n; i++) codes16[i] = (uint16_t)(rng_next(&rng) % 597);
    double t0 = now_ns();
    for (int it = 0; it < iters; it++) {
        dict_hist_u8(codes, n, hist256, 256);
    }
    double t1 = now_ns();
    printf("%-28s %10.2f GB/s (rows: %.2f Gelem/s, sink=%u)\n",
           "dict_hist_u8 (256, n=1024)",
           (double)n / ((t1 - t0) / iters),
           (double)n / ((t1 - t0) / iters),
           hist256[0]);

    t0 = now_ns();
    for (int it = 0; it < iters; it++) {
        dict_hist_u16(codes16, n, hist1024, 597);
    }
    t1 = now_ns();
    printf("%-28s %10.2f GB/s (rows: %.2f Gelem/s, sink=%u)\n",
           "dict_hist_u16 (597, n=1024)",
           (double)(n * 2) / ((t1 - t0) / iters),
           (double)n / ((t1 - t0) / iters),
           hist1024[0]);

    t0 = now_ns();
    for (int it = 0; it < iters; it++) {
        dict_hist_u16_masked(codes16, mask, n, hist1024, 597);
    }
    t1 = now_ns();
    printf("%-28s %10.2f GB/s (rows: %.2f Gelem/s, sink=%u)\n",
           "dict_hist_u16m (597, 50%)",
           (double)(n * 2) / ((t1 - t0) / iters),
           (double)n / ((t1 - t0) / iters),
           hist1024[0]);

    lut4_force_portable = 0;
#undef BENCH_ONE
}

int
main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "bench") == 0) {
        run_bench();
        return 0;
    }
    uint64_t rng = UINT64_C(0x9E3779B97F4A7C15);
    printf("lut4_have_simd() = %d\n", lut4_have_simd());
    test_lut4_eval(&rng);
    test_bp256_kernels(&rng);
    test_dict_hist(&rng);
    printf("ok test_lut4\n");
    return 0;
}
