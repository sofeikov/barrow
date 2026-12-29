"""Records what the figures of the site show of real files. It needs the library, the data sets and the files that
bench/query_times.py and bench/text.py write. The site itself is built from the recorded JSON and needs none of them.

    .venv/bin/python docsite/record.py [names, all by default]

queries    name, data set and SQL of each query of bench/queries.py, and what barrow touched to answer it
columns    each column of the three data sets: its bytes in barrow and in Parquet, and its encoding
anatomy    where every part of a small file lies, with the bounds and checksums of its chunks
shapes     the size of typical columns with each encoding alone, and what the writer chooses
symbols    what FSST does with web addresses: the symbol table that it learns, and the sizes before and after
blocks     smallest and largest value of each block of 1,024 rows, for some columns"""

import ctypes
import json
import os
import struct
import sys
import tempfile
from pathlib import Path

import numpy as np
import pyarrow as pa
import pyarrow.parquet as pq

ROOT = Path(__file__).resolve().parent.parent
sys.path[:0] = [str(ROOT / "bench"), str(ROOT / "python")]

import common  # noqa: E402
from queries import LARGE, QUERIES  # noqa: E402

import barrow as bw  # noqa: E402
from barrow import _lib  # noqa: E402
from barrow._lib import ENCODINGS, lib  # noqa: E402

OUT = Path(__file__).resolve().parent / "recorded"
FILES = {"hits": "hits.text-fast", "taxi": "taxi", "sensors": "sensors"}        # written with the default, text="fast"


def brw(data: str) -> Path:
    return common.OUT / f"{FILES[data]}.brw"


# ---- queries ----

def queries() -> list[dict]:
    files = {data: bw.open(brw(data)) for data in FILES} | {"zones": bw.open(common.OUT / "zones.brw")}
    out = []
    for q in QUERIES + LARGE:
        entry = {"name": q.name, "data": q.data, "what": q.what, "sql": q.sql.replace("{t}", q.data),
                 "hard": q.name.startswith("adv") and q.name != "adv1",
                 "label": f"Q{int(q.name[2:])}" if q.name.startswith("cb") else "Q29" if q.name == "adv1" else q.name}
        before = files[q.data].last_stats
        q.run(files[q.data], files, 1)
        stats = files[q.data].last_stats
        if stats is not None and stats is not before and q.name not in ("adv9", "adv10"):
            entry["stats"] = stats._asdict()
        out.append(entry)
    for f in files.values():
        f.close()
    return out


def first_rows(data: str, names: list[str], n: int) -> pa.Table:
    """The first `n` rows of some columns, from the barrow file. The whole data set would take several GB of memory."""
    batches, have = [], 0
    with bw.open(brw(data)) as f:
        for batch in pa.RecordBatchReader.from_stream(f.scan(names)):
            batches.append(batch)
            have += len(batch)
            if have >= n:
                break
        table = pa.Table.from_batches(batches).slice(0, n)
    schema = pa.schema([pa.field(c.name, pa.string() if pa.types.is_string_view(c.type) else c.type) for c in table.schema])
    return table.cast(schema).combine_chunks()


# ---- columns ----

def _parquet_bytes(path: Path) -> dict[str, int]:
    meta = pq.ParquetFile(path).metadata
    return {meta.row_group(0).column(c).path_in_schema: sum(meta.row_group(rg).column(c).total_compressed_size for rg in range(meta.num_row_groups))
            for c in range(meta.num_columns)}


def _plain_bytes(f, name: str) -> int:
    """Bytes of the column as an Arrow array that is not compressed, with 32-bit offsets for text."""
    array = f.scan([name]).to_arrow()[name]
    if pa.types.is_string_view(array.type):
        array = array.cast(pa.string())
    return array.combine_chunks().nbytes


def columns() -> dict:
    out = {}
    for data in FILES:
        parquet = _parquet_bytes(common.OUT / f"{data}.pyarrow-zstd.parquet")
        with bw.open(brw(data)) as f:
            sizes = f.sizes()
            out[data] = {"rows": f.num_rows, "row_groups": f.num_row_groups, "bytes": brw(data).stat().st_size, "columns": [
                {"name": c.name, "type": str(c.type), "arrow": _plain_bytes(f, c.name), "bytes": sizes[c.name], "parquet": parquet[c.name], "encoding": f.describe(c.name)[0]}
                for c in f.schema]}
    return out


# ---- anatomy ----

