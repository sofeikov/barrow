"""How each column of a Parquet file is stored in barrow, and what it takes there and in Parquet.

    python bench/columns.py data/hits_0.parquet [columns to show, largest first]
"""

import os
import sys
import time
from pathlib import Path

import pyarrow as pa
import pyarrow.parquet as pq

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "python"))

import barrow
from barrow import _lib
from barrow._lib import lib


def barrow_columns(path) -> list[tuple[int, str]]:
    """Bytes of each column, and its encoding in the first row group."""
    file = lib.brw_open_many((C.c_char_p * 1)(os.fsencode(path)), 1, 0)
    rgs = range(lib.brw_num_rgs(file))
    out = [(sum(lib.brw_chunk_bytes(file, rg, c) for rg in rgs), _lib.describe(file, 0, c)) for c in range(lib.brw_num_cols(file))]
    lib.brw_close(file)
    return out


def parquet_columns(path) -> list[int]:
    meta = pq.ParquetFile(path).metadata
    return [sum(meta.row_group(rg).column(c).total_compressed_size for rg in range(meta.num_row_groups)) for c in range(meta.num_columns)]


def write_time(write, rounds: int = 5) -> float:
    times = []
    for _ in range(rounds):
        start = time.perf_counter()
        write()
        times.append(time.perf_counter() - start)
    return min(times)


def main(source: Path, show: int) -> None:
    table = pq.read_table(source).combine_chunks()
    out = ROOT / "build" / "bench"
    out.mkdir(parents=True, exist_ok=True)
    files = {"brw": out / f"{source.stem}.brw", "snappy": out / f"{source.stem}.snappy.parquet", "zstd": out / f"{source.stem}.zstd.parquet"}
    seconds = {
        "brw": write_time(lambda: barrow.write_table(table, files["brw"])),
        "brw, 1 thread": write_time(lambda: barrow.write_table(table, files["brw"], threads=1)),
        "snappy": write_time(lambda: pq.write_table(table, files["snappy"], compression="snappy"), 2),
        "zstd": write_time(lambda: pq.write_table(table, files["zstd"], compression="zstd", compression_level=3), 2),
    }
    print(f"{source.name}: {table.num_rows:,} rows, {table.num_columns} columns, {table.nbytes / 1e6:.0f} MB as Arrow data")
    print(f"  source file: {source.stat().st_size / 1e6:.1f} MB")
    for name, t in seconds.items():
        size = files[name.split(",")[0]].stat().st_size
        print(f"  {name}: {size / 1e6:.1f} MB, written in {t:.2f} s ({table.nbytes / 1e6 / t:.0f} MB/s)")
    brw, given = barrow_columns(files["brw"]), parquet_columns(source)
    snappy, zstd = parquet_columns(files["snappy"]), parquet_columns(files["zstd"])
    order = sorted(range(table.num_columns), key=lambda c: -brw[c][0])
    print(f"{'column':<22} {'type':<14} {'barrow kB':>9} {'source':>8} {'snappy':>8} {'zstd':>8}  encoding of row group 0")
    for c in order[:show]:
        field = table.schema.field(c)
        sizes = "".join(f" {x / 1e3:8.0f}" for x in (given[c], snappy[c], zstd[c]))
        print(f"{field.name:<22} {str(field.type):<14} {brw[c][0] / 1e3:9.0f}{sizes}  {brw[c][1]}")


if __name__ == "__main__":
    main(Path(sys.argv[1]), int(sys.argv[2]) if len(sys.argv) > 2 else 1 << 30)
