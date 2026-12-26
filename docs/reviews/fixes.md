# Repair of the three reviews: result

The reviewers found no wrong query result. I reproduced their findings. All bugs are fixed, except the parts listed under "Left open". Nothing is committed. `src/kernels/` is unchanged, and I found no bug there.

**Final checks, on the final code**
- `make -j8` and `make -j3 test-c` (5 of 5) pass. `make -j3 asan` (5 of 5) passes with no sanitizer report.
- `make test-py`: 199 passed. The 1,206 tests that a default run leaves out also pass (run in parts).
- All 42 queries of `bench/queries.py` equal DuckDB. 41 are in `tests/py/test_queries.py`. I checked adv5 (693,261 rows) by hand with 1 and 8 threads. For `ORDER BY ... LIMIT`, only the counts are compared for rows tied at the cut.
- ThreadSanitizer on `test_exec` and `test_scan`: no report.
- x86 with gcc 15: C tests and ASan/UBSan pass. After that run I added only a pair of parentheses in `exec_join.c`, and re-ran `test_exec` there. I did not run the Python tests on x86. I copied the sources to the owner's x86 machine and removed them afterwards.

## Storage

| Finding | Verdict | What was done |
|---|---|---|
| 1. Null strings store a copy | Confirmed | Fixed. 401 MB is now 1.0 MB. The 2^20-row group: 67.3 to 7.8 MB. Hex ids at 40% null: 2.25 to 1.42 MB. FORMAT.md corrected. |
| 2. Two writers destroy a file | Confirmed | Fixed. Each writer has its own temporary file, opened exclusively. The last to finish wins. |
| 3. Column named `""` | Confirmed | Fixed. |
| 4. More than 2 GB of text in a row group | Confirmed | Fixed. Such a group reads as views. As `string` it gives a clear error, because Arrow cannot hold it. |
| 5. Small text chunks write slowly | Confirmed | Partly fixed. 1,024-row groups of short strings: 35.0 to 13.9 ms. 500 columns x 1,000 rows: 388 to 178 ms (pyarrow: 63). |
| 6. Crafted input | Confirmed | Fixed in the encoder: 2,582 to 3.6 ms, and 1,140 to 13 ms for the sort. |
| 7. Dictionary misses its margin; rows without columns | Confirmed | Fixed for strings and for tables without columns. The choice for numbers is still by sample: 1 of about 4,500 random columns was 1.5x the best size. |
| No `fsync`; `abort()` when memory runs out | Seen in the code only | Documented, not changed. |

## Engine

| Finding | Verdict | What was done |
|---|---|---|
| 1. Read past a heap block (`exec.c:305`) | Confirmed | Fixed. |
| 2. `sizes()` with equal names | Confirmed | Fixed: sizes are added up. |
| 3. Column named `""` | Confirmed | Fixed (storage 3). |
| 4. Wrong exception in the docs | Confirmed | Docs now say `ValueError`. |
| 5. Sanitizer stops on Linux | Confirmed | Fixed. |
| 6. Join of times with and without a zone | Confirmed | Now an error. Text with binary still joins, and this is documented. |
| 7. Join table loaded when no fact is left | Confirmed | Fixed. |
| 8. `cloudpickle` for polars filters | Confirmed, not a barrow fault | Documented. |
| 9. NUL in names, negative row number, limit of 64 values | Confirmed | First two fixed, limit documented. |

## Benchmarks

**F2, cold page cache: fixed** with `madvise`. barrow now wins all 14 queries of `cold.py`. Before, it won 7. Examples, 8 threads, barrow against DuckDB's file: sens4 11.4 against 15.3 ms, taxi4 5.5 against 8.2, cb20 16.9 against 31.6. The reviewer put the cost at 2 to 3%. For very short queries with a new handle it is more: sens2 takes 0.97 instead of about 0.75 ms.

**F3, memory: fixed for scans.** A full scan of hits kept 935 MB and now keeps nothing. The price is that a second scan with the same handle takes 201 instead of 121 ms (1 thread). Queries, `take` and scan filters still keep their chunks. All bench queries in turn leave 875 MB, against 766 MB in DuckDB's pool.

**F5, joins and other losses.** Times are warm / fresh / DuckDB file, in ms:

