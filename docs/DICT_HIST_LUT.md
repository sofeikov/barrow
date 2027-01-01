# Histogram-deferred dictionary aggregation and SIMD LUT evaluation

This document specifies how barrow lifts unary expressions onto dictionaries, defers dictionary aggregation through integer histograms, accelerates 2D `GROUP BY` over small dictionary pairs, and evaluates 4-bit codebooks with in-register SIMD lookup tables.

The design makes zero changes to the on-disk file format. Node layouts, checksums, and format versions stay unchanged. Existing `.brw` files benefit immediately on read.

## Problem and scope

When a query evaluates an expression over a `BRW_ENC_DICT` column, `src/exec_calc.c` currently decodes the column for every passing row and runs the expression step by step. Examples include `SUM(fare_amount * 1.08)`, `AVG(length(url))`, and `GROUP BY hour(ts)`. (The existing `measure()` helper caches string lengths only for a standalone `BYTES` or `CHARS` step, not for general expressions, aggregation deferral, or group keys.)

In addition, Decision #71 in `docs/DECISIONS.md` restricts `SUM(float)` inside one row group to a single thread so floating-point addition order stays deterministic across thread counts.

Dictionary codes lie in a small domain $c \in [0, D)$ with $D \le 65,536$. This design covers four optimizations over that domain:

1. **Homomorphic unary expression lifting** evaluates a pure single-column expression once per dictionary entry (plus one sentinel entry for SQL `NULL`).
2. **1D histogram-deferred aggregation** counts integer code frequencies during the row scan and computes one dot product at row-group end. This unlocks bit-deterministic multi-threaded float sums inside a row group.
3. **2D `GROUP BY` contingency matrix** counts `(group_code, value_code)` pairs for small pairs of dictionary columns and reduces each hit group in sorted code order.
4. **4-bit block codebooks and in-register SIMD LUT** evaluate 1..4-bit `BP_MODE_FOR` blocks without patches (both global $D \le 16$ and local 1,024-row 16-code windows inside large dictionaries) and 1-byte `RAW` blocks with $D \le 16$ using `vpshufb` / `vqtbl1q_u8`.

## Query switch

A new query flag turns off all dictionary-histogram, unary-lifting, and LUT paths for ablation measurements and differential testing:

- `include/barrow.h`: `#define BRW_Q_NO_DICT_HIST 16`
- `python/barrow/_lib.py`: `Q_NO_DICT_HIST = 16`
- `python/barrow/file.py`: `dict_hist: bool = True` keyword argument on `File.query()`. When `False`, it sets `BRW_Q_NO_DICT_HIST`.
- `src/exec.c`: `check_shape()` accepts `BRW_Q_NO_DICT_HIST` in `q->flags`.

## Homomorphic unary expression lifting

### Definition and compile-time detection

A calculated column `x_calc` is **unary over fact column `u`** when all of these hold:

1. It contains no `BRW_X_IF` step. (An `IF` step reads per-row predicate masks that can depend on other columns.)
2. It has at least one column reference (`BRW_X_COL`, or `BRW_X_BYTES` / `BRW_X_CHARS` with `e->col >= 0`).
3. Every column reference names the same `x_col` index `u`.
4. `x->col[u].joined == 0` and `x->col[u].calc == NULL`.

Example: `hour(ts)` compiles to `COL ts, TYPE l, IDIV 3600000000, MOD 24`. Every reference names `ts` and there is no `IF`, so `unary_col` equals the index of `ts`. By contrast, `fare + tip` references two columns, so `unary_col = -1`.

`add_column()` in `src/exec_calc.c` computes `k->unary_col` once at query compile time. Because `brw_x_calc()` flattens nested expressions into one `x_calc`, nested pure expressions over one column are automatically detected.

### Per-row-group dictionary evaluation

When `brw_x_open(w, c)` runs for a calculated column `c` with `k->unary_col >= 0`, it lifts `c` for the current row group if all of these hold:

- `!(x->q->flags & BRW_Q_NO_DICT_HIST)`
- `!w->is_full` (i.e., `late=True`)
- Source chunk `w->chunk[u]` has `root != NULL && root->enc == BRW_ENC_DICT`
- Dictionary size `D = nd->u.dict.size <= w->left`

For a lifted column, `brw_x_open()` evaluates $f$ on the $D + 1$ entries $D[0..D]$ in chunks of at most `VEC` (1,024) entries, reusing `w->stack` and `w->stack_flag`:

- Entries $0 \dots D - 1$ receive source value `D[c]` and source flag `0`.
- Entry $D$ is the **null sentinel**. It receives a dummy value (`0` or empty `brw_sv`) and source flag `NULL_ROW`.

Evaluating entry $D$ through the same step engine preserves exact SQL three-valued logic such as `NULL OR 1` (result `1`, `flag[D] == 0`), `NULL AND 0` (result `0`, `flag[D] == 0`), `NULL + 1` (`flag[D] == NULL_ROW`), and `CAST(NULL AS int32)` (`flag[D] == NULL_ROW`).

The lifted table `x_lifted` stores:

- `val[0..D]` (`uint64_t`) for numeric results (`X_I64` or `X_F64`), or `str[0..D]` (`brw_sv`) for `X_STR` results.
- `flag[0..D]` (`uint8_t`) holding `NULL_ROW`, `BAD_ROW`, `BAD_TYPE`, and `BAD_DATE`.
- `has_flag`: `true` if any `flag[0..D]` is nonzero.
- `has_err`: `true` if any `flag[c]` for `c in 0..D` has `(flag[c] & ~NULL_ROW) != 0 && !(flag[c] & NULL_ROW)`.

