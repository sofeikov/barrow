BENCHMARK REVIEW

All numbers are provisional. Other agents were running, with a load average of 5 to 20. Everything below was reproduced on this machine unless marked "from the code".

**VERDICT**
- The table is not faked. I found no unfair setting that explains it, and the lead survives every correction I made.
- "Beats DuckDB on all 26 queries" is still misleading. It depends on four choices: the query list, a warm page cache, a warm handle that keeps decompressed data, and data in a favourable order.
- I found losses for each of the first, second and fourth. With a fresh handle, barrow still won all 26 of the original queries.

## 1. Findings, worst first

**F1. Misleading claim: the query list was picked by what the engine can do.** (`bench/queries.py`, SKIPPED)
- barrow cannot express 17 of the 43 ClickBench queries:
  - Q4, 5, 8-11, 13, 22: count(distinct)
  - Q18, 42: parts of a time
  - Q27, 28: length, HAVING, regexp
  - Q39: CASE
  - Q23-26: ORDER BY without GROUP BY
- The old SKIPPED text was wrong. It called Q13 (count distinct) and Q29 (90 sums) "close to one in the list, or trivial". barrow loses Q29 by 7x on 1 thread.
- I added the expressible queries that were missing (cb31, 35, 37, 38, 40, 41, and Q29 as adv1) and corrected the text. cb40 is a tie or small loss: fresh 7.0 ms, DuckDB file 6.1 ms (1 thread).

**F2. Misleading and slow: with a cold page cache, barrow loses or ties about half the time.** (`src/file.c:163` and `:326`, no `madvise`)
- `bench/cold.py` drops the file from the page cache before each round and checks with `mincore` that 0% is left. 8 threads, best of 5, ms:

| query | barrow | DuckDB file |
|---|---|---|
| sens4 | 44.0 | 17.2 |
| taxi4 | 16.4 | 9.9 |
| taxi1 | 40.8 | 27.5 |
| taxi2 | 39.7 | 33.0 |
| cb33 | 59.9 | 51.0 |
| cb20 | 42.5 | 38.9 |

- barrow won 7 of 14 by more than 10%, lost 4 by more than 10%, and 3 were within 10%.
- Likely cause: `mmap` page faults, against DuckDB's large reads.
- Fix, tested on a copy in `build/benchrev/patched`: in `open_chunk`, before parsing, call `madvise(page-aligned start of the chunk, length, MADV_WILLNEED)`.
- With the fix barrow won all 14 (sens4 11.1 ms, taxi4 5.4, cb20 17.2, cb33 25.9). It cost 2 to 3% on fresh queries with a warm page cache.
- I recommend this before the report. The patch hard-codes 16 KB pages; use `sysconf` instead.

**F3. Memory: a file handle never gives memory back.** (`brw_file_chunk` in `src/file.c`, also used by `src/scan.c:380, 491, 952`)
- Streaming all of hits with `f.scan().reader()`, dropping each batch at once, leaves 927 MB on the heap for a 231 MB file. The highest value I saw on the way was 1,246 MB. `drop_cache()` frees it.
- So a scan of a table larger than memory will run out of memory (from the code; I did not run one).
- Kept after one query, barrow against DuckDB's buffer pool:

| query | barrow MB | DuckDB MB |
|---|---|---|
| cb20, cb33 | 225 | 66 |
| cb36 | 141 | 25 |
| adv8 | 583 | 158 |
| adv9 | 914 | 261 |
| all queries in turn | 1,180-1,206 | 766 |

- On most taxi and sensor queries barrow keeps less than DuckDB (taxi2: 28 against 92).
- Fix: let a stream drop the chunks it opened itself, or cap the cache. At least document it in `PYTHON_API.md`.

**F4. Misleading claim: "warm" is not like for like.**
- A warm barrow handle keeps string dictionaries decompressed. DuckDB's pool holds compressed blocks.
- cb20 on 1 thread: warm 16.5 ms, fresh 39.8. cb21: 5.2 against 30.3.
- "fresh" against DuckDB's file, whose pool stays warm, is the careful comparison. Put that in the headline.

**F5. Slow: joins with a large dimension table.** (`src/exec_join.c:23` `read_column`, `:213` `brw_x_dim_load`)
- The dimension is always the build side. It is decoded in full and hashed on one thread, before its own filter is applied and even when few fact rows are left.
- adv2 on 8 threads: barrow 32.8 ms, DuckDB file 3.2 ms. More threads do not help barrow (32.3 ms on 1 thread).
- Fix: apply the dimension's predicates before decoding its other columns, read row groups in parallel, and filter by the fact side's key range when few facts are left.

**F6. Misleading: row order flatters some group-bys.** Random row order, 1 thread, ms:

