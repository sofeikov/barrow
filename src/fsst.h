/* FSST: strings as one-byte codes for symbols of 1 to 8 bytes (Boncz, Neumann, Leis, "FSST: Fast
 * Random Access String Compression", VLDB 2020).
 *
 * Code c < nsym stands for symbol c, and 255 says that the next byte stands for itself. The
 * encoder is greedy: at each byte it takes the longest symbol that matches, and the escape where
 * none does. So equal strings have equal codes, and equality needs no decompression.
 */
#ifndef BRW_FSST_H
#define BRW_FSST_H

#include "internal.h"

#define FSST_ESC 255
#define FSST_MAX_TABLE (1 + 255 + 255 * 8)   /* bytes of the largest serialized table */
#define FSST_SLACK 32                        /* bytes the decoder may write after its output */

static inline uint64_t load64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static inline uint32_t load32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
/* The first min(len, 8) bytes at p as a little-endian number, without reading past them. */
static inline uint64_t load_upto8(const uint8_t *p, size_t len)
{
    if (len >= 8) return load64(p);
    if (len >= 4) return load32(p) | (uint64_t)load32(p + len - 4) << (8 * (len - 4));
    if (len == 0) return 0;
    return p[0] | (uint64_t)p[len / 2] << (8 * (len / 2)) | (uint64_t)p[len - 1] << (8 * (len - 1));
}

/* A symbol table as the decoder needs it. Codes without a symbol have length 0. */
struct brw_fsst {
    uint64_t sym[256];       /* the bytes in memory order, zeros after them */
    uint8_t len[256];
    uint8_t order[256];      /* codes by first byte, longest first: for `brw_fsst_encode_one` */
    uint16_t first[257];     /* where each first byte starts in `order` */
};

/* Read a serialized table of `len` bytes (FORMAT.md, "FSST"). */
int brw_fsst_open(const uint8_t *p, size_t len, brw_fsst *t);

/* Decompress n strings that lie one after another in `in`; string i is in[off[i] .. off[i + 1]).
 * They come out one after another as well, and string i is out[end[i] .. end[i + 1]).
 *
 * `out` needs room for 8 * (off[n] - off[0]) + FSST_SLACK bytes, whatever the bytes in `in` are,
 * and `in` must be readable up to 4 bytes past the last string. A string is cut short once it has
 * at least `limit` bytes. Returns end[n]. */
size_t brw_fsst_decode(const brw_fsst *t, const uint8_t *in, const uint64_t *off, size_t n, size_t limit,
                       uint8_t *out, uint64_t *end);

/* Compress one string into at most 2 * len bytes, as the bulk encoder below does. Returns how many. */
size_t brw_fsst_encode_one(const brw_fsst *t, const uint8_t *p, size_t len, uint8_t *out);

/* The encoder: a table with fast lookup of the longest symbol. */
typedef struct brw_fsst_enc brw_fsst_enc;

/* Train a table on a sample of the strings. `ratio` gets compressed / original bytes of the
 * sample, without the table. NULL when out of memory; free with free(). */
brw_fsst_enc *brw_fsst_train(const brw_sv *v, size_t n, double *ratio);
size_t brw_fsst_table_put(const brw_fsst_enc *e, uint8_t out[FSST_MAX_TABLE]);   /* its length */
/* Compress into `out`, which has room for 2 * len bytes. Returns the length. */
size_t brw_fsst_encode(const brw_fsst_enc *e, const uint8_t *p, size_t len, uint8_t *out);

#endif
