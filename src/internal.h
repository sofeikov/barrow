/* What the parts of barrow share. docs/FORMAT.md describes the bytes; this file, the code.
 *
 *   util.c      errors, buffers, arenas, narrow arrays, checksum, thread pool
 *   node.c      opening and dispatch of encoding nodes
 *   node_num.c  integer and float nodes, and the choice between them
 *   node_str.c  string nodes, and the choice between them;  fsst.c  the FSST codec;
 *               frames.c  text in zstd frames
 *   file.c      footer, column chunks, validity, reader;  writer.c  Arrow input, writer
 *   format.h    the fixed records that both use
 *   scan.c      Arrow output, take, streams
 *   top.c       the first rows in a given order
 *   exec.c      queries
 *
 * Values inside a node have one of three classes. Every integer type is widened to int64 before it
 * is encoded, so that one set of kernels serves all of them:
 *
 *   I64   bool, int8..int64, uint8..uint32, date, time as their value;
 *         a decimal as the integer without its point: 12.50 with two decimals is 1250;
 *         uint64 as value ^ 2^63, which keeps the order;
 *         float32 as its zero-extended bit pattern (its order is NOT the order of the floats)
 *   F64   float64, bit for bit
 *   STR   utf8 and binary
 *
 * Numeric values travel in arrays of uint64_t: the int64 or the bits of the double.
 */
#ifndef BRW_INTERNAL_H
#define BRW_INTERNAL_H

#include "../include/barrow.h"
#include "kernels/_bitmask.h"
#include "kernels/_bitpacked.h"
#include "kernels/_bp256.h"
#include "kernels/_decimal.h"
#include "kernels/_dict_rle.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define BRW_BLOCK 1024              /* values in a block */
#define BRW_BLOCK_WORDS 16          /* mask words of a block */
#define BRW_DEFAULT_RG 131072
#define BRW_MAX_RG (1u << 24)
#define BRW_MAX_DICT 65536          /* so a code always fits uint16_t */

typedef __int128 brw_i128;

static inline size_t brw_min(size_t a, size_t b) { return a < b ? a : b; }
static inline size_t brw_max(size_t a, size_t b) { return a > b ? a : b; }
static inline size_t brw_align8(size_t n) { return (n + 7) & ~(size_t)7; }
static inline size_t brw_blocks(size_t n) { return (n + BRW_BLOCK - 1) / BRW_BLOCK; }
static inline size_t brw_words(size_t n) { return (n + 63) / 64; }
static inline size_t brw_block_len(size_t n, size_t b) { return brw_min(n - b * BRW_BLOCK, BRW_BLOCK); }
static inline uint64_t brw_f64_bits(double v) { uint64_t b; memcpy(&b, &v, 8); return b; }
static inline double brw_bits_f64(uint64_t b) { double v; memcpy(&v, &b, 8); return v; }
static inline float brw_bits_f32(uint64_t b) { uint32_t s = (uint32_t)b; float v; memcpy(&v, &s, 4); return v; }
static inline uint64_t brw_mix(uint64_t x)  /* a strong 64-bit hash of an integer */
{
    x ^= x >> 32; x *= UINT64_C(0xd6e8feb86659fd93);
    x ^= x >> 32; x *= UINT64_C(0xd6e8feb86659fd93);
    return x ^ x >> 32;
}

/* ---- util.c: errors ---- */

/* Record a message for this thread and return -1. */
int brw_fail(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* Copy a text for a message, or as much of it as fits. It is not cut inside of a UTF-8 character: DuckDB drops a message that
 * is not UTF-8, and its user does not learn what happened. */
void brw_copy_text(char *out, size_t cap, const char *text);

/* The same for a path. Of a long one the end is shown. */
#define BRW_PATH_SHOWN 204
void brw_copy_path(char out[BRW_PATH_SHOWN], const char *path);
#define BRW_IN_MEMORY "a table in memory"

/* ---- util.c: growing buffer, for writing ---- */

typedef struct {
    uint8_t *p;
    size_t len, cap;
    int oom;            /* an allocation failed; the content is then useless */
} brw_buf;

/* Room for n more bytes at the end; advances len; the bytes are not initialized. The pointer is
 * valid until the next call on this buffer. NULL when out of memory. */
uint8_t *brw_buf_grow(brw_buf *b, size_t n);
void brw_buf_put(brw_buf *b, const void *src, size_t n);
void brw_buf_pad8(brw_buf *b);      /* zeros up to a multiple of 8 */
void brw_buf_free(brw_buf *b);

/* ---- util.c: arena, for everything that lives as long as an open chunk or a query ---- */

typedef struct brw_arena_block brw_arena_block;
typedef struct {
    brw_arena_block *head;
} brw_arena;
/* Zeroed memory aligned to 64 bytes, or NULL (with an error recorded). Never moves. */
void *brw_alloc(brw_arena *a, size_t bytes);
/* As brw_alloc, but not zeroed: for large arrays that are overwritten at once. */
void *brw_alloc_raw(brw_arena *a, size_t bytes);
void brw_arena_free(brw_arena *a);

/* ---- util.c: bounded reading of a serialized node ---- */

typedef struct {
    const uint8_t *p, *end;
} brw_in;
/* The next n bytes, with the cursor moved past them and on to a multiple of 8 from `p` as it was
 * (all parts are padded to 8). NULL, with an error recorded, when fewer are left. */
const uint8_t *brw_take_bytes(brw_in *in, size_t n);

/* ---- util.c: narrow arrays (FORMAT.md, "Narrow array") ---- */

/* n int64 values as base + unsigned offsets of 0, 1, 2, 4 or 8 bytes, modulo 2^64. */
void brw_put_narrow(brw_buf *out, const int64_t *v, size_t n);
size_t brw_narrow_bytes(const int64_t *v, size_t n);   /* what brw_put_narrow would append */
/* A view into the file, without copying. */
typedef struct {
    int64_t base;
    const uint8_t *data;
    uint32_t width;     /* 0, 1, 2, 4 or 8 */
} brw_narrow;
int brw_get_narrow(brw_in *in, size_t n, brw_narrow *out);
void brw_narrow_copy(const brw_narrow *v, size_t from, size_t count, int64_t *out);
static inline int64_t brw_narrow_at(const brw_narrow *v, size_t i)
{
    uint64_t x = 0;
    switch (v->width) {
    case 1: x = v->data[i]; break;
    case 2: { uint16_t t; memcpy(&t, v->data + 2 * i, 2); x = t; break; }
    case 4: { uint32_t t; memcpy(&t, v->data + 4 * i, 4); x = t; break; }
    case 8: memcpy(&x, v->data + 8 * i, 8); break;
    default: break;
    }
    return (int64_t)((uint64_t)v->base + x);
}
/* As brw_get_narrow, widened into the arena. NULL on error. */
int64_t *brw_get_narrow_i64(brw_in *in, size_t n, brw_arena *a);

/* ---- util.c: checksum and threads ---- */

uint64_t brw_xxh64(const void *data, size_t len, uint64_t seed);

int brw_cores(void);                /* performance cores where the system tells them apart */
/* Run fn(ctx, task, worker) for every task in [0, ntasks) on up to `nthreads` threads (0 = all
 * cores), the caller included. Threads take the next task from a shared counter, so slow tasks do
 * not hold up the others. `worker` is in [0, nthreads), and two threads never have the same number at
 * the same time. Calls from several threads at once are allowed, and so is a nested call. It runs on its
 * caller alone, or, when the outer call has only one task, on as many threads as that one may use. A
 * forked child may call it too. */
void brw_parallel(int nthreads, size_t ntasks, void (*fn)(void *ctx, size_t task, int worker), void *ctx);
/* The number of workers brw_parallel uses for `nthreads`: the length of per-worker arrays. */
int brw_workers(int nthreads);
/* For a task of brw_parallel that has parts of its own: run fn(ctx, part, worker) for each of them,
 * with the help of threads that ran out of tasks. All together are never more than the `nthreads`
 * of the outer call, and `worker` is the number of the thread in that call. Outside of any call, the
 * caller runs them alone. */
void brw_share(size_t ntasks, void (*fn)(void *ctx, size_t task, int worker), void *ctx);
/* The same for parts that may be short: the caller begins alone, and shares the rest when that would
 * take it brw_help_ns or more. With less left, waking a thread does not pay. With `again`, the first part
 * makes what the others use, and each thread that joins makes it once more. Then only as many may join
 * as find enough to do for that. */
void brw_share_late(size_t ntasks, bool again, void (*fn)(void *ctx, size_t task, int worker), void *ctx);
extern uint64_t brw_help_ns;
/* Blocks of a row group that make one such part. Tests set this to 1 and brw_help_ns to 0, and then
 * everything is shared. */
extern size_t brw_piece;

/* ---- strings ---- */

/* A string in 16 bytes ("German string"): up to 12 bytes are stored in the view, longer ones as
 * their first four bytes and a pointer. Unused bytes are zero, so that two views of short strings
 * are equal exactly when their 16 bytes are. */
typedef struct {
    uint32_t len;
    uint8_t prefix[4];
    union {
        uint8_t rest[8];
        const uint8_t *ptr;   /* all of the string, when len > 12 */
    };
} brw_sv;
_Static_assert(sizeof(brw_sv) == 16, "a view takes 16 bytes");

/* Copy at most 12 bytes. A call of memcpy for each short string takes most of the time of the loop around it. */
static inline void brw_copy_short(uint8_t *to, const uint8_t *p, size_t len)
{
    if (len >= 8) {
        uint64_t head;
        uint32_t tail;
        memcpy(&head, p, 8);
        memcpy(&tail, p + len - 4, 4);
        memcpy(to, &head, 8);
        memcpy(to + len - 4, &tail, 4);
    } else if (len >= 4) {
        uint32_t head, tail;
        memcpy(&head, p, 4);
        memcpy(&tail, p + len - 4, 4);
        memcpy(to, &head, 4);
        memcpy(to + len - 4, &tail, 4);
    } else if (len) {
        uint8_t first = p[0], middle = p[len / 2], last = p[len - 1];
        to[0] = first;
        to[len / 2] = middle;
        to[len - 1] = last;
    }
}

static inline brw_sv brw_sv_make(const uint8_t *p, size_t len)
{
    brw_sv v;
    memset(&v, 0, sizeof v);
    v.len = (uint32_t)len;
    if (len <= 12) brw_copy_short((uint8_t *)&v + offsetof(brw_sv, prefix), p, len);      /* it goes on behind `prefix` */
    else { memcpy(v.prefix, p, 4); v.ptr = p; }
    return v;
}
/* The bytes of *v. For a short string they lie in *v itself, so *v must stay in place. */
static inline const uint8_t *brw_sv_data(const brw_sv *v) { return v->len <= 12 ? v->prefix : v->ptr; }
static inline bool brw_sv_eq(const brw_sv *a, const brw_sv *b)
{
    uint64_t x[2], y[2];
    memcpy(x, a, 16);
    memcpy(y, b, 16);
    if (x[0] != y[0]) return false;                 /* length and first four bytes */
    if (x[1] == y[1]) return true;
    return a->len > 12 && memcmp(a->ptr, b->ptr, a->len) == 0;
}
/* Order of the bytes, a prefix before what it starts: <0, 0, >0. */
int brw_sv_cmp(const brw_sv *a, const brw_sv *b);
uint64_t brw_sv_hash(const brw_sv *v);

/* n strings to encode. */
typedef struct {
    const brw_sv *v;
    size_t n;
    const uint64_t *valid;    /* a bit for each; NULL: none is null. The slot of a null holds the string before it */
} brw_strs;

/* ---- compiled predicates ---- */

enum {
    BRW_DOM_I64 = 0,      /* values are int64 */
    BRW_DOM_F64 = 1,      /* values are the bits of doubles */
    BRW_DOM_F32 = 2,      /* values are the zero-extended bits of floats (an I64 node) */
    BRW_DOM_STR = 3
};
enum {
    BRW_P_RANGE = 0,      /* I64: lo <= x <= hi, or not, when `invert` */
    BRW_P_CMP = 1,        /* F64, F32: x op1 c1, or not, when `invert`: a NaN satisfies "not x < 5" */
    BRW_P_CMP2 = 2,       /* F64, F32: x op1 c1 and x op2 c2, or not, when `invert` */
    BRW_P_SET = 3,        /* any: x is in the set, or not, when `invert` */
    BRW_P_STR = 4,        /* STR: x `op1` str[0], or not, when `invert`; BRW_OP_GT..NE, BETWEEN,
                           * PREFIX, CONTAINS */
    BRW_P_ALL = 5,        /* every value, or none, when `invert` */
};
/* A predicate on the values of a node, as file.c builds it from a brw_pred. NULLs are not its
 * business: a row that is null holds some filler value here, and file.c clears its bit. */
typedef struct {
    uint8_t dom, kind, invert;
    uint8_t op1, op2;             /* BRW_OP_* */
    int64_t lo, hi;               /* RANGE; lo <= hi */
    double c1, c2;                /* CMP, CMP2 */
    uint32_t nset;
    const uint64_t *set;          /* SET: I64 sorted as int64 without repeats; F64 and F32: doubles, any order */
    const brw_sv *str;            /* STR: one or two operands; SET: nset sorted strings */
} brw_cpred;

/* ---- encoding nodes ---- */

enum { BRW_CLS_I64 = 0, BRW_CLS_F64 = 1, BRW_CLS_STR = 2 };

/* Start of every serialized node; the body follows. Nodes start at multiples of 8 bytes. */
typedef struct {
    uint8_t enc, cls;
    uint16_t flags;       /* an encoding's own */
    uint32_t n;           /* values, at least 1 */
    uint64_t bytes;       /* of the whole node with this header and its kids; a multiple of 8 */
} brw_node_hdr;
_Static_assert(sizeof(brw_node_hdr) == 16, "the header takes 16 bytes");

typedef struct brw_fsst brw_fsst;       /* a symbol table, fsst.c */
typedef struct brw_frames brw_frames;   /* compressed text, frames.c */

/* Flag of a DICT node of strings: its entries leave out what they share with the one before. */
#define BRW_DICT_FRONT 1

/* An opened node: pointers into the file where its bytes can be used as they are, arena memory
 * where they had to be expanded. Any number of threads may use it: it is read-only once opened,
 * but for the frames of a ZSTD node, which are decompressed when they are needed, under a lock. */
typedef struct brw_node brw_node;
struct brw_node {
    uint8_t enc, cls;
    uint16_t flags;
    uint32_t n;
    uint64_t bytes;
    brw_node *kid[2];
    union {
        struct { uint64_t bits; brw_sv sv; } cst;
        brw_narrow raw;                                   /* f64: width 8, base 0 */
        bp_col bp;
        dec_col dec;
        struct {
            uint32_t size;                                /* distinct values, 1..65,536 */
            const uint64_t *val;                          /* I64, F64: the sorted values */
            const brw_sv *sv;                             /* STR */
        } dict;
        struct {
            uint32_t runs;
            const uint32_t *end;                          /* rising; the last is n */
            const uint64_t *val;
            const uint32_t *first;                        /* the run that holds the first row of each block */
        } rle;
        struct {
            uint64_t fill;
            uint32_t count;
            const uint32_t *pos;                          /* rising */
            const uint64_t *val;
            const uint32_t *first;                        /* entries before each block, and the total at the end */
        } sparse;
        struct {
            const uint8_t *data;                          /* STR_RAW, FSST */
            uint64_t len;
            const brw_fsst *table;                        /* FSST */
            brw_frames *frames;                           /* ZSTD */
        } str;
        struct {
            uint64_t base, factor;                        /* value = base + factor * the kid's */
            bool small;                                   /* the factor and the kid's values fit uint32 */
        } scale;
    } u;
};

/* node.c. Parse the node at p, of at most `avail` bytes, and check it so far that no function
 * below reads outside it, whatever the bytes are. NULL on error. The frames of a ZSTD node are
 * only known to be good once they are decompressed: brw_chunk_check. */
brw_node *brw_node_open(const uint8_t *p, size_t avail, brw_arena *a);
int brw_node_describe(const brw_node *nd, char *out, size_t cap);     /* length, as snprintf */
/* Append a header with bytes = 0 and return its position; `brw_node_end` pads and fills it in. */
size_t brw_node_begin(brw_buf *out, int enc, int cls, unsigned flags, size_t n);
void brw_node_end(brw_buf *out, size_t at);
/* The version of the file format (format.h) that a reader of this serialized node must know. */
uint32_t brw_node_version(const uint8_t *node);
/* Parse the body of a node whose header is in *nd; `in` spans the body. */
int brw_num_open(brw_node *nd, brw_in *in, brw_arena *a);             /* node_num.c */
int brw_str_open(brw_node *nd, brw_in *in, brw_arena *a);             /* node_str.c */
/* Open the kid at `in` and move past it. */
brw_node *brw_kid_open(brw_in *in, brw_arena *a);

/* What the encoder may do. */
typedef struct {
    int depth;            /* levels of kids still allowed below this node */
    uint32_t disable;     /* bit (1 << BRW_ENC_x) forbids an encoding */
    int text;             /* BRW_TEXT_*: where ZSTD is used */
    bool entries;         /* these strings are a dictionary, which is always read as a whole */
} brw_enc_opts;
/* Bit of `disable` for tests: take what is left even where RAW or STR_RAW would be smaller. It
 * holds for the node itself, not for its kids. */
#define BRW_FORCE (1u << 31)

/* Choose an encoding for v[0 .. n), n >= 1, and append the node. 0 or -1. */
int brw_enc_num(int cls, const uint64_t *v, size_t n, const brw_enc_opts *o, brw_buf *out);
int brw_enc_str(brw_strs s, const brw_enc_opts *o, brw_buf *out);

/* ---- numeric nodes (I64 and F64), node_num.c ----
 *
 * Blocks are addressed by [b0, b0 + nb); the last block of a node may be short. Outputs hold the
 * values of these blocks only: out[0] is row b0 * 1,024. */

void brw_num_decode(const brw_node *nd, size_t b0, size_t nb, uint64_t *out);
/* The same as elements of `width` 1, 2 or 4 bytes: the low bytes of each value. I64 only. */
void brw_num_decode_narrow(const brw_node *nd, size_t b0, size_t nb, unsigned width, void *out);
/* Values of the rows idx[0 .. m), which rise (repeats are allowed). Decodes a block only when
 * enough of its rows are wanted, and reads single fields otherwise. */
void brw_num_gather(const brw_node *nd, const uint32_t *idx, size_t m, uint64_t *out);
/* One bit for each row that satisfies `p`, with zeros above the last row: nb * 16 words, or fewer
 * for a short last block, brw_words(rows). Where `sel` is given, a block whose 16 words of `sel`
 * are all zero is skipped and its words are zero; bits outside `sel` are otherwise unspecified, so
 * the caller combines the two. `sel` starts at block b0 as `words` does, spans whole blocks
 * (nb * 16 words, also when the last one is short), and has zeros above the last row. */
void brw_num_mask(const brw_node *nd, const brw_cpred *p, size_t b0, size_t nb, const uint64_t *sel, uint64_t *words);
/* `p` on n plain values. */
void brw_num_test(const brw_cpred *p, const uint64_t *v, size_t n, uint64_t *words);
/* The exact sum over whole blocks of an I64 node of integers, from packed data where possible. */
brw_i128 brw_num_sum(const brw_node *nd, size_t b0, size_t nb);
/* Smallest and largest int64 of these blocks, from stored bounds where possible. I64 only. */
void brw_num_bounds(const brw_node *nd, size_t b0, size_t nb, int64_t *min, int64_t *max);
/* The bits of up to four values of block b, for a guess at the smallest and the largest one: both are among them, but
 * for a dictionary, runs or a sparse node of doubles with both signs. Returns how many, or 0 for raw doubles. */
int brw_num_ends(const brw_node *nd, size_t b, uint64_t end[4]);

/* Codes of a dictionary (the I64 node nd->kid[0]) as uint16. */
void brw_codes_decode(const brw_node *codes, size_t b0, size_t nb, uint16_t *out);
/* As brw_num_mask, for "hit[code] != 0", with `size` entries in `hit`. */
void brw_codes_mask(const brw_node *codes, const uint8_t *hit, size_t size, size_t b0, size_t nb,
                    const uint64_t *sel, uint64_t *words);
/* Check that no read of `codes` can give a value outside [0, size): not a decoded value, not a
 * stored bound, not a packed field that a patch hides. The kernels index with all of them. Every
 * dictionary node calls this when it is opened. 0 or -1. */
int brw_codes_check(const brw_node *codes, uint64_t size);

/* ---- string nodes, node_str.c ---- */

/* Memory for strings that had to be decompressed. Grows without moving; views may point into it. */
typedef struct {
    brw_arena arena;
    uint8_t *cur;
    size_t left;
} brw_heap;
uint8_t *brw_heap_get(brw_heap *h, size_t n);    /* n bytes, not aligned; NULL when out of memory */
/* Copy the bytes that these views point to into the heap: once where neighbours point to the same. */
int brw_views_keep(brw_sv *v, size_t n, brw_heap *h);
void brw_heap_free(brw_heap *h);

/* As for numbers. Views point into the file, the chunk's arena or `heap`. These functions cannot
 * report an error, so they end the process when memory runs out.
 *
 * A mask of CONTAINS on a dictionary searches all of its entries once for each call. So ask for a
 * whole row group at once, with `sel`, not block by block. It takes about 110 KB of stack. */
void brw_str_decode(const brw_node *nd, size_t b0, size_t nb, brw_sv *out, brw_heap *heap);
void brw_str_gather(const brw_node *nd, const uint32_t *idx, size_t m, brw_sv *out, brw_heap *heap);
/* Decompress what a read of these blocks, or of these rising rows, will need, with the help of idle
 * threads. `sel` as in brw_num_mask. Only ZSTD nodes have something to do. brw_str_mask does this
 * itself. */
void brw_str_ahead(const brw_node *nd, size_t b0, size_t nb, const uint64_t *sel);
void brw_str_ahead_of(const brw_node *nd, const uint32_t *idx, size_t m);
void brw_str_mask(const brw_node *nd, const brw_cpred *p, size_t b0, size_t nb, const uint64_t *sel, uint64_t *words);
void brw_str_test(const brw_cpred *p, const brw_sv *v, size_t n, uint64_t *words);

/* ---- file.c ---- */

/* How a column's type maps to a class. */
enum { BRW_XF_NONE = 0, BRW_XF_U64 = 1, BRW_XF_F32 = 2 };
typedef struct {
    const char *name;
    const char *format;      /* Arrow format string: the logical type */
    uint8_t cls;             /* BRW_CLS_* of its nodes */
    uint8_t xform;           /* BRW_XF_* */
    uint8_t width;           /* bytes of a value in Arrow data: 1, 2, 4, 8, for decimals also 16 and 32; 0 for bool,
                              * strings and null */
    uint8_t is_signed;       /* integers */
    uint8_t is_bool, is_utf8;
    uint8_t is_null;         /* the type of a column that has nothing but nulls */
    uint8_t is_dec, scale;   /* a decimal: the value is an integer divided by 10^scale */
} brw_col;
#define BRW_MAX_SCALE 38
extern const double brw_pow10[BRW_MAX_SCALE + 1];
/* Class and layout of an Arrow format string. -1 for a type that is not supported. */
int brw_col_parse(const char *format, brw_col *out);

/* Bounds of the non-null values of a chunk. I64: int64. F64 and F32: the bits of a double, NaN
 * left out. STR: the first 8 bytes, big-endian, padded with zeros, so `max` stands for every
 * string that starts with it. */
#define BRW_ZONE_VALID 1     /* there are bounds */
#define BRW_ZONE_NAN 2       /* F64, F32: there are NaNs, which the bounds leave out */
#define BRW_ZONE_SORTED 4    /* the values never fall, and none is null */
typedef struct {
    uint64_t min, max;
    uint32_t nulls;
    uint32_t flags;
} brw_zone;

/* An opened column chunk. */
typedef struct {
    bool kept;                   /* it belongs to the file, not to who opened it */
    brw_arena arena;
    const brw_node *root;        /* NULL when every value is null */
    uint32_t n;
    uint32_t nulls;
    const uint64_t *valid;       /* one bit for each row, in whole blocks of 16 words with zeros
                                  * above the last row; NULL when no value is null, or all are */
} brw_chunk;

/* A brw_file is one file, or several files with the same columns as one table: brw_open_many. All that follows takes the
 * number of a row group in the table, and finds the file that has it. */

/* The way from the number of a row to its row group. In one file every row group but the last has `rg_rows` rows, so it is a
 * division. With several files, the last group of each may be shorter, and `first` tells where each one starts. */
typedef struct {
    uint32_t rg_rows;            /* no row group has more. A multiple of 1,024 */
    unsigned shift;              /* one file: rg_rows is 2 to this power, or 0 */
    const uint64_t *first;       /* several files: the first row of each group, and the number of all rows. NULL for one file */
    const uint32_t *near;        /* several files: the group of each row whose number is a multiple of 2^shift, and the last group twice */
} brw_rg_map;
const brw_rg_map *brw_file_map(const brw_file *f);
static inline uint64_t brw_rg_first(const brw_rg_map *m, uint32_t rg) { return m->first ? m->first[rg] : (uint64_t)rg * m->rg_rows; }
/* `row` must be in the table. */
static inline uint32_t brw_rg_of(const brw_rg_map *m, uint64_t row)
{
    if (!m->first) return (uint32_t)(m->shift ? row >> m->shift : row / m->rg_rows);
    uint32_t lo = m->near[row >> m->shift], hi = m->near[(row >> m->shift) + 1];
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo + 1) / 2;
        if (m->first[mid] <= row) lo = mid; else hi = mid - 1;
    }
    return lo;
}
/* Never NULL. A column whose record in the footer is corrupt has the format "", and then
 * brw_file_chunk and brw_pred_compile report the error. */
