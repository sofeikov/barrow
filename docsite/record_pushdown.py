"""Records who tests which part of a WHERE, for the figure `pushdown`: barrow, pyarrow or DuckDB.

    .venv/bin/python docsite/record_pushdown.py

Every entry is run on the made-up trips of the page "Get started". What each of the three tests, and how many rows it lets
through, is read from the dataset and from DuckDB's EXPLAIN. By hand are only the reasons, and which words of the SQL belong
to whom. An entry whose words do not fit to what happened stops the script."""

import datetime as dt
import json
import sys
import tempfile
from pathlib import Path

import duckdb
import numpy as np
import pyarrow as pa

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "python"))

import barrow as bw  # noqa: E402
import barrow.duckdb as bridge  # noqa: E402
from barrow import _lib, col  # noqa: E402
from barrow.expr import Condition  # noqa: E402

OUT = Path(__file__).resolve().parent / "recorded" / "pushdown.json"
SIGNS = {_lib.OP_GT: ">", _lib.OP_GE: ">=", _lib.OP_LT: "<", _lib.OP_LE: "<=", _lib.OP_EQ: "=", _lib.OP_NE: "<>"}
B, P, D, BP = "barrow", "pyarrow", "duckdb", "both"      # "both": barrow tests it first, and pyarrow once more

# Group, parts of the WHERE with who tests each, and the reason.
ENTRIES = [
    ("Several conditions", [("pickup >= '2024-03-20'", BP), " AND ", ("(passengers = 4 OR payment = 'free')", P), " AND ", ("address LIKE '%Bridge%'", D)],
     "All three have work here. barrow takes the date. The OR needs two columns, so barrow cannot test it, and pyarrow tests the filter on the rows that are left. "
     "It tests the date once more, because the filter comes as one piece. DuckDB never hands over a search in text."),
    ("One column and a constant", [("payment = 'cash'", B)],
     "The best case. In each row group, barrow looks up the code of 'cash' in the dictionary, and compares codes of 2 bits. No text is made for this, and DuckDB does not even get the column."),
    ("One column and a constant", [("pickup >= '2024-03-20'", B)],
     "The footer has the first and the last time of each row group. Most row groups end before that day, so barrow does not read them at all."),
    ("One column and a constant", [("distance <= 10", B)],
     "Smaller than a constant means the same to all three programs. Compare it with the next condition."),
    ("One column and a constant", [("distance > 10", D)],
     "To DuckDB, NaN is larger than every number, so it has to pass this test. To pyarrow it is not. DuckDB hands over no >, >= or <> on floats, and tests the decoded column. "
     "This table has no NaN, but DuckDB cannot know."),
    ("One column and a constant", [("passengers > 2.5", D)],
     "The column has integers and the constant is not one. DuckDB turns every value into a decimal number first, and a converted column is not handed over. Written as passengers >= 3, the condition goes to barrow."),
    ("One column and a constant", [("address LIKE '%Bridge%'", D)],
     "DuckDB 2.0 hands over no LIKE with a % in it. So barrow decodes a million addresses, and DuckDB searches them. The next condition is the way around."),
    ("One column and a constant", "where",
     "The same search as a condition of the dataset. barrow searches each different address of a row group once, and hands out only the rows that match. DuckDB sees a smaller table and knows nothing about the search."),
    ("DuckDB rewrites it first", [("pickup::DATE = '2024-02-14'", B)],
     "A function on a column looks like a lost case. But DuckDB knows that a day is a range of times, and hands over two comparisons. year(pickup) = 2024 and date_trunc('day', pickup) = ... work in the same way."),
    ("DuckDB rewrites it first", [("passengers + 1 = 4", B)],
     "DuckDB moves the 1 to the other side, and hands over passengers = 3."),
    ("Several conditions", [("passengers = 3 OR passengers = 4", B)],
     "An OR between equalities of one column is a list of values. barrow tests it as passengers IN (3, 4)."),
    ("Several conditions", [("payment NOT IN ('cash', 'free')", B)],
     "Two conditions for barrow: one for each constant. With more than 100 constants, pyarrow gets the filter."),
    ("Several conditions", [("passengers = 4 OR payment = 'free'", P)],
     "DuckDB hands this over, but barrow has no OR between two columns. So barrow decodes both columns, and pyarrow tests the filter before DuckDB sees a row."),
    ("Several conditions", [("passengers = 4", B), " AND ", ("address LIKE '%Bridge%'", D)],
     "An AND can be taken apart. barrow tests the first half, and hands out addresses only for the rows that pass. DuckDB searches in these few."),
    ("Several conditions", [("fare > 4 * distance", D)],
     "A comparison of two columns has no constant to translate. barrow has no such test, and DuckDB does not hand it over."),
]