### Deferred error checking

During per-row-group lifting, evaluation **never** raises `BAD_ROW`, `BAD_TYPE`, or `BAD_DATE` eagerly. A dictionary often holds values for rows that the query predicate filters out.

Example: A `uint64` dictionary has entry `c = 5` equal to `UINT64_MAX`, and `WHERE id < 100` excludes every row with code `5`. Lifting records `BAD_ROW` in `flag[5]`. Because no passing row hits code `5`, the query succeeds. If a passing row does hit code `5`, the lookup or histogram reduction checks `flag[5]` and fails with the exact same error message as row-by-row evaluation.

The rule matches `check_flags()` in `src/exec_calc.c`: if `flag[c]` has `NULL_ROW` set, it is null and not an error.

### Lookup fast path and helper thread sharing

In `brw_x_ready(w, c, v)`, when `w->lifted[c]` is valid for the current row group (`rg_tag == w->rg + 1 && size > 0`):

1. Read source codes `code[0..n)` from `u` via `brw_x_codes(w, u, v, code)`.
2. If `w->chunk[u]->valid != NULL`, replace null row positions with sentinel code `D = size`.
3. For `X_F64` or `X_I64`, gather `out[i] = val[code[i]]`. When the source block is a 4-bit `BP_MODE_FOR` block without patches and without nulls in the block, `lut4_bp256_eval_u64()` may gather directly from the packed payload. For `X_STR`, gather `out[i] = str[code[i]]`.
4. If `has_flag` is `false`, set `w->flag[c] = NULL` and return `0`.
5. Otherwise, copy `w->flag_room[c][i] = flag[code[i]]` and OR `bad |= flag[code[i]] & NULL_ROW ? 0 : flag[code[i]]`. If `has_err && bad`, call `brw_x_report_flag(k, bad)` and return `-1`.

When `brw_x_calc_help(h, w)` prepares a helper worker `h` for `w`'s row group, it copies the read-only `w->lifted[0..ncols-1]` view structs into `h->lifted[0..ncols-1]`. Each worker keeps its own reusable allocations in a separate `w->lifted_room[0..ncols-1]` array (matching the `choice`/`choice_room` and `length`/`length_room` pattern in `src/exec.h`). Copying `w->lifted` never overwrites or leaks `h->lifted_room`, so a worker can switch between owner and helper across row groups with zero leaks or extra allocations. Helper threads only read `val`, `str`, and `flag` while the owner blocks inside `brw_share_late()`, so access is race-free.

When lifting evaluates `BRW_X_BYTES` or `BRW_X_CHARS`, it computes string lengths directly from `D[0..D-1]` inside the synthetic chunk evaluator and skips `measure()` so `read_lengths()` never touches `w->length[e->table]` or calls `brw_x_codes()`.

### String lifetime

For `X_STR` results, `str[c]` points either into the source dictionary's `nd->u.dict.sv` or into a query-lifetime `BRW_X_STR` constant. The source chunk stays open until `brw_x_done(w)` runs after all helper threads finish. `brw_x_str_fades()` already checks the source column recursively, so `S_MINS` and `S_MAXS` copy winning strings longer than 12 bytes into `w->best` or `w->keep`.

### Group key lifting

In `src/exec_group.c`, `brw_x_open_keys()` checks if a non-joined key column `key->col` has a valid lifted table `w->lifted[key->col]`. If so, it binds the `x_reader` directly to the source column's `kid[0]` codes:

- `r->src_col = lifted->src_col`
- `r->codes = w->chunk[r->src_col]->root->kid[0]`
- `r->size = lifted->size` (sentinel index is `D = lifted->size`)
- `r->val = lifted->val`, `r->sv = lifted->str`
- `r->flag = lifted->flag`, `r->has_err = lifted->has_err`
- `r->null = NULL` (do **not** reuse `r->null`, because `src/exec_distinct.c` treats `r->null && !key->joined` as an all-null chunk).

Example: For `GROUP BY hour(ts)` over a dictionary of 4,000 timestamps, `look_up_all()` caches `code -> group_id` in `r->map[0..4000]`. Passing rows read the code and index `r->map[code]` without evaluating `IDIV` or `MOD` per row.

When `brw_x_read_key()` reads a lifted key (`r->src_col >= 0`), it bypasses `brw_x_ready(w, key->col, v)` and `brw_x_nulls(w, key->col, v, ...)` because `w->flag[key->col]` is not populated:

1. Read codes from `r->src_col` via `brw_x_codes(w, r->src_col, v, w->code[k])`.
2. If `w->chunk[r->src_col]->valid != NULL`, overwrite null rows (from `w->chunk[r->src_col]->valid`) with sentinel code `r->size`.
3. If `r->has_err`, check `r->flag[code[i]]` on hit codes and report the first error.
4. For `look_up()` (single key or string key), test nullness as `(r->flag[c] & NULL_ROW) != 0` rather than `c == r->size`, because entry `D` can be non-null (for example `NULL OR 1`).
5. For multi-key `GROUP BY` and `COUNT(DISTINCT f(col))`, populate `raw->null` with positions where `(r->flag[code[i]] & NULL_ROW) != 0`.

