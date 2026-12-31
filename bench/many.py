"""One table of 4,000,000 rows in 1, 4, 200 and 2,000 files, and the time to add rows to a file.

    python bench/many.py

The table is made up: 200 days of trips, in order of time. "barrow" is bw.sql on the open files, and "barrow, new" opens them
by a pattern in the query. "duckdb" is DuckDB on zstd Parquet files that are cut in the same way, also by a pattern. It does not
have to read their footers again. "take" gets 200,000 random rows of two columns. All take 8 threads, and the files are in the
page cache. The median of nine rounds counts, and the engines take turns.

For new rows there are three ways: append_table, a file of their own, and a new file of all rows.
"""

import shutil
import statistics
import time

import common
import numpy as np
import pyarrow as pa
import pyarrow.parquet as pq

ROWS, FILES, NEW = 4_000_000, (1, 4, 200, 2000), (1, 1000, 100_000, 1_000_000)
TAKE = np.random.default_rng(2).integers(0, ROWS, 200_000)
QUERIES = {
    "sum by a text of 500 values": "SELECT city, sum(fare), count(*) FROM {} GROUP BY city",
    "count and average by a number, with a filter": "SELECT zone, count(*), avg(fare) FROM {} WHERE meters < 200000 GROUP BY zone",
    "sum of one day": "SELECT sum(fare) FROM {} WHERE day = 77",
    "count of different ids": "SELECT count(DISTINCT id) FROM {}",
    "ten dearest trips": "SELECT id, fare FROM {} ORDER BY fare DESC LIMIT 10",
    "12,000 rows by a filter": "SELECT id, city, fare FROM {} WHERE meters < 3000",
}


def trips(n: int) -> pa.Table:
    rng = np.random.default_rng(1)
    cities = pa.array([f"city {k}" for k in range(500)])
    return pa.table({"day": np.arange(n) // (n // 200), "zone": rng.integers(0, 300, n), "fare": np.round(rng.exponential(20, n), 2),
                     "meters": rng.integers(0, 1_000_000, n), "city": cities.take(pa.array(rng.integers(0, 500, n))), "id": rng.permutation(n)})


def medians(fns: dict, rounds: int = 9) -> dict[str, float]:
    times = {name: [] for name in fns}
    for i in range(rounds + 1):
        for name in list(fns) if i % 2 else reversed(fns):
            start = time.perf_counter()
            fns[name]()
            times[name].append(time.perf_counter() - start)
    return {name: round(statistics.median(t[1:]) * 1e3, 3) for name, t in times.items()}


def queries(table: pa.Table, out) -> list[dict]:
    import duckdb

    import barrow as bw
    con, result = duckdb.connect(), []
    con.execute("SET threads = 8; SET parquet_metadata_cache = true")
    for count in FILES:
        folder = out / str(count)
        folder.mkdir()
        for k in range(count):
            a, b = k * ROWS // count, (k + 1) * ROWS // count
            bw.write_table(table.slice(a, b - a), folder / f"{k:04}.brw")
            pq.write_table(table.slice(a, b - a), folder / f"{k:04}.parquet", compression="zstd", row_group_size=122_880)
        pattern, parquet = f"'{folder}/*.brw'", f"'{folder}/*.parquet'"
        found = {"files": count, "mb": {kind: round(sum(p.stat().st_size for p in folder.glob(f"*.{kind}")) / 1e6, 1) for kind in ("brw", "parquet")},
                 "open": medians({"barrow": lambda: bw.open(folder / "*.brw").close()})["barrow"]}
        with bw.open(folder / "*.brw") as f:
            assert f.take(TAKE, ["id", "fare"]) == table.select(["id", "fare"]).take(TAKE)
            found["take"] = medians({"barrow": lambda: f.take(TAKE, ["id", "fare"], threads=8)})["barrow"]
            for name, text in QUERIES.items():
                answers = [sorted(map(str, t.to_pylist())) for t in (bw.sql(text.format("t"), t=f), con.sql(text.format(parquet)).to_arrow_table())]
                assert len(answers[0]) == len(answers[1]) and ("avg" in text or "sum" in text or answers[0] == answers[1]), text
                found[name] = medians({"barrow": lambda: bw.sql(text.format("t"), t=f, threads=8), "barrow, new": lambda: bw.sql(text.format(pattern), threads=8),
                                       "duckdb": lambda: con.sql(text.format(parquet)).to_arrow_table()})
        result.append(found)
        print(found, flush=True)
    return result


def new_rows(table: pa.Table, out) -> list[dict]:
    import barrow as bw
    result, whole = [], out / "whole.brw"
    bw.write_table(table, whole)
    for n in NEW:
        some, times = table.slice(0, n), {"append_table": [], "a file of their own": [], "all rows again": []}
        for i in range(9 if n < NEW[-1] else 3):
            path = shutil.copy(whole, out / "copy.brw")
            for name, fn in (("append_table", lambda: bw.append_table(some, path)), ("a file of their own", lambda: bw.write_table(some, out / "own.brw"))):
                start = time.perf_counter()
                fn()
                times[name].append(time.perf_counter() - start)
            if i < 2:
                all_rows = pa.concat_tables([table, some])
                start = time.perf_counter()
                bw.write_table(all_rows, out / "again.brw")
                times["all rows again"].append(time.perf_counter() - start)
        assert (out / "copy.brw").read_bytes() == (out / "again.brw").read_bytes()
        result.append({"new rows": n, **{name: round(statistics.median(t) * 1e3, 2) for name, t in times.items()}})
        print(result[-1], flush=True)
    return result


def main():
    out = common.OUT / "many"
    shutil.rmtree(out, ignore_errors=True)
    out.mkdir()
    table = trips(ROWS)
    common.save("many", queries(table, out) + new_rows(table, out))
    shutil.rmtree(out)


if __name__ == "__main__":
    main()
