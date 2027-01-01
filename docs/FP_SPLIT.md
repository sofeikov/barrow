# Precision-split floats (`FP_SPLIT`)

This document specifies the `BRW_ENC_FP_SPLIT` encoding for `float64` columns in barrow (issue #21). It splits each 64-bit float into three vertical streams so that range filters and `TOP-K` queries read only the top 16 bits for most rows.

## Problem and motivation

In barrow, `BRW_CLS_F64` columns have four encodings for non-constant data: `DECIMAL`, `DICT`, `RLE`, and `SPARSE`, plus uncompressed `RAW`. `DECIMAL` compresses numbers that are exact multiples of a power of ten, such as prices. Non-decimal `float64` columns—scientific telemetry, sensor readings with noise, unit-sphere embeddings, and computed ratios—fall back to `RAW` (8 bytes per row).

The low 48 mantissa bits of these floats carry near-random entropy and do not compress well. Yet a comparison such as `x > 98.6` rarely depends on those bits. With `RAW`, the reader still loads all 8 bytes of every row from memory.

`FP_SPLIT` separates the top 16 bits of an order-preserving 64-bit key (Stream 0) from the middle 16 bits (Stream 1) and the low 32 bits (Stream 2). Stream 0 stores the sign, the 11-bit exponent, and the top 4 mantissa bits (`bfloat16` precision). Stream 0 compresses well when exponents repeat, and filters compare 2 bytes per row (or fewer when packed) instead of 8.

Example: in a 10M-row sensor column (80 MB as `RAW`), `WHERE temp > 98.6` reads Stream 0 (~20 MB raw, often 6–12 MB compressed). Streams 1 and 2 (60 MB) are read only for rows whose top 16 bits match the top 16 bits of `98.6`.

## Exact order-key bijection

### Forward and inverse maps

Let `b` be the IEEE-754 binary64 bit pattern of a `double`, viewed as a `uint64_t`. Define the order-key map $K : \{0,\dots,2^{64}-1\} \to \{0,\dots,2^{64}-1\}$:

```c
static inline uint64_t brw_fp_key(uint64_t b)
{
    return (b >> 63) ? ~b : (b ^ (UINT64_C(1) << 63));
}

static inline uint64_t brw_fp_unkey(uint64_t u)
{
    return (u >> 63) ? (u ^ (UINT64_C(1) << 63)) : ~u;
}
```

Both functions have a branchless, standard C11 form with no implementation-defined shifts:

```c
static inline uint64_t brw_fp_key(uint64_t b)
{
    return b ^ (-(b >> 63) | (UINT64_C(1) << 63));
}

static inline uint64_t brw_fp_unkey(uint64_t u)
{
    return u ^ (~(-(u >> 63)) | (UINT64_C(1) << 63));
}
```

$K$ is a bijection on all $2^{64}$ bit patterns, and `brw_fp_unkey(brw_fp_key(b)) == b` holds for every input `b`. Every bit of the original `double` is preserved, including values that differ only in bit 0, subnormals, signed zero, infinities, and all quiet or signaling `NaN` payloads.

This differs from `brw_x_order()` in `src/exec.h`. `brw_x_order()` collapses every `NaN` to `0x7ff8000000000000` and is not invertible. `FP_SPLIT` must use `brw_fp_key()` and `brw_fp_unkey()` so that decoding is bit-exact.

Example: `1.0` has bits `0x3ff0000000000000` and key `0xbff0000000000000` (top 16 bits `0xbff0`). `-1.0` has bits `0xbff0000000000000` and key `0x400fffffffffffff` (top 16 bits `0x400f`). Because `0x400f < 0xbff0`, unsigned comparison on Stream 0 gives `-1.0 < 1.0`.

### Order of special IEEE-754 values

Unsigned 64-bit order on `u = brw_fp_key(b)` places values as follows:

| Value class | IEEE-754 bits `b` | Order key `u` | Top 16 bits `s0 = u >> 48` |
|---|---|---|---|
| Negative `NaN` (quiet/signaling) | `0xfff0000000000001` .. `0xffffffffffffffff` | `0x0000000000000000` .. `0x000ffffffffffffe` | `0x0000` .. `0x000f` |
| `-Inf` (`K_NEG_INF`) | `0xfff0000000000000` | `0x000fffffffffffff` | `0x000f` |
| Negative finite (`-DBL_MAX` .. `-5e-324`) | `0xffefffffffffffff` .. `0x8000000000000001` | `0x0010000000000000` .. `0x7ffffffffffffffe` | `0x0010` .. `0x7fff` |
| `-0.0` (`K_NEG_ZERO`) | `0x8000000000000000` | `0x7fffffffffffffff` | `0x7fff` |
| `+0.0` (`K_POS_ZERO`) | `0x0000000000000000` | `0x8000000000000000` | `0x8000` |
| Positive finite (`5e-324` .. `DBL_MAX`) | `0x0000000000000001` .. `0x7fefffffffffffff` | `0x8000000000000001` .. `0xffefffffffffffff` | `0x8000` .. `0xffef` |
| `+Inf` (`K_POS_INF`) | `0x7ff0000000000000` | `0xfff0000000000000` | `0xfff0` |
| Positive `NaN` (signaling/quiet) | `0x7ff0000000000001` .. `0x7fffffffffffffff` | `0xfff0000000000001` .. `0xffffffffffffffff` | `0xfff0` .. `0xffff` |

Every non-`NaN` float (finite or infinite) lies in the closed interval `[K_NEG_INF, K_POS_INF]`. Every negative `NaN` has `u < K_NEG_INF`, and every positive `NaN` has `u > K_POS_INF`.

Notice two shared top-16-bit buckets:
- Bucket `0x000f` contains both `-Inf` and negative `NaN`s with payload bits in the low 48 bits.
- Bucket `0xfff0` contains both `+Inf` and positive signaling `NaN`s with payload bits in the low 48 bits.
- Buckets `0x7fff` and `0x8000` split `-0.0` (`0x7fffffffffffffff`) from `+0.0` (`0x8000000000000000`).

Example: `-0.0` and `+0.0` map to adjacent 64-bit keys `0x7fffffffffffffff` and `0x8000000000000000`, so they are lossless on decode while belonging to different Stream-0 buckets (`0x7fff` and `0x8000`).

### Preserving Decisions #16 and #17

Decision #16 requires IEEE-754 filter semantics: `NaN` fails `<`, `<=`, `>`, `>=`, `==`, `BETWEEN`, and `IN`, and passes `!=` and `NOT (x op c)` for every comparison other than `NE`. Both zeros compare equal (`-0.0 == +0.0` is true, and `-0.0 < +0.0` is false).

For any non-`NaN` constant `c`, define its order-key span `[c_lo, c_hi]`:
- If `c == 0.0` (either `+0.0` or `-0.0`): `c_lo = K_NEG_ZERO`, `c_hi = K_POS_ZERO`.
- Otherwise: `c_lo = c_hi = brw_fp_key(brw_f64_bits(c))`.

Every scalar comparison reduces to one closed unsigned interval `[lo, hi]` on `u` (with optional mask inversion for `NE` and `invert`):

| Predicate | Unsigned interval on `u` | Invert result? |
|---|---|---|
| `x > c` | `[c_hi + 1, K_POS_INF]` | no |
| `x >= c` | `[c_lo, K_POS_INF]` | no |
| `x < c` | `[K_NEG_INF, c_lo - 1]` | no |
| `x <= c` | `[K_NEG_INF, c_hi]` | no |
| `x == c` | `[c_lo, c_hi]` | no |
| `x != c` | `[c_lo, c_hi]` | yes |
| `x BETWEEN c1 AND c2` (`c1 <= c2`) | `[c1_lo, c2_hi]` | no |

Empty intervals (`lo > hi`, such as `x > +Inf` or `x < -Inf`) match no rows before inversion. For `BRW_P_CMP`, the final inversion flag is `inv = (op == BRW_OP_NE) ^ (p->invert != 0)`. For `BRW_P_CMP2` (`compile_f64` only emits `op1 == BRW_OP_GE && op2 == BRW_OP_LE`), `inv = (p->invert != 0)`. When `inv` is set, the kernel flips every bit of the block mask, so every `NaN` passes `!=` and `NOT (x > c)` and fails `NOT (x != c)`. `file.c` masks out null rows afterwards, so nulls pass neither a test nor its negation.

For `IN` with a set of non-`NaN` constants, each constant expands to its `[c_lo, c_hi]` interval (two keys if `0.0` is in the set; `file.c` already strips `NaN` constants).

Decision #17 requires total order for `MIN`, `MAX`, `GROUP BY`, `COUNT(DISTINCT)`, and `ORDER BY` / `TOP-K`: all `NaN`s compare equal and largest, and `-0.0` equals `+0.0`. Barrow already applies `brw_x_order()` (mapping `-0.0` to `0.0` and all `NaN`s to `0x7ff8000000000000`) after decoding or gathering values in `exec_agg.c`, `exec_group.c`, and `top.c`. `FP_SPLIT` preserves bit-exact values on decode and gather, so Decision #17 holds without changing those callers.

Example: `x >= -0.0` uses `[K_NEG_ZERO, K_POS_INF]`. For a row containing `+0.0` (`u = 0x8000000000000000`), `u` is inside the interval and passes. For a row containing `-0.0` (`u = 0x7fffffffffffffff`), `u` equals `lo` and passes. For a row containing negative quiet `NaN` (`u = 0x0007ffffffffffff`) or positive quiet `NaN` (`u = 0xfff8000000000000`), `u` is outside `[K_NEG_INF, K_POS_INF]` and fails. For `NOT (x >= -0.0)`, flipping the mask makes both `NaN`s pass and both zeros fail.

## Wire format

### Encoding ID and format version

Existing encoding IDs `BRW_ENC_FRONT = 10` and `BRW_ENC_ZSTD = 11` remain unchanged. Add:

- `BRW_ENC_FP_SPLIT = 12` (class `BRW_CLS_F64` only)
- `BRW_ENC_COUNT = 13`
- Python mapping in `python/barrow/_lib.py`: `"fp_split": 12`

Bump `VERSION` in `src/format.h` from `3` to `4`. The version rule in `docs/FORMAT.md` gains one row:

| Version | The file has |
|---|---|
| 4 | an `FP_SPLIT` node |
| 3 | a column of decimals or of the type null |
| 2 | a ZSTD node |
| 1 | none of the above |

A file without `FP_SPLIT` nodes keeps version 1, 2, or 3 unchanged, byte for byte. An older reader rejects a version 4 file with a clear version error instead of reporting corruption.

`brw_node_version()` in `src/node.c` must return:
- `4` for `BRW_ENC_FP_SPLIT`,
- `2` for `BRW_ENC_ZSTD`,
- the recursive `brw_node_version(kid[1])` for `BRW_ENC_DICT` of class `STR` (preserving current behavior),
- the maximum of `1` and `brw_node_version(kid[1])` for `BRW_ENC_DICT`, `BRW_ENC_RLE`, and `BRW_ENC_SPARSE` of class `F64`, because `FP_SPLIT` can appear as `kid[1]` of those numeric cascades. Note that `kid[0]` starts at offset `sizeof(brw_node_hdr) + 8` for `DICT` and `RLE`, and at `sizeof(brw_node_hdr) + 16` (past `count` and `fill`) for `SPARSE`.

Example: a file whose only `float64` column is `dict[500](bitpack, fp_split)` contains an `FP_SPLIT` node in `kid[1]` and receives format version `4`.

### Node layout

Every serialized `FP_SPLIT` node starts with the standard 16-byte `brw_node_hdr`:

| Field | Value |
|---|---|
| `enc` | `12` (`BRW_ENC_FP_SPLIT`) |
| `cls` | `1` (`BRW_CLS_F64`) |
| `flags` | bit 0: `BRW_FP_SPLIT_HAS_NAN` (`1`); all other bits must be `0` |
| `n` | number of rows (`1 <= n <= BRW_MAX_RG + 1`) |
| `bytes` | total node length including header, kid, streams, and padding (multiple of 8) |

The body follows immediately in three contiguous sections:

| Part | Bytes | Content |
|---|---|---|
| kid 0 (Stream 0) | `kid0.bytes` (multiple of 8) | `BRW_CLS_I64` node of length `n`. Every value is `s0[i] = u[i] >> 48`, in `[0, 65535]`. |
| Stream 1 | `align8(2 * n)` | `uint16_t s1[n]` little-endian, where `s1[i] = (u[i] >> 32) & 0xFFFF`, zero-padded to 8 bytes. |
| Stream 2 | `align8(4 * n)` | `uint32_t s2[n]` little-endian, where `s2[i] = u[i] & 0xFFFFFFFF`, zero-padded to 8 bytes. |

The total node length is `16 + kid0.bytes + align8(2 * n) + align8(4 * n)`.

`BRW_FP_SPLIT_HAS_NAN` is set by the writer if any slot `v[0..n)` is a `NaN` bit pattern (including null filler slots, which readers mask out anyway). When `BRW_FP_SPLIT_HAS_NAN` is `0`, every `u[i]` lies in `[K_NEG_INF, K_POS_INF]`. Even when it is `1`, exact interval filtering on Stream 0 handles `NaN`s without false positives or false negatives.

Stream 1 and Stream 2 are flat arrays directly inside the node rather than nested `RAW` kids. This avoids extra headers and narrow-array indirection, guarantees direct pointer indexing on the memory map, and keeps Stream 0, Stream 1, and Stream 2 on mostly separate OS pages for large row groups (only boundary pages may be shared between adjacent streams).

Example: for a full row group of `n = 131,072` rows where Stream 0 packs to 6 bits/row (~99 KB):
- Header: 16 bytes.
- Stream 0 (`bitpack`): ~99,000 bytes (at chunk offset `16` .. `~99 KB`).
- Stream 1 (`uint16_t[131072]`): 262,144 bytes (at chunk offset `~99 KB` .. `~361 KB`).
- Stream 2 (`uint32_t[131072]`): 524,288 bytes (at chunk offset `~361 KB` .. `~885 KB`).
- Total: ~885 KB (~6.75 bytes/row), compared with 1,048,592 bytes (8.00 bytes/row) for `RAW`.

### Validation rules for untrusted bytes

When `open_fp_split()` opens a serialized node in `src/node_num.c`, it must verify (and `brw_num_open()` must also allow nonzero `nd->flags` for `BRW_ENC_FP_SPLIT`, alongside `BRW_ENC_BITPACK`):
1. `nd->cls == BRW_CLS_F64`.
2. `(nd->flags & ~BRW_FP_SPLIT_HAS_NAN) == 0`.
3. `nd->kid[0] = open_kid(in, a, BRW_CLS_I64, nd->n)` succeeds.
4. `brw_codes_check(nd->kid[0], 65536) == 0`. This verifies every decoded value, block bound, and masked packed field of Stream 0 lies in `[0, 65535]`, and that Stream 0 is not a `SCALE` node.
5. `brw_take_bytes(in, (size_t)nd->n * 2)` succeeds for Stream 1.
6. `brw_take_bytes(in, (size_t)nd->n * 4)` succeeds for Stream 2.
7. `in->p == in->end` (no trailing unconsumed bytes).

Note on `brw_codes_check` and `SCALE`: `codes_ok()` in `src/node_num.c` currently returns `false` for `BRW_ENC_SCALE`. Therefore the writer must encode Stream 0 (`kid[0]`) with `depth = o->depth > 0 ? o->depth - 1 : 0` and `disable` including `1u << BRW_ENC_SCALE`. This also keeps nesting depth strictly below `MAX_NESTING = 8` even when `FP_SPLIT` sits at `max_depth = 6`.

Note on `BRW_FP_SPLIT_HAS_NAN` mismatch: `HAS_NAN` is advisory metadata, and the reader does not trust it for filter correctness (validating `s1` and `s2` at open time would defeat unread streams). If a corrupt file clears `BRW_FP_SPLIT_HAS_NAN` even though Stream 0 contains `0x0000`..`0x000f` or `0xfff0`..`0xffff` (or contains a `NaN` hidden in those buckets), `open_fp_split()` still succeeds, and **query filtering** still checks `[K_NEG_INF, K_POS_INF]` whenever a query interval touches `0x000f` or `0xfff0` and treats `s0 < 0x000f` or `s0 > 0xfff0` as non-matching (`NaN`). That way a forged flag cannot bypass bounds or produce wrong IEEE-754 answers.

### In-memory `brw_node` layout

Add one small arm to the union inside `struct brw_node` (`src/internal.h`):

```c
struct {
    const uint16_t *s1;   /* middle 16 bits, n entries */
    const uint32_t *s2;   /* low 32 bits, n entries */
} fp_split;
```

Stream 0 lives in `nd->kid[0]`. This arm takes 16 bytes, which is smaller than existing union arms (`bp`, `dec`, `rle`, `sparse`, `str`), so `sizeof(brw_node)` does not increase.

`brw_node_describe()` prints `fp_split(<kid0>)`, for example `fp_split(bitpack<for:6.0>)` or `fp_split(dict[18](bitpack<for:5.0>, raw2))`.

## Barrow integration analysis

### Checksum verification and `madvise` in `src/file.c`

`open_chunk()` in `src/file.c` does two things before returning an opened chunk:
1. `read_ahead()` calls `madvise(p, r->len, MADV_WILLNEED)` for any chunk of 64 KB or larger.
2. `check_sum()` computes `brw_xxh64(p, r->len, 0)` over the **entire** chunk unless `BRW_OPEN_NO_VERIFY` is passed (or the chunk was already checked on this handle).

This directly constrains cold I/O savings:
- **Default (`flags = 0`, verify on):** on first open of a chunk, `open_chunk()` faults in and hashes Stream 0, Stream 1, and Stream 2. Cold I/O does **not** skip Streams 1 and 2 with default flags.
- **`BRW_OPEN_NO_VERIFY` (`flags = 2`, verify off):** `check_sum()` is skipped. However, `read_ahead()` still issues `MADV_WILLNEED` for the whole chunk `r->len`. To measure true cold unread-stream I/O, benchmarks must either check how `MADV_WILLNEED` behaves or note its prefetch effect on Stream 1 and Stream 2. (A follow-up option is skipping `MADV_WILLNEED` on `FP_SPLIT` chunks, or splitting `MADV_WILLNEED` to cover only the chunk header, validity, and Stream 0 when `BRW_OPEN_NO_VERIFY` is active.)
- **Warm / in-memory queries (after first open):** `checked[]` caches verification on the handle (Decision #57). Every subsequent filter, `MIN`/`MAX`, or `TOP-K` query skips Streams 1 and 2 in DRAM and CPU cache, cutting memory bandwidth by ~3–4x for selective and medium-selectivity range scans.

Getting cold unread-stream I/O with verification enabled would require per-stream checksums (for example, one XXH64 for Stream 0 and separate checksums or a Merkle tree for Streams 1 and 2). That is a broader file-format change (Decision #53) and is out of scope for this PR.

### Query kernels

#### Range filters and point predicates

For a single interval `[lo, hi]` with final inversion flag `inv` (`(op == BRW_OP_NE) ^ (p->invert != 0)` for `BRW_P_CMP`; `p->invert != 0` for `BRW_P_CMP2`, where `compile_f64` only emits `op1 == BRW_OP_GE && op2 == BRW_OP_LE`):
1. If `lo > hi` (empty interval, such as `x > +Inf` or `x < -Inf`), fill `words` with `0` (or all-ones if `inv` is set), clear trailing bits past `count`, and return immediately before computing `lo >> 48` or `hi >> 48`.
2. Compute `lo_hi = lo >> 48` and `hi_hi = hi >> 48` (both in `[0, 65535]`).
3. **Interior certain-pass mask** (`pass`): Stream 0 values with `lo_hi < s0 && s0 < hi_hi`. Run this directly on `nd->kid[0]` using `brw_num_mask()` with a `BRW_P_RANGE` predicate—no Stream 1 or Stream 2 bytes are read.
   - Using `LO48 = 0x0000FFFFFFFFFFFFULL`, set signed `pass_lo = (lo & LO48) == 0 ? (int32_t)lo_hi : (int32_t)lo_hi + 1` and `pass_hi = (hi & LO48) == LO48 ? (int32_t)hi_hi : (int32_t)hi_hi - 1`. If `pass_lo <= pass_hi`, every row with `pass_lo <= s0 <= pass_hi` is certain-pass (and buckets outside `[lo_hi, hi_hi]` are certain-fail). This handles `lo_hi == hi_hi`, `0x0000`, and `0xFFFF` with no unsigned wraparound.
4. **Boundary tie mask** (`ties`): Stream 0 values with `s0 == lo_hi || s0 == hi_hi`. Only blocks with at least one bit in `sel` (when `sel` is non-NULL) are checked.
5. **Tiered tie resolution** (only for set bits in `ties`):
   - **High-tie fallback:** if a block has many ties (for example, `tie_count >= count / 4`), skip scattered gathers and decode the whole block's `s0`, checking `s1` and `s2` linearly inside the block.
   - **Sparse ties:** iterate set bits of `ties` using `__builtin_ctzll`. First compare `s1[row]` against the middle 16 bits of `lo` and `hi`. Read `s2[row]` only when `s1[row]` also ties the middle 16 bits of `lo` or `hi`.
6. Combine `words[i] = pass[i] | resolved_ties[i]`.
7. If `inv` is set, negate `words[i]` and clear trailing bits past `count`.

For `BRW_P_SET` (`IN`):
- Expand each non-`NaN` set member `c` into its exact key(s) (`K_NEG_ZERO` and `K_POS_ZERO` if `c == 0.0`, else `brw_fp_key(c)`).
- Build a Stream-0 predicate covering the distinct top-16-bit heads (`s0` set or range).
- Only for rows matching a head in that set, resolve with `s1[row]` and then `s2[row]` against the exact 64-bit keys in a small sorted array or hash table.
- Apply `invert` if set.

`brw_pred_compile()` and `brw_zone_test()` in `src/file.c` operate on `BRW_DOM_F64` and `brw_zone` and require no changes.

#### `brw_num_ends` and `brw_top`

`top.c:choose_blocks()` calls `brw_num_ends(nd, b, end)` to sort blocks by promise before sampling the first `some` blocks. Currently `RAW` `F64` returns `0` (forcing evenly spaced block sampling).

For `FP_SPLIT`, `brw_num_ends()` queries `brw_num_bounds(nd->kid[0], b, 1, &s0_min, &s0_max)` without touching Streams 1 or 2:
- Compute `u_lo = (uint64_t)s0_min << 48` and `u_hi = ((uint64_t)s0_max << 48) | 0x0000FFFFFFFFFFFFULL`.
- Track `has_nan = (u_lo < K_NEG_INF) || (u_hi > K_POS_INF)`.
- Clamp the finite bracket to `[K_NEG_INF, K_POS_INF]`, emit `brw_fp_unkey(u_lo)` and `brw_fp_unkey(u_hi)` (when the clamped range is non-empty), and emit a quiet `NaN` (`0x7ff8000000000000`) if `has_nan` is true.

`brw_top` then runs `near_bound()` through `brw_chunk_mask()`. Row groups are pruned by footer zone maps, blocks are ordered and pruned by Stream 0, and Streams 1 and 2 are read only for rows in the boundary bucket of the current $K$-th best value. No changes to `src/top.c` are needed.

Note on the `brw_num_ends()` contract: for `FP_SPLIT`, the returned endpoints are conservative bracket bounds reconstructed from Stream 0 (for example, a block containing a negative `NaN` and `1.0` clamps `u_lo` to `K_NEG_INF`, emitting `-Inf`). These values may not appear literally in the block, which is safe for `top.c:choose_blocks()`'s promise sort, though slightly broader than the existing `src/internal.h` comment.

Note: `brw_num_bounds()` and `brw_num_sum()` remain `I64`-only functions.

#### Full materialization (`brw_num_decode`) and SIMD reassembly

To decode block `b` of `count` rows:
1. Decode `nd->kid[0]` directly into `uint16_t s0[BRW_BLOCK]` using `brw_num_decode_narrow(nd->kid[0], b, 1, 2, s0)`.
2. Combine `s0[i]`, `s1[row0 + i]`, and `s2[row0 + i]` into `u` and apply `brw_fp_unkey(u)`.

On ARM64 (`__aarch64__` and `__ARM_NEON`), reassemble 4 values per iteration (or 8 unrolled) using little-endian NEON interleaves:
- Load `s0` (`uint16x4_t` / `uint16x8_t`), `s1` (`uint16x4_t` / `uint16x8_t`), and `s2` (`uint32x4_t`).
- Form `hi32 = (s0 << 16) | s1` with low half first: `vzip1q_u16(s1, s0)` and `vzip2q_u16(s1, s0)`.
- Form `u = (hi32 << 32) | s2` with low half first: `vzip1q_u32(s2, hi32)` and `vzip2q_u32(s2, hi32)`.
- Apply the branchless inverse mask (`sign_ext = vreinterpretq_u64_s64(vshrq_n_s64(vreinterpretq_s64_u64(u), 63))`, `inv_ext = vreinterpretq_u64_u32(vmvnq_u32(vreinterpretq_u32_u64(sign_ext)))`, `flip = vorrq_u64(inv_ext, sign_bit)`, `veorq_u64(u, flip)`). Alternatively, use `vbslq_u64` against `sign_bit` and all-ones.

On other architectures (including x86-64), use a clean C11 loop calling `brw_fp_unkey(((uint64_t)s0[i] << 48) | ((uint64_t)s1[i] << 32) | s2[i])`, which compilers auto-vectorize cleanly.

#### `brw_num_gather`

To gather rows `idx[0..m)`:
1. Gather `s0` using `brw_num_gather(nd->kid[0], idx, m, out)` (into a scratch or `out` buffer).
2. For each `i`, read `s1[idx[i]]` and `s2[idx[i]]`, assemble `u`, and write `out[i] = brw_fp_unkey(u)`.

#### `MIN`, `MAX`, `SUM`, and `AVG`

- Whole-chunk `MIN`/`MAX` already use footer zone maps (`brw_zone`).
- Filtered or grouped `MIN`/`MAX`, `SUM`, and `AVG` call `brw_x_num()`, which calls `brw_num_decode()` or `brw_num_gather()`. Exact IEEE-754 summation order (Decision #18) is preserved bit-for-bit.
- `FP_SPLIT` does not add a separate aggregate kernel in this PR; benchmarks measure the exact reassembly cost on `SUM`/`AVG` and full `scan` versus `RAW`.

### Features outside current `main` API (deferred)

Issue #21 also mentions two ideas that `main` does not currently support:
- **Two-column comparisons (`a < b`):** `brw_pred` compares one column against constants, not two columns against each other. Supporting Stream-0-first `a < b` requires extending `brw_pred` (or `brw_filter`), Python expression lowering, and `exec_scan.c`. This PR does not add a fake SQL syntax or change `brw_pred`.
- **Bounded-error `AVG` / `SUM`:** `brw_agg` has only exact aggregate kinds (`BRW_AGG_SUM`, `BRW_AGG_AVG`). Approximate aggregates with error bounds (such as $\le 2^{-5}$ from Stream 0 or $\le 2^{-21}$ from Streams 0+1) require explicit opt-in API flags or aggregate kinds so callers never get rounded results silently. This PR keeps `SUM` and `AVG` exact IEEE-754 `float64`.

Both ideas can be added later as separate PRs if `FP_SPLIT` proves useful on the core format and filter benchmarks.

### Encoder selection heuristic

In `src/enc_num.c`:
- `FP_SPLIT` is a candidate for `BRW_CLS_F64` alongside `RAW`, `DECIMAL`, `DICT`, `RLE`, and `SPARSE` (`menu.o[8]` already has room for all 6 candidates).
- `BRW_ENC_FP_SPLIT` obeys `disable` (`1u << BRW_ENC_FP_SPLIT`) and `BRW_FORCE`. When only `FP_SPLIT` is allowed (or forced), `write_given` emits `FP_SPLIT` (falling back to `RAW` only if not forced and `FP_SPLIT` is larger than `RAW`).
- **Stream-0 construction and entropy check:** during estimation (skipped when `FP_SPLIT` is disabled), compute `s0[i] = brw_fp_key(v[i]) >> 48` on the chunk (or sample up to `TRY_ALL` / evenly spaced blocks), measure `s0_distinct` and the share of the single most frequent `s0` head (`top_share`), and estimate Stream-0 encoded bytes. When writing Stream 0 (`kid[0]`), pass `depth = o->depth > 0 ? o->depth - 1 : 0` and include `1u << BRW_ENC_SCALE` in `disable`.
- **Clustered-float guard:** when floats are tightly clustered in the same `bfloat16` bucket (for example, `1000.0 + N(0, 1e-4)` or NYC lat/lon), Stream 0 compresses to nearly nothing, so `FP_SPLIT` looks smaller than `RAW` by ~25%—yet almost every query inside the data range ties 100% on Stream 0 and pays scattered gather overhead on Streams 1 and 2.
  - Reject `FP_SPLIT` as an automatic choice (unless `BRW_FORCE` is set) when `s0_distinct < 8` or `top_share > 0.50` (and fall back to `DECIMAL`, `DICT`, `RLE`, `SPARSE`, or `RAW`).
  - Also reject `FP_SPLIT` automatically when its estimated (and later actual) size exceeds `RAW`.
- **Scan cost:** in `scan_cost()`, assign `FP_SPLIT` a weight slightly above `RAW` (for example, `1.1` to `1.3`) so `DECIMAL`, `DICT`, `RLE`, and `SPARSE` still win whenever they compress significantly better.

Example: a column of 10M `1000.0 + N(0, 1e-4)` floats has only 1–2 distinct `s0` heads (`top_share ≈ 1.0`). The clustered-float guard rejects `FP_SPLIT` automatically and keeps `RAW` (or `DECIMAL` if rounded). By contrast, a unit-sphere embedding column with `N(0, 1)` entries spreads across hundreds of exponents and mantissa buckets (`s0_distinct` in the hundreds, `top_share < 0.05`), so the writer selects `FP_SPLIT` when it saves bytes over `RAW`.

## Test plan

### C unit tests (`tests/c/test_fp_split.c`)

- **Exact round-trip:** `-0.0`, `+0.0`, smallest/largest subnormals, `+/-Inf`, positive and negative quiet and signaling `NaN` payloads, values differing only in bit 0 (`nextafter`), mixed valid/null blocks.
- **Comparison semantics (Decisions #16 and #17):** `>`, `>=`, `<`, `<=`, `BETWEEN`, `==`, `!=`, `IN`, and `invert`/`NOT` across all special values, including `NOT (x > c)` passing `NaN`, `-0.0 == +0.0`, and constants at `0.0`, `-0.0`, `±Inf`, and `NaN`.
- **Tie paths:** ties on Stream 0 only, ties on Stream 0+1, boundary ties in `BETWEEN` and `IN`, high-tie block fallback (`tie_count >= count / 4`), sparse ties, and `sel` mask skipping.
- **`brw_num_ends` and `brw_top`:** ascending/descending, nulls first/last, ties at the $K$-th boundary, blocks containing `NaN` and `±Inf`.
- **Encoder & format:** clustered floats (identical top 16 bits) rejected automatically, `BRW_FORCE` forcing `FP_SPLIT`, `disable` excluding `FP_SPLIT`, format version `4` stamped both at root and when nested inside `DICT`/`RLE`/`SPARSE` `kid[1]`, `brw_verify`, `brw_writer_append`, multi-threaded reading.
- **Malformed/corrupt node rejection:** wrong class, unknown flags, truncated Stream 0/1/2, trailing bytes, Stream 0 value `>= 65536`, Stream 0 with wrong class/length, `BRW_ENC_SCALE` inside Stream 0, mismatched `HAS_NAN` flag.
- **Existing tests:** add `BRW_ENC_FP_SPLIT` to `ENC[]` and depth-0 check in `tests/c/test_num.c`; run `make test-c`, `make asan`, `build/tests/test_file corrupt 50`, and `build/tests/test_num 2 5000`.

### Python oracle tests (`tests/py/test_fp_split.py`)

Verify DuckDB oracle parity across 1 and 8 threads (matching `tests/py/test_top.py` and `tests/py/oracle.py` conventions for `NaN` and `-0.0`):
- IEEE-754 edge cases (`-0.0`, `+0.0`, subnormals, `±Inf`, positive/negative quiet/signaling `NaN`s, `math.nextafter`).
- `WHERE` (`>`, `>=`, `<`, `<=`, `BETWEEN`, `==`, `!=`, `IN`, `~`, `IS NULL`, `IS NOT NULL`).
- `MIN`, `MAX`, `SUM`, `AVG`, `COUNT`, `COUNT(DISTINCT)`.
- `f.top` (asc/desc, nulls first/last, offset, `K = 0, 1, 10, all`, boundary ties).
- `scan`, `take`, `append`, `disable=["fp_split"]`, and encoding inspection via `brw_describe`.

## Usefulness benchmark plan

Existing datasets in `data/`: `hits_{0,1}.parquet` have no float columns. In `taxi_2019_{01,02}.parquet` (~7.7M / ~7.0M rows), the 4 lat/lon columns are all-null, and the remaining 9 `float64` columns are low-cardinality decimal-like values. `bench/fp_split.py` therefore benchmarks 10M-row synthetic non-decimal columns alongside real `taxi_2019_01` columns:

| Workload | Description | Expected `FP_SPLIT` behavior |
|---|---|---|
| `sensor_10m` | 10M `float64`, smooth signal + noise | Primary target from #21 |
| `telemetry` | 10M multi-regime (`1e-6` to `1e6`), spikes, 1% nulls | Wide exponent spread |
| `geo_coords` | 10M NYC-area lat/lon (`40.5–40.9`, `-74.2–-73.7`) | Tight top-16-bit clustering |
| `embeddings` | 10M unit-sphere / `N(0, 1)` floats | High mantissa noise, many heads |
| `ratios` | 10M computed `a / b` ratios | Non-decimal, moderate head spread |
| `clustered` | 10M `1000.0 + N(0, 1e-4)` floats | Worst case (~1–2 `s0` heads); heuristic guard |
| `taxi_real` | `trip_distance`, `total_amount` from `taxi_2019_01.parquet` | Verifies no regression on real decimal-like data |

Comparisons: `FP_SPLIT` vs `RAW` (`disable=["fp_split"]`) vs `DECIMAL` (where applicable) vs DuckDB (in-memory and zstd Parquet).

Metrics (1 and 8 threads; fastest of 7 warm rounds, fastest of 5 cold rounds with page-cache eviction):
- File size (bytes/row), write throughput (rows/s), and chosen encoding via `brw_describe`.
- Warm and cold range filters (`>`, `BETWEEN`) at 0.1%, 10%, 50% selectivity, plus a boundary-tie filter inside a busy `bfloat16` bucket.
- Cold filter split by default verify vs `BRW_OPEN_NO_VERIFY` (honestly separating checksum I/O from unread Streams 1 and 2).
- `MIN`/`MAX`, `TOP-K` (`K = 10`, `K = 1000`, asc/desc, with and without boundary ties).
- Full `scan` materialization and `SUM`/`AVG` (measures full reassembly cost versus `RAW`).

### Verdict criteria

- **Win (keep enabled by default):** warm selective/medium range filters and/or `TOP-K` improve by >= 1.5x (or cold `NO_VERIFY` >= 2x), with <= 5% size overhead and <= 1.25x full-scan/`SUM`/`AVG` regression on target non-decimal workloads, and no significant regression on `clustered` or `taxi_real`.
- **Mixed / niche:** meaningful wins appear only with `BRW_OPEN_NO_VERIFY`, only at extreme selectivity, or only on cold data. Keep behind explicit opt-in or document tradeoffs honestly.
- **Not worth keeping:** warm filter gains are < 1.2x, or size, write-time, or full-scan regressions outweigh the gains.

## Measured results and verdict

Measured on an Apple M1 Pro (10 cores), Python 3.13.12, pyarrow 27.0.0, DuckDB 2.0.1, using `bench/fp_split.py` (`bench/results/fp_split.json`). Synthetic workloads have 10M rows; `taxi_real` (`trip_distance` / `total_amount` from `taxi_2019_01.parquet`) has 7,667,255 rows. Warm timings are best-of-7; cold timings are best-of-5 after page-cache eviction (`left=0.00` on all cold runs).

### File size, write throughput, and automatic encoding choice

| Workload | `bf16` distinct | Top share | `FP_SPLIT` B/r | `RAW` B/r | zstd Parquet B/r | `FP_SPLIT` MB/s | `RAW` MB/s | Parquet MB/s | Auto encoding |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---|
| `sensor_10m` | 480 | 0.077 | 6.66 | 8.00 | 7.66 | 485 | 2336 | 351 | `fp_split(bitpack<for:4.0+patches>)` |
| `telemetry` | 1278 | 0.005 | 7.51 | 8.13 | 8.04 | 490 | 2229 | 372 | `fp_split(dict[1278](...))` |
| `geo_coords` | 1 | 1.000 | 6.00* | 8.00 | 14.51 | 761 | 1317 | 153 | `raw64` (guard fired) |
| `embeddings` | 662 | 0.015 | 7.13 | 8.00 | 7.93 | 440 | 1192 | 334 | `fp_split(dict[396](...))` |
| `ratios` | 304 | 0.025 | 7.03 | 8.00 | 7.82 | 425 | 1568 | 279 | `fp_split(bitpack<for:8.1+patches>)` |
| `clustered` | 1 | 1.000 | 6.00* | 8.00 | 5.86 | 808 | 879 | 134 | `raw64` (guard fired) |
| `taxi_real` | 290 | 0.050 | 6.89* | 8.00 | 2.70 | 519 | 755 | 216 | `dict[2217](bitpack, decimal)` (1.54 B/r) |

`*` marks workloads where `FP_SPLIT` was forced (with `dict` disabled where needed) because the automatic encoder rejected it. On all four target non-decimal workloads, `FP_SPLIT` is **8%–17% smaller than `RAW`**, **smaller than zstd Parquet** (`6.66–7.51` vs `7.66–8.04` B/row), and **faster to write than zstd Parquet** (`425–490` vs `279–372` MB/s), though 2.7x–4.8x slower to write than `RAW`.

### Warm speedups (`raw / fp_split`, `>1x` means `FP_SPLIT` is faster)

Single thread (`t1`):

| Workload | `gt_0.1%` | `gt_10%` | `gt_50%` | `btw_10%` | `tie_gt` | `minmax_10%` | `top_d10` | `top_d1000` | `top_a10` | `scan` | `sum_avg` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `sensor_10m` | 1.75x | 0.47x | 1.16x | 0.54x | 0.34x | 0.65x | 2.46x | 1.31x | 2.41x | 0.01x | 0.70x |
| `telemetry` | 1.19x | 0.60x | 0.77x | 0.52x | 0.54x | 0.55x | 0.95x | 0.78x | 1.83x | 0.01x | 0.71x |
| `embeddings` | 1.09x | 0.54x | 1.24x | 0.52x | 0.48x | 0.52x | 2.57x | 1.34x | 2.79x | 0.01x | 0.40x |
| `ratios` | 2.02x | 0.74x | 0.79x | 0.45x | 0.63x | 0.69x | 3.83x | 1.47x | 3.08x | 0.01x | 0.73x |
| `geo_coords`* | 0.17x | 0.19x | 0.17x | 0.20x | 0.14x | 0.35x | 0.15x | 0.21x | 0.17x | 0.01x | 0.75x |
| `clustered`* | 0.18x | 0.13x | 0.14x | 0.21x | 0.13x | 0.35x | 0.16x | 0.21x | 0.20x | 0.01x | 0.78x |
| `taxi_real`* | 1.67x | 0.72x | 0.41x | 0.32x | 0.34x | 0.65x | 3.74x | 1.37x | 2.51x | 0.01x | 0.70x |

Eight threads (`t8`):

| Workload | `gt_0.1%` | `gt_10%` | `gt_50%` | `btw_10%` | `tie_gt` | `minmax_10%` | `top_d10` | `top_d1000` | `top_a10` | `scan` | `sum_avg` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `sensor_10m` | 1.66x | 0.56x | 1.89x | 1.13x | 1.17x | 0.79x | 1.48x | 1.29x | 2.50x | 0.02x | 0.96x |
| `telemetry` | 3.07x | 1.80x | 2.28x | 1.72x | 1.57x | 0.70x | 1.14x | 1.04x | 1.43x | 0.11x | 0.59x |
| `embeddings` | 1.77x | 0.95x | 2.40x | 0.61x | 1.50x | 0.67x | 2.43x | 1.26x | 2.72x | 0.01x | 0.50x |
| `ratios` | 1.98x | 1.14x | 1.45x | 0.49x | 0.62x | 1.14x | 3.65x | 1.46x | 4.16x | 0.01x | 1.50x |
| `geo_coords`* | 0.38x | 0.52x | 0.34x | 0.48x | 0.32x | 0.47x | 0.44x | 0.45x | 0.26x | 0.05x | 0.85x |
| `clustered`* | 0.40x | 0.34x | 0.45x | 0.49x | 0.41x | 0.49x | 0.29x | 0.47x | 0.34x | 0.11x | 0.90x |
| `taxi_real`* | 3.65x | 2.02x | 1.21x | 0.82x | 0.89x | 0.81x | 1.75x | 1.14x | 1.41x | 0.13x | 1.00x |

### Cold 8-thread reads (`raw / fp_split`, `left=0.00`)

| Workload | `gt_0.1%` (verify) | `gt_0.1%` (no verify) | `gt_10%` (verify) | `gt_10%` (no verify) | `gt_50%` (verify) | `gt_50%` (no verify) |
|---|---:|---:|---:|---:|---:|---:|
| `sensor_10m` | 1.21x (5.49 / 6.64 ms) | 1.16x (5.39 / 6.27 ms) | 1.23x (7.14 / 8.79 ms) | 1.26x (6.94 / 8.77 ms) | 1.46x (9.74 / 14.24 ms) | 1.53x (9.54 / 14.59 ms) |
| `telemetry` | 1.07x (14.50 / 15.51 ms) | 1.18x (12.94 / 15.21 ms) | 1.10x (16.44 / 18.14 ms) | 1.13x (12.85 / 14.58 ms) | 1.15x (13.75 / 15.81 ms) | 1.23x (12.73 / 15.66 ms) |
| `embeddings` | 1.16x (12.43 / 14.38 ms) | 1.20x (12.14 / 14.59 ms) | 1.15x (12.45 / 14.29 ms) | 1.15x (12.30 / 14.09 ms) | 1.12x (12.57 / 14.08 ms) | 1.09x (12.10 / 13.23 ms) |
| `ratios` | 1.51x (12.32 / 18.63 ms) | 1.57x (12.29 / 19.30 ms) | 1.12x (13.14 / 14.69 ms) | 1.06x (13.19 / 13.93 ms) | 1.11x (12.68 / 14.11 ms) | 0.99x (16.10 / 15.92 ms) |

Cold `BRW_OPEN_NO_VERIFY` tracks verified cold reads closely across every workload. This confirms the design prediction: `open_chunk()` issues `madvise(MADV_WILLNEED)` for the entire chunk length `r->len`, so the OS still faults in Streams 1 and 2 on cold opens, and cold speedup tracks file-size reduction (~8%–17%) rather than 4x unread-stream I/O.

### Honest verdict: Mixed / Niche

`FP_SPLIT` does **not** meet our unconditional "win everywhere" bar, because of three measured regressions:
1. **Full `scan` loses zero-copy mmap:** `RAW` exports a direct pointer into the memory map (`src/scan.c:135`), finishing in `0.05–0.24 ms` on `t8`. `FP_SPLIT` must decode and reassemble 80 MB (`2.19–9.38 ms` on `t8`, `0.01x–0.11x`). (The DuckDB `scan` baseline of `560–938 ms` calls `.fetchall()`, which includes Python tuple boxing, whereas barrow calls `.to_arrow()`.)
2. **Single-thread medium/boundary-tie filters regress:** `gt_10%`, `btw_10%`, and `tie_gt` run at `0.34x–0.74x` on `t1` because Stream-0 tie buckets still trigger per-row checks against Streams 1 and 2.
3. **`SUM`/`AVG` and write speed:** `SUM`/`AVG` runs at `0.40x–0.73x` on `t1` (`0.50x–1.50x` on `t8`), and writes are 2.7x–4.8x slower than `RAW` (though still faster than zstd Parquet).

Where `FP_SPLIT` genuinely wins:
- **Space:** 8%–17% smaller than `RAW` and smaller than zstd Parquet on all four target non-decimal workloads.
- **`TOP-K`:** `1.14x–3.65x` on `t8 top_d10` and `1.43x–4.16x` on `t8 top_a10` (and `0.95x–3.83x` / `1.83x–3.08x` on `t1`).
- **8-thread range filters:** 1.7x–3.1x faster on `gt_0.1%` and 1.5x–2.4x faster on `gt_50%` (`8.0x–13.6x` faster than DuckDB in-memory on `gt_0.1%`).
- **Guard accuracy:** `geo_coords` and `clustered` drop to `0.13x–0.52x` when forced, and the automatic encoder cleanly rejects both (`raw64`). `taxi_real` stays on `dict[2217](bitpack, decimal)` (1.54 B/row) with no regression.

### Recommended follow-ups

- **Cold unread-stream I/O:** skip or split `madvise(MADV_WILLNEED)` on `FP_SPLIT` chunks under `BRW_OPEN_NO_VERIFY` (or add per-stream checksums in a later format revision) so cold reads actually leave Streams 1 and 2 off disk.
- **Masking `sel` before tie checks:** as noted in review, mask `t1`/`t2` with `bsel` before `bm_count`/`bm_any` and tie iteration so partially selected blocks do not read Streams 1 and 2 for unselected rows or trigger the linear fallback falsely.
- **Tie-resolution speed:** optimize the busy-bucket tie path on `t1` to reduce the `0.34x–0.74x` regression on `gt_10%` and `btw_10%`.
- **Default policy decision:** decide whether to keep `FP_SPLIT` enabled by default (for smaller files, faster `TOP-K`, and faster `t8` filters) or behind explicit opt-in (to preserve zero-copy `RAW` scans and `t1` medium-selectivity speed).
