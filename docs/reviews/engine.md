REVIEW: engine, scans, Arrow export, Python (`src/exec*.c`, `src/scan.c`, `src/arrow_out.c`, `python/barrow/*.py`)

SUMMARY
- I found no wrong query, scan or take result on files with distinct column names.
- There is one real memory error: a 1-byte read past a heap block. It does not change results.
- The rest is small: Python API faults with odd column names, one wrong line in the docs, a loose type check in joins, and one slow case.
- No project file was edited. Probes are in `build/rev_engine/`. All findings are REPRODUCED. Findings 1 to 9, except 5, were run again at the end (finding 1 on the unpatched `build/asan/libbarrow.dylib`). `final.py` there reproduces 2, 3, 4, 6, 7 and 9.

FINDINGS

1. MEMORY ERROR (no effect on results). `src/exec.c:305`, `x->tok_bits = used[0];`
- Repro (`used0b.py`, ASan library):
  `bw.write_table(pa.table({"x":[1,2,3]}), p); f = bw.open(p); f.query([bw.count()], col("x").isin([10*i for i in range(8104)]))`
- ASan: `heap-buffer-overflow READ of size 1, add_keys exec.c:305 ... 0 bytes after 65600-byte region`.
- Cause: without `group_by`, `used` has 0 bytes (2 * nkeys). When the arena block is exactly full, `used[0]` lies past its end. The value is not used, because `ntok` is 0 and so `direct` is false.
- Fix: `x->tok_bits = x->nkeys ? used[0] : 0;`. With this one change in a private build, all my ASan runs were clean.

2. WRONG RESULT, minor. `python/barrow/file.py:75-78`, `File.sizes()`
- Repro: columns named x, x, y give `{'x': 56, 'y': 56}`. One x column is not counted.
- Cause: a dict by name, so the last column with a name wins.
- Fix: add up the sizes of equal names, or refuse duplicate names in the writer.

3. API FAILURE, minor. `python/barrow/_lib.py:153`, `_pointer`, used by `_text`
- Repro: write a table with a column named `""`. `query([bw.sum("")])` works. `column_names`, `schema`, `sizes()` and `scan_polars` raise `BarrowError` with an empty message.
- Cause: `if not result` treats the empty name `b""` as a NULL pointer.
- Fix: in `_text`, test `result is None`.

4. MISLEADING CLAIM. `docs/PYTHON_API.md:57`
- The text says that a mix of datetime with and without a time zone raises `TypeError`. It raises `ValueError` (`python/barrow/convert.py:185`).
- Repro: `col("t") == dt.datetime(2020,1,1)` on a `timestamp[us, tz=UTC]` column.
- Fix: correct the doc or the exception type.

5. SANITIZER TESTS STOP ON LINUX. `src/exec.c:563`, `copy_groups`
- On x86-64 Linux with gcc 15.2 and the project's own ASan flags, `build/asan/tests/test_exec` stops at once: `exec.c:563:9: runtime error: null pointer passed as argument 2, which is declared to never be null`.
- Cause: `memcpy` with size 0 from a NULL `p->tok`, when there are no token keys. From the code, line 564 does the same with `p->str`. It is harmless in practice, but undefined in C11. macOS does not report it.
- Fix: guard both copies with `if (ntok)` and `if (nstr)`.
- With only that check turned off, `test_exec` gives 0 failures. `test_scan` passes under ASan as it is.

6. INCONSISTENT SEMANTICS, minor. `src/exec_join.c:190-196`, `same_kind()`
- Repro: a join of `timestamp[us, tz=UTC]` with naive `timestamp[us]` matches without an error (count 3 of 3). For constants, the same mix is an error (DECISIONS 20). A utf8 column also joins with a binary column.
- Cause: only the first 3 characters of the format are compared, so the zone is ignored. Line 193 accepts any two string classes.
- Fix: also compare whether a zone is present, or document it.

7. SLOW. `src/exec.c:320`, `compile()` calls `brw_x_dim_load`
- The join table is loaded in full even when zone maps have already removed every row group of the fact table.
- Repro: 2M fact rows, filter `id < 0`, 1 thread. A 1M-row dimension takes 11.7 ms, against 0.07 ms for the same query without the join. A 100k-row dimension takes 0.70 ms against 0.04 ms. The filter `id < 100` costs the same.
- Fix: skip the load when `x->nrgs == 0`. `x->nrgs` is already used by `use_column` at that point.

