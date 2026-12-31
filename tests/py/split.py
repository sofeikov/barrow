"""Cuts every table that a test writes into several files. Whoever opens its path gets these files as one table.

So the tests for one file also check many: `pytest --split` runs all tests like this, and test_many.py some of them."""

import os
import zlib
from contextlib import contextmanager

import numpy as np
import pyarrow as pa

import barrow as bw
from barrow import file as reader

parts: dict[str, list[str]] = {}
_write, _paths = bw.write_table, reader._paths


def cuts(rng, n: int, rg_rows: int) -> list[int]:
    """The first row of each file, and n. Files have any size: none, one row, or full row groups."""
    form = rng.integers(4)
    count = int(rng.integers(1, 6))
    at = rng.integers(0, n + 1, count)
    if form == 1:                               # all rows in one of the files, and the others are empty or have a row
        at = np.minimum(np.arange(count), n)
    elif form == 2:                             # every file ends with a full row group
        at = at // rg_rows * rg_rows
    elif form == 3:                             # many small files
        at = np.arange(0, n + 1, max(n // 40, 1))
    return [0, *sorted(int(x) for x in at), n]


def write_table(data, path, *, rg_rows: int = 131072, **options) -> None:
    path = os.fspath(path)
    parts.pop(path, None)
    if not isinstance(data, pa.Table):
        return _write(data, path, rg_rows=rg_rows, **options)
    rng = np.random.default_rng([zlib.crc32(repr(data.schema.types).encode()), data.num_rows, rg_rows])
    at = cuts(rng, data.num_rows, rg_rows)
    paths = [path, *(f"{path}.{i}" for i in range(1, len(at) - 1))]
    for a, b, p in zip(at, at[1:], paths):
        size = rg_rows if rng.random() < 0.7 else 1024 * int(rng.integers(1, rg_rows // 1024 + 1))
        _write(data.slice(a, b - a), p, rg_rows=size, **options)
    parts[path] = paths


def paths(given) -> list[str]:
    return [q for p in _paths(given) for q in parts.get(p, [p])]


@contextmanager
def split():
    before = bw.write_table, reader._paths      # with --split, a test may do this inside of the same for all tests
    bw.write_table, reader._paths = write_table, paths
    try:
        yield
    finally:
        bw.write_table, reader._paths = before
        if before[0] is _write:
            parts.clear()