const brw_col *brw_file_col(const brw_file *f, uint32_t col);
/* A file whose bytes are not on the disk. It takes them over, also after an error, and frees them with itself. */
brw_file *brw_open_memory(brw_buf *bytes);
const brw_zone *brw_file_zone(const brw_file *f, uint32_t rg, uint32_t col);
void brw_chunk_retain(const brw_chunk *c);
void brw_chunk_release(const brw_chunk *c);
/* Open a chunk, or return the opened one. Any thread may call this. NULL on error. The file keeps
 * the chunk for the next caller until it is closed. The exception are chunks with text in zstd
 * frames, once the file has much of it: see brw_file_keep_text. So every caller calls
 * brw_chunk_done, and then uses nothing that points into a chunk that is not `kept`. */
const brw_chunk *brw_file_chunk(brw_file *f, uint32_t rg, uint32_t col);
static inline void brw_chunk_done(const brw_chunk *c) { if (c && !c->kept) brw_chunk_release(c); }
/* The same for a single use: a chunk that was not open is not kept for others. The caller has a
 * reference to the chunk and gives it back with brw_chunk_release. */
const brw_chunk *brw_file_chunk_once(brw_file *f, uint32_t rg, uint32_t col);
/* The file keeps chunks with frames as long as their text has at most so many bytes in all. For
 * tests. */
