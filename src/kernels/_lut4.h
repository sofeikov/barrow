/* Pure C11 / SIMD (ARM64 NEON, x86-64 AVX2) 4-bit LUT and dictionary histogram kernels. */
#ifndef HOTKERNELS_LUT4_H
#define HOTKERNELS_LUT4_H

#include <stddef.h>
#include <stdint.h>

/* 4-bit code lookup: out[i] = lut[codes[i] & 15]. */
void lut4_eval_u8(const uint8_t *codes, const uint8_t lut[16], uint8_t *out, size_t n);
void lut4_eval_u16(const uint8_t *codes, const uint16_t lut[16], uint16_t *out, size_t n);
void lut4_eval_u32(const uint8_t *codes, const uint32_t lut[16], uint32_t *out, size_t n);
void lut4_eval_u64(const uint8_t *codes, const uint64_t lut[16], uint64_t *out, size_t n);

/* Pack bool_lut[codes[i] & 15] != 0 into LSB-first uint64_t words, with zeros above n. */
void lut4_eval_bitmask(const uint8_t *codes, const uint8_t bool_lut[16], uint64_t *words, size_t n);

/* Exact sum of lut[codes[i] & 15] over selected rows (all rows when mask == NULL).
 * Reads at most (n + 63) / 64 words from mask. */
uint64_t lut4_sum_u8_masked(const uint8_t *codes, const uint8_t lut[16], const uint64_t *mask, size_t n);

/* Direct consumers of _bp256 packed blocks with width in 1..4 (also tolerates width == 0).
 * Each group holds 256 residuals in 32 * width bytes. */
void lut4_bp256_unpack4(const uint8_t *src, unsigned width, size_t groups, uint8_t *out);
/* Reads at most (n + 63) / 64 words from mask; requires n <= 256 * groups. */
uint64_t lut4_bp256_sum_u8_masked(const uint8_t *src, unsigned width, size_t groups,
                                  const uint8_t lut[16], const uint64_t *mask, size_t n);
/* Writes exactly n elements to out; requires n <= 256 * groups. */
void lut4_bp256_eval_u64(const uint8_t *src, unsigned width, size_t groups,
                         const uint64_t lut[16], uint64_t *out, size_t n);

/* Dictionary code histograms (adds to caller-initialized hist[0..n_codes-1]).
 * Uses 4-way banked uint32_t arrays for small n_codes to avoid store-to-load stalls. */
void dict_hist_u8(const uint8_t *codes, size_t n, uint32_t *hist, size_t n_codes);
void dict_hist_u16(const uint16_t *codes, size_t n, uint32_t *hist, size_t n_codes);
void dict_hist_u32(const uint32_t *codes, size_t n, uint32_t *hist, size_t n_codes);
void dict_hist_u8_masked(const uint8_t *codes, const uint64_t *mask, size_t n,
                         uint32_t *hist, size_t n_codes);
void dict_hist_u16_masked(const uint16_t *codes, const uint64_t *mask, size_t n,
                          uint32_t *hist, size_t n_codes);

/* Tests only: nonzero forces portable C11 fallback paths. */
extern int lut4_force_portable;

/* Returns nonzero when NEON or AVX2 code paths are active. */
int lut4_have_simd(void);

#endif