## 1D histogram-deferred dictionary aggregation

### Eligibility

In `src/exec_agg.c`, an active aggregate input `in` (with `w->need[i] != NEED_NOTHING`) qualifies for 1D histogram deferral in a row group when all of these hold:

- `x->nkeys == 0`
- `x->ndistinct == 0` (when `x->ndistinct > 0`, `brw_x_distinct()` must still walk rows per vector)
- `!brw_x_is_staged(x)` (no multi-row join walks or post-join `where` checks)
- `!w->is_full` (`late=True`)
- `!(x->q->flags & BRW_Q_NO_DICT_HIST)`
- The input is either:
  - a plain fact `BRW_ENC_DICT` column (`!calc && !joined && root && root->enc == BRW_ENC_DICT`), or
  - a lifted unary `x_calc` over a plain fact `BRW_ENC_DICT` column (`w->lifted[in->col].rg_tag == w->rg + 1 && w->lifted[in->col].size > 0`).
- Either:
  - `D <= 8192 && w->left >= 2 * D`, or
  - `kid[0]->enc == BRW_ENC_RLE || kid[0]->enc == BRW_ENC_SPARSE`.

For unfiltered non-null `S_SUM64`, `S_SUM128`, `S_MIN`, `S_MAX`, `S_MINS`, `S_MAXS`, and `S_COUNT` on plain columns, `whole_column()` in `src/exec_agg.c` runs first and settles those slots directly from footer zone maps or `brw_num_sum()`. Histogram deferral handles filtered queries, `S_SUMF`, `S_MIN`/`S_MAX` on floats, nullable columns, and lifted expressions.

### Tallying the histogram

Allocate a `uint32_t` histogram of length `D + 1` (zeroed once per row group per participating worker). A row group has at most `BRW_MAX_RG = 2^24` rows, so `uint32_t` counts never overflow.

For each block `b` in the worker's range:

1. Obtain the passing row mask `sel` (all ones if `w->all`, otherwise `w->mask + b * BRW_BLOCK_WORDS`). Skip empty blocks.
2. Let `count = brw_block_len(w->rows, b)` and `valid = src_chunk->valid ? src_chunk->valid + b * BRW_BLOCK_WORDS : NULL`.
3. Compute the non-null passing mask `keep[w] = sel[w] & valid[w]` (masking unused high bits in the tail word). Accumulate the null count:
   `hist[D] += __builtin_popcountll(sel[w] & ~valid[w]);`
   If `valid == NULL`, `keep` equals `sel` and no nulls are added.
4. Tally codes for rows set in `keep`:
   - If `kid[0]` is `BRW_ENC_RLE` or `BRW_ENC_SPARSE`, walk runs (or fill + exceptions) and add the `keep` popcount over each run's `[start, end)` directly into `hist[code]`.
   - If `kid[0]` is a `BRW_ENC_BITPACK` `BP_MODE_FOR` block without patches and `width in 1..4` and the active slot is an exact integer `S_SUM64`/`S_SUM128` whose block values `val[base + r]` satisfy `(uint64_t)(max_val - min_val) <= 255` (computed with unsigned 64-bit subtraction to avoid signed overflow), `lut4_bp256_sum_u8_masked()` can sum the block directly as `(brw_i128)(int64_t)min_val * (brw_i128)kept_count + offset_sum`.
   - If `kid[0]` is `BRW_ENC_CONST`, add `keep` popcount to `hist[base]`.
   - Otherwise, decode block codes to `uint8_t` (when `D <= 256`) or `uint16_t` (when `D <= 65536`) and call `dict_hist_u8_masked()` or `dict_hist_u16_masked()`.

For small dictionaries (`D <= 1024`), the histogram kernels use 4-way banked `uint32_t` arrays (four lanes per code, merged at the end of the call). This breaks the loop-carried store-to-load forwarding stall noted in `src/node_num.c:1554` when codes repeat back to back. For `D = 1024`, four banks take 16 KB and fit in L1 data cache.

Example: On NYC Taxi (`total_amount` is `DICT` with ~3,000 entries for 131,072 rows), `SELECT SUM(total_amount) WHERE passenger_count > 1` replaces per-row float loads and additions with integer increments into a 12 KB array plus one pass over 3,000 entries.

### Exact dot-product reduction

After all counts for the row group are summed into `hist[0..D]`, the owner reduces every active slot for input `in` in strictly increasing code order `c = 0..D - 1`:

