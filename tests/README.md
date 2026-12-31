# Tests

- `make test-c` builds and runs the C tests in `tests/c/test_*.c`. Each compares the library with plain loops on random data, and then reads damaged bytes.
- For the thread pool, and code that threads share, run them under ThreadSanitizer, too: `make CFLAGS="-O1 -g -fsanitize=thread" test-c` in a copy of the sources, with `TSAN_OPTIONS=die_after_fork=0`.
- `make asan` runs the same tests under AddressSanitizer and UndefinedBehaviorSanitizer. Damaged bytes mostly show there only, so run this after every change to a node.
- `make test-py` runs the Python tests in `tests/py`. `tests/c/helper.c` gives them what the public interface does not have, such as a comparison of every value with the Arrow data it came from.

The Python tests check the engine against other programs:

| File | What it compares |
| --- | --- |
| `test_queries.py` | each query of `bench/queries.py` on the real data with DuckDB, with 1 and 8 threads and with each switch off |
| `test_random_queries.py` | random tables, filters, aggregates, keys and joins with DuckDB |
| `test_shapes.py` | queries, scans and takes from seeds, on tables whose row groups differ in shape, nulls and encoding, with large joined tables, and the bits and the order of the result for several numbers of threads, also when these share all they can |
| `test_streams.py` | random scans with a loop in Python, and `take` with pyarrow |
| `test_polars.py` | random polars filters on a file with the same on a DataFrame |
| `test_duckdb.py` | random SQL filters over `bw.dataset` with the same on a table of DuckDB, how much of each filter barrow tests, and very long filters |
| `test_calculated.py` | values that are calculated for each row, as keys and in aggregates, with DuckDB and Python: every part of a date for every unit of time and all years, casts, `when`, lengths, names and errors |
| `test_top.py` | `File.top` on random tables, orders and conditions with DuckDB, with 1 and 8 threads |
| `test_sql.py` | random `SELECT`s and one for each case in `bw.sql` with the same on tables of DuckDB: values, names, types and order. Also who answers, and plans with unknown fields |
| `test_clickbench.py` | the 43 queries of ClickBench as SQL over a barrow file, with `bw.sql` and with DuckDB alone, with the same on the Parquet files |
| `test_constants.py` | constants of other types with Python's own comparison |
| `test_damage.py` | files with one changed byte in every region: each way to read them gives an error or the right result |
| `test_api.py` | what `docs/PYTHON_API.md` promises, errors, and how long results live |
| `test_joins.py` | random trees of up to five tables with all kinds of joins, through `query` and as SQL, with DuckDB. Also one test for each rule: nulls, several matches, keys of different types, orders, wrong requests |
| `test_many.py` | tables of several files with the same in one file and with DuckDB, patterns and lists, files that do not fit together, and rows that are added in steps with one write of all rows, byte for byte. Also signals, forks, and several programs that add rows at once |
| `test_writer.py` | every Arrow type and layout that the writer takes, with what comes back |

`pytest --split` cuts every table that a test writes into several files, and opens these as one table. So the tests for one file check many files, too. It does not suit `test_api.py`, `test_damage.py` and `test_writer.py`, which look at a single file. In the others, two tests fail with it for reasons of their own: `test_intervals` opens the file in another process, and `test_too_large` checks the number of a row.

`make test-long` runs the random ones, C and Python, with many more examples. It takes several minutes. A failure of `test_shapes.py` names its seed, and `pytest -s "tests/py/test_shapes.py::test_small[7]"` prints the queries of seed 7. `test_queries.py` and `test_clickbench.py` skip datasets that are not in `data/`.

The Python tests also run on the sanitized library. On macOS:

```sh
make asan-lib
DYLD_INSERT_LIBRARIES=$(cc -print-file-name=libclang_rt.asan_osx_dynamic.dylib) ASAN_OPTIONS=strip_env=0 \
    BARROW_LIB=$PWD/build/asan/libbarrow.dylib .venv/bin/python -m pytest -q tests/py
```

On Linux, use `LD_PRELOAD="$(cc -print-file-name=libasan.so) $(cc -print-file-name=libstdc++.so)"` and `ASAN_OPTIONS=detect_leaks=0`. Without `libstdc++`, the sanitizer ends the process at the first C++ exception inside DuckDB, and pytest shows no message.
