"""Records the numbers of chapter 1, "Rows, columns, and where the time goes". It needs the library and the files that
bench/query_times.py writes. The site itself is built from the recorded JSON and needs none of them.

    .venv/bin/python docsite/record_journey.py [names, all by default]

journey    two queries on the taxi file: what a reader of Parquet that decodes all values reads, decompresses and decodes,
           and what barrow reads and decodes
roworder   one million taxi trips as text, row by row and column by column, how small zstd makes each of the two, and the
           size of the same trips as a barrow file"""

import json
import re
import sys
import tempfile
from pathlib import Path

import numpy as np
import pyarrow as pa
import pyarrow.compute as pc
import pyarrow.parquet as pq

ROOT = Path(__file__).resolve().parent.parent
sys.path[:0] = [str(ROOT / "bench"), str(ROOT / "python")]

import common  # noqa: E402
from queries import QUERIES  # noqa: E402
from record import brw, first_rows  # noqa: E402

import barrow as bw  # noqa: E402

OUT = Path(__file__).resolve().parent / "recorded"
BLOCK = 1024
SPARSE_SHARE = 10       # src/exec_scan.c: with fewer than one row in 10 left, rows are read one by one, not by the block

# The columns of a filter with a function that tests them, and the columns that are needed after it.
WANTED = {
    "taxi1": ({"trip_distance": lambda v: v > 10, "passenger_count": lambda v: (v >= 2) & (v <= 4)}, ["total_amount"]),
    "taxi6": ({"passenger_count": lambda v: v == 1}, ["fare_amount", "tip_amount", "tolls_amount"]),
}


def _entries(tree: str) -> int:
    """Bytes of the lists that barrow decodes when it opens a chunk: 8 for each entry of a dictionary, and 12 for each
    value that a SPARSE node lists with its position."""
    return sum(int(n) * (8 if kind == "dict" else 12) for kind, n in re.findall(r"(dict|sparse)\[(\d+)\]", tree))


def journey() -> list[dict]:
    path = common.OUT / "taxi.zstd.parquet"             # written by DuckDB, and read by it in bench/query_times.py
    meta = pq.ParquetFile(path).metadata
    index = {meta.row_group(0).column(c).path_in_schema: c for c in range(meta.num_columns)}
    out = []
    with bw.open(common.OUT / "taxi.brw") as f:
        rows, rg_rows = f.num_rows, 131_072
        sizes = f.sizes()
        for query in (q for q in QUERIES if q.name in WANTED):
            tests, later = WANTED[query.name]
            table = f.scan(list(tests), strings="utf8").to_arrow()
            passed = np.ones(rows, bool)
            for name, test in tests.items():
                passed &= test(table[name].to_numpy())
            blocks = np.add.reduceat(passed, np.arange(0, rows, BLOCK))
            decoded = 0
            for start in range(0, rows, rg_rows):
                here = passed[start:start + rg_rows]
                left = int(here.sum())
                if left < len(here) // SPARSE_SHARE:
                    decoded += left
                else:
                    ends = np.minimum(np.arange(start, start + len(here), BLOCK) + BLOCK, start + len(here))
                    decoded += int(sum(e - s for s, e in zip(range(start, start + len(here), BLOCK), ends) if passed[s:e].any()))
            query.run(f, {}, 1)
            stats = f.last_stats
            assert stats.rows_passed == passed.sum() and stats.rows_scanned == rows, stats
            # A reader of Parquet may skip the row groups that the bounds in the footer rule out. None of them is.
            for g in range(meta.num_row_groups):
                for name, test in tests.items():
                    s = meta.row_group(g).column(index[name]).statistics
                    values = np.linspace(s.min, s.max, 1001) if isinstance(s.min, float) else np.arange(s.min, s.max + 1)
                    assert test(values).any(), (g, name)
            columns = [{"name": n, "use": "filter" if n in tests else "result", "barrow": sizes[n],
                        "opened": sum(map(_entries, f.describe(n))),
                        "compressed": sum(meta.row_group(g).column(index[n]).total_compressed_size for g in range(meta.num_row_groups)),
                        "pages": sum(meta.row_group(g).column(index[n]).total_uncompressed_size for g in range(meta.num_row_groups)),
                        "width": 8} for n in [*tests, *later]]
            assert stats.bytes_touched == sum(c["barrow"] for c in columns), stats
            out.append({"name": query.name, "sql": query.sql.replace("{t}", "taxi"), "rows": rows, "passed": int(passed.sum()),
                        "decoded": decoded, "blocks": len(blocks), "blocks_with_rows": int((blocks > 0).sum()),
                        "row_groups": f.num_row_groups, "parquet_row_groups": meta.num_row_groups, "columns": columns})
    return out


def roworder(n: int = 1_000_000, level: int = 3) -> dict:
    """The same characters in two orders. Both start as text, so nobody has to believe in a clever encoding."""
    with bw.open(brw("taxi")) as f:
        names = f.schema.names
    table = first_rows("taxi", names, n)
    text = [pc.fill_null(c.cast(pa.string()), "").combine_chunks() for c in table.columns]
    lines = pc.binary_join_element_wise(*text, ",")
    by_row = "\n".join(lines.to_pylist()).encode() + b"\n"
    by_column = b"".join("\n".join(c.to_pylist()).encode() + b"\n" for c in text)
    assert len(by_row) == len(by_column)
    codec = pa.Codec("zstd", compression_level=level)
    path = Path(tempfile.mkdtemp()) / "x.brw"
    bw.write_table(table, path)
    barrow = path.stat().st_size
    path.unlink()
    return {"rows": n, "columns": len(text), "level": level, "plain": len(by_row), "by_row": len(codec.compress(by_row)),
            "by_column": len(codec.compress(by_column)), "barrow": barrow}


def main(names: list[str]) -> None:
    everything = {f.__name__: f for f in (journey, roworder)}
    for name in names or everything:
        text = json.dumps(everything[name](), separators=(",", ":"))
        (OUT / f"{name}.json").write_text(text + "\n")
        print(f"{name}: {len(text):,} bytes")


if __name__ == "__main__":
    main(sys.argv[1:])
