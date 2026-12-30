"""Filters with OR and NOT: barrow, DuckDB on its own file and on Parquet, and SQL over bw.dataset.

    python bench/conditions.py [--threads 1 8] [--rounds 15]

Each query counts the rows that pass and adds up one column. Times are the milliseconds of the fastest round, on open files
in the page cache. "alone" has the time of each part of the filter in a query of its own, on barrow. "tests" is the number
of conditions that DuckDB left to barrow. All engines must give the same result.

Takes about a minute, and 2 GB of memory when the files are there."""

import argparse
import math

import common
from query_times import prepare
from text import ensure, race

import barrow as bw
from barrow import col

number, tip, fare, distance = col("AdvEngineID"), col("tip_amount"), col("fare_amount"), col("trip_distance")
AIRPORTS = [132, 138]
# Name: table, column to add up, the filter for barrow and in SQL, and its parts.
QUERIES = {
    "two ranges": ("taxi", "total_amount", (distance < 1) | (distance > 20), "trip_distance < 1 OR trip_distance > 20", [distance < 1, distance > 20]),
    "two columns": ("taxi", "total_amount", (tip > 20) | (fare > 100), "tip_amount > 20 OR fare_amount > 100", [tip > 20, fare > 100]),
    "two lists": ("taxi", "total_amount", col("pickup_location_id").isin(AIRPORTS) | col("dropoff_location_id").isin(AIRPORTS),
                  "pickup_location_id IN (132, 138) OR dropoff_location_id IN (132, 138)", [col("pickup_location_id").isin(AIRPORTS), col("dropoff_location_id").isin(AIRPORTS)]),
    "text or number": ("hits", "ResolutionWidth", (col("SearchPhrase") != "") | (number != 0), "SearchPhrase <> '' OR AdvEngineID <> 0", [col("SearchPhrase") != "", number != 0]),
    "two searches": ("hits", "ResolutionWidth", col("URL").contains("google") | col("Title").contains("Google"), "URL LIKE '%google%' OR Title LIKE '%Google%'",
                     [col("URL").contains("google"), col("Title").contains("Google")]),
    "OR of ANDs": ("hits", "ResolutionWidth", ((col("RegionID") == 229) & (number != 0)) | ((col("CounterID") == 62) & (col("ResolutionWidth") > 1900)),
                   "(RegionID = 229 AND AdvEngineID <> 0) OR (CounterID = 62 AND ResolutionWidth > 1900)", [(col("RegionID") == 229) & (number != 0), (col("CounterID") == 62) & (col("ResolutionWidth") > 1900)]),
    "NOT IN": ("hits", "ResolutionWidth", ~col("RegionID").isin([229, 2, 208]), "RegionID NOT IN (229, 2, 208)", []),
}


def measure(name: str, con, files: dict, tables: dict, threads: int, rounds: int) -> dict:
    data, x, where, sql, parts = QUERIES[name]
    f, table = files[data], tables[data]
    text = f"SELECT count(*), sum({x}) FROM {{}} WHERE {sql}"
    con.execute(f"SET threads = {threads}")

    def query(condition):
        return lambda: list(f.query([bw.count(), bw.sum(x)], where=condition, threads=threads).to_pylist()[0].values())
    runs = {
        "barrow": query(where), "duckdb": lambda: con.execute(text.format(f"native.{data}")).fetchall()[0],
        "duckdb on parquet": lambda: con.execute(text.format(f"parquet.{data}")).fetchall()[0], "duckdb on barrow": lambda: con.execute(text.format(f"{data}_brw")).fetchall()[0],
    }
    con.register(f"{data}_brw", table)
    want = runs["duckdb"]()
    ms = race(runs, rounds, lambda engine, got: ensure(got[0] == want[0] and math.isclose(got[1], want[1], rel_tol=1e-9), f"{name}, {engine}"))
    tests = table.last_scan.tests
    alone = race({str(i): query(part) for i, part in enumerate(parts)}, rounds, lambda *_: None)
    return {"query": name, "table": data, "sql": sql, "threads": threads, "passed": want[0] / f.num_rows, "tests": tests, "ms": ms, "alone": list(alone.values())}


def main() -> None:
    args = argparse.ArgumentParser()
    args.add_argument("--threads", type=int, nargs="+", default=[1, 8])
    args.add_argument("--rounds", type=int, default=15)
    args = args.parse_args()
    con, paths = prepare(names=("hits", "taxi"))
    files, rows = {name: bw.open(path) for name, path in paths.items()}, []
    for threads in args.threads:
        tables = {name: bw.dataset(f, threads=threads) for name, f in files.items()}
        for name in QUERIES:
            rows.append(r := measure(name, con, files, tables, threads, args.rounds))
            print(threads, f"{name:<15}{r['passed']:7.2%} ", {k: round(v, 2) for k, v in r["ms"].items()}, "alone", [round(v, 2) for v in r["alone"]], "tests", r["tests"], flush=True)
        some = [r["ms"] for r in rows if r["threads"] == threads]
        for engine in list(some[0])[1:]:
            print(f"  barrow against {engine}: {math.exp(sum(math.log(ms[engine] / ms['barrow']) for ms in some) / len(some)):.2f}x")
    common.save("conditions", rows)


if __name__ == "__main__":
    main()
