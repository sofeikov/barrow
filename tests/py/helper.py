"""build/tests/libhelper (tests/c/helper.c), comparing a file with the data it was written from, and how threads share
their work."""

import ctypes as C
import os
from pathlib import Path

import pyarrow as pa

from barrow._lib import ArrowArray, ArrowSchema, lib, release
from barrow.writer import _row_groups

BUILD = Path(__file__).resolve().parents[2] / "build"


def _load():
    # Where BARROW_LIB names a sanitized library, the helper beside it is sanitized too.
    base = Path(os.environ["BARROW_LIB"]).parent if "BARROW_LIB" in os.environ else BUILD
    found = [p for p in (base / "tests" / f"libhelper.{e}" for e in ("dylib", "so")) if p.exists()]
    if not found:
        raise ImportError(f"no libhelper in {base / 'tests'}: run 'make test-py'")
    dll = C.CDLL(str(found[0]))
    dll.helper_compare.argtypes = [C.c_char_p, C.c_uint32, C.POINTER(ArrowArray), C.POINTER(ArrowSchema), C.POINTER(C.c_int64)]
    dll.helper_layout.argtypes = [C.c_char_p, C.POINTER(C.c_uint32)]
    dll.brw_last_error.restype = C.c_char_p
    return dll


helper = _load()


def layout(name: str) -> list[int]:
    out = (C.c_uint32 * 64)()
    return list(out[:helper.helper_layout(name.encode(), out)])


def share_all(on: bool) -> None:
    """Let threads share everything that they can, block by block, or only what pays."""
    C.c_uint64.in_dll(lib._dll, "brw_help_ns").value = 0 if on else 100_000
    C.c_size_t.in_dll(lib._dll, "brw_piece").value = 1 if on else 16


def assert_same(path, data: pa.Table, rg_rows: int = 131072) -> None:
    """Every value and null of the file is the one in `data`, bit for bit."""
    schema, groups = _row_groups(data, rg_rows)
    file = lib.brw_open(os.fsencode(path), 0)
    rows, rgs = lib.brw_num_rows(file), lib.brw_num_rgs(file)
    names = [lib.brw_col_name(file, i) for i in range(lib.brw_num_cols(file))]
    lib.brw_close(file)
    assert (rows, names) == (data.num_rows, data.schema.names)
    seen = 0
    for rg, batch in enumerate(groups):
        array, exported = ArrowArray(), ArrowSchema()
        batch._export_to_c(C.addressof(array), C.addressof(exported))
        bad = (C.c_int64 * max(batch.num_columns, 1))()
        try:
            status = helper.helper_compare(os.fsencode(path), rg, C.byref(array), C.byref(exported), bad)
        finally:
            release(array)
            release(exported)
        assert status == 0, helper.brw_last_error()
        wrong = {names[i]: bad[i] for i in range(batch.num_columns) if bad[i] != -1}
        assert not wrong, f"row group {rg}: the first row that differs, by column: {wrong}"
        seen += 1
    assert seen == rgs