void brw_file_keep_text(brw_file *f, uint64_t most);
/* 0, or an error when a part of this chunk that was read turned out to be damaged. The functions that
 * read a node cannot report it, and give empty bytes instead. So who can report an error calls this
 * after reading. Only ZSTD nodes have such parts. */
int brw_chunk_check(const brw_file *f, uint32_t rg, uint32_t col, const brw_chunk *c);
void brw_file_retain(brw_file *f);     /* brw_close drops one reference */
/* For the writer that continues a file: what it can keep, which are the full row groups. */
typedef struct {
    brw_file *file;              /* the caller closes it */
    uint32_t rgs, version;
    uint64_t rows, end;          /* no chunk of them has a byte behind `end` */
    const uint8_t *chunks, *bytes;       /* the records of their chunks, and the file */
} brw_full;
int brw_file_full(int fd, const char *path, brw_full *out);
/* 0, or an error that says how the first column, of a file or of new rows, differs from the second one in `where2`. */
int brw_same_column(uint32_t col, const char *name, const char *format, const char *name2, const char *format2, const char *where2);

/* A comparison of calculated values, ready for a file: see exec_test.c. */
typedef struct brw_ctest brw_ctest;

/* A brw_pred made ready for a file: validated, with its constants copied into `a`, and in the
 * simplest form: an IN list without gaps is a RANGE, one of a single string is EQ, a NaN constant
 * or an empty range is ALL, and NOT_CONTAINS is CONTAINS with `invert`. */
