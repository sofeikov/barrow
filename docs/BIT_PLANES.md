# Vertical bit-plane encoding (`BITPLANE`)

This document specifies the `BRW_ENC_BITPLANE` encoding for `BRW_CLS_I64` columns in barrow (issue #20). It stores each 1,024-row block of non-negative residuals as vertical bit-planes instead of horizontal packed words. Queries can then run filtered sums, affine dot products, exact medians, radix `TOP-K`, constant range comparisons, and two-column comparisons directly on compressed bits without unpacking integers.

## Problem and motivation

Barrow's `BITPACK` encoding (`src/kernels/_bitpacked.h`) stores 1,024-row blocks horizontally in 256-row SIMD lanes. That layout is fast for constant filters and full-block decoding, but it leaves four gaps:

- Filtered or nullable `SUM` must unpack values block by block before adding them.
- Dot products such as `SUM(a * b)` (for example TPC-H Q6) and second moments such as `SUM(x * x)` must decode both columns to 64-bit integers and multiply every row.
- Exact `MEDIAN` and filtered `TOP-K` either decode and sort values or fall back to DuckDB.
- Two-column comparisons (`a < b`, `a == b`, such as TPC-H Q12) decode both columns to 64-bit integers before comparing.

`BITPLANE` transposes each block of `count` residuals of width `w` bits into `w` contiguous bit-planes stored MSB-first. Each full plane holds 1,024 bits (128 bytes, 16 `uint64_t` words). The block also stores its minimum (`base`) and maximum (`min + span`).

Example: for a 1,024-row column of 4-bit residuals with base `1`, `SUM(quantity)` over a selection mask `S` is:

$$\sum_{i \in S} x_i = \operatorname{popcount}(S) \cdot \text{base} + \sum_{k=0}^{3} 2^k \cdot \operatorname{popcount}(P_k \mathbin{\&} S)$$

That computes the exact sum with four 128-byte bitwise `AND` + `POPCNT` sweeps and zero unpacked integers.

## Wire format

### Encoding ID and format version

Existing encoding IDs `BRW_ENC_FRONT = 10` and `BRW_ENC_ZSTD = 11` remain unchanged. This design adds:

- `BRW_ENC_BITPLANE = 12` (class `BRW_CLS_I64` only)
- `BRW_ENC_COUNT = 13`
- Python mapping in `python/barrow/_lib.py`: `"bitplane": 12`

`VERSION` in `src/format.h` increases from `3` to `4`:

| Version | The file has |
|---|---|
| 4 | a `BITPLANE` node |
| 3 | a column of decimals or of the type null |
| 2 | a `ZSTD` node |
| 1 | none of the above |

A file without `BITPLANE` nodes keeps version 1, 2, or 3 unchanged, byte for byte. An older reader rejects a version 4 file with a clear version error instead of reporting corruption.

`brw_node_version()` in `src/node.c` inspects container nodes recursively so a `BITPLANE` node nested inside `SCALE`, `DICT`, `RLE`, `SPARSE`, `STR_RAW`, `FSST`, or `ZSTD` raises the file version to `4`.

Example: a column encoded as `scale[1000](bitplane<6.0>)` stores a `BITPLANE` node as `kid[0]` of `SCALE`, so the file gets version `4`.

### Node layout

Each `BITPLANE` node starts with the standard 16-byte `brw_node_hdr`:

| Field | Value |
|---|---|
| `enc` | `12` (`BRW_ENC_BITPLANE`) |
| `cls` | `0` (`BRW_CLS_I64`) |
| `flags` | bit 0: `VP_FLAG_TAGS` (`1`); all other bits must be `0` |
| `n` | number of rows (`1 <= n <= BRW_MAX_RG + 1`) |
| `bytes` | total node length including header, metadata, payload, and padding (multiple of 8) |

Let `B = ceil(n / 1024)` be the number of blocks. Block `b` has `count_b = min(1024, n - 1024 * b)` rows and `nw_b = ceil(count_b / 64)` 64-bit words per raw plane. The body contains these contiguous sections:

| Part | Present | Content |
|---|---|---|
| `widths` | always | `B` bytes (`0..64`), padded to 8 bytes |
| `mins` | always | narrow array of `B` `int64_t` values (each serves as `base[b]`) |
| `spans` | always | narrow array of `B` `int64_t` values: `(uint64_t)max[b] - (uint64_t)min[b]` |
| `tags` | flag 1 (`VP_FLAG_TAGS`) | `sum_b ceil(widths[b] / 4)` bytes, padded to 8 bytes |
| `payload` | always | block-by-block, plane-by-plane MSB-first (`p = 0 .. widths[b] - 1`) |

**Plane ordering and tags.** Planes are stored **MSB-first**: index `p = 0` is bit `w - 1` (the most significant bit), and index `p = w - 1` is bit `0` (the least significant bit). Storing the MSB first puts the early-exit comparison and radix selection planes at the front of each block for sequential memory access.

When `VP_FLAG_TAGS` is `0`, every plane in every block is raw (`VP_PLANE_RAW`), and no `tags` section is written. When `VP_FLAG_TAGS` is `1`, each block stores `ceil(w / 4)` tag bytes. Each byte packs four 2-bit tags LSB-first (bits `0..1` for `p % 4 == 0`, bits `2..3` for `p % 4 == 1`, and so on):

| Tag value | Name | Payload bytes in block `b` | Meaning |
|---|---|---|---|
| `0` | `VP_PLANE_ZERO` | `0` | every row in block `b` has bit `0` in this plane |
| `1` | `VP_PLANE_ONE` | `0` | every row in block `b` has bit `1` in this plane |
| `2` | `VP_PLANE_RAW` | `nw_b * 8` | `nw_b` little-endian `uint64_t` words, LSB-first row order |
| `3` | invalid | — | reader rejects the node |

Unused high bits in the final tag byte of each block must be `0`. In the final block when `count_b % 64 != 0`, unused trailing bits above `count_b` in every raw plane word must be `0`.

Every row `i` in block `b` reconstructs as:

$$x_i = \text{min}[b] + \sum_{p=0}^{w-1} b_{p,i} \cdot 2^{w - 1 - p} \pmod{2^{64}}$$

Example: suppose block 0 has 1,024 rows with `min = 10`, `max = 26`, and `w = 5`, and every residual is either `0`, `1`, `2`, `3`, `16`, or `17` (so bit 3 and bit 2 are always `0`). The encoder sets `VP_FLAG_TAGS = 1`, stores 2 tag bytes encoding `[RAW, ZERO, ZERO, RAW, RAW]` (`p = 0..4` for bits `4, 3, 2, 1, 0`), and writes only 3 × 128 = 384 bytes of payload instead of 5 × 128 = 640 bytes.

### Validation rules for untrusted bytes

`open_bitplane()` in `src/node_num.c` verifies every rule before a node can be read:

1. `nd->cls == BRW_CLS_I64`.
2. `(nd->flags & ~VP_FLAG_TAGS) == 0`.
3. `widths`, `mins`, and `spans` decode within the node bounds.
4. For every block `b`:
   - `widths[b] <= 64`.
   - `max[b] = (int64_t)((uint64_t)mins[b] + (uint64_t)spans[b])` satisfies `max[b] >= mins[b]`.
   - `(uint64_t)spans[b] <= vp_mask(widths[b])`.
5. If `VP_FLAG_TAGS` is set, read `sum_b ceil(widths[b] / 4)` tag bytes:
   - Every plane tag `p < widths[b]` is `0`, `1`, or `2` (never `3`).
   - All unused high bits in each block's final tag byte are `0`.
6. Compute exact `offsets[b]` by summing `nw_b * 8` bytes for each `VP_PLANE_RAW` plane, then read `offsets[B]` payload bytes.
7. Require `in->p == in->end` (no trailing unconsumed bytes).
8. In the final block when `count_b % 64 != 0`, verify that trailing bits above `count_b` in the last `uint64_t` word of every `VP_PLANE_RAW` plane are `0`.

`bitplane_codes_ok()` in `src/node_num.c` checks that every value lies in `[0, size)` when a `BITPLANE` node appears as dictionary codes in an arbitrary file: it checks `mins[b] >= 0` and `(uint64_t)maxs[b] < size`, and when `vp_mask(w) >= size - mins[b]`, it runs `vp_range_block` for `[size, INT64_MAX]` (or unsigned check against `size - base`) and requires an empty mask.

### In-memory `brw_node` layout

Add one arm `vp_col vp;` to the union inside `struct brw_node` (`src/internal.h`). `vp_col` holds pointers to `payload`, `mins`, `maxs`, `widths`, `tags`, `tag_offsets`, and `offsets`, plus `n`.

`brw_node_describe()` prints `bitplane<%.1f>` or `bitplane<%.1f+tags>`, where the number is the average count of `VP_PLANE_RAW` planes per block.

## Zero-unpack algorithms and proofs

### 1. Bit-matrix transpose for encode and decode

Packing and unpacking use the self-inverse 8×8 bit-matrix transpose (`transpose_8x8`, Warren's *Hacker's Delight*). On each block of 1,024 rows:

- Process 64 rows at a time (one `uint64_t` word per plane).
- Break each byte-lane of 8 values across 8 rows into an 8×8 bit matrix, transpose once, and scatter the 8 resulting bytes into the 8 consecutive bit-planes.
- During `vp_plan()`, OR all residuals in the block into a single `uint64_t or_all`. Any bit `k` where `(or_all >> k) & 1 == 0` has an all-zero plane, so `VP_PLANE_ZERO` is detected in one linear pass without transposing.
- For `vp_pack()`, skip `VP_PLANE_ZERO` and `VP_PLANE_ONE` planes directly.
- For `vp_decode_block()`, initialize the byte matrix from each plane byte (`0x00` for `ZERO`, `0xFF` for `ONE`, plane byte for `RAW`), transpose back, and add `mins[b]`.

Example: unpacking 64 rows of width `w = 8` requires only eight 8×8 transposes (one per 8 rows) instead of 64 × 8 individual bit extractions.

### 2. Filtered and nullable `SUM` via `POPCNT`

For block `b`, let `M` be the effective selection mask (`sel & valid`, or `all-1` clipped to `count_b` when both are `NULL`). Define `cnt = popcount(M)`. Then:

$$\sum_{i \in M} x_i = \text{cnt} \cdot \text{base}_b + \sum_{p=0}^{w-1} 2^{w - 1 - p} \cdot c_p$$

where `c_p` is:
- `0` if plane `p` is `VP_PLANE_ZERO`,
- `cnt` if plane `p` is `VP_PLANE_ONE`,
- `popcount(P_p & M)` if plane `p` is `VP_PLANE_RAW`.

All accumulation uses `__int128` (`unsigned __int128` for the weighted residual sum `c_p << k`), so there is zero overflow even for `w = 64` and values spanning `INT64_MIN` to `INT64_MAX`.

On ARM64 NEON, for a full 16-word (128-byte) block, the kernel hoists `M` into eight `uint8x16_t` registers and sweeps each raw plane with `vandq_u8` + `vcntq_u8` + `vpadalq_u8` + `vaddlvq_u16`. On x86-64, it uses AVX2/POPCNT or `__builtin_popcountll`.

When a query computes `AVG` or nullable `SUM`, `cnt_out` returns the exact surviving non-null row count from the same loop so sibling `S_COUNT` slots settle without a second pass.

### 3. Zero-multiply affine dot product `SUM(a * b)` and `SUM(x * x)`

Many analytical queries multiply two affine column expressions:

- `SUM(a * b)` (`a_mul = 1, a_off = 0, b_mul = 1, b_off = 0`)
- `SUM(a * (1 - b))` (`a_mul = 1, a_off = 0, b_mul = -1, b_off = 1`)
- `SUM(x * x)` (`same_col = true`, identical affine parameters)

Write each row's affine value in block `b` as:

$$A_i = \alpha_b + m_a \cdot r_{a,i}, \qquad B_i = \beta_b + m_b \cdot r_{b,i}$$

where $\alpha_b = a_{\text{off}} + m_a \cdot \text{base}_{a,b}$ and $\beta_b = b_{\text{off}} + m_b \cdot \text{base}_{b,b}$. Expanding over mask `M`:

$$\sum_{i \in M} A_i B_i = \text{cnt} \cdot \alpha_b \beta_b + \alpha_b m_b \sum_{i \in M} r_{b,i} + \beta_b m_a \sum_{i \in M} r_{a,i} + m_a m_b \sum_{j=0}^{w_a-1} \sum_{k=0}^{w_b-1} 2^{j+k} \cdot \operatorname{popcount}(A_j \mathbin{\&} B_k \mathbin{\&} M)$$

Planes with tag `ZERO` contribute nothing and are skipped. Planes with tag `ONE` fold into the linear sum terms. When `same_col` is true and both affine transforms match, $A_j \mathbin{\&} A_k = A_k \mathbin{\&} A_j$ and $A_j \mathbin{\&} A_j = A_j$, so the kernel iterates only the upper triangle $k > j$ with weight $2 \cdot 2^{j+k}$ and adds the diagonal $j = k$ with weight $2^{2j}$.

Example: on 4-bit `quantity` and 4-bit `discount`, `SUM(quantity * discount)` over 1,024 filtered rows executes 16 `AND + POPCNT` sweeps over 128-byte planes with zero integer multiplications.

**Overflow and width cutoff.** The engine enables this path only when the expression planner proved no per-row `int64` overflow (`!step.check`), both operands are plain `BRW_CLS_I64` file columns (not biased `uint64`), and neither requires widening past `int64`. Inside `vp_dot_masked()`, if a block has `raw_a * raw_b > VP_DOT_MAX_PAIRS` (initially `96`, tuned by benchmark) or `w_a + w_b > 96`, that block falls back to `vp_decode_block` + scalar multiply-add so wide columns do not suffer quadratic slowdown.

### 4. Constant range comparisons (early-exit MSB-to-LSB)

For a closed range `[lo, hi]` with `lo <= hi` on block `b`:

1. If `hi < min[b]` or `lo > max[b]`, return all zeros immediately.
2. If `lo <= min[b]` and `max[b] <= hi`, return all ones (clipped to `count_b`) immediately.
3. Convert to residual bounds `r_lo = (lo <= min[b]) ? 0 : (uint64_t)lo - (uint64_t)min[b]` and `r_hi = (hi >= max[b]) ? vp_mask(w) : (uint64_t)hi - (uint64_t)min[b]`.
4. Track two masks per word across `p = 0 .. w - 1` (MSB to LSB):
   - `eq_lo`: rows equal to `r_lo` so far (strictly greater rows have already passed the lower bound).
   - `eq_hi`: rows equal to `r_hi` so far (strictly smaller rows have already passed the upper bound).
   - `pass`: rows still alive (not yet rejected by either bound).
   Update for each bit `bit = w - 1 - p`:
   - If bit `bit` of `r_lo` is `1`: `pass &= ~(eq_lo & ~plane)` (rows with `0` fall below `r_lo`).
   - If bit `bit` of `r_lo` is `0`: `eq_lo &= ~plane` (rows with `1` are now strictly above `r_lo`).
   - If bit `bit` of `r_hi` is `0`: `pass &= ~(eq_hi & plane)` (rows with `1` rise above `r_hi`).
   - If bit `bit` of `r_hi` is `1`: `eq_hi &= plane` (rows with `0` are now strictly below `r_hi`).
   - Stop reading lower planes for a word (or entire block) as soon as `(eq_lo | eq_hi) & pass == 0`.
5. Clip trailing bits above `count_b` to `0`.

Example: when `r_lo == r_hi` (equality test `x == c`), the algorithm collapses to `pass &= (bit ? plane : ~plane)` and stops as soon as `pass == 0`.

Note on `brw_num_mask` contract: when `sel` is non-empty for a block, `brw_num_mask` writes exact predicate bits for all rows in that block (not masked by `sel`); only blocks where `sel` is completely empty are skipped.

### 5. Exact `MEDIAN` and single-block radix `TOP-K`

**Single-block $O(w)$ radix `TOP-K` (`vp_select_topk_block`).** Start with `cand = sel` and remaining target count `rem = k`. Walk planes MSB-to-LSB (`p = 0 .. w - 1`). To select the largest `k` rows (`desc = true`), let `preferred = plane`; for the smallest `k` rows (`desc = false`), let `preferred = ~plane`:

- Count `c = popcount(cand & preferred)`.
- If `c >= rem`: all remaining winners lie in the preferred branch; set `cand &= preferred`.
- Otherwise: emit `cand & preferred` into `winners`, set `rem -= c`, and set `cand &= ~preferred`.

After at most `w` passes, `kth_val` is known exactly. If `include_ties` is `true` (used for multi-column `ORDER BY`), add all remaining `cand` rows to `winners`. Otherwise break ties deterministically by taking the lowest `rem` set bit positions from `cand`.

**Multi-block / multi-RG exact `MEDIAN`.** For scalar integer queries across `N` surviving non-null values, define target ranks `r1 = (N - 1) / 2` and `r2 = N / 2`:

1. Initialize global value bracket `[lo_val, hi_val]` from the block/RG bounds.
2. Perform MSB-to-LSB value-space binary search on `mid = lo_val + ((uint64_t)hi_val - (uint64_t)lo_val) / 2` (or bit-by-bit across `64` bits down to `0`, skipping leading equal bits).
3. In each iteration, count `total_le = sum popcount(cand & (x <= mid))` in parallel across all active row groups:
   - Blocks whose `[min, max]` lies entirely `<= mid` add `popcount(cand_b)` in O(1) without reading planes.
   - Blocks whose `min > mid` add `0` in O(1).
   - For `BITPLANE` (and `SCALE(BITPLANE)`) blocks straddling `mid`, `vp_count_le_block()` skips planes above `bit_length(r_lo ^ r_hi) - 1`, narrows `cand_b` in place, and exits early when `eq == 0`.
   - For other `I64` encodings (`BITPACK`, `RAW`, `DICT`, `RLE`, `SPARSE`, `SCALE`, `CONST`), packed range filtering counts matching rows without decoding.
4. Once `v1` is found: if `N` is odd or `total_le(v1) > r2`, then `v2 = v1`. Otherwise run one parallel pass to find `v2 = min { x > v1 }` (using $O(w)$ `vp_min_gt_block()` for `BITPLANE` blocks).
5. Unbias `uint64` if needed, compute `((double)v1 + (double)v2) * 0.5`, apply affine scale/offset, and divide by `10^scale` for decimals.

For float columns, calculated expressions, joins, or `BRW_Q_NO_BITPLANE`, the engine falls back to collecting surviving non-null values (mapping floats with `brw_x_order` and `-0.0 -> 0.0` so `NaN` is largest and `-0.0 == 0.0`) and running linear-time quickselect.

### 6. Two-column comparisons (`a < b`, `a == b`, ...)

For two `BITPLANE` blocks `A` and `B` of the same length with `base_a = min_a[b]`, `max_a = max_a[b]`, `base_b = min_b[b]`, `max_b = max_b[b]`:

1. **O(1) block-bound pruning.** If `max_a < min_b`, `min_a > max_b`, or `min_a == max_a == min_b == max_b`, the answer for all rows is settled without reading any plane.
2. **Equal bases (`base_a == base_b`).** Walk MSB-to-LSB for `p = 0 .. max(w_a, w_b) - 1` (treating out-of-range high planes as `0`). Maintain `eq = active` and `lt = 0`:
   - `diff = pa ^ pb`
   - `lt |= eq & (~pa & pb)`
   - `eq &= ~diff`
   - Exit early as soon as `eq == 0`.
3. **Differing bases (`base_a != base_b`).** Swap operands (and flip the operator) if `base_a < base_b` so that `base_a > base_b`. Let `D = (uint64_t)base_a - (uint64_t)base_b > 0`. Because step 1 already handled `min_a > max_b`, we have `base_a <= max_b = base_b + span_b`, which guarantees:

   $$0 < D \le \text{span}_b < 2^{w_b}$$

   So `D` fits in at most `w_b` bits without overflow. Comparing `base_a + r_a` against `base_b + r_b` reduces to comparing `r_a + D` against `r_b` bit-by-bit **LSB-to-MSB** across `W = max(w_a, w_b) <= 64` planes using a ripple carry `carry` and comparator state `(lt, eq)`:
   - `da = (k < 64) ? -((D >> k) & 1) : 0`
   - `s = pa ^ da ^ carry` (bit `k` of `r_a + D`)
   - `carry = (pa & da) | (carry & (pa ^ da))`
   - `gt_k = s & ~pb`, `lt_k = ~s & pb`, `eq_k = ~(s ^ pb)`
   - `lt = lt_k | (eq_k & lt)`
   - `eq = eq_k & eq`
   After bit `W - 1`, if `carry != 0`, `r_a + D >= 2^W > r_b`, so `lt = 0` and `eq = 0` for those rows (`gt = active`).

   This holds without overflow for every signed 64-bit pair, including `INT64_MIN` vs `INT64_MAX`.

4. **SQL NULL semantics on `NOT (a op b)`.** In `brw_ctest_mask()`, `NOT (a < b)` must return false (not true) when either `a` or `b` is null. The engine intersects `sel` with `valid_a & valid_b` first, then flips the comparison operator (`GT <-> LE`, `GE <-> LT`, `EQ <-> NE`).

Example: if `a` has `base_a = 10` and `r_a in [0, 3]`, and `b` has `base_b = 8` and `r_b in [0, 7]`, then `D = 2 <= 7 < 2^3`. The loop compares `r_a + 2` against `r_b` across 3 LSB-to-MSB bit-plane steps with zero unpacking and zero integer subtractions.

## Encoder heuristic and tradeoffs

`enc_num.c` considers `BRW_ENC_BITPLANE` for `BRW_CLS_I64` nodes when:

- `BRW_ENC_BITPLANE` is not disabled.
- The sampled average raw bit-width is `<= 16` (or the caller forced `BITPLANE`).
- The block is clean FOR (no DELTA mode).

Its scan cost in the cost model is `1.65`, slightly below `BITPACK` (`1.7`), because constant comparisons, filtered sums, dot products, medians, and two-column comparisons avoid unpacking.

**Structural kids stay horizontal.** The writer disables `BRW_ENC_BITPLANE` for `DICT` codes (`put_dict` `kid[0]`), `RLE` run ends (`put_rle` `kid[0]`), `SPARSE` positions (`put_sparse` `kid[0]`), and string offsets/codes in `src/node_str.c`. Those kids are always decoded sequentially into arrays or binary-searched, where horizontal `BITPACK` is faster. `BITPLANE` remains enabled for top-level `I64` columns and `SCALE` `kid[0]`.

**Tradeoffs:**
- Random single-row access (`take`) reads up to `w` separate 128-byte planes (one bit per plane) instead of one contiguous word. For `w <= 16` this stays in L1 cache; for wide random reads `vp_gather` switches to full-block decode once a block has enough requested rows (`max(16, 128 / max(1, w))`).
- `SUM(a * b)` is quadratic in raw plane counts (`raw_a * raw_b`), so wide columns fall back to decode+multiply at `VP_DOT_MAX_PAIRS`.
- `BRW_Q_NO_BITPLANE = 16` (`bitplane=False` in Python `File.query()`) disables the bit-plane query fast paths for ablation benchmarks.

## Verification and benchmarks

Planned verification:
- Standalone kernel unit and fuzz suite (`tests/c/test_bitplane.c`) under default build and ASan/UBSan across widths `0..64`, edge sizes `1..3073`, extreme `int64` values, injected `VP_PLANE_ONE` tags, and random masks.
- Full C test suite (`test_num` including corrupt-node fuzzing, `test_file`, `test_exec`, `test_scan`, `test_str`, `test_frames`, `test_pool`) and Python pytest suite (`tests/py/test_bitplane.py` against DuckDB across 1 and 8 threads).
- Benchmarks (`bench/bitplane.py`) comparing `BITPLANE`, horizontal `BITPACK` (`disable=["bitplane"]`), `bitplane=False`, and DuckDB on filtered/nullable `SUM`, `SUM(a * b)` (including TPC-H Q6), `SUM(x * x)`, exact `MEDIAN` (real Taxi and synthetic), filtered/unfiltered `TOP-K`, two-column `a < b` (including TPC-H Q12), full `scan`, and random `take`.

*(Measured benchmark tables and final verdict will be recorded here after implementation.)*