1. **Always skip `hist[c] == 0`.** Never multiply `0.0 * val[c]`, because IEEE 754 yields `NaN` for `0.0 * Inf` and `0.0 * NaN`.
2. If the input is lifted and `has_err`, check `flag[c] & ~NULL_ROW` (when `!(flag[c] & NULL_ROW)`). Report the error immediately on the first hit bad code.
3. For lifted inputs, if `flag && (flag[c] & NULL_ROW)`, skip entry `c` (it is SQL `NULL`).
4. Update each active slot of input `in`:
   - `S_COUNT`: `count += hist[c]`.
   - `S_SUM64`: accumulate `(brw_i128)(int64_t)val[c] * (brw_i128)hist[c]` into `sum128`, then add `(uint64_t)sum128` to the slot. (Using 128-bit accumulation avoids signed overflow UB if intermediate terms cancel.)
   - `S_SUM128`: add `(brw_i128)(int64_t)val[c] * (brw_i128)hist[c]`. For `BRW_XF_U64` plain columns, `val[c]` remains biased (`u64 ^ 2^63`); `S_COUNT` tracks non-null rows so `int_sum()` unbiases the final sum exactly.
   - `S_SUMF`: convert `double d = is_f32 ? (double)brw_bits_f32(val[c]) : brw_bits_f64(val[c])` (where `is_f32 = !col->calc && col->type->xform == BRW_XF_F32`; lifted `x_calc` values are already promoted to `f64`), then add `(double)hist[c] * d` to `double sum`. (Starting `sum` at `+0.0` matches `exec_agg.c` where states are zero-initialized.)
   - `S_MIN` / `S_MAX`: for `X_F64` or plain `BRW_XF_F32` (`!col->calc && col->type->xform == BRW_XF_F32`), convert to `f64` bits and map through `brw_x_order()`. Compare as signed `int64_t`. For `X_I64` (including biased `BRW_XF_U64`), compare `(int64_t)val[c]`.
   - `S_MINS` / `S_MAXS`: compare `sv[c]` with `brw_sv_cmp()`. (For plain `DICT` strings, entries are sorted, so the smallest hit `c` is `MIN` and the largest hit `c` is `MAX`.) Copy a winning view longer than 12 bytes into `w->keep` if `brw_x_str_fades(w, src_col)`.
5. Handle sentinel entry `c = D`:
   - If the input is a plain `DICT` column, `hist[D]` counts NULLs and is ignored for all slots.
   - If the input is a lifted `x_calc` and `hist[D] > 0 && !(flag[D] & NULL_ROW)`, check `flag[D]` for errors and apply step 4 to entry `D`.

### Multi-threaded float determinism

Decision #71 kept `SUM(float)` single-threaded inside a row group because row-order float addition is not associative. Integer histogram counting **is** associative and commutative.

When every active `S_SUMF` slot in a row group uses histogram deferral (and all other active slots also use histogram deferral), `brw_x_scalar()` dispatches a per-row-group `hist_job` through `brw_share_late()` over the row group's blocks:

1. Each thread obtains its worker struct via `brw_x_helper(owner, worker, NULL)` and records `job.used[worker] = 1`.
2. On the first piece of a new task (`h->hist_task != owner->task + 1`), worker `h` zeroes its reusable `h->hist_buf[i]` buffers.
3. Each thread tallies its assigned blocks into its own `h->hist_buf[i]`. No locks or atomics touch the histograms.
4. `brw_share_late()` joins all participating threads before returning.
5. The owner sums `hist_buf[i][c]` across all workers where `job.used[k] == 1` into `owner->hist_buf[i][c]`.
6. The owner runs the sorted dot-product reduction over `c = 0..D - 1` (plus `D` if applicable) and writes the result into `x->total[s][w->task]`.

Because the summed integer histogram `hist[0..D]` is identical regardless of how blocks were split across threads, the floating-point sum is **bit-identical across 1, 2, 4, and 8 threads**.

## 2D `GROUP BY` contingency matrix

### Eligibility

In `src/exec_group.c`, a row group qualifies for 2D contingency-matrix aggregation when all of these hold:

- `x->nkeys == 1`
- `x->ndistinct == 0`
- `!brw_x_is_staged(x)`
- `!w->is_full` (`late=True`)
- `!(x->q->flags & BRW_Q_NO_DICT_HIST)`
- Key `0` is a plain fact `BRW_ENC_DICT` column or a lifted unary `x_calc` over one, with extended cardinality `G' = G + 1` (entries `0..G-1` plus null sentinel `G`).
- Every active aggregate input `i` (`w->need[i] != NEED_NOTHING`) is a plain fact `BRW_ENC_DICT` column or a lifted unary `x_calc` over one, with extended cardinality `D'_i = D_i + 1`.
- For every active input `i`: `G' * D'_i <= 16384`.
- Total matrix memory across all active inputs (plus a `uint32_t row_count[G']` array if `x->count_rows` and no input exists) is at most 64 KB (`sum_i G' * D'_i * 4 <= 65536`).
- `w->left >= 2 * G' * max_i(D'_i)`.

Example: `SELECT payment_type, SUM(total_amount), AVG(tip_amount) FROM taxi GROUP BY payment_type` has `G = 5` (`G' = 6`). If `total_amount` has `D = 1,200` and `tip_amount` has `D = 900`, then `6 * 1201 = 7,206 <= 16,384`, `6 * 901 = 5,406 <= 16,384`, and total memory is `4 * (7206 + 5406) = 50,448 B <= 64 KB`.

### Tallying and parallel execution

Each active input `i` has a flat row-major matrix `H_i[g * D'_i + c]` (`uint32_t`). If `x->count_rows` is true and there are no active inputs, a 1D array `row_count[G']` suffices.

For each block `b`:

1. Read key codes `gk[0..n)` from key `0`'s source `kid[0]`, mapping key nulls to sentinel `G`.
2. For each active input `i`, read value codes `vc[0..n)` from input `i`'s source `kid[0]`, mapping input nulls to sentinel `D_i`.
3. For every passing row `r` in the block (`keep` bit set in `sel`), increment `H_i[gk[r] * D'_i + vc[r]]++`. (When `x->count_rows` is true and there are no active inputs, increment `row_count[gk[r]]++`.)