| Query | 1 thread | 8 threads | State |
|---|---|---|---|
| adv1, 90 sums | 43.2 / 43.8 / 8.2 | 7.4 / 7.7 / 6.6 | Loses. Was 64 and 14.7. |
| adv2, few facts join 2M rows | 7.8 / 8.9 / 7.8 | 2.9 / 3.9 / 2.7 | Loses with a fresh handle. Was 32 and 33. |
| adv3, filter on a 2M-row table | 7.8 / 8.5 / 7.0 | 1.6 / 2.4 / 2.7 | Loses on 1 thread, wins on 8. |
| adv4, group by a joined string | 26.8 / 48.6 / 68.6 | 9.8 / 14.3 / 16.4 | Wins. Was 62 and 50. |
| adv5, large string result | 88 / 105 / 124 | 22.5 / 24.7 / 27.2 | Wins. Was 46 on 8 threads. |
| adv6, unclustered groups | 29.6 / 30.0 / 20.7 | 5.6 / 6.1 / 8.8 | Loses on 1 thread. |

- adv1 is inherent. DuckDB rewrites the 90 sums into one. barrow computes 90 expressions.
- adv6 on 1 thread is inherent in the design. Groups are collected per worker and then merged, and one worker pays for that without a gain.

**F1, F4, F6 to F9 are confirmed.** They concern how the results are presented, so they go into the wording below. The false SKIPPED text was already corrected.

I re-measured everything in `bench/results/`. Three things affect the numbers:
- The owner's browser and editor were running, so small differences are noise.
- Many earlier numbers come from a busy machine. Compare engines within one run, not old runs with new ones.
- `query_times.py` with only `--threads` overwrites the saved file.

## Tests added
- New `tests/py/test_shapes.py`: the engine reviewer's random tester. 58 seeds run by default and 1,200 in `make test-long`.
- New C tests: null text, two writers, hash collisions, bad pivots, dictionary margin, the heap read, and scans that keep nothing.
- New Python tests: odd names, joins of times, what a join reads, 2 GB strings (long run only), and two writers.
- `make test-long` now also runs the C testers with more rounds.
- With the old sources, the tests for collisions, bad pivots, margin and the heap read fail. I did not repeat that proof for every other new test.
- **No test guards the speed fixes** (cold cache, joins, string results, FSST training). Tests cover only their results.

Decisions 27 to 34 are new in `docs/DECISIONS.md`. I also corrected 12 and 13: DuckDB does check the blocks of its own file.

## Left open
- Small text chunks still write slower than pyarrow. The rest is symbol training.
- Hash tables of groups and joins have no guard against crafted keys.
- The hash table of a join is built on one thread.
- There is no `fsync`. A power loss soon after writing may damage a file, and only the checksums show it.
- If memory runs out while strings are decompressed, the process ends.
- gcc gives one "maybe uninitialized" warning at `exec_group.c:412`. It looks like a false alarm.

## What the owner must be told

**Queries.** Suggested wording: "We compared 32 queries with DuckDB on its own file, with files in the page cache and a new barrow handle for each query. barrow was faster in 29 on 1 thread and 29 on 8. It lost 1 and 2 (cb40; cb38 and cb41), and the rest were within 10%. The geometric mean is 2.3x and 1.8x. A handle that stays open gives 4.3x and 3.7x, but keeps decompressed data in memory. barrow cannot run 17 of the 43 ClickBench queries."
- The sensors data is synthetic and flatters barrow. Without it, the means are 2.0x and 1.7x.
- 10 more queries were chosen to be bad for barrow. It wins 6 on 1 thread and 8 on 8.
- With rows in random order, the means are 2.0x and 1.6x, and barrow loses cb15 and cb35 on 1 thread.
- Ratios of queries under 1 ms mostly measure DuckDB's SQL planning.

**Size in MB:**

| | hits | taxi | sensors |
|---|---|---|---|
| barrow | 231 | 179 | 93 |
| Parquet zstd (pyarrow / DuckDB) | 190 / 170 | 194 / 188 | 111 / 105 |
| Parquet snappy | 294 | 257 | 163 |
| Vortex | 233 | 191 | 96 |
| DuckDB file | 347 | 305 | 89 |

**Against Vortex.** barrow loses scans of 3 hits columns (58 against 48 ms on 1 thread, 13 against 10 on 8). It now wins full scans of hits (375 against 507, 78 against 111) and all taxi scans. For 1 or 100 random rows of hits, a fresh handle loses to fresh Vortex (1.5 against 0.8 ms, 5.8 against 5.0).

**Do not say** "beats DuckDB on all queries" or "the fastest format".

**Disk space.** `build/bench` holds 12 GB. It can be deleted, and the scripts write it again. `build/rev_storage`, `build/rev_engine`, `build/benchrev` and `build/fix` are scratch and can go too. `build/benchrev/queries_before.json` is the only copy outside git history of the first results table.