def anatomy() -> dict:
    """A file with 300,000 taxi trips and 6 columns, read as docs/FORMAT.md describes it."""
    names = ["pickup_datetime", "passenger_count", "trip_distance", "pickup_location_id", "payment_type", "total_amount"]
    table = first_rows("taxi", names, 300_000)
    path = Path(tempfile.mkdtemp()) / "trips.brw"
    bw.write_table(table, path)
    raw = path.read_bytes()
    footer, footer_len, footer_hash, version, magic = struct.unpack_from("<QQQI4s", raw, len(raw) - 32)
    rows, cols, rgs, rg_rows, _, strings, _ = struct.unpack_from("<QIIIIQQ", raw, footer)
    columns_at = footer + 40
    chunks_at = columns_at + 16 * cols
    strings_at = chunks_at + 64 * cols * rgs
    with bw.open(path) as f:
        trees = {name: f.describe(name) for name in names}
        schema = {c.name: str(c.type) for c in f.schema}
    chunks = []
    for i in range(cols * rgs):
        at, length, checksum, low, high, nulls, flags = struct.unpack_from("<QQQqqII", raw, chunks_at + 64 * i)
        rg, col = divmod(i, cols)
        name = names[col]
        slice_ = table.column(name).slice(rg * rg_rows, rg_rows)
        limits = pa.compute.min_max(slice_).as_py()
        chunks.append({"row_group": rg, "column": col, "offset": at, "length": length, "checksum": f"{checksum:016x}", "min": str(limits["min"]), "max": str(limits["max"]),
                       "nulls": nulls, "sorted": bool(flags & 4), "encoding": trees[name][rg], "record": chunks_at + 64 * i})
    out = {"bytes": len(raw), "rows": rows, "row_group_rows": rg_rows, "row_groups": rgs, "version": version, "magic": magic.decode(),
           "columns": [{"name": n, "type": schema[n], "record": columns_at + 16 * i} for i, n in enumerate(names)], "chunks": chunks,
           "footer": {"offset": footer, "length": footer_len, "checksum": f"{footer_hash:016x}", "head": 40, "columns_at": columns_at, "chunks_at": chunks_at,
                      "strings_at": strings_at, "strings": strings},
           "tail": {"offset": len(raw) - 32, "length": 32}, "arrow_bytes": table.nbytes}
    path.unlink()
    return out


# ---- shapes ----