def trips(n: int = 1_000_000) -> pa.Table:
    """The table of the page "Get started"."""
    rng = np.random.default_rng(1)
    distance = rng.gamma(2, 1.6, n).round(1)
    streets = [f"{name} {kind}" for name in ("Station", "Bridge", "Church", "Park", "Mill", "Garden") for kind in ("Road", "Street", "Lane")]
    return pa.table({
        "pickup": np.datetime64("2024-01-01") + np.sort(rng.integers(0, 90 * 86_400, n)).astype("timedelta64[s]"),
        "zone": rng.integers(1, 41, n),
        "distance": distance,
        "passengers": rng.choice([1, 2, 3, 4], n, p=[.75, .15, .06, .04]),
        "payment": rng.choice(["card", "cash", "free"], n, p=[.70, .28, .02]),
        "fare": (3 + 2.5 * distance).round(2),
        "address": [f"{number} {streets[k]}" for number, k in zip(rng.integers(1, 999, n), rng.integers(0, len(streets), n))],
    })


# ---- what happens in a scan ----

seen: dict = {}


def _counted(reader: pa.RecordBatchReader, name: str) -> pa.RecordBatchReader:
    seen[name] = 0

    def batches():
        for batch in reader:
            seen[name] += batch.num_rows
            yield batch
    return pa.RecordBatchReader.from_batches(reader.schema, batches())


class _CountedScan:
    def __init__(self, scan):
        self._scan = scan

    def reader(self):
        return _counted(self._scan.reader(), "barrow")


def watch() -> None:
    """Count the rows that leave barrow, and those that leave pyarrow."""
    original = bridge._reader
    bridge._reader = lambda scan, *more: _counted(original(_CountedScan(scan), *more), "pyarrow")


def plan(node: dict):
    yield node
    for child in node.get("children", []):
        yield from plan(child)


def constant(column: str, value):
    """A constant of a test, as Python has it. The bridge has times as numbers in the unit of the column, here seconds."""
    if column != "pickup":
        return value
    return dt.datetime(1970, 1, 1) + dt.timedelta(seconds=float(value))


def as_text(column: str, op: int, values: list) -> str:
    texts = [f"'{v}'" if isinstance(v, (str, dt.datetime)) else f"{v:g}" for v in values]
    return f"{column} IN ({', '.join(texts)})" if op == _lib.OP_IN else f"{column} {SIGNS[op]} {texts[0]}"


def record(con, path: Path, group: str, parts, why: str) -> dict:
    where = parts == "where"
    data = bw.dataset(path, col("address").contains("Bridge")) if where else bw.dataset(path)
    con.register("trips", data)
    words = "true" if where else "".join(p if isinstance(p, str) else p[0] for p in parts)
    rows = con.execute(f"SELECT count(*) FROM trips WHERE {words}").fetchone()[0]
    given = seen.copy()
    assert rows == con.execute(f"SELECT count(*) FROM own WHERE {'contains(address, $1)' if where else words}", ["Bridge"] if where else None).fetchone()[0], words

    scan = data.last_scan
    tests = []
    if scan.tests:
        found, _ = data._tests(bridge._parse(data._filter)[0])
        tests = [(x, op, tuple(constant(x, v) for v in values)) for x, op, values in found]
    condition = col("address").contains("Bridge") if where else Condition(tuple(tests)) if tests else None
    data.file.query(bw.count(), condition)
    stats = data.file.last_stats
    assert stats.rows_passed == given["barrow"], words

    nodes = [n for top in json.loads(con.execute(f"EXPLAIN (FORMAT json) SELECT count(*) FROM trips WHERE {words}").fetchone()[1]) for n in plan(top)]
    kept = [p[0] for p in parts if p[-1] == D and not isinstance(p, str)]
    who = {p[1] for p in parts if not isinstance(p, str)}
    assert any(n["name"] == "FILTER" for n in nodes) == bool(kept), words
    assert (scan.rest is not None) == bool(who & {P, BP}), words
    assert bool(tests) == bool(who & {B, BP}), words
    return {
        "group": group, "sql": [[p, None] if isinstance(p, str) else list(p) for p in ([] if where else parts)], "where": 'col("address").contains("Bridge")' if where else None,
        "barrow": ['address contains "Bridge"'] if where else [as_text(*t) for t in tests],
        "pyarrow": str(scan.rest) if scan.rest is not None else None, "duckdb": kept, "why": why,
        "rows": [data.file.num_rows, given["barrow"], given["pyarrow"], rows], "row_groups": [stats.rgs_pruned, stats.rgs_total], "columns": scan.columns,
    }


def main() -> None:
    watch()
    path = Path(tempfile.mkdtemp()) / "trips.brw"
    table = trips()
    bw.write_table(table, path)
    con = duckdb.connect()
    con.register("source", table)
    con.execute("CREATE TABLE own AS FROM source")
    entries = [record(con, path, *e) for e in ENTRIES]
    path.unlink()
    OUT.write_text(json.dumps({"rows": table.num_rows, "columns": table.column_names, "entries": entries}, separators=(",", ":")) + "\n")
    for e in entries:
        print("".join(p for p, _ in e["sql"]) or e["where"], "| barrow", e["barrow"], "| pyarrow", e["pyarrow"], "| duckdb", e["duckdb"], e["rows"], e["row_groups"], e["columns"])
    print(f"{OUT.name}: {OUT.stat().st_size:,} bytes")


if __name__ == "__main__":
    main()