Because all matrix updates are integer increments, multiple threads run in parallel inside one row group via `brw_share_late()` **even when `x->ordered` (`S_SUMF`) is active**. Each worker writes to its own `hist_buf` matrix indexed by `worker`, and the owner sums the integer matrices after `brw_share_late()` joins.

### Reduction and group insertion

After summing matrices across workers, the owner processes local key codes `g` in strictly increasing order `0..G - 1`, then sentinel `G`. In `brw_x_group()`, the 2D matrix path runs before (in place of) `find_segments()` whenever eligible. When `!x->ordered`, the owner updates `w->g.use.asked += w->left` and calls `set_aside_if_large(w)` before inserting groups so `w->g` stays bounded across row groups with disjoint keys.

1. Check whether key code `g` was hit (sum of `H_0[g * D'_0 + c]` over `c = 0..D'_0 - 1` is nonzero, or `row_count[g] > 0`). Skip unhit `g`.
2. If key `0` is lifted and `has_err`, check `key_lifted->flag[g]` for non-NULL errors.
3. Map `g` to its group ID `gid` in `w->g` via `look_up()` (so lifted keys such as `hour(ts)` that collide on the same output value merge into one group ID, and `NULL` / `-0.0` / `NaN` follow exact key semantics).
4. Reduce each active input `i` row `H_i[g * D'_i .. g * D'_i + D'_i - 1]` using the exact same sorted dot-product rules as 1D deferral (skipping zero counts, checking hit error flags, preserving `BRW_XF_U64` bias, plain `BRW_XF_F32` promotion, `brw_x_order`, and `S_MINS`/`S_MAXS` string lifetime).
5. If `x->count_rows`, add `row_count[g]` (when there are no active inputs) or `sum_{c=0}^{D_0} H_0[g * D'_0 + c]` (including sentinel `c = D_0`) to slot `0`.

When `x->ordered` is active, the owner emits **one** per-row-group run (`order = (uint64_t)w->rg << 32 | w->rg_runs++`) and clears `w->g`. Because the matrices are summed as integers and reduced in sorted `(g, c)` order, every `GROUP BY` float sum is **bit-identical across 1, 2, 4, and 8 threads**.

## 4-bit block codebooks and in-register SIMD LUT

### Eligible blocks

Existing `BRW_ENC_DICT` `kid[0]` nodes already expose two 4-bit-friendly encodings without changing the file format:

1. **Packed 1..4-bit FOR blocks:** `kid[0]->enc == BRW_ENC_BITPACK` where for block `b`:
   - `bp->modes[b] == BP_MODE_FOR`
   - `bp->patch_ends[b + 1] == bp->patch_ends[b]` (zero patches)
   - `bp->widths[b] >= 1 && bp->widths[b] <= 4`
   Every residual `r[i]` is in `[0, (1 << w) - 1] ⊆ [0, 15]`, and `code[i] = base + r[i]` where `base = bp->bases[b]`. This matches **both** global low-cardinality dictionaries ($D \le 16$) **and** local 1,024-row windows inside large dictionaries where a single block spans at most 16 consecutive codes.
2. **1-byte `RAW` codes:** `kid[0]->enc == BRW_ENC_RAW && kid[0]->u.raw.width == 1` with $D \le 16$ (or a block whose base and span fit in 16 entries).

**Bounds safety:** Callers must pass a 16-entry `lut[16]`. When `D < 16` or `base + 16 > D`, the caller copies the valid `min(16, D - base)` entries into a zero-padded stack array of length 16 before calling `lut4_*`. For `lut4_bp256_sum_u8_masked()` and `lut4_bp256_eval_u64()` with `n <= 256 * groups`, implementations must not read past `brw_words(n)` in `mask` or write past index `n - 1` in `out` on partial tail blocks.

### SIMD implementations

`src/kernels/_lut4.c` provides three paths sharing one exact contract:

- **ARM64 NEON:** `vqtbl1q_u8` for 1-byte lookups (16 entries in one register), `vqtbl4q_u8` / lane-split `vqtbl1q_u8` for wider elements, and `vpadalq_u8` / widening adds for masked `u8` sums.
- **x86-64 AVX2:** `_mm256_shuffle_epi8` (`vpshufb`) for parallel 16-entry lookups in both 128-bit lanes and `_mm256_sad_epu8` (`vpsadbw` against zero) for horizontal byte sums. Runtime dispatch uses `__builtin_cpu_supports("avx2")`, warmed up once in `at_load()` in `src/util.c` to avoid first-call data races across threads.
- **Portable C11:** plain scalar loops, used on other architectures and whenever `lut4_force_portable != 0` (for differential testing).

## C API contract

### `src/exec.h`

