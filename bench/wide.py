"""A table of 10,000 columns and 20,000 rows: open the file and read one column.

    python bench/wide.py

The columns take turns: int32 with 1,000 values, float64 with two decimals, random int64. Every round opens the
file again and reads another column. The default writers are used, so barrow and Parquet have one row group. All
files are in the page cache. For Parquet there is also a reader that gets the footer from an earlier open.
`pyarrow.parquet.read_table` is left out: it takes nearly twice as long as `ParquetFile` here."""

import statistics
import time

import common
import numpy as np
import pyarrow as pa

COLUMNS, ROWS, ROUNDS = 10_000, 20_000, 30


def make() -> pa.Table:
    rng = np.random.default_rng(3)
    kinds = [lambda: rng.integers(0, 1000, ROWS, dtype=np.int32), lambda: np.round(rng.normal(50, 20, ROWS), 2), lambda: rng.integers(0, 1 << 62, ROWS)]
    return pa.table({f"c{i:05}": kinds[i % 3]() for i in range(COLUMNS)})


def part(threads: int) -> list[dict]:
    import pyarrow.parquet as pq
    from formats import FORMATS, READERS, same, size, store
    table, rows = make(), []
    print(f"{COLUMNS:,} columns x {ROWS:,} rows, {table.nbytes / 1e6:.0f} MB as Arrow data: ms to open and read one column")
    readers = {r: READERS[r] for r in ("barrow", "vortex", "vortex mmap", "lance")}
    readers["parquet polars"] = READERS["polars zstd"]
    readers["parquet pyarrow"] = ("parquet zstd", lambda p, c, n: pq.ParquetFile(p).read(c))
    path, seconds = {}, {}
    for fmt in dict.fromkeys(f for f, _ in readers.values()):
        start = time.perf_counter()
        path[fmt] = store(table, "wide", fmt)
        seconds[fmt] = time.perf_counter() - start
    footer = pq.read_metadata(path["parquet zstd"])
    readers["parquet pyarrow, footer given"] = ("parquet zstd", lambda p, c, n: pq.ParquetFile(p, metadata=footer).read(c))
    for reader, (fmt, read) in readers.items():
        times = []
        for i in np.random.default_rng(4).choice(COLUMNS, ROUNDS + 1, replace=False):
            name = [f"c{i:05}"]
            start = time.perf_counter()
            got = read(path[fmt], name, threads)
            times.append(time.perf_counter() - start)
            if not same(got, table.select(name)):
                raise SystemExit(f"{reader}: {name[0]} is not what was written")
        times = times[1:]
        rows.append({"reader": reader, "ms": min(times) * 1e3, "ms_median": statistics.median(times) * 1e3, "bytes": size(path[fmt]), "write_seconds": seconds[fmt]})
        print(f"  {reader:<30}{rows[-1]['ms']:9.3f} fastest {rows[-1]['ms_median']:9.3f} median   file {rows[-1]['bytes'] / 1e6:6.0f} MB, written in {seconds[fmt]:5.2f} s", flush=True)
    return rows


if __name__ == "__main__":
    here = common.part()
    if here:
        common.answer(part(here[0]))
    else:
        common.save("wide", common.limited(__file__, 8))
