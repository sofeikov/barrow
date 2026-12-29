"""Records what the chapters "Grouping, adding up and joining" and "Eight cores, one answer" show of real files.
See record.py for what it needs. It takes a few seconds.

    .venv/bin/python docsite/record_engine.py

groups       how many rows and how many groups some queries have
runs         in how many runs the first row group of a column is stored
row_groups   the size of one column in each row group, and how many rows a filter leaves in each
sums         the sum of one column of floats, from barrow and DuckDB with different numbers of threads"""

import json
import re
from pathlib import Path

import duckdb
import numpy as np
import pyarrow as pa
import pyarrow.compute as pc
from record import OUT, brw, common  # noqa: I001  (record.py makes the next two importable)

import barrow as bw
from barrow._lib import lib

GROUPS = {"cb07": ("hits", ["AdvEngineID"], bw.col("AdvEngineID") != 0), "cb15": ("hits", ["UserID"], None), "cb16": ("hits", ["UserID", "SearchPhrase"], None),
          "cb32": ("hits", ["WatchID", "ClientIP"], None), "cb33": ("hits", ["URL"], None), "cb35": ("hits", ["ClientIP"], None),
          "adv6": ("hits", ["EventTime"], None), "taxi2": ("taxi", ["payment_type"], None)}
FIRST_DAY, LAST_DAY = 15887, 15917      # 2013-07-01 and 2013-07-31, in days since 1970


def groups(files: dict[str, bw.File]) -> dict:
    out = {}
    for name, (data, keys, where) in GROUPS.items():
        found = files[data].query([bw.count()], where=where, group_by=keys, threads=2)
        out[name] = {"rows": pc.sum(found["count"]).as_py(), "groups": found.num_rows}
    return out


def runs(f: bw.File, column: str) -> dict:
    tree = f.describe(column)[0]
    return {"column": column, "rows": 131_072, "runs": int(re.match(r"rle\[(\d+)\]", tree)[1]), "encoding": tree}


def row_groups(f: bw.File) -> dict:
    url = f.column_names.index("URL")
    t = f.scan(["CounterID", "EventDate", "DontCountHits", "IsRefresh", "URL"], threads=2).to_arrow()
    day = t["EventDate"].cast(pa.int32())
    tests = [pc.equal(t["CounterID"], 62), pc.greater_equal(day, FIRST_DAY), pc.less_equal(day, LAST_DAY),
             pc.equal(t["DontCountHits"], 0), pc.equal(t["IsRefresh"], 0), pc.not_equal(t["URL"], "")]
    passed = np.logical_and.reduce([np.asarray(x) for x in tests])
    return {"url_bytes": [lib.brw_chunk_bytes(f._handle(), rg, url) for rg in range(f.num_row_groups)],
            "cb36_rows": [int(passed[at:at + 131_072].sum()) for at in range(0, len(passed), 131_072)]}


def sums(f: bw.File) -> dict:
    column = "total_amount"
    values = f.scan([column], threads=2).to_arrow()[column].to_numpy()
    cents = np.rint(values * 100).astype(np.int64)
    assert (cents / 100 == values).all(), "the column has more than 2 decimals, so the sum in cents is not the exact one"
    con = duckdb.connect(str(common.OUT / "queries.duckdb"), read_only=True)
    theirs = []
    for threads in (1, 2, 8, 8, 8):
        con.execute(f"set threads = {threads}")
        theirs.append({"threads": threads, "sum": repr(con.execute(f"select sum({column}) from taxi").fetchone()[0])})
    whole, part = divmod(int(cents.sum()), 100)
    return {"column": column, "rows": len(values), "exact": f"{whole}.{part:02}", "one_by_one": repr(float(np.cumsum(values)[-1])),
            "barrow": [{"threads": t, "sum": repr(f.query([bw.sum(column)], threads=t)[0][0].as_py())} for t in (1, 2, 8, 8, 8)], "duckdb": theirs}


def main() -> None:
    files = {data: bw.open(brw(data)) for data in ("hits", "taxi")}
    out = {"groups": groups(files), "runs": runs(files["hits"], "UserID"), "row_groups": row_groups(files["hits"]), "sums": sums(files["taxi"])}
    path = Path(OUT) / "engine.json"
    path.write_text(json.dumps(out, separators=(",", ":")) + "\n")
    print(path.read_text())


if __name__ == "__main__":
    main()