```c
/* Flags of a calculated value (moved from exec_calc.c). */
#define NULL_ROW 1
#define BAD_ROW  2
#define BAD_TYPE 4
#define BAD_DATE 8

/* Added to x_calc: */
int unary_col;              /* >= 0: single plain fact x_col index; -1 otherwise */

/* Per-worker reusable storage for lifted dictionary tables (indexed by x_col). */
typedef struct {
    size_t cap;             /* allocated entries (0 or >= D + 1) */
    uint64_t *val;          /* capacity `cap` for X_I64 / X_F64 */
    brw_sv *str;            /* capacity `cap` for X_STR */
    uint8_t *flag;          /* capacity `cap` (NULL_ROW | BAD_*) */
} x_lifted_room;

/* Active read-only view of a lifted dictionary table for the current RG (indexed by x_col).
 * Helpers copy this struct from the owner in brw_x_calc_help() without touching lifted_room. */
typedef struct {
    uint32_t rg_tag;        /* w->rg + 1 when valid for current RG; 0 otherwise */
    uint32_t size;          /* source D (entries 0..D-1, sentinel at index D); 0 = not lifted */
    int src_col;            /* index of plain fact x_col in x->col */
    bool has_flag;          /* true if any flag[0..D] != 0 */
    bool has_err;           /* true if any flag[0..D] has non-NULL error bit */
    const uint64_t *val;    /* points into owner's lifted_room[c].val */
    const brw_sv *str;      /* points into owner's lifted_room[c].str */
    const uint8_t *flag;    /* points into owner's lifted_room[c].flag */
} x_lifted;

/* Added to x_reader: */
int src_col;                /* >= 0: lifted unary calc reading codes from x->col[src_col]; -1: plain */
const uint8_t *flag;        /* lifted: flags for entries 0..size, or NULL */
bool has_err;               /* lifted: true if any flag[0..size] has non-NULL error bit */

/* Added to x_worker: */
x_lifted *lifted;           /* length x->ncols (read-only view, copied into helpers) */
x_lifted_room *lifted_room; /* length x->ncols (owned reusable allocations, freed in free_worker) */
uint32_t **hist_buf;        /* reusable integer histogram buffers for 1D/2D deferral */
size_t *hist_cap;           /* capacity in uint32_t elements of each hist_buf[i] */
size_t hist_n;              /* length of hist_buf and hist_cap */
size_t hist_task;           /* w->task + 1 for which hist_buf was last zeroed */

/* Prototypes added to exec.c / exec_calc.c declarations: */
/* Exported from static helper() in src/exec.c:1060. */
x_worker *brw_x_helper(const x_worker *w, int number, int (*begin)(x_worker *));
int brw_x_report_flag(const x_calc *k, uint8_t bad);
int brw_x_check_flags(const x_calc *k, const uint8_t *flag, size_t n);
```

### `src/kernels/_lut4.h`

```c
#ifndef HOTKERNELS_LUT4_H
#define HOTKERNELS_LUT4_H

#include <stddef.h>
#include <stdint.h>

void lut4_eval_u8(const uint8_t *codes, const uint8_t lut[16], uint8_t *out, size_t n);
void lut4_eval_u16(const uint8_t *codes, const uint16_t lut[16], uint16_t *out, size_t n);
void lut4_eval_u32(const uint8_t *codes, const uint32_t lut[16], uint32_t *out, size_t n);
void lut4_eval_u64(const uint8_t *codes, const uint64_t lut[16], uint64_t *out, size_t n);
void lut4_eval_bitmask(const uint8_t *codes, const uint8_t bool_lut[16], uint64_t *words, size_t n);
uint64_t lut4_sum_u8_masked(const uint8_t *codes, const uint8_t lut[16], const uint64_t *mask, size_t n);

void lut4_bp256_unpack4(const uint8_t *src, unsigned width, size_t groups, uint8_t *out);
uint64_t lut4_bp256_sum_u8_masked(const uint8_t *src, unsigned width, size_t groups,
                                  const uint8_t lut[16], const uint64_t *mask, size_t n);
void lut4_bp256_eval_u64(const uint8_t *src, unsigned width, size_t groups,
                         const uint64_t lut[16], uint64_t *out, size_t n);

void dict_hist_u8(const uint8_t *codes, size_t n, uint32_t *hist, size_t n_codes);
void dict_hist_u16(const uint16_t *codes, size_t n, uint32_t *hist, size_t n_codes);
void dict_hist_u32(const uint32_t *codes, size_t n, uint32_t *hist, size_t n_codes);
void dict_hist_u8_masked(const uint8_t *codes, const uint64_t *mask, size_t n,
                         uint32_t *hist, size_t n_codes);
void dict_hist_u16_masked(const uint16_t *codes, const uint64_t *mask, size_t n,
                          uint32_t *hist, size_t n_codes);

extern int lut4_force_portable;
int lut4_have_simd(void);

#endif
```

## Tradeoffs and edge cases

