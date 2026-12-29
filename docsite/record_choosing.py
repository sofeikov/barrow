"""Records how good the choices of the writer are, and how much they differ between row groups: `docsite/recorded/choosing.json`.
It needs the library, the data sets and the files that bench/query_times.py and bench/text.py write.

    .venv/bin/python docsite/record_choosing.py

others   the first four row groups of each column of the three data sets, written with the default options and then with one
         encoding forbidden, or a third level allowed. When one of these files has a smaller chunk, the writer did not
         find the smallest form. Only sizes and the names of encodings are kept
shapes   for each column of the whole files: the encoding trees of its row groups without their numbers, and how many
         row groups have each"""

import json
import re
import tempfile
from collections import Counter
from pathlib import Path

import pyarrow as pa
import pyarrow.parquet as pq
from record import FILES, OUT, brw, common

import barrow as bw
from barrow._lib import ENCODINGS, lib

GROUPS = 4
ROWS = 131_072 * GROUPS
OTHERS = {f"no {name}": {"disable": [name]} for name in ENCODINGS if name not in ("raw", "zstd")} | {"depth 3": {"max_depth": 3}}


def _first_rows() -> dict[str, pa.Table]:
    """The first rows of the three data sets, as common.py makes them, without the months and parts that are not needed."""
    hits = common._text(pq.read_table(common.DATA / "hits_0.parquet").slice(0, ROWS))
    i = hits.schema.get_field_index("EventDate")
    hits = hits.set_column(i, "EventDate", hits.column(i).cast(pa.int32()).cast(pa.date32()))
    with bw.open(brw("taxi")) as f:
        names = f.column_names          # without the columns that are all null
    taxi = pq.read_table(common.DATA / "taxi_2019_01.parquet", columns=names).slice(0, ROWS).replace_schema_metadata(None)
    return {"hits": hits, "taxi": taxi, "sensors": common.load_sensors().slice(0, ROWS)}


def _chunks(table: pa.Table, path: Path, **options) -> dict[str, list[tuple[int, str]]]:
    """The bytes and the encoding tree of each column chunk."""
    bw.write_table(table, path, threads=4, **options)
    with bw.open(path) as f:
        return {name: [(lib.brw_chunk_bytes(f._file, rg, i), tree) for rg, tree in enumerate(f.describe(name))] for i, name in enumerate(f.column_names)}


def others() -> list[dict]:
    path, out = Path(tempfile.mkdtemp()) / "x.brw", []
    for data, table in _first_rows().items():
        chosen = _chunks(table, path)
        rest = {name: _chunks(table, path, **options) for name, options in OTHERS.items()}
        for column, chunks in chosen.items():
            for rg, (size, tree) in enumerate(chunks):
                variant = min(rest, key=lambda v: rest[v][column][rg][0])
                best, other = rest[variant][column][rg]
                out.append({"data": data, "column": column, "rg": rg, "bytes": size, "tree": tree,
                            "best": min(best, size), **({"variant": variant, "best_tree": other} if best < size else {})})
    path.unlink()
    return out


def _shape(tree: str) -> str:
    return re.sub(r"<[^>]*>|\[\d+\]", "", tree)


def shapes() -> dict:
    out = {}
    for data in FILES:
        with bw.open(brw(data)) as f:
            out[data] = {name: Counter(map(_shape, f.describe(name))).most_common() for name in f.column_names}
    return out


def main() -> None:
    result = {"rows": ROWS, "others": others(), "shapes": shapes()}
    path = OUT / "choosing.json"
    path.write_text(json.dumps(result, separators=(",", ":")) + "\n")
    print(f"{path.name}: {path.stat().st_size:,} bytes")


if __name__ == "__main__":
    main()