8. MINOR, a polars limit that the docs do not mention. `scan_polars` with a Python function in a filter
- Repro: `bw.scan_polars(p).filter(pl.col("i").map_elements(lambda x: x > 5, return_dtype=pl.Boolean)).collect()` raises `ComputeError: ModuleNotFoundError: No module named 'cloudpickle'`. The same filter works on a DataFrame. In `select` it works.
- Cause: not barrow. A bare `register_io_source` without barrow fails in the same way (`p11.py`).
- Fix: one line in PYTHON_API.md, or name `cloudpickle` as an optional dependency.

9. VERY MINOR
- A column name with a NUL byte is cut without a word: `a\0b` and `a\0c` both become `a`. The Arrow C interface passes names as C strings. The Python writer could refuse such names.
- `take` with uint64 numbers from 2^63 on is refused correctly, but the message shows a negative row number.
- An expression that keeps more than 64 values at once gives a clear error. The limit is not in PYTHON_API.md.

WHAT I TRIED THAT CAME OUT CLEAN

Random tests against DuckDB (`fuzz.py`)
- Coverage: all column types, nulls, NaN, -0.0, random `disable` and `max_depth`, a different data shape per row group, joins with duplicate, missing, null and uint64/int64 keys, all four switches, 1/2/3/8 threads, order and limit, near-overflow sums, up to 10^6 groups and more.
- The 18 logs I kept hold 126,444 query runs, plus thousands of scans and takes in the three string modes. There were no failures and no bit differences between thread counts. (The first two reported failures were a mistake in my SQL, not in barrow.)
- Part of the runs used ASan: no report except finding 1.
- Line coverage in two 35 s runs plus the API probes: 97% to 100% for each `exec*.c`, `scan.c` and `arrow_out.c`.

Does the tester find bugs? I planted 25 in private copies.
- 21 were caught. Two of them only thinly (1 failing seed in 130): "max ignores NaN" on both sizes, "sum shortcut with nulls" on large tables.
- 2 were not caught. I judge both harmless from the code: "loose run taken as merged" and "tail nulls".
- "Overflow check ignores join repeats" was not caught by the tester. A direct probe (2^50 repeated 2^12 to 2^14 times) shows that the real code is right and the planted bug is not.
- 2 gave no result, because the run did not end in time: "runs of 2nd key do not advance" and "join restart at duplicates". So the tester is not proven for these two.
- That is 26 rows with the -0.0 bug counted once per float width.

Other probes
- `scan_polars`: 875 seeds of 40 random plans each, both polars engines, against the same plan on a DataFrame: 0 differences. About 25 more plans (tail, slice, join, row index, limits of types): the same. One float sum after a self-concat differed in the last bit. That is polars: its own DataFrame sum varies from run to run.
- `last_stats.rows_passed`, scan counts and group counts against DuckDB: 11,505 conditions, all equal.
- Constants at and beyond the type limits: 147 of 147 as in Python. Wrong types raise clear errors.
- `take`: all integer types, big-endian, strided, negative, too large, empty; plus 2,001 random large takes (up to 1.5M rows, 534 of them under ASan). All right.
- Damaged files under ASan, opened without `verify`: 173,160 calls, 61,438 gave `BarrowError`, no crash and no report. I did not check the values that the other calls returned.
- Lifetimes: readers, batches and frames used after close, GC and `drop_cache`. All right, also under ASan.
- Threads: 10 Python threads on one cold File, 12,180 calls, 0 wrong. A C harness under ThreadSanitizer: no report.
- Writer round trips: dictionaries with null values, slices, odd batches, views, empty tables, a failing source (the old file is kept). All right.
- 1.23 GB of strings in one row group, row groups of 2^24 rows, 13 group keys, 5,000 columns: all right.
- Memory: repeated queries, failing queries and partly read scans keep RSS flat.

Speed against DuckDB with in-memory tables (rough, the machine was busy with load 7 to 18)
- 1M groups: 0.7x to 0.8x of DuckDB's time.
- Row groups of 1,024 rows: 1.5x to 2.0x.
- Join on a 1M-row integer key: 2.3x with 1 thread, 1.2x with 8. On a string key: 1.5x and 2.0x.

NOT COVERED
- The DuckDB comparison ran only on the M1. On x86 I ran only the project's C tests `test_exec` and `test_scan` (release: 0 failures).
- For that I copied `src`, `include`, `tests`, `python` and the Makefile to the owner's x86 machine, and removed the copy afterwards.

None of my processes are still running. `build/rev_engine/` holds about 160 MB or more of probes and test files, and can be deleted.