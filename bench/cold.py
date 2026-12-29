"""Queries when the file is not in the page cache: the same engines as in query_times.py, each opened anew.

    python bench/cold.py [query names]

Before each round the pages of the file are dropped from the page cache, and `left` says how much of it was still
there (0 is right). DuckDB opens its file before that, and barrow after it. The disk may have a cache of its own.
8 threads, the fastest of 5 rounds."""

import ctypes
import mmap
import os
import sys
import time

import common
import duckdb
from queries import QUERIES

import barrow as bw

NAMES = "cb02 cb12 cb15 cb20 cb33 cb36 taxi1 taxi2 taxi4 taxi5 taxi7 sens1 sens2 sens4".split()
THREADS, ROUNDS = 8, 5
libc = ctypes.CDLL(None, use_errno=True)
libc.mmap.restype = ctypes.c_void_p
libc.mmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int64]
libc.msync.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int]
libc.munmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
libc.mincore.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p]


def evict(path) -> float:
    """Drop the pages of a file from the page cache. Returns the share that is still there."""
    size, fd = os.path.getsize(path), os.open(path, os.O_RDONLY)
    if hasattr(os, "posix_fadvise"):
        os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
    at = libc.mmap(None, size, mmap.PROT_READ, mmap.MAP_SHARED, fd, 0)
    if sys.platform == "darwin":
        libc.msync(at, size, 2)         # MS_INVALIDATE
    libc.munmap(at, size)
    os.close(fd)
    return min(1.0, in_cache(path) / size)


def in_cache(path) -> int:
    """How many bytes of a file are in the page cache, in whole pages."""
    size, fd = os.path.getsize(path), os.open(path, os.O_RDONLY)
    at = libc.mmap(None, size, mmap.PROT_READ, mmap.MAP_SHARED, fd, 0)
    pages = (ctypes.c_ubyte * -(-size // mmap.PAGESIZE))()
    libc.mincore(at, size, pages)
    libc.munmap(at, size)
    os.close(fd)
    return sum(p & 1 for p in pages) * mmap.PAGESIZE


def main() -> None:
    names, rows = sys.argv[1:] or NAMES, []
    dims = {"zones": bw.open(common.brw("zones"))}
    for data in {q.data for q in QUERIES if q.name in names}:
        common.brw(data)
    print(f"cold page cache, {THREADS} threads, ms\n{'query':<7}{'barrow':>9}{'parquet':>9}{'native':>9}{'native/barrow':>15}{'left':>6}")
    for query in (q for q in QUERIES if q.name in names):
        row, left = {"query": query.name, "threads": THREADS}, 0.0
        for engine, file in (("barrow", f"{query.data}.brw"), ("parquet", f"{query.data}.zstd.parquet"), ("native", "queries.duckdb")):
            times = []
            for _ in range(ROUNDS):
                if engine != "barrow":
                    con = duckdb.connect()
                    con.execute(f"SET threads = {THREADS}; ATTACH '{common.OUT / 'queries.duckdb'}' AS native (READ_ONLY)")
                    for data in ("zones", query.data):
                        con.execute(f"CREATE VIEW {data} AS FROM " + (f"native.{data}" if engine == "native" else f"'{common.OUT / data}.zstd.parquet'"))
                left = max(left, evict(common.OUT / file))
                start = time.perf_counter()
                if engine == "barrow":
                    with bw.open(common.OUT / file) as f:
                        query.run(f, dims, THREADS)
                else:
                    con.sql(query.sql.format(t=query.data)).to_arrow_table()
                times.append(time.perf_counter() - start)
            row[engine] = min(times) * 1e3
        row["left"] = left
        rows.append(row)
        print(f"{query.name:<7}{row['barrow']:9.1f}{row['parquet']:9.1f}{row['native']:9.1f}{row['native'] / row['barrow']:14.2f}x{left:6.2f}", flush=True)
    if not sys.argv[1:]:
        common.save("cold", rows)


if __name__ == "__main__":
    main()