- **Floating-point rounding difference vs. row order:** Summing $\sum_{c=0}^{D-1} \text{hist}[c] \cdot v[c]$ produces a different rounding order than row-by-row addition. On typical datasets it has smaller rounding drift because fewer additions occur and values are grouped by magnitude. It is bit-deterministic across 1..8 threads.
- **Unseen `NaN`, `+Inf`, `-Inf`, and `-0.0`:** Skipping `hist[c] == 0` guarantees unhit `NaN` or `Inf` dictionary entries never enter the sum.
- **Unseen invalid entries:** Deferring `BAD_ROW`, `BAD_TYPE`, and `BAD_DATE` until a passing row hits entry `c` preserves exact error semantics of filtered expressions.
- **`BRW_XF_U64` values above `INT64_MAX`:** Plain `DICT` sums stay biased in `S_SUM128`, and `S_COUNT` records non-null rows so `int_sum()` unbiases exactly. Inside `x_calc`, `BRW_X_COL` performs the same bias XOR and `BAD_ROW` check as row-by-row evaluation.
- **`BRW_XF_F32` promotion:** Values are promoted to `double` before multiplying by `hist[c]` for `S_SUMF` or ordering via `brw_x_order()` for `S_MIN`/`S_MAX`.
- **Decimal128 sums:** Decimals are stored as scaled `int64_t` values and accumulated in `brw_i128` (`S_SUM128`).
- **Sparse filters:** When `w->left < 2 * D`, histogram deferral is skipped (except for `RLE`/`SPARSE` code streams) so the engine avoids allocating and scanning a mostly empty histogram.
- **Memory limit on 2D matrices:** Capping total matrix memory at 64 KB keeps hot matrices inside L1/L2 cache per worker and prevents blowup when multiple large dictionaries are aggregated together.
- **Short last blocks and partial tail groups:** Masked histogram and `lut4_bp256_*` calls receive the exact row count `n` and mask tail bits past `n` so zero-padding in the final group is never counted.
- **`late=False` (`NO_LATE`) and `dict_hist=False` (`NO_DICT_HIST`):** Both bypass lifting, histogram deferral, and 2D matrices cleanly.
- **Lifted `BRW_X_IF`:** Excluded at compile time because predicates can reference other columns.

## Verification and benchmark plan

1. **Kernel unit tests (`tests/c/test_lut4.c`):** Compare NEON (ARM64) and AVX2 (x86-64) against `lut4_force_portable = 1` across `width = 1..4`, partial tails, empty masks, dense/sparse masks, `n_codes = 1..8192`, and all `lut4_*` / `dict_hist_*` functions under normal builds and ASan/UBSan.
2. **Query correctness tests (`tests/py/test_dict_hist_lut.py`):**
   - Bit-exactness across `threads = 1, 2, 4, 8` on float `SUM`/`AVG`, unary expressions (`fare * 1.08`, `fare * 1.08 + 2.5`, `hour(ts)`, `length(url)`, `byte_length(url)`), 2D `GROUP BY` matrix queries, `GROUP BY hour(ts)` / `GROUP BY length(url)`, and `COUNT(DISTINCT f(col))`.
   - Edge cases: NULLs in key and/or value, all-NULL row groups, `NaN`, `+Inf`, `-Inf`, `-0.0`, `float32`, `uint64 > INT64_MAX`, `decimal128`, unhit overflow/bad-type/bad-date dict entries (must not error when filtered out; must error when hit), `NULL OR 1` and `NULL AND 0`, 4-bit blocks (`D <= 16`, `w = 1..4`, partial tail blocks, `base > 0` local windows inside large `DICT`), `RLE`/`SPARSE` dict codes, and `dict_hist=True` vs `dict_hist=False` parity against DuckDB.
3. **Full test suite:** `make -j4 test-c`, `make -j4 asan`, and `make test-py` on Apple M1 Pro (ARM64 NEON), plus `make -j8 test-c && make -j8 asan` on x86-64 AVX2.
4. **Benchmarks (`bench/dict_hist_lut.py`, `bench/ablation.py switches`):**
   - 1T and 8T timings for `dict_hist=True` vs `dict_hist=False` vs DuckDB on NYC Taxi and ClickBench.
   - `test_lut4 bench` microbenchmarks on ARM64 NEON and x86-64 AVX2.
   - Regression check across the 42-query ablation suite.

## Measured results

### 4-bit SIMD LUT microbenchmarks (`test_lut4 bench`, `n = 1,024`, `200,000` iterations)

Values show SIMD throughput, portable C11 throughput, and speedup (GB/s). Histogram rows show GB/s and Gelem/s.

| Kernel | Apple M1 Pro NEON | x86-64 AVX2 |
|---|---:|---:|
| `lut4_eval_u8` | 123.45 / 6.75 (**18.29x**) | 127.72 / 8.62 (**14.81x**) |
| `lut4_eval_u16` | 70.46 / 10.11 (**6.97x**) | 149.85 / 15.44 (**9.70x**) |
| `lut4_eval_u32` | 56.94 / 16.95 (**3.36x**) | 67.37 / 25.75 (**2.62x**) |
| `lut4_eval_u64` | 50.82 / 30.42 (**1.67x**) | 85.47 / 46.31 (**1.85x**) |
| `lut4_eval_bitmask` | 48.59 / 2.37 (**20.47x**) | 116.47 / 1.93 (**60.33x**) |
| `lut4_sum_u8_unmasked` | 56.39 / 4.36 (**12.92x**) | 97.85 / 5.11 (**19.15x**) |
| `lut4_sum_u8_masked_50pct` | 28.55 / 3.05 (**9.36x**) | 49.91 / 5.66 (**8.81x**) |
| `lut4_bp256_unpack4_w4` | 101.22 / 7.50 (**13.50x**) | 112.28 / 30.32 (**3.70x**) |
| `lut4_bp256_sum_u8_w4_unmask` | 14.31 / 1.09 (**13.08x**) | 41.62 / 1.86 (**22.41x**) |
| `lut4_bp256_sum_u8_w4_50pct` | 12.70 / 1.15 (**11.01x**) | 22.54 / 2.54 (**8.86x**) |
| `lut4_bp256_eval_u64_w4` | 39.17 / 15.98 (**2.45x**) | 78.85 / 27.86 (**2.83x**) |
| `dict_hist_u8 (256)` | 2.51 GB/s (2.51 Gelem/s) | 4.62 GB/s (4.62 Gelem/s) |
| `dict_hist_u16 (597)` | 6.03 GB/s (3.02 Gelem/s) | 8.23 GB/s (4.11 Gelem/s) |
| `dict_hist_u16m (597, 50%)` | 4.43 GB/s (2.21 Gelem/s) | 4.44 GB/s (2.22 Gelem/s) |