def _shapes(n: int) -> dict:
    rng = np.random.default_rng(5)
    walk = np.cumsum(rng.integers(8, 13, n))
    rare = np.where(rng.random(n) < 0.002, rng.integers(1, 6, n), 0)
    return {
        "One value everywhere": ("the same number in every row", np.full(n, 42)),
        "A counter": ("0, 1, 2, 3, ...", np.arange(n)),
        "Small numbers": ("random, 0 to 100", rng.integers(0, 101, n)),
        "Small numbers with a few huge ones": ("random 0 to 100, and 1 row in 1,000 has a random 40-bit number", np.where(rng.random(n) < 0.001, rng.integers(0, 1 << 40, n), rng.integers(0, 101, n))),
        "Times in milliseconds": ("rising by 8 to 12 ms from row to row", 1_700_000_000_000 + walk),
        "Times on full seconds": ("milliseconds that all end in 000, in random order over a day", 1_700_000_000_000 + 1000 * rng.integers(0, 86_400, n)),
        "Keys that repeat": ("each value about 100 times in a row", np.repeat(rng.integers(0, 1 << 40, n // 100 + 1), 100)[:n]),
        "Rare status": ("0, and 1 row in 500 has another value", rare),
        "Large ids, few different": ("1,000 different 60-bit ids, in random order", rng.integers(0, 1 << 60, 1000)[rng.integers(0, 1000, n)]),
        "Large ids, all different": ("random 60-bit numbers", rng.integers(0, 1 << 60, n)),
        "Prices": ("floats with 2 decimals, 0.00 to 999.99", np.round(rng.uniform(0, 1000, n), 2)),
        "Random floats": ("all bits of a float64 in use", rng.normal(0, 1, n)),
    }


def shapes(n: int = 131_072) -> dict:
    """One row group of each shape. For the size with one encoding alone, the writer may use no other in the first level."""
    everything = set(ENCODINGS) - {"raw", "str_raw"}
    path = Path(tempfile.mkdtemp()) / "x.brw"
    out = []

    def written(values, **options) -> tuple[int, str]:
        bw.write_table(pa.table({"x": values}), path, **options)
        with bw.open(path) as f:
            return f.sizes()["x"], f.describe("x")[0]

    for name, (what, values) in _shapes(n).items():
        size, tree = written(values)
        row = {"name": name, "what": what, "plain": int(values.nbytes), "bytes": size, "encoding": tree, "first": [v.item() for v in values[:8]], "alone": {}}
        for encoding in ("const", "bitpack", "decimal", "dict", "rle", "sparse", "scale"):
            # Its kids are integers and may be bit-packed, or the comparison would be between things that nobody uses.
            allowed = {encoding, "bitpack"}
            size, tree = written(values, disable=sorted(everything - allowed), max_depth=1)
            if tree.startswith(encoding):
                row["alone"][encoding] = {"bytes": size, "encoding": tree}
        row["alone"]["raw"] = dict(zip(("bytes", "encoding"), written(values, disable=sorted(everything), max_depth=0)))
        out.append(row)
    path.unlink()
    return {"rows": n, "shapes": out}


# ---- symbols ----

def _addresses(n: int) -> list[str]:
    """Made-up web addresses. The data sets have real ones, but these need not be on a web page."""
    rng = np.random.default_rng(3)
    hosts = ["www.example.com", "shop.example.org", "news.example.net", "maps.example.com", "blog.example.org"]
    words = ["garden", "kitchen", "bicycle", "holiday", "weather", "football", "station", "library", "camera", "winter", "summer", "museum"]
    pick = lambda options: options[rng.integers(0, len(options))]
    return [f"https://{pick(hosts)}/{pick(words)}/{pick(words)}-{pick(words)}?id={rng.integers(1000, 999_999)}" for _ in range(n)]


def symbols(n: int = 131_072) -> dict:
    texts = _addresses(n)
    path = Path(tempfile.mkdtemp()) / "x.brw"
    bw.write_table(pa.table({"url": texts}), path, disable=["dict", "zstd"])
    raw = path.read_bytes()
    footer = struct.unpack_from("<Q", raw, len(raw) - 32)[0]
    chunk, length = struct.unpack_from("<QQ", raw, footer + 40 + 16)
    node = chunk + 16                               # the chunk has no nulls, so the root node follows its head
    encoding = raw[node]
    assert encoding == ENCODINGS["fsst"], encoding
    table_len = struct.unpack_from("<Q", raw, node + 16)[0]
    table = raw[node + 24:node + 24 + table_len]
    count = table[0]
    lengths, at, found = table[1:1 + count], 1 + count, []
    for size in lengths:
        found.append(table[at:at + size].decode("latin-1"))
        at += size
    data_at = node + 24 + (table_len + 7) // 8 * 8
    data_len = struct.unpack_from("<Q", raw, data_at)[0]
    path.unlink()
    plain = sum(map(len, texts))
    return {"symbols": found, "examples": texts[:6], "strings": n, "plain": plain, "compressed": data_len, "table": table_len, "chunk": length}


# ---- blocks ----

def blocks() -> dict:
    """Bounds of the first 512 blocks of some columns, and how many rows pass `>= constant` for 201 constants."""
    out = {}
    wanted = {"taxi": ["pickup_datetime", "trip_distance", "pickup_location_id", "total_amount"], "sensors": ["ts", "temperature", "noise"], "hits": ["EventTime", "CounterID"]}
    n = 512 * 1024
    for data, names in wanted.items():
        table = first_rows(data, names, n)
        for name in names:
            column = table[name].combine_chunks()
            kind = str(column.type)
            values = np.asarray(column.cast(pa.int64()) if pa.types.is_temporal(column.type) else column.fill_null(0), dtype=np.float64)
            parts = values.reshape(512, 1024)
            grid = np.linspace(values.min(), values.max(), 201)
            digits = lambda x: [round(float(v), 4) for v in x]
            out[f"{data}.{name}"] = {"data": data, "column": name, "type": kind, "rows": n, "low": digits(parts.min(axis=1)), "high": digits(parts.max(axis=1)),
                                     "grid": digits(grid), "rows_at_least": [int((values >= g).sum()) for g in grid]}
    return out


def main(names: list[str]) -> None:
    OUT.mkdir(exist_ok=True)
    everything = {f.__name__: f for f in (queries, columns, anatomy, shapes, symbols, blocks)}
    for name in names or everything:
        text = json.dumps(everything[name](), separators=(",", ":"), default=str)
        (OUT / f"{name}.json").write_text(text + "\n")
        print(f"{name}: {len(text):,} bytes")


if __name__ == "__main__":
    main(sys.argv[1:])
