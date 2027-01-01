#ifndef BRW_FSST_SEARCH_H
#define BRW_FSST_SEARCH_H

#include "fsst.h"

#define BRW_FSST_SHIFT_MAX 64
#define BRW_LIKE_Q_MAX 64
#define BRW_LIKE_NO_STATE UINT8_MAX

/* ---- Shift-And (Shift-Or dual) for CONTAINS / NOT_CONTAINS on FSST ---- */

typedef struct {
    _Alignas(64) uint8_t trigger[256];
    uint64_t A[256];
    uint64_t C[256];
    uint64_t H[256];
    uint64_t B[256];
    uint8_t L[256];
    uint8_t whole[256];
    uint8_t trig_codes[4];
    uint16_t ntrig;
    uint8_t m;
    uint8_t use_sentinel;
    uint64_t hit_bit;
} brw_fsst_sa_core;

typedef struct {
    _Alignas(64) uint8_t trigger[256]; /* 0xFF iff c == FSST_ESC || whole[c] || C_prefix[c] != 0 */
    uint64_t A[256];                   /* per-symbol propagation mask */
    uint64_t C[256];                   /* per-symbol injection mask (with sentinel bit if use_sentinel) */
    uint64_t H[256];                   /* per-symbol hit mask (with sentinel bit for whole if use_sentinel) */
    uint64_t B[256];                   /* single-byte masks for FSST_ESC literal bytes */
    uint8_t L[256];                    /* symbol lengths (0 for unused/corrupt codes) */
    uint8_t whole[256];                /* 1 iff pattern completes inside symbol c */
    uint8_t trig_codes[4];             /* trigger byte values when ntrig <= 4 */
    uint16_t ntrig;                    /* count of nonzero entries in trigger (1..256) */
    uint8_t m;                         /* active pattern length (1..64; 64 if full_len > 64) */
    uint8_t use_sentinel;              /* 1 iff 2 <= m <= 63 */
    uint8_t is_prefix_filter;          /* 1 iff full_len > 64 (candidates require exact verify) */
    uint8_t pat_byte0;                 /* pat[0] for m == 1 fast path */
    uint64_t hit_bit;                  /* UINT64_C(1) << (m - 1) */
    const uint8_t *full_pat;           /* borrowed pointer to full pattern when is_prefix_filter */
    size_t full_len;                   /* full pattern length in bytes */
    uint8_t use_alt;                   /* 1 iff a rarer sub-window prefilter in `alt` is active */
    brw_fsst_sa_core alt;              /* rarer contiguous sub-window (always requires full verify) */
} brw_fsst_shift_and;

void brw_fsst_shift_and_build(const brw_fsst *t, const uint8_t *pat, size_t len, brw_fsst_shift_and *out);
bool brw_fsst_shift_and_match_one(const brw_fsst_shift_and *sa, const brw_fsst *t,
                                  const uint8_t *p, const uint8_t *stop, brw_heap *heap);
void brw_fsst_shift_and_mask_block(const brw_fsst_shift_and *sa, const brw_fsst *t,
                                   const uint8_t *data, const uint64_t *off, size_t rows,
                                   const uint64_t *sel, brw_heap *heap, uint64_t *words);
void brw_fsst_shift_and_mask_sparse(const brw_fsst_shift_and *sa, const brw_fsst *t,
                                    const uint8_t *data, const uint64_t *off, size_t rows,
                                    const uint64_t *sel, brw_heap *heap, uint64_t *words);

/* ---- Zero-decompression PREFIX on FSST ---- */

typedef struct {
    uint8_t first_code[256]; /* 0 reject, 1 partial, 2 immediate match, 3 FSST_ESC */
    const uint8_t *pat;
    size_t len;              /* >= 1 */
} brw_fsst_prefix;

void brw_fsst_prefix_build(const brw_fsst *t, const uint8_t *pat, size_t len, brw_fsst_prefix *out);
bool brw_fsst_prefix_match_one(const brw_fsst_prefix *px, const brw_fsst *t,
                               const uint8_t *p, const uint8_t *stop);
void brw_fsst_prefix_mask_block(const brw_fsst_prefix *px, const brw_fsst *t,
                                const uint8_t *data, const uint64_t *off, size_t rows,
                                const uint64_t *sel, uint64_t *words);

/* ---- LIKE compilation, symbol-striding DFA, and plain-byte matcher ---- */

enum {
    BRW_LIKE_ALL = 0,
    BRW_LIKE_EQ = 1,
    BRW_LIKE_PREFIX = 2,
    BRW_LIKE_CONTAINS = 3,
    BRW_LIKE_DFA = 4,
    BRW_LIKE_FALLBACK = 5
};

typedef struct {
    uint8_t kind;            /* BRW_LIKE_* */
    uint8_t is_utf8;
    uint8_t nstates;         /* 1..BRW_LIKE_Q_MAX when kind == BRW_LIKE_DFA */
    uint8_t start;
    uint8_t accept_state;    /* absorbing accept_all state, or BRW_LIKE_NO_STATE */
    uint8_t dead_state;      /* absorbing dead state, or BRW_LIKE_NO_STATE */
    uint64_t accept_mask;    /* bit s == 1 iff state s accepts at end of string */
    const uint8_t *lit;      /* literal operand for EQ, PREFIX, CONTAINS (in arena) */
    size_t lit_len;
    const uint8_t *pat;      /* original pattern bytes (borrowed or in arena) */
    size_t pat_len;
    uint8_t *byte_T;         /* nstates * 256 byte transition table in arena when DFA */
} brw_like_plan;

typedef struct {
    uint8_t T[BRW_LIKE_Q_MAX][256]; /* per-chunk symbol transitions (<= 16 KB) */
    const uint8_t *byte_T;          /* borrowed from brw_like_plan for FSST_ESC */
    uint8_t nstates;
    uint8_t start;
    uint8_t accept_state;
    uint8_t dead_state;
    uint64_t accept_mask;
} brw_fsst_dfa;

/* Compile a SQL LIKE pattern into `out` using `a` for allocations. Returns 0 on success, -1 on OOM. */
int brw_like_compile(const uint8_t *pat, size_t len, bool is_utf8, brw_like_plan *out, brw_arena *a);
/* Exact SQL LIKE match on plain bytes without building a DFA. */
bool brw_like_match(const uint8_t *pat, size_t pat_len, bool is_utf8, const uint8_t *s, size_t s_len);
/* Match plain bytes using a compiled brw_like_plan (handles all BRW_LIKE_* kinds). */
bool brw_like_plan_match(const brw_like_plan *plan, const uint8_t *s, size_t s_len);

void brw_fsst_dfa_build(const brw_like_plan *plan, const brw_fsst *t, brw_fsst_dfa *out);
bool brw_fsst_dfa_match_one(const brw_fsst_dfa *dfa, const uint8_t *p, const uint8_t *stop);
void brw_fsst_dfa_mask_block(const brw_fsst_dfa *dfa, const uint8_t *data, const uint64_t *off,
                             size_t rows, const uint64_t *sel, uint64_t *words);
void brw_fsst_dfa_mask_sparse(const brw_fsst_dfa *dfa, const uint8_t *data, const uint64_t *off,
                              size_t rows, const uint64_t *sel, uint64_t *words);

#endif