| query | barrow fresh | DuckDB file | in the original order |
|---|---|---|---|
| cb15 | 36.3 | 29.6 | 9.2 against 25.8 |
| cb35 | 34.3 | 21.5 (Parquet 24.5) | 8.5 against 22.5 |
| cb16, cb33 | tie | tie | barrow wins |

- Cause: in the original order UserID and ClientIP are stored as runs, and groups are looked up once per run.
- On 8 threads the shuffled losses are cb03 and cb07, with a fresh handle.
- Overall lead on shuffled data (fresh, geometric mean): 2.0x on 1 thread, 1.6x on 8.

**F7. Misleading if only hits_0 is quoted for size.**
- hits_0 alone: 80.4 MB, against 80.0 for zstd Parquet.
- Both files: 231 MB, against 190 (pyarrow zstd-3) and 170 (DuckDB zstd). barrow is 22% to 36% larger.
- OriginalURL, URL and Referer cause most of it (OriginalURL: 41.5 MB against 17.3).
- On sensors, DuckDB's own file is smaller than barrow's (89-90 MB against 92.9). The likely reason is ALPRD on `noise`, which barrow stores raw.

**F8. Minor: sub-millisecond ratios mostly measure SQL planning.**
- cb06 "18x": DuckDB takes 0.26 ms, of which 0.24 is parsing and planning. barrow has no SQL.
- The old script also used `con.sql`, which plans twice. That cost DuckDB 0.02 to 0.1 ms on its own file and up to 0.7 ms on Parquet. Fixed.

**F9. Minor: the sensors data is synthetic and smooth.**
- It gives the largest ratios (geometric mean 5.8x fresh on 1 thread, against 2.0x on hits and 2.8x on taxi). sens2 is answered mostly by block bounds.
- Say that it is synthetic, and do not average it with the others.

## 2. What I checked and found fair
- **DuckDB file:** checkpointed, no WAL, storage version 2.0, compressed (DICT_FSST, ALP, BitPacking, RLE).
- **Same data:** types match, strings are VARCHAR. Values and row order were equal in all columns of taxi, sensors and zones, and in the 8 columns of hits I compared.
- **Threads:** both sides get 8.
- **DuckDB's local file cache for Parquet:** no measurable difference on the 8 queries tried.
- **Result fetching:** Arrow on both sides.
- **DuckDB `:memory:` tables:** barrow warm still won all 26. barrow fresh lost cb21 (1 thread) and cb36 (8 threads).
- **polars on Parquet:** slower on all 26.
- **Parquet codec:** zstd is DuckDB's slowest. Geometric mean lead over DuckDB on Parquet, 1 thread: 5.9x zstd, 4.4x snappy, 3.7x uncompressed. The uncompressed file ties or wins cb38. Name the codec.
- **Not tested:** the effect of HUGEINT sums. Collation and ties do not matter in these queries (from the SQL).

## 3. Unfavourable queries (now in `bench/queries.py`)
ms, barrow warm / fresh / DuckDB file:

| query | 1 thread | 8 threads | result |
|---|---|---|---|
| adv1: ClickBench Q29, 90 sums | 63.9 / 65.0 / 8.8 | 14.7 / 14.8 / 7.3 | loses |
| adv2: few facts join 2M rows | 32.3 / 34.1 / 7.6 | 32.8 / 35.5 / 3.2 | loses |
| adv3: filter on a 2M-row dimension | 17.3 / 19.0 / 7.5 | 5.6 / 7.5 / 3.4 | loses |
| adv4: group by URL of a joined table | 61.7 / 85.5 / 71.6 | 49.6 / 75.8 / 19.3 | loses, except warm on 1 thread |
| adv5: returns 693,261 strings | 89.6 / 109 / 138 | 46.4 / 47.8 / 32.3 | loses on 8 threads |
| adv6: group by EventTime | 30.6 / 31.1 / 21.4 | 7.2 / 7.8 / 12.1 | loses on 1 thread |

- polars on Parquet also beats barrow on adv1 to adv3, and on adv4 with 8 threads (separate run).
- I tried these to make barrow lose, and it won: LIKE on OriginalURL (adv7), min and max of strings (adv8), `SELECT *` with a filter (adv9, adv10), IN lists of 1,000 values, 8M groups, filters on random doubles.

## 4. Other formats (new scripts)
Every reader's output was compared with the source table, value by value.

**Size in MB, and write time on 1 / 8 threads.** pyarrow writes Parquet on one thread only.

| | hits | taxi | sensors |
|---|---|---|---|
| barrow | 231 (2.9 / 0.75 s) | 179 (2.0 / 0.46 s) | 93 (0.26 / 0.12 s) |
| Parquet snappy | 294 (4.0 s) | 257 (5.0 s) | 163 |
| Parquet zstd-3 | 190 (4.7 s) | 194 (5.4 s) | 111 |
| Parquet zstd, DuckDB | 170 (4.1 / 0.8 s) | 188 (4.9 / 0.9 s) | 105 |
| DuckDB file | 347 | 305 | 89 |
| Vortex | 233 (5.9 / 1.6 s) | 191 (5.1 / 1.9 s) | 96 |
| Lance | 691 (2.7 / 1.0 s) | 560 (1.1 / 0.5 s) | 208 (0.17 / 0.16 s) |

