# Tests

- `make test-c` builds and runs the C tests in `tests/c/test_*.c`. Each compares the library with plain loops on random data, and then reads damaged bytes.
- `make asan` runs the same tests under AddressSanitizer and UndefinedBehaviorSanitizer. Damaged bytes mostly show there only, so run this after every change to a node.
- `make test-py` runs the Python tests in `tests/py`. `tests/c/helper.c` gives them what the public interface does not have, such as a comparison of every value with the Arrow data it came from.

The Python tests also run on the sanitized library. On macOS:

```sh
make asan-lib
DYLD_INSERT_LIBRARIES=$(cc -print-file-name=libclang_rt.asan_osx_dynamic.dylib) \
    BARROW_LIB=build/asan/libbarrow.dylib .venv/bin/python -m pytest -q tests/py
```

On Linux, use `LD_PRELOAD=$(cc -print-file-name=libasan.so)` and `ASAN_OPTIONS=detect_leaks=0`.