### End-to-end queries (Apple M1 Pro, `dict_hist=True` vs `dict_hist=False` vs DuckDB)

Full results live in `bench/results/dict_hist_lut.json`. Min times in ms; 25-round recheck values are marked with `*`.

| Query | Threads | `dict_hist=True` | `dict_hist=False` | Speedup | DuckDB | vs DuckDB |
|---|---:|---:|---:|---:|---:|---:|
| `taxi sum_fare_x108` | 1T | 6.78* | 8.93* | **1.32x** | 28.67 | 4.15x |
| `taxi sum_fare_x108` | 8T | 1.21* | 1.59* | **1.32x** | 6.03 | 4.43x |
| `taxi sum_fare_x108_filt` | 1T | 8.67 | 12.00 | **1.38x** | 30.85 | 3.56x |
| `taxi sum_fare_x108_filt` | 8T | 1.70* | 2.19* | **1.29x** | 8.42 | 3.25x |
| `taxi sum_total` | 1T | 7.36* | 7.41* | 1.01x | 25.50 | 3.43x |
| `taxi sum_total` | 8T | 1.27* | 1.27* | 1.01x | 5.07 | 2.81x |
| `taxi sum_total_filt` | 1T | 9.93 | 11.30 | **1.14x** | 28.61 | 2.88x |
| `taxi gb_pay_total_fare_tip` | 1T | 55.51 | 55.69 | 1.00x | 161.58 | 2.91x |
| `taxi gb_pay_total_fare_tip` | 8T | 9.09 | 8.88 | 0.98x | 29.62 | 3.26x |
| `taxi gb_pay_expr` | 1T | 30.06* | 30.00* | 1.00x | 109.01 | 3.61x |
| `hits avg_len_url` | 1T | 33.49* | 32.37* | 0.97x | 91.52 | 2.71x |
| `hits sum_bytelen_url` | 1T | 14.36* | 13.54* | 0.94x | 63.10 | 4.02x |
| `hits gb_hour_et` | 1T | 6.25 | 6.09 | 0.97x | 17.66 | 2.82x |
| `hits gb_hour_et` | 8T | 1.24 | 1.30 | 1.05x | 4.48 | 3.61x |

Note: on `taxi sum_total_filt` (8T), `dict_hist=True` measured 4.14 vs 3.88 ms (0.94x), and on `taxi gb_pay_expr` (8T, binary expression, not lifted), 25-round medians were 9.75 vs 9.05 ms (0.93x, noisy). On ClickBench, `EventTime` and `IsRefresh` are not `DICT`, and `AdvEngineID` and `ResolutionWidth` are `rle(dict)`, not root `DICT`.

### 42-query ablation suite (`bench/ablation.py switches`, 1T)

- `taxi5`: **1.22x faster** (`0.166` vs `0.203 ms`).
- `cb37`: **1.14x faster** (`3.65` vs `4.15 ms`).
- `cb03`: **1.00x** on 25-round recheck (`0.36` vs `0.36 ms`).
- `sens2`: **1.01x** on 25-round recheck (`0.26` vs `0.27 ms`).
- `sens3`: **0.95x median / 0.83x min** on 25-round recheck (`1.94` vs `1.84 ms` median, noisy).
- All other 35 queries are within ±5% (between `0.96x` and `1.04x`).

## Verdict

The design delivers clear end-to-end wins where unary dictionary expressions or filtered dictionary sums apply, large SIMD kernel speedups on both ARM64 NEON and x86-64 AVX2, and bit-deterministic multi-threaded floating-point sums across 1 to 8 threads:

- **Strong wins:** `taxi sum_fare_x108` runs **1.32x faster** at 1T and 8T, `taxi sum_fare_x108_filt` runs **1.38x faster** at 1T (**1.29x** at 8T), `taxi sum_total_filt` runs **1.14x faster** at 1T, `taxi5` runs **1.22x faster**, and `cb37` runs **1.14x faster**. The 4-bit LUT kernels reach **13x to 60x** over portable C11 on 1-byte lookups, bitmasks, and masked 4-bit sums.
- **Parity:** Unfiltered `taxi sum_total` (1.01x) and `taxi gb_pay_total_fare_tip` (1.00x 1T / 0.98x 8T) match the baseline after tiered banking removed small-block bank zeroing overhead.
- **Honest shortfall:** `hits.URL` has `D = 22,577` entries per row group. `lift_calc()` runs per row group instead of the simpler `measure()` path, making `hits avg_len_url` 3% slower (0.97x) and `hits sum_bytelen_url` 6% slower (0.94x) at 1T. A small follow-up can keep `measure()` for standalone `BYTES`/`CHARS` steps when `D > 8,192`.
- **Verification:** All C tests (8/8), ASan/UBSan tests (8/8), x86-64 AVX2 C + ASan/LSan tests (8/8, zero compiler warnings in modified files), 739 existing Python tests, and 9 new `tests/py/test_dict_hist_lut.py` tests pass.
