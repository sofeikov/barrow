"""The file formats that the benchmarks compare: how each is written and read.

Threads are set in four ways, so each measurement runs in a process of its own: see `common.limited`.
pyarrow writes Parquet on one thread, whatever is asked for."""

import os
import shutil
from dataclasses import dataclass
from pathlib import Path
from typing import Callable

import common
import duckdb
import lance
import pyarrow as pa
import pyarrow.parquet as pq
import vortex as vx

import barrow as bw


@dataclass
class Format:
    suffix: str
    write: Callable         # (table, path, threads) -> None
    read: Callable          # (path, columns or None, threads) -> pyarrow Table with plain utf8 strings
    writes_on: str = "all"  # "one": the writer has no threads


def _duckdb_write(kind: str):
    def write(table: pa.Table, path: Path, threads: int) -> None:
        con = duckdb.connect()
        con.execute(f"SET threads = {threads}")
        con.register("source", table)
        if kind == "parquet":
            con.execute(f"COPY source TO '{path}' (FORMAT parquet, COMPRESSION zstd)")
        else:
            con.execute(f"ATTACH '{path}' AS db; CREATE TABLE db.data AS FROM source; CHECKPOINT db; DETACH db")
        con.close()
    return write


def _duckdb_read(kind: str):
    def read(path: Path, columns, threads: int) -> pa.Table:
        con = duckdb.connect()
        con.execute(f"SET threads = {threads}")
        if kind == "native":
            con.execute(f"ATTACH '{path}' AS db (READ_ONLY)")
        names = ", ".join(f'"{c}"' for c in columns) if columns else "*"
        return con.sql(f"SELECT {names} FROM {'db.data' if kind == 'native' else repr(str(path))}").to_arrow_table()
    return read


def _barrow_read(path: Path, columns, threads: int) -> pa.Table:
    with bw.open(path) as f:
        return f.scan(columns, threads=threads).to_arrow()


def _parquet_read(path: Path, columns, threads: int) -> pa.Table:
    return pq.read_table(path, columns=columns, use_threads=threads > 1)


def _polars_read(path: Path, columns, threads: int) -> pa.Table:
    import polars as pl         # its thread pool is made at the import
    table = pl.read_parquet(path, columns=columns).to_arrow(compat_level=pl.CompatLevel.oldest())
    plain = [pa.field(f.name, pa.string() if pa.types.is_large_string(f.type) else f.type) for f in table.schema]
    return table.cast(pa.schema(plain))     # polars has large_string, whose offsets are 64 bits


def _vortex_read(memory_map: bool):
    def read(path: Path, columns, threads: int) -> pa.Table:
        f = vx.open(str(path), memory_map=memory_map)
        schema = pa.schema([pa.field(x.name, pa.string() if pa.types.is_string_view(x.type) else x.type) for x in f.dtype.to_arrow_schema()])
        if columns:
            schema = pa.schema([schema.field(c) for c in columns])
        return f.to_arrow(columns, schema=schema).read_all()
    return read


def _lance_read(path: Path, columns, threads: int) -> pa.Table:
    return lance.dataset(path).to_table(columns=columns)


FORMATS = {
    "barrow": Format("brw", lambda t, p, n: bw.write_table(t, p, threads=n), _barrow_read),
    "parquet snappy": Format("pyarrow-snappy.parquet", lambda t, p, n: pq.write_table(t, p, compression="snappy"), _parquet_read, "one"),
    "parquet zstd": Format("pyarrow-zstd.parquet", lambda t, p, n: pq.write_table(t, p, compression="zstd", compression_level=3), _parquet_read, "one"),
    "parquet zstd duckdb": Format("zstd.parquet", _duckdb_write("parquet"), _duckdb_read("parquet")),
    "duckdb": Format("one.duckdb", _duckdb_write("native"), _duckdb_read("native")),
    "vortex": Format("vortex", lambda t, p, n: vx.io.write(t, str(p)), _vortex_read(False)),
    "lance": Format("lance", lambda t, p, n: lance.write_dataset(t, p), _lance_read),
}
# Other ways to read the files above.
READERS = {
    **{name: (name, f.read) for name, f in FORMATS.items()},
    "polars snappy": ("parquet snappy", _polars_read),
    "polars zstd": ("parquet zstd", _polars_read),
    "vortex mmap": ("vortex", _vortex_read(True)),
}


def size(path: Path) -> int:
    """Bytes of a file, or of all files in a directory."""
    return path.stat().st_size if path.is_file() else sum(p.stat().st_size for p in path.rglob("*") if p.is_file())


def remove(path: Path) -> None:
    shutil.rmtree(path) if path.is_dir() else path.unlink(missing_ok=True)


def store(table: pa.Table, name: str, fmt: str, threads: int = 8) -> Path:
    """Write the table as dataset `name`. The file appears at its place when it is finished."""
    path = common.OUT / f"{name}.{FORMATS[fmt].suffix}"
    new = path.with_name(f"{path.name}.{os.getpid()}.new")
    remove(new)
    FORMATS[fmt].write(table, new, threads)
    if path.is_dir():
        remove(path)
    os.replace(new, path)
    return path


def file(name: str, fmt: str) -> Path:
    """The file of a dataset in a format, written if it is missing."""
    path = common.OUT / f"{name}.{FORMATS[fmt].suffix}"
    if fmt == "barrow":
        return common.brw(name)
    return path if path.exists() else store(common.dataset(name), name, fmt)


def same(got: pa.Table, want: pa.Table) -> bool:
    """Whether the names, all values, and the order of the rows are the same. Types may differ in what engines
    call them, such as the unit of a timestamp."""
    if got.column_names != want.column_names or got.num_rows != want.num_rows:
        return False
    return all(g.equals(w) if g.type == w.type else g.cast(w.type).equals(w) for g, w in zip(got.columns, want.columns))
