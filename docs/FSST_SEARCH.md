# Bit-parallel Shift-And and DFA search on compressed FSST bytes

This document specifies direct substring (`CONTAINS`), prefix (`PREFIX`), and SQL `LIKE` filtering over compressed `BRW_ENC_FSST` string columns in barrow (issue #19). It lets queries skip decompression for most or all rows without changing the on-disk file format.

## Problem and scope

In barrow, `BRW_ENC_FSST` stores each string as a sequence of one-byte symbol codes (each representing 1 to 8 bytes) plus escape byte `0xFF` (`FSST_ESC`) for literal bytes. Equality (`EQ` and `IN`) already operates on compressed bytes because greedy encoding makes equal strings produce equal code sequences.

Substring, prefix, and `LIKE` predicates do not have that property yet. Today `mask_blocks()` and `test_few()` in `src/node_str.c` call `brw_fsst_decode()` to decompress every string in every active 1,024-row block before searching. On non-dictionary FSST columns—such as `URL`, `Title`, `Referer`, and `OriginalURL` in ClickBench Q20–Q23 (and in shuffled row order, where dictionaries do not apply)—decompression dominates query time even when very few rows match.

Example: ClickBench Q20 (`SELECT count(*) FROM hits WHERE URL LIKE '%google%'`) matches only 232 rows out of ~2M rows in `hits_{0,1}.parquet`, yet decodes every URL byte in every block before running `find()`.

This design introduces three zero-decompression kernels for `BRW_ENC_FSST`:

1. **Exact bit-parallel Shift-And (Shift-Or dual)** for `BRW_OP_CONTAINS` and `BRW_OP_NOT_CONTAINS`, accelerated with SIMD trigger-skip scanning.
2. **Direct symbol-walking `BRW_OP_PREFIX`** using a 256-entry first-code dispatch table.
3. **Symbol-striding DFA** for `BRW_OP_LIKE` and `BRW_OP_NOT_LIKE` with exact DuckDB SQL `LIKE` semantics (including UTF-8 code-point `_` matching).

### Zero format change

This change does not modify the file format, node layouts, symbol tables, checksums, or format version. Existing barrow files get the new kernels immediately on read.

Dictionary-encoded string columns (`BRW_ENC_DICT`) decode their FSST `kid[1]` once into `STR_RAW` when the chunk opens (`open_dictionary()` in `src/node_str.c`). Those dictionaries continue to search plain bytes and are unaffected.

Order-preserving symbol coding (such as HOPE) requires encoder and format changes to support range predicates (`<`, `<=`, `>`, `>=`, `BETWEEN`) on compressed strings. That work is deferred to a separate follow-up.

## Exact bit-parallel Shift-And over FSST symbols

We use the Shift-And formulation (the bitwise dual of Shift-Or, with `1` meaning match and `0` meaning mismatch) because bitwise `0` naturally represents "no active prefix match" and enables fast trigger-skipping.

### Byte-level recurrence

Let $P = P[0] P[1] \dots P[m - 1]$ be a byte pattern with $1 \le m \le 64$. For each byte $b \in \{0, \dots, 255\}$, define the 64-bit pattern mask $B[b]$:

- Bit $j$ of $B[b]$ is `1` iff $0 \le j < m$ and $P[j] = b$.

Maintain a 64-bit state mask $M$ where bit $j$ ($0 \le j < m$) is `1` iff prefix $P[0..j]$ is a suffix of the decoded bytes seen so far. At the start of each string, $M = 0$.

For one literal byte $b$, the Shift-And step is:

$$M' = ((M \ll 1) \mid 1) \mathbin{\&} B[b]$$

A match of $P$ completes at this byte iff bit $m - 1$ of $M'$ is `1`.

### Closed-form per-symbol composition

Each FSST symbol $c = b_1 b_2 \dots b_L$ expands to $L \in [1, 8]$ fixed bytes. Because Shift-And is an affine bitwise operator over $M$, composing $k$ byte steps yields another affine operator:

$$M_k = ((M \ll k) \mathbin{\&} A_k) \mid C_k$$

Proof by induction on $k$:

- Base case ($k = 0$): $A_0 = \text{mask}_m$ (or `~UINT64_C(0)`), $C_0 = 0$, so $M_0 = M$.
- Step ($k - 1 \to k$ on byte $b_k$):
  $$M_k = (((((M \ll (k - 1)) \mathbin{\&} A_{k - 1}) \mid C_{k - 1}) \ll 1) \mid 1) \mathbin{\&} B[b_k]$$
  $$= ((M \ll k) \mathbin{\&} (A_{k - 1} \ll 1) \mathbin{\&} B[b_k]) \mid (((C_{k - 1} \ll 1) \mid 1) \mathbin{\&} B[b_k])$$

Therefore, once per chunk (when opening the search plan against `brw_fsst *t`), compute for every code $c \in [0, 255]$:

1. Initialize `A_0 = ~UINT64_C(0)`, `C_0 = 0`, `H[c] = 0`, `whole[c] = 0`.
2. For `k = 1` to `L = t->len[c]`:
   - `A_k = (A_{k-1} << 1) & B[b_k]`
   - `C_k = ((C_{k-1} << 1) | 1) & B[b_k]`
   - If `(C_k >> (m - 1)) & 1`: set `whole[c] = 1`.
   - If `(A_k >> (m - 1)) & 1`: set `H[c] |= UINT64_C(1) << (m - 1 - k)`.
3. Store `A[c] = A_L`, `C[c] = C_L`, `L[c] = L`.

Notice why `m - 1 - k` never underflows: `A_k` shifts left $k$ times from `A_0`, so its low $k$ bits are always `0`. Bit $m - 1$ of `A_k` can be `1` only when $k \le m - 1$.

At search time, processing one non-escaped symbol code $c$ takes two operations:

```c
if (whole[c] || (M & H[c])) return true;
M = ((M << L[c]) & A[c]) | C[c];
```

Here `M << L[c]` shifts by at most 8, so it is never a shift by 64.

### Worked example

Consider the pattern `P = "google"` (`m = 6`, `m - 1 = 5`). Its byte masks (bits `0..5`) are:

- `B['g'] = 0b001001` (bits 0, 3)
- `B['o'] = 0b000110` (bits 1, 2)
- `B['l'] = 0b010000` (bit 4)
- `B['e'] = 0b100000` (bit 5)

Four FSST symbols (`1 <= L <= 8`):

| Symbol | `L` | Step trace | `A[c]` | `C[c]` | `H[c]` | `whole[c]` |
|---|---:|---|---|---|---|---:|
| `"google.c"` | 8 | `C_1=0b000001`, ..., `C_6=0b100000` hits bit 5 | `0` | `0` | `0` | `1` |
| `"goo"` | 3 | `A_1=0b001000`, `A_2=0`, `C_3=0b000100` | `0` | `0b000100` | `0` | `0` |
| `"oo"` | 2 | `A_1=0b000110`, `A_2=0b000100`, `C_2=0` | `0b000100` | `0` | `0` | `0` |
| `"gle/"` | 4 | `A_1=0b001000`, `A_2=0b010000`, `A_3=0b100000` hits bit 5 at `k=3` -> `H |= 1 << (5-3)` | `0` | `0` | `0b000100` | `0` |

Tracing the encoded string `"goo"` + `"gle/"`:

1. Start with `M = 0`.
2. Code `"goo"`: `whole` is 0, `M & H == 0`. Update `M = ((0 << 3) & 0) | 0b000100 = 0b000100` (matched `"goo"`).
3. Code `"gle/"`: `M & H = 0b000100 & 0b000100 != 0`. Immediate hit without shifting or decoding.

Tracing `"g"` + `"oo"` + `"gle/"`:

1. After `"g"`, `M = 0b000001`.
2. Code `"oo"`: `M = ((0b000001 << 2) & 0b000100) | 0 = 0b000100`.
3. Code `"gle/"`: `M & H != 0`. Hit.

### Edge cases

- **`m == 1`:** Reduce to pure 256-entry membership. Set `whole[c] = 1` iff byte `pat[0]` occurs in symbol `c`, and leave `C[c] = 0` for all codes so `trigger[c]` marks only `FSST_ESC` and `whole[c] == 1` (not `C_prefix`). No state `M` is needed. A non-escaped code hits iff `whole[c] != 0`; an escape `FSST_ESC` hits iff `p + 1 < stop && p[1] == pat[0]`.
- **`2 <= m <= 63` (`use_sentinel == 1`):** Bit 63 is unused by the pattern mask. Keep sentinel bit `SENTINEL = UINT64_C(1) << 63` set in `M` during scalar matching:
  - Set `C[c] |= SENTINEL` for all codes and `H[c] |= SENTINEL` whenever `whole[c] != 0`.
  - Initialize rows and re-enter scalar mode from trigger-skip with `M = SENTINEL`.
  - On a non-escaped symbol code, the hit test merges into one check: `if (M & H[c]) return true;`.
  - On `FSST_ESC`, because `B[p[1]]` only sets bits `0..m-1`, re-OR `SENTINEL` after the step: `M = (((M << 1) | 1) & B[p[1]]) | SENTINEL; if (M & hit_bit) return true;`.
  - Return from scalar mode back to SIMD trigger-skip when `M == SENTINEL` (not `M == 0`).
- **`m == 64`:** Bit 63 is pattern bit `m - 1`, so no sentinel bit is free (`use_sentinel == 0`). Keep `whole[c]` separate and test `if (whole[c] || (M & H[c])) return true;`. Return to trigger-skip when `M == 0`. Every shift is `L[c] <= 8` or `k <= 63`, so shift-by-64 UB never occurs.
- **`m > 64`:** Run Shift-And on the 64-byte prefix `pat[0..63]` (`is_prefix_filter = 1`). Only for candidate rows where the 64-byte prefix matches, decode that row with `brw_fsst_decode()` into `heap` and verify the full needle `pat[0..full_len - 1]` with `find()`.
- **Unused or corrupt codes (`t->len[c] == 0`):** The composition loop runs zero times, leaving `A[c] = ~UINT64_C(0)`, `C[c] = 0`, `H[c] = 0`, `whole[c] = 0`. Transitioning on code `c` is an exact identity no-op (`M = M`) and never produces a match or out-of-bounds read.
- **Escape byte (`FSST_ESC = 255`):** When `*p == FSST_ESC`:
  - If `p + 1 >= stop`: a lone trailing `0xFF` stands for nothing, matching `brw_fsst_decode()` in `src/fsst.c`. Stop the row immediately without reading `p[1]`.
  - Otherwise, run one single-byte Shift-And step on literal byte `p[1]`, test bit `m - 1`, and advance `p += 2`.
- **Clamped offsets:** Callers pass offsets clamped by `block_offsets()` in `src/node_str.c` (monotonically non-decreasing inside `[0, nd->u.str.len]`). Every scan loop bounds reads strictly by `stop = data + off[i + 1]`.

## SIMD trigger-skip acceleration

When `M` holds no active prefix match, most FSST symbols cannot start a match and do not contain the pattern. Define the 256-entry lookup table `trigger[b]`:

- `trigger[b] = 0xFF` iff `b == FSST_ESC || whole[b] != 0 || C_prefix[b] != 0` (where `C_prefix[b]` excludes the sentinel bit).
- `trigger[b] = 0x00` otherwise.

### Soundness proof

Suppose we are at a valid code boundary `p` inside row `i` with no active prefix match (`M == 0`, ignoring the sentinel bit). Let `q >= p` be the first byte position where `trigger[data[q]] != 0`.

1. No byte in `[p, q)` equals `FSST_ESC`, so every byte in `[p, q)` is a standalone one-byte symbol code.
2. No byte in `[p, q)` has `whole[b] != 0`, so no match completes inside any symbol in `[p, q)`.
3. No byte in `[p, q)` has `C_prefix[b] != 0`, so starting from `M == 0`, every step produces `((0 << L[b]) & A[b]) | 0 = 0`.

Therefore `M` stays `0` across `[p, q)` and `q` is guaranteed to be a valid code boundary.

This holds across row boundaries too:

- If `q < off[i + 1]`: enter scalar Shift-And at `q` inside row `i`.
- If `q >= off[i + 1]`: row `i` contains no trigger and definitely does not match. Every row `j` with `off[j + 1] <= q` also lies entirely inside `[p, q)` and can be skipped without scanning. For the row `k` containing `q` (`off[k] <= q < off[k + 1]`):
  - If row `k` is selected (or `sel == NULL`): enter scalar Shift-And directly at `q`.
  - If row `k` is unselected in `sel`: advance to the next selected row `k' > k` and restart trigger-skip at `data + off[k']` (do not reuse `q` or assume bytes after `off[k']` were scanned from a valid code boundary).

Example: for `P = "google"` on ClickBench `URL`, typically only 2 to 6 codes contain `'g'` at the end or contain `"google"` itself (plus `FSST_ESC`). SIMD skips over 95% of all compressed bytes without touching `A`, `C`, `H`, or row loop control.

### Vectorized scan

We store `0xFF` (not `1`) in `trigger[256]` so nibble extraction works directly with existing repo helpers.

Guard every 16-byte SIMD load with `p + 16 <= end` (where `end = data + off[rows]`), and scan the remaining `< 16`-byte tail with a scalar `trigger[*p]` loop. That guarantees zero out-of-bounds reads even when a caller provides no 16-byte slack past `data + off[rows]`.

- **aarch64 NEON (`ntrig <= 4` fast path):** Record the trigger values in `trig_codes[0..ntrig - 1]` and scan 16 bytes at a time using 1 to 4 `vceqq_u8` instructions ORed together. Because `ntrig` is small for selective substrings (especially 3–8 byte words), this avoids table lookups.
- **aarch64 NEON (general path):** Load `trigger[256]` as four `uint8x16x4_t` tables (`t0`..`t3`, covering byte ranges `0..63`, `64..127`, `128..191`, `192..255`). For each 16-byte chunk `v`:
  ```c
  uint8x16_t m = vorrq_u8(
      vorrq_u8(vqtbl4q_u8(t0, v), vqtbl4q_u8(t1, vsubq_u8(v, c64))),
      vorrq_u8(vqtbl4q_u8(t2, vsubq_u8(v, c128)), vqtbl4q_u8(t3, vsubq_u8(v, c192)))
  );
  ```
  `vqtbl4q_u8` returns `0` for any index `>= 64`, so wrapping unsigned subtraction selects each byte from exactly one table. Test nonzero lanes with `vshrn_n_u16` (the same `nibbles()` helper as `src/node_str.c`).
- **x86-64 / portable fallback:** On x86-64 with `__SSSE3__` (or portable C11), scan 16 bytes at a time using `_mm_cmpeq_epi8` for `ntrig <= 4`, or an unrolled scalar `trigger[p[k]]` OR loop for general trigger sets.

The scalar Shift-And loop runs only while `M` is active (has a nonzero prefix bit) inside the active row. It exits immediately back to SIMD trigger-skip when `M` drops back to zero, or jumps straight to `off[i + 1]` on a hit. Unselected rows in `sel` are skipped without entering scalar matching.

Two implementation optimizations avoid worst-case slowdowns on high-frequency prefixes:

- **Hoisted NEON constants (`sa_skip_ctx`):** `brw_fsst_shift_and_mask_block()` loads the `vceqq_u8` vectors or four `vqtbl4q_u8` tables once before the row loop instead of reloading them after every trigger.
- **Rare sub-window prefilter (`alt`):** When `len >= 8` and `ntrig > 4` (for example, `"http://www.googl"` where `"http://"` triggers on nearly every URL), `brw_fsst_shift_and_build()` scans interior offsets `1..min(len - 5, 60)` for a strictly rarer contiguous sub-window and stores its Shift-And tables in `sa->alt` (`use_alt = 1`). Candidate rows matched by `alt` are always verified against the full pattern `full_pat[0..full_len - 1]`.

## Zero-decompression `BRW_OP_PREFIX` on FSST

For `BRW_OP_PREFIX` with non-empty pattern `pat[0..len - 1]`, build a 256-entry `first_code[256]` lookup table against `brw_fsst *t`:

| Value | Meaning | Condition |
|---:|---|---|
| `0` | Reject | `t->len[c] > 0` and first `min(t->len[c], len)` bytes of `t->sym[c]` differ from `pat` |
| `1` | Partial match / no-op | `t->len[c] == 0` (unused or corrupt code; advances `p += 1` with `pos = 0`), or `t->len[c] < len` and all `t->len[c]` bytes of `t->sym[c]` match `pat[0..t->len[c]-1]` |
| `2` | Immediate full match | `t->len[c] >= len` and the first `len` bytes of `t->sym[c]` match `pat` |
| `3` | Escape | `c == FSST_ESC` |

For each selected row `i` with bytes `[p, stop)`:

1. If `p == stop`, reject (empty string cannot match non-empty prefix).
2. Read `first_code[*p]`:
   - `0`: reject immediately.
   - `2`: accept immediately.
   - `1`: walk subsequent codes comparing `t->sym[c]` (length `t->len[c]`) against the remaining pattern bytes `pat[pos..len - 1]`. Unused or corrupt codes with `t->len[c] == 0` are identity no-ops (advance `p += 1`, leave `pos` unchanged). Return `true` as soon as `pos == len`, or `false` on mismatch or end of row.
   - `3`: handle `FSST_ESC` (if `p + 1 >= stop`, reject; otherwise compare `p[1]` against `pat[0]` and continue walking if `len > 1`).

Example: for `PREFIX "https://"`, if symbol `42` is `"https://"` (or `"https://w"`), `first_code[42] == 2`, so every matching row resolves with one array load and zero decompression.

In `brw_fsst_prefix_mask_block()`, the block scan writes one byte per row into `uint8_t hit[BRW_BLOCK]` and packs the result with `bm_pack()`, avoiding loop-carried read-modify-write on `words`. Follow-up symbol comparisons in `prefix_walk_after_first()` use masked `uint64_t` word comparisons (`load64` / `load_upto8`) instead of `memcmp`.

## Symbol-striding DFA over FSST (`BRW_OP_LIKE` / `BRW_OP_NOT_LIKE`)

### Exact SQL `LIKE` semantics

We add `BRW_OP_LIKE = 16` and `BRW_OP_NOT_LIKE = 17` to `include/barrow.h`, preserving existing values `0..15` (including `BRW_OP_AND = 13`, `BRW_OP_OR = 14`, `BRW_OP_NOT = 15`).

Semantics match DuckDB SQL `LIKE` with no implicit escape character:

- `%` matches zero or more bytes (or code points).
- `_` matches exactly one valid UTF-8 code point (RFC 3629) when the column is UTF-8 (`col->is_utf8`, Arrow format `"u"`), or exactly one byte (`0x00..0xFF`) when the column is binary (`"z"`).
  - Exact RFC 3629 byte sequences for one code point:
    - 1 byte: `0x00..0x7F`
    - 2 bytes: `0xC2..0xDF`, `0x80..0xBF`
    - 3 bytes: `0xE0` + `0xA0..0xBF` + `0x80..0xBF`; or `(0xE1..0xEC | 0xEE..0xEF)` + `0x80..0xBF` + `0x80..0xBF`; or `0xED` + `0x80..0x9F` + `0x80..0xBF`
    - 4 bytes: `0xF0` + `0x90..0xBF` + `0x80..0xBF` + `0x80..0xBF`; or `0xF1..0xF3` + three `0x80..0xBF`; or `0xF4` + `0x80..0x8F` + two `0x80..0xBF`
  - Overlong encodings, UTF-16 surrogates (`U+D800..U+DFFF`), code points above `U+10FFFF`, and stray continuation bytes fail to match `_` when `is_utf8` is true. Both the DFA and `brw_like_match()` enforce this exact rule so they agree on all byte inputs. (DuckDB rejects `BLOB LIKE` and requires valid UTF-8 for `VARCHAR`.)
- All other bytes match literally.
- Patterns are full-string anchored (unlike `CONTAINS`).

### Specializations

Before constructing a DFA, `brw_like_compile()` collapses consecutive `%` wildcards and detects simpler operators:

| Pattern shape | Plan kind | Kernel used |
|---|---|---|
| Only `%` (one or more, no `_`, no literals) | `BRW_LIKE_ALL` | `mask_all` |
| Empty `""`, or literals only (no `%`, no `_`) | `BRW_LIKE_EQ` | Existing compressed `EQ` |
| Non-empty literal followed by `%` | `BRW_LIKE_PREFIX` | `brw_fsst_prefix` |
| `%`, non-empty literal, `%` | `BRW_LIKE_CONTAINS` | `brw_fsst_shift_and` |
| All other patterns fitting in `<= 64` byte-DFA states | `BRW_LIKE_DFA` | Symbol-striding DFA |
| Patterns exceeding `64` byte-DFA states | `BRW_LIKE_FALLBACK` | Exact matcher on decoded strings |

Example: `URL LIKE '%google%'` simplifies to `BRW_LIKE_CONTAINS` and runs the SIMD trigger-skip Shift-And kernel. `URL LIKE 'http%://%.org'` stays `BRW_LIKE_DFA`.

### Byte-level DFA compilation

- **`%`-only patterns (no `_`):** Split on `%` into literal segments $s_0, s_1, \dots, s_k$. If the pattern does not start with `%`, match $s_0$ anchored at position 0 (mismatch goes to `dead_state`). For each remaining non-empty segment $s_i$, build a linear KMP automaton of $|s_i|$ states. Reaching the end of a non-final segment transitions directly to state 0 of the next segment (or `accept_state` if a trailing `%` follows). For a final segment without trailing `%`, KMP failure links handle overlapping suffixes. Total states are at most $2 + \sum |s_i|$. If `nstates > BRW_LIKE_Q_MAX`, fall back to `BRW_LIKE_FALLBACK`.
  - Example: `%aba` has 4 states (`0`..`3`, where `3` is accepting). From state `3`, seeing `'b'` follows the longest proper prefix-suffix (`lps[2] = 1`, `"a"`) to state `2` (`"ab"`), and `'a'` goes to state `1`. Thus `"ababa"` transitions `0 -> 1 -> 2 -> 3 -> 2 -> 3` (accept), while `"abab"` ends at state `2` (reject).
- **Patterns with `_`:** Compile to a byte-level NFA using exact UTF-8 1-to-4-byte code-point transitions when `is_utf8` is true (single byte `0x00..0xFF` when false), then run subset construction. Abort and return `BRW_LIKE_FALLBACK` as soon as the number of reachable DFA states exceeds `BRW_LIKE_Q_MAX = 64`.

Track two optional absorbing states:

- `dead_state`: no suffix can ever accept (e.g., anchored prefix mismatch). All transitions from `dead_state` loop to `dead_state`.
- `accept_state`: a trailing `%` has been reached, so every suffix accepts. All transitions from `accept_state` loop to `accept_state`.

Use `BRW_LIKE_NO_STATE` (`UINT8_MAX`) when an absorbing state does not exist. Record all accepting states (including `accept_state`) in the 64-bit mask `accept_mask`. Note that accepting states without a trailing `%` are **not** absorbing—a row matches iff `(accept_mask >> state) & 1` is `1` at the end of the row.

### Per-chunk symbol-striding table

For `BRW_LIKE_DFA`, compile `plan->byte_T` (`nstates * 256` bytes) into a per-chunk table `T[Q][256]` (at most `64 * 256 = 16 KB`, L1-resident):

- For each state `s < nstates` and each code `c < 255`:
  - If `t->len[c] == 0` (unused or corrupt code): `T[s][c] = s` (self-loop).
  - Otherwise, trace `s = byte_T[s][b_k]` for each byte `b_k` of symbol `c` (`k = 1..t->len[c]`) and store the resulting state in `T[s][c]`.
- Store `T[s][FSST_ESC] = s` (never indexed directly; the hot loop checks for `FSST_ESC`).

For each selected row `[p, stop)`:

1. Start `s = dfa->start`.
2. While `p < stop`:
   - If `s == dfa->accept_state`: return `true`.
   - If `s == dfa->dead_state`: return `false`.
   - Read code `c = *p++`.
   - If `c == FSST_ESC`:
     - If `p == stop`: break (lone trailing `0xFF` stands for nothing).
     - `s = dfa->byte_T[(size_t)s * 256 + *p++]`.
   - Else:
     - `s = dfa->T[s][c]`.
3. Return `(dfa->accept_mask >> s) & 1`.

Because `accept_state` and `dead_state` are absorbing in `byte_T`, reaching either mid-symbol lands in that state at the end of the symbol and exits on the next iteration.

## C interface contract (`src/fsst_search.h`)

The kernel implementation (`src/fsst_search.c`) exposes the following self-contained C11 interface for `src/node_str.c` and unit tests:

```c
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
```

Notes on contract usage:

- Precondition: `len >= 1` for both `brw_fsst_shift_and_build()` and `brw_fsst_prefix_build()` (empty patterns simplify to `OP_ALL` or `EQ ""` before reaching FSST search).
- `heap` may be `NULL` in `brw_fsst_shift_and_*` when `!sa->is_prefix_filter`; when `sa->is_prefix_filter` is `1`, `heap` provides candidate decode buffers for exact verification.
- `words` receives `brw_words(rows)` 64-bit words with trailing bits above `rows` cleared.
- When `sel` is non-NULL, bits outside `sel` may be left cleared or unspecified (the caller masks with `sel` and `valid`).
- All functions are stateless and re-entrant after `build`; threads may share a built `brw_fsst_shift_and`, `brw_fsst_prefix`, `brw_like_plan`, or `brw_fsst_dfa` read-only.
- Per-chunk tables (`brw_fsst_shift_and`, `brw_fsst_prefix`, `brw_fsst_dfa`) are built once per `mask_text()` call, not once per block.
- `brw_like_compile()` is called inside `src/node_str.c` (`mask_text()` / `test_views()` / `mask_dict()`) rather than storing a `brw_like_plan` inside `brw_cpred`. This keeps `brw_cpred` small and ensures direct `brw_str_mask()` / `brw_str_test()` callers work without extra setup.

## Query switch and ablation

To measure FSST search directly without global mutable state:

- Add `#define BRW_Q_NO_FSST_SEARCH 16` in `include/barrow.h` (and `Q_NO_FSST_SEARCH = 16` in `python/barrow/_lib.py`).
- Add `uint8_t is_utf8;` and `uint8_t no_fsst_search;` to `brw_cpred` in `src/internal.h`.
  - `brw_pred_compile()` in `src/file.c` sets `p->is_utf8 = c->is_utf8` and `p->no_fsst_search = 0`.
  - `brw_x_test_rows()` in `src/exec_scan.c` copies `*p` to a local `brw_fpred` and sets `local.p.no_fsst_search = 1` when `w->x->q->flags & BRW_Q_NO_FSST_SEARCH` is set.
  - When `no_fsst_search == 1`, `BRW_ENC_FSST` bypasses all direct FSST search kernels (`CONTAINS`, `NOT_CONTAINS`, `PREFIX`, `LIKE`, and `NOT_LIKE`, including `PREFIX`/`CONTAINS` specializations of `LIKE`) and decodes with `brw_fsst_decode()` before running plain-byte matching (`find()`, `starts_with()`, `brw_like_plan_match()`).
  - `brw_scan`, `brw_top`, and `brw_join` leave `no_fsst_search = 0`, so direct FSST search stays enabled there.
- Add `fsst_search: bool = True` to `File.query()` in `python/barrow/file.py`.
- Add `"fsst_search"` to `SWITCHES` in `bench/ablation.py`.

## Verification and benchmark plan

### C unit and fuzz tests (`tests/c/test_str.c`)

Run under both `-O3` (`make test-c`) and ASan/UBSan (`make asan`):

- Differential fuzz against `brw_fsst_decode()` + plain `find()` / `starts_with()` / `brw_like_match()` across random FSST tables, random escapes (including lone trailing `0xFF`), unused codes (`t->len[c] == 0`), empty strings, sparse `sel` masks, and short last blocks.
- Pattern length coverage: `m = 1, 2, 3, 6, 16, 63, 64, 65, 100`.
- Both NEON trigger-skip paths (`ntrig <= 4` and `ntrig > 4`) and the portable fallback.
- `LIKE` coverage: `%`-only, `_`-only, mixed `%` and `_`, UTF-8 multi-byte code points (1, 2, 3, and 4 bytes), invalid UTF-8 sequences, binary columns (`is_utf8 = false`), KMP overlapping final segments (`%aba`), anchored prefixes/suffixes, absorbing `accept_state` and `dead_state`, and patterns exceeding `BRW_LIKE_Q_MAX = 64` falling back cleanly.
- End-to-end `BRW_OP_LIKE`, `BRW_OP_NOT_LIKE`, `BRW_Q_NO_FSST_SEARCH`, and multi-threaded `mask_text` parity.

### Python oracle tests

- Compare `CONTAINS`, `NOT_CONTAINS`, `PREFIX`, `LIKE`, and `NOT_LIKE` against DuckDB across UTF-8 and binary columns, stored and shuffled orders, 1 and 8 threads, and `fsst_search=True` vs `fsst_search=False`.
- Verify `bw.sql` pushes `LIKE` patterns to barrow when applicable.

### Benchmarks

1. **ClickBench Q20–Q23** (both stored order and shuffled row order) on 1 and 8 threads, comparing `fsst_search=True`, `fsst_search=False`, and DuckDB.
2. **`bench/text.py` and `bench/queries.py`** (`cb20`, `cb21`, `adv7`, `adv9`) to verify no regressions on dictionary or zstd text columns.
3. **`bench/ablation.py switches`** with the new `"fsst_search"` switch.
4. **Microbenchmark** over non-dictionary FSST columns across `m = 1, 2, 3, 6, 16, 64, 100` for `CONTAINS`, `PREFIX`, and multi-wildcard `LIKE` (both `%`-only and with `_`), reporting ms and GB/s of uncompressed input scanned.

## Measured results

Measured on `hits.text-fast.brw` (`URL` = 175.04 MB uncompressed, best of 7 rounds, Apple Silicon / aarch64 NEON).

### ClickBench queries (`fsst_search=True` vs `False`)

| Query | Order | Threads | On (ms) | Off (ms) | Speedup |
|---|---|---:|---:|---:|---:|
| Q20 | stored | 1 | 10.46 | 16.63 | 1.59x |
| Q20 | stored | 8 | 2.57 | 3.88 | 1.51x |
| Q20 | shuffled | 1 | 39.62 | 71.50 | 1.80x |
| Q20 | shuffled | 8 | 6.35 | 12.36 | 1.95x |
| Q21 | stored | 1 | 4.75 | 5.26 | 1.11x |
| Q21 | stored | 8 | 1.37 | 1.44 | 1.05x |
| Q21 | shuffled | 1 | 10.91 | 19.63 | 1.80x |
| Q21 | shuffled | 8 | 2.47 | 4.21 | 1.70x |
| Q22 | stored | 1 | 3.76 | 3.70 | 0.98x |
| Q22 | stored | 8 | 1.74 | 1.64 | 0.94x |
| Q22 | shuffled | 1 | 5.10 | 4.96 | 0.97x |
| Q22 | shuffled | 8 | 1.74 | 1.54 | 0.88x |
| `adv7` | stored | 1 | 11.62 | 17.47 | 1.50x |
| `adv7` | stored | 8 | 2.59 | 4.14 | 1.60x |
| `adv7` | shuffled | 1 | 3.79 | 3.82 | 1.01x |
| `adv7` | shuffled | 8 | 1.45 | 1.49 | 1.02x |

In Q22 and shuffled `adv7`, `Title` and `OriginalURL` are dictionary-encoded, so FSST search does not run there; the small differences around 1.5 ms are measurement noise.

With `fsst_search=True`:

- Q23 (`bw.sql`): stored 3.33 ms (1T) / 3.42 ms (8T); shuffled 15.18 ms (1T) / 7.82 ms (8T).
- `adv9` (`scan`): stored 41.10 ms (1T) / 9.82 ms (8T); shuffled 70.91 ms (1T) / 15.30 ms (8T).

### `URL` FSST microbenchmark (shuffled, pure FSST, 1 thread)

| Kind | Pattern | Hits | On (ms) | Off (ms) | On (GB/s) | Off (GB/s) | Speedup |
|---|---|---:|---:|---:|---:|---:|---:|
| `CONTAINS` | `g` | 1,222,341 | 40.15 | 100.60 | 4.36 | 1.74 | 2.51x |
| `CONTAINS` | `go` | 348,604 | 46.15 | 81.37 | 3.79 | 2.15 | 1.76x |
| `CONTAINS` | `goo` | 10,017 | 39.42 | 69.41 | 4.44 | 2.52 | 1.76x |
| `CONTAINS` | `google` | 232 | 39.95 | 72.11 | 4.38 | 2.43 | 1.80x |
| `CONTAINS` | `http://www.googl` | 0 | 38.99 | 70.72 | 4.49 | 2.48 | 1.81x |
| `CONTAINS` | `len=64` | 0 | 36.11 | 67.01 | 4.85 | 2.61 | 1.86x |
| `CONTAINS` | `len=100` | 0 | 36.85 | 73.09 | 4.75 | 2.39 | 1.98x |
| `PREFIX` | `http://` | 1,397,617 | 9.28 | 11.90 | 18.86 | 14.70 | 1.28x |
| `PREFIX` | `https://` | 481,935 | 9.81 | 12.00 | 17.85 | 14.59 | 1.22x |
| `PREFIX` | `http://www.` | 0 | 13.64 | 15.23 | 12.83 | 11.49 | 1.12x |
| `LIKE` | `%google%` | 232 | 39.46 | 71.96 | 4.44 | 2.43 | 1.82x |
| `LIKE` | `%http%google%` | 232 | 198.15 | 434.80 | 0.88 | 0.40 | 2.19x |
| `LIKE` | `http://%google%` | 191 | 149.61 | 341.40 | 1.17 | 0.51 | 2.28x |
| `LIKE` | `%.html` | 18,363 | 198.76 | 433.78 | 0.88 | 0.40 | 2.18x |

Before hoisting the NEON lookup tables and adding the rare sub-window prefilter (`alt`), common-prefix `CONTAINS` (`m = 16, 64, 100`) ran at 111–112 ms (0.58x–0.63x); after tuning, all three run at 36–39 ms (1.81x–1.98x). Before switching `PREFIX` to word comparisons and `bm_pack()`, `PREFIX` ran at 13.2–20.5 ms (0.72x–0.87x); after tuning, it runs at 9.3–13.6 ms (1.12x–1.28x).

### Ablation and comparison against DuckDB

- `bench/ablation.py switches` (1 thread): `cb20` 1.6x (10.43 ms), `cb21` 1.3x (4.66 ms), `adv7` 1.5x (11.80 ms).
- `bench/text.py queries` (new handle, `DuckDB / fast`):
  - 1 thread: `cb20` 2.71x (39.06 vs 106.00 ms), `cb21` 2.56x (33.83 vs 86.58 ms), `adv7` 2.28x (24.10 vs 55.07 ms).
  - 8 threads: `cb20` 2.96x (7.89 vs 23.37 ms), `cb21` 2.57x (7.10 vs 18.24 ms), `adv7` 3.16x (5.92 vs 18.71 ms).

### Test verification

- `make -j4 test-c`: all 7 C test suites passed.
- `make -j4 asan`: all 7 C test suites passed under ASan/UBSan.
- `build/tests/test_str 2000 2`: passed (`151458 of 442000 corrupt nodes opened`).
- `make test-py`: 842 passed, 1 skipped (including 37/37 in `tests/py/test_fsst_search.py` and 86/86 in `tests/py/test_clickbench.py`).
