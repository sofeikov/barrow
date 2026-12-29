"""Records what the bounds of blocks decide: `docsite/recorded/filters.json`. It needs the library, the data sets and the files
that bench/query_times.py writes.

    .venv/bin/python docsite/record_filters.py

steps        for the columns of blocks.json: 101 constants, each at a value of the column, so that about 100, 99, 98 ... 0 of
             100 rows are `>= constant`, and how many rows are. blocks.json has the constants at equal distances, which says
             little about a column with a few very large values
conditions   for conditions of bench/queries.py: how many row groups the footer rules out, and how many blocks of the others
             have no row that passes, only such rows, or both"""

import datetime as dt
import json

import numpy as np
import pyarrow as pa
from record import OUT, brw, common

import barrow as bw

BLOCK, GROUP, FIRST = 1024, 131_072, 512 * 1024
STEPS = {"taxi": ["pickup_datetime", "trip_distance", "pickup_location_id", "total_amount"], "sensors": ["ts", "temperature", "noise"], "hits": ["EventTime", "CounterID"]}
MS = lambda *t: dt.datetime(*t, tzinfo=dt.timezone.utc).timestamp() * 1000
CONDITIONS = [          # query, data, column, condition in words, smallest and largest value that pass
    ("sens1", "sensors", "ts", "one hour", MS(2023, 11, 15), MS(2023, 11, 15, 1)),
    ("taxi5", "taxi", "pickup_datetime", "one day", MS(2019, 2, 10), MS(2019, 2, 11) - 1),
    ("sens2", "sensors", "temperature", "> 27.5", np.nextafter(27.5, 99), np.inf),
    ("sens2", "sensors", "voltage", "< 3.28", -np.inf, np.nextafter(3.28, 0)),
    ("taxi4", "taxi", "total_amount", "> 500", np.nextafter(500, 999), np.inf),
    ("taxi1", "taxi", "trip_distance", "> 10", np.nextafter(10, 99), np.inf),
    ("taxi1", "taxi", "passenger_count", "between 2 and 4", 2, 4),
]


def _values(data: str, column: str) -> tuple[np.ndarray, np.ndarray]:
    """The values as float64, and where they are not null. A null takes the value before it, as in the file."""
    array = common.dataset(data)[column].combine_chunks()
    valid = np.asarray(array.is_valid())
    values = np.asarray(array.cast(pa.int64()) if pa.types.is_temporal(array.type) else array.fill_null(0), dtype=np.float64)
    return values, valid


def steps() -> dict:
    out = {}
    for data, names in STEPS.items():
        for name in names:
            ordered = np.sort(_values(data, name)[0][:FIRST])
            at = sorted({float(ordered[min(FIRST - 1, k * FIRST // 100)]) for k in range(101)})
            out[f"{data}.{name}"] = {"at": at, "rows": [int(FIRST - np.searchsorted(ordered, c)) for c in at]}
    return out


def _bounds(tree: str) -> bool:
    """Whether the encoding stores bounds for each block."""
    return tree.startswith(("bitpack", "decimal", "scale")) or (tree.startswith("dict") and "(bitpack" in tree.split(",")[0])


def conditions() -> list[dict]:
    out = []
    for query, data, column, words, low, high in CONDITIONS:
        values, valid = _values(data, column)
        n = len(values)
        entry = {"query": query, "data": data, "column": column, "words": words, "rows": n, "passed": int(((values >= low) & (values <= high) & valid).sum()),
                 "groups": 0, "ruled_out": 0, "none": 0, "every": 0, "look": 0}
        with bw.open(brw(data)) as f:
            trees = f.describe(column)
        entry["with_bounds"] = sum(map(_bounds, trees))
        for rg, start in enumerate(range(0, n, GROUP)):
            v, ok = values[start:start + GROUP], valid[start:start + GROUP]
            entry["groups"] += 1
            if not ok.any() or v[ok].max() < low or v[ok].min() > high:
                entry["ruled_out"] += 1
                continue
            for at in range(0, len(v), BLOCK):
                b, k = v[at:at + BLOCK], ok[at:at + BLOCK]
                kind = "none" if not k.any() or b[k].max() < low or b[k].min() > high else "every" if b[k].min() >= low and b[k].max() <= high else "look"
                entry[kind] += 1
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
