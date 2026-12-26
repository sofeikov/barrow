# Tests

- `make test-c` builds and runs the C tests in `tests/c/test_*.c`. Each compares the library with plain loops on random data, and then reads damaged bytes.
- `make asan` runs the same tests under AddressSanitizer and UndefinedBehaviorSanitizer. Damaged bytes mostly show there only, so run this after every change to a node.
- `make test-py` runs the Python tests in `tests/py`. `tests/c/helper.c` gives them what the public interface does not have, such as a comparison of every value with the Arrow data it came from.

The Python tests check the engine against other programs:

| File | What it compares |
| --- | --- |
| `test_queries.py` | each query of `bench/queries.py` on the real data with DuckDB, with 1 and 8 threads and with each switch off |
| `test_random_queries.py` | random tables, filters, aggregates, keys and joins with DuckDB |
| `test_streams.py` | random scans with a loop in Python, and `take` with pyarrow |
| `test_polars.py` | random polars filters on a file with the same on a DataFrame |
| `test_constants.py` | constants of other types with Python's own comparison |
| `test_api.py` | what `docs/PYTHON_API.md` promises, errors, and how long results live |

`make test-long` runs the random ones with many more examples. It takes several minutes. `test_queries.py` skips datasets that are not in `data/`.

The Python tests also run on the sanitized library. On macOS:

```sh
make asan-lib
DYLD_INSERT_LIBRARIES=$(cc -print-file-name=libclang_rt.asan_osx_dynamic.dylib) \
    BARROW_LIB=build/asan/libbarrow.dylib .venv/bin/python -m pytest -q tests/py
```

On Linux, use `LD_PRELOAD=$(cc -print-file-name=libasan.so)` and `ASAN_OPTIONS=detect_leaks=0`.