typedef struct {
    int32_t col;                 /* -1 with `calc` */
    int32_t op;                  /* BRW_OP_IS_NULL and NOT_NULL use no node */
    brw_cpred p;                 /* with `calc`, only `invert` counts */
    const brw_ctest *calc;       /* of BRW_OP_TRUE, or NULL */
} brw_fpred;
int brw_pred_compile(const brw_file *f, const brw_pred *in, brw_fpred *out, brw_arena *a);
/* What the zone map says about a row group: 0 no row can satisfy it, 1 unknown, 2 every row does. */
int brw_zone_test(const brw_file *f, uint32_t rg, const brw_fpred *p);
/* Rows of blocks [b0, b0 + nb) that satisfy `p`, nulls handled. `sel` as in brw_num_mask. */
void brw_chunk_mask(const brw_chunk *c, const brw_fpred *p, size_t b0, size_t nb, const uint64_t *sel, uint64_t *words);

/* ---- filter.c: conditions joined by AND, OR and NOT ---- */

typedef struct {
    int kind;                    /* BRW_OP_AND, BRW_OP_OR, or a test */
    int test;                    /* number of the test */
    int first, next;             /* its first part, and the next part of the node above; -1: none */
    int level;                   /* 0 for the root */
} brw_fnode;
/* Node 0 is an AND of everything. There is no NOT: the tests of its parts are turned around instead. */
typedef struct {
    const brw_file *file;
    brw_fpred *test;
    brw_fnode *node;
    int ntests, nnodes;
    int levels;                  /* of AND and OR */
    uint32_t *col;               /* the columns that test t reads: col[at[t] .. at[t + 1]), in all `ncols` */
    int *at, ncols;
} brw_filter;
/* What a thread needs to run it. */
typedef struct {
    size_t words;                /* of the mask of a row group */
    uint8_t *zone;               /* for each node, as brw_zone_test says it */
    int *first, *next;           /* the parts of a node that decide anything, in the order in which they run */
    double *rank;
    uint64_t *masks;             /* two for each level */
} brw_fwork;
/* `in` as brw_query has it. The tests keep its order, but comparisons of the same columns that are parts of one AND or OR become one test. */
int brw_filter_compile(brw_filter *f, const brw_file *file, const brw_pred *in, int32_t n, brw_arena *a);
int brw_filter_work(const brw_filter *f, brw_fwork *w, brw_arena *a);
/* Whether every row satisfies it, because there are no conditions. */
static inline bool brw_filter_none(const brw_filter *f) { return f->node[0].first < 0; }
/* Whether a row that has only nulls satisfies it, or -1 when that is not known. */
int brw_filter_nulls(const brw_filter *f);
/* As brw_zone_test. */
int brw_filter_zone(const brw_filter *f, brw_fwork *w, uint32_t rg);
/* The rows that satisfy test number `test`, for whole row groups, with `sel` as in brw_num_mask. Returns 0, or -1 on error. */
typedef int brw_test_rows(void *ctx, int test, const uint64_t *sel, uint64_t *words);
/* The core of such a function. `c` has the opened chunks of the columns of the test. */
int brw_test_mask(const brw_filter *f, int test, uint32_t rg, const brw_chunk *const *c, const uint64_t *sel, uint64_t *words);
/* All of it, with chunks that it opens, checks and gives back. `file` is that of the filter. */
int brw_test_file(const brw_filter *f, int test, brw_file *file, uint32_t rg, const uint64_t *sel, uint64_t *words);
/* How many rows of a row group satisfy the filter, and which, in whole blocks. `sel`: only these rows count, or all when it is NULL.
 * When all rows of the row group or none are left, `mask` may be left as it was. `zones`: whether to use the zone maps. */
int brw_filter_rows(const brw_filter *f, brw_fwork *w, uint32_t rg, bool zones, brw_test_rows *test, void *ctx, const uint64_t *sel, uint64_t *mask,
                    uint32_t *left);

/* ---- exec_test.c: comparisons of calculated values ---- */

#define BRW_TEST_COLS 64         /* columns that one of them may read */
/* NULL on error. What it needs later is in `a`. */
const brw_ctest *brw_ctest_compile(const brw_file *f, const brw_expr *e, int32_t n, brw_arena *a);
const uint32_t *brw_ctest_cols(const brw_ctest *t, int *n);
/* About how long it takes for a row, in the unit of `guess` in filter.c. */
double brw_ctest_cost(const brw_ctest *t);
/* For a row that has only nulls: 0 when a side of the comparison is null, as it mostly is, and otherwise -1, for not known. */
int brw_ctest_nulls(const brw_ctest *t);
/* Whether both read the same columns, and it is quicker to do them together. `op` joins them, and `not_a` and `not_b` tell if they are
 * inverted. Never when a step of them can fail, as each test sees only the rows that the others leave open. And never when they have other
 * comparisons inside, which would be compiled again on each level. */
bool brw_ctest_alike(const brw_ctest *a, bool not_a, const brw_ctest *b, bool not_b, int op);
/* Several comparisons as one, by BRW_OP_AND or BRW_OP_OR: then their columns are decoded once, and equal steps are done once. `invert` as
 * below, for each of them. Only while their expressions are still there. NULL when it is too much for one, or on another error. */
const brw_ctest *brw_ctest_join(const brw_file *f, int op, const brw_ctest *const *t, const bool *invert, int n, brw_arena *a);
/* As brw_test_mask. `invert`: the rows that satisfy the opposite. */
int brw_ctest_mask(const brw_ctest *t, uint32_t rg, const brw_chunk *const *c, bool invert, const uint64_t *sel, uint64_t *words);

/* ---- node_num.c / util.c: bit helpers ---- */

/* Set the bits [from, to). */
void brw_set_bits(uint64_t *words, size_t from, size_t to);
/* Whether the 16 words of a block are all zero. */
static inline bool brw_block_empty(const uint64_t *w)
{
    uint64_t any = 0;
    for (int i = 0; i < BRW_BLOCK_WORDS; i++) any |= w[i];
    return any == 0;
}

#endif