- Lance writes faster than barrow on taxi and sensors with 1 thread.

**Scans to Arrow, ms:**

| | barrow | pyarrow snappy | Vortex mmap |
|---|---|---|---|
| hits, all columns, 1 thread | 482 | 855 | 541 |
| hits, all columns, 8 threads | 221 | 212 | 188 |
| hits, 3 columns, 1 thread | 67 | 91 | 54 |
| hits, 3 columns, 8 threads | 19.7 | 59 | 13.4 |
| taxi, all columns, 8 threads | 94 | 203 | 114 |
| taxi, 3 columns, 8 threads | 14.5 | 91 | 34 |

- **barrow loses to Vortex on hits**, except for all columns on 1 thread. It wins on taxi.

**Random rows from hits, median ms for 1 / 100 / 10,000:**

| | 1 | 100 | 10,000 |
|---|---|---|---|
| barrow warm (keeps 234 MB) | 0.015 | 0.39 | 1.6 |
| barrow fresh | 1.8 | 9.5 | 10.2 |
| Vortex, open file | 0.65 | 5.5 | 7.2 |
| Vortex, fresh | 1.0 | 8.2 | 10.7 |
| DuckDB file | 1.3 | 9.3 | 19.0 |

- A fresh barrow handle loses to fresh Vortex for 1 and 100 rows. It has to expand the URL dictionary first.
- On taxi, barrow fresh beats Vortex at all three counts.

**10,000 columns, open and read one (fastest):** barrow 0.15 ms, polars Parquet 10, pyarrow Parquet 19 (8.4 with the footer given), Vortex 24, Lance 128. This is barrow's clearest win.

**Ablation:**
- The dictionary matters most. Without it, hits_0 grows from 80 to 214 MB, and its queries from 200 to 510 ms.
- "No bitpack" makes the files 31% and 59% larger but the queries no slower. So bit-packing buys size, not speed.
- FSST makes hits_0 24% smaller and fresh queries about 14% slower.
- `max_depth` 3 gains nothing over 2. CONST gives no gain on either dataset. SCALE only helps taxi (10%).
- Row groups of 1,048,576 rows are bad for hits_0 (223 MB, 511 ms). The likely cause is the limit of 65,536 dictionary entries.

## 5. Wording I suggest
- **Queries:** "On 32 aggregate queries that barrow can express, with files in the page cache and a handle opened for each query, barrow was faster than DuckDB on its own file in 30 on 1 thread and 31 on 8. The geometric mean is about 2.4x. A handle that stays open gives 4 to 5x, but keeps up to several hundred MB of decompressed dictionaries. barrow cannot run 17 of the 43 ClickBench queries. It loses Q29, joins with large tables, and large string results. It also loses several queries when the file is not cached."
- **Size:** "Smaller than snappy Parquet on all three datasets, and than zstd Parquet on taxi and sensors. 22% to 36% larger than zstd Parquet on ClickBench, and about equal to Vortex."
- **Do not say:** "beats DuckDB on all queries", or "the fastest format".

## 6. How to run
Use a quiet machine and `.venv/bin/python`. Times are what I measured.

| command | time |
|---|---|
| `bench/query_times.py` (`--shuffled` for random row order) | 95-105 s; split with `--threads 1` or query names, but a run with `--threads` overwrites the saved file with that part only |
| `bench/sizes.py [hits\|taxi\|sensors]` | 15-50 s for each dataset |
| `bench/scans.py [hits\|taxi]` | 110 s for both |
| `bench/takes.py [hits\|taxi]` | 55 s for both |
| `bench/wide.py` | 25 s |
| `bench/ablation.py [switches\|hits_0\|taxi_1]` | 16 / 46 / 21 s |
| `bench/cold.py`, `bench/memory.py` (macOS) | 11 s, 7 s |

- Results go to `bench/results/*.json`. sizes, scans and takes merge by dataset, so parts can run alone. A `query_times.py` run with query names saves nothing.
- Run `query_times.py` once first: ablation, cold and memory use its files.

## 7. What I changed
- Only `bench/`, plus scratch in `build/benchrev/`. Nothing was committed.
- `bench/results/queries.json` now has my noisy run. The first table is saved as `build/benchrev/queries_before.json`.
- adv5 is in a separate list, `LARGE`, because it added 33 s to the tests. `tests/py/test_queries.py` passes with the new queries (41 tests, 11 s). For adv5 I checked the values against DuckDB once, with that test, before I moved it.
- `build/bench` has grown to 12 GB.