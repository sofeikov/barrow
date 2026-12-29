"""Records what the bounds of blocks decide: `docsite/recorded/filters.json`. It needs the library, the data sets and the files
that bench/query_times.py writes.

    .venv/bin/python docsite/record_filters.py

steps        for the columns of blocks.json: 101 constants, each at a value of the column, so that about 100, 99, 98 ... 0 of
             100 rows are `>= constant`, and how many rows are. blocks.json has the constants at equal distances, which says
             little about a column with a few very large values
conditions   for conditions of bench/queries.py, each alone: how many row groups the footer rules out, and how many blocks of
             the others have no row that passes by their bounds, only such rows, or perhaps both. These are the bounds in
             the file: a dictionary has those of its codes, and a block of decimals leaves out its outliers, which are
             compared one by one. `compared` is the number of values in the last kind of block, and of these outliers.
             `look_by_value` counts the last kind as it would be with the smallest and largest value of each block"""

import datetime as dt
import json
import struct

import numpy as np
import pyarrow as pa
from record import OUT, brw, common

import barrow as bw
from barrow._lib import ENCODINGS

BLOCK, GROUP, FIRST = 1024, 131_072, 512 * 1024
STEPS = {"taxi": ["pickup_datetime", "trip_distance"], "sensors": ["ts", "temperature", "noise"], "hits": ["EventTime"]}
MS = lambda *t: dt.datetime(*t, tzinfo=dt.timezone.utc).timestamp() * 1000
CONDITIONS = [          # query, data, column, condition in words, smallest and largest value that pass
    ("sens1", "sensors", "ts", "one hour", MS(2023, 11, 15), MS(2023, 11, 15, 1)),
    ("taxi5", "taxi", "pickup_datetime", "one day", MS(2019, 2, 10), MS(2019, 2, 11) - 1),
    ("sens2", "sensors", "temperature", "> 27.5", np.nextafter(27.5, 99), np.inf),
    ("sens2", "sensors", "voltage", "< 3.28", -np.inf, np.nextafter(3.28, 0)),
    ("taxi4", "taxi", "total_amount", "> 500", np.nextafter(500, 999), np.inf),
    ("taxi1", "taxi", "trip_distance", "> 10", np.nextafter(10, 99), np.inf),
]


def _values(data: str, column: str) -> tuple[np.ndarray, np.ndarray]:
    """The values as float64, and where they are not null. A null takes the value before it, as in the file."""
    with bw.open(brw(data)) as f:       # one column of the file. The whole data set would take 5 GB of memory
        array = f.scan([column]).to_arrow()[column].combine_chunks()
    valid = np.asarray(array.is_valid())
    values = np.asarray(array.cast(pa.int64()) if pa.types.is_temporal(array.type) else array.fill_null(0), dtype=np.float64)
    return values, valid


def steps() -> dict:
    out = {}
    for data, names in STEPS.items():
        for name in names:
            ordered = np.sort(_values(data, name)[0][:FIRST])
            at = sorted({round(float(ordered[min(FIRST - 1, k * FIRST // 100)]), 4) for k in range(101)})      # digits as in blocks.json
            out[f"{data}.{name}"] = {"at": at, "rows": [int(FIRST - np.searchsorted(ordered, c)) for c in at]}
    return out


def _has_bounds(tree: str) -> bool:
    """Whether the encoding stores bounds for each block."""
    return tree.startswith(("bitpack", "decimal", "scale")) or (tree.startswith("dict") and "(bitpack" in tree.split(",")[0])


def _outcome(smallest: float, largest: float, first: float, last: float) -> str:
    if largest < first or smallest > last:
        return "none"
    return "every" if smallest >= first and largest <= last else "look"


def _keys(v: np.ndarray, tree: str, low: float, high: float) -> tuple[np.ndarray, float, float]:
    """What the bounds of the blocks are made of, and the smallest and largest key that pass. In a dictionary these are the
    codes. Its floats are sorted by their bits, so negative numbers come after all others."""
    if not tree.startswith("dict") or np.array_equal(v, v.astype(np.int64)):
        return v, low, high
    entries, codes = np.unique(v.view(np.uint64), return_inverse=True)
    hits = np.flatnonzero((entries.view(np.float64) >= low) & (entries.view(np.float64) <= high))
    assert len(hits) and hits[-1] - hits[0] + 1 == len(hits)
    return codes, hits[0], hits[-1]


def _narrow(raw: np.ndarray, at: int, n: int) -> tuple[np.ndarray, int]:
    """A narrow array of docs/FORMAT.md, and where the next part begins."""
    base, width = struct.unpack_from("<qQ", raw, at)
    kind = {1: np.uint8, 2: np.uint16, 4: np.uint32, 8: np.int64}
    offsets = np.frombuffer(raw, kind[width], n, at + 16).astype(np.int64) if width else np.zeros(n, np.int64)
    return offsets + base, at + 16 + (n * width + 7) // 8 * 8


def _decimal_bounds(path, column: int) -> list[tuple[np.ndarray, np.ndarray, int]]:
    """For each row group of a decimal column: the smallest and largest packed value of the blocks, and how many values are
    kept apart. Read as docs/FORMAT.md describes it."""
    raw = np.memmap(path, np.uint8, "r")
    footer = struct.unpack_from("<Q", raw, len(raw) - 32)[0]
    _, columns, groups = struct.unpack_from("<QII", raw, footer)
    out = []
    for rg in range(groups):
        chunk = struct.unpack_from("<Q", raw, footer + 40 + 16 * columns + 64 * (rg * columns + column))[0]
        n, _, validity = struct.unpack_from("<III", raw, chunk)
        node, blocks = chunk + 16 + ((n + 63) // 64 * 8 if validity else 0), (n + BLOCK - 1) // BLOCK
        assert raw[node] == ENCODINGS["decimal"] and struct.unpack_from("<I", raw, node + 4)[0] == n
        step = (blocks + 7) // 8 * 8                # widths, modes and scales have one byte for each block
        modes, scales = (np.frombuffer(raw, np.uint8, blocks, node + 16 + k * step) for k in (1, 2))
        assert (modes < 3).all()                    # no block of plain floats
        smallest, at = _narrow(raw, node + 16 + 3 * step, blocks)
        spans, at = _narrow(raw, at, blocks)
        apart, _ = _narrow(raw, at, blocks)
        value = lambda q: np.where(modes == 2, q * 10.0**scales, q / 10.0**scales)
        out.append((value(smallest), value(smallest + spans), int(apart.sum())))
    return out


def conditions() -> list[dict]:
    out = []
    for query, data, column, words, low, high in CONDITIONS:
        values, valid = _values(data, column)
        n = len(values)
        entry = {"query": query, "data": data, "column": column, "words": words, "rows": n, "passed": int(((values >= low) & (values <= high) & valid).sum()),
                 "groups": 0, "ruled_out": 0, "none": 0, "every": 0, "look": 0, "look_by_value": 0, "compared": 0}
        with bw.open(brw(data)) as f:
            trees, at = f.describe(column), f.column_names.index(column)
        assert all(map(_has_bounds, trees)), column
        decimals = _decimal_bounds(brw(data), at) if set(trees) == {"decimal"} else None
        for rg, start in enumerate(range(0, n, GROUP)):
            v, ok = values[start:start + GROUP], valid[start:start + GROUP]
            entry["groups"] += 1
            if not ok.any() or v[ok].max() < low or v[ok].min() > high:
                entry["ruled_out"] += 1
                continue
            key, first, last = _keys(v, trees[rg], low, high)
            entry["compared"] += decimals[rg][2] if decimals else 0
            for b, at in enumerate(range(0, len(v), BLOCK)):
                k, x = key[at:at + BLOCK], v[at:at + BLOCK]
                bounds = (decimals[rg][0][b], decimals[rg][1][b]) if decimals else (k.min(), k.max())
                kind = _outcome(*bounds, first, last)
                entry[kind] += 1
                entry["look_by_value"] += _outcome(x.min(), x.max(), low, high) == "look"
                entry["compared"] += len(x) if kind == "look" else 0
        out.append(entry)
        print(entry)
    return out


def main() -> None:
    result = {"steps": steps(), "conditions": conditions()}
    path = OUT / "filters.json"
    path.write_text(json.dumps(result, separators=(",", ":")) + "\n")
    print(f"{path.name}: {path.stat().st_size:,} bytes")


if __name__ == "__main__":
    main()
