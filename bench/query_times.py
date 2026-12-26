"""The queries of queries.py in barrow, and in DuckDB on Parquet (zstd) and on its own database file.

    python bench/query_times.py [--threads 1 8] [--rounds 7] [query names, all by default]

Every result is fetched as an Arrow table, and every file is in the page cache. "warm" uses one file handle
for all rounds, as an application would; "fresh" opens the file in each round, so it also pays for the
footer and for the dictionaries. DuckDB keeps its connection, and is told to keep the Parquet footers too.
"""

import argparse
import time

import common
import duckdb
from queries import QUERIES

import barrow as bw

ENGINES = ["warm", "fresh", "parquet", "native"]


def prepare() -> duckdb.DuckDBPyConnection:
    """Write the files that are missing. Returns a connection with a schema for each kind of file."""
    con = duckdb.connect()
    con.execute(f"SET parquet_metadata_cache = true; ATTACH '{common.OUT / 'queries.duckdb'}' AS native; CREATE SCHEMA parquet")
    there = {name for name, in con.execute("SELECT table_name FROM duckdb_tables() WHERE database_name = 'native'").fetchall()}
    for name in common.DATASETS:
        brw, parquet = common.OUT / f"{name}.brw", common.OUT / f"{name}.zstd.parquet"
        if not brw.exists():
            bw.write_table(common.dataset(name), brw)
        if not parquet.exists():
            con.register("source", common.dataset(name))
            con.execute(f"COPY source TO '{parquet}' (FORMAT parquet, COMPRESSION zstd)")
        if name not in there:
            con.execute(f"CREATE TABLE native.{name} AS FROM '{parquet}'; CHECKPOINT native")
        con.execute(f"CREATE VIEW parquet.{name} AS FROM '{parquet}'")
    return con


def runs(query, con, handles, threads: int) -> dict:
    """What to time, by the name of the engine."""
    dims = {"zones": handles["zones"]}

    def fresh():
        with bw.open(common.OUT / f"{query.data}.brw") as f:
            return query.run(f, dims, threads)

    def sql(schema):
        con.execute(f"SET threads = {threads}; USE {schema}")
        return lambda: con.sql(query.sql.format(t=query.data)).to_arrow_table()
    return {
        "warm": lambda: lambda: query.run(handles[query.data], dims, threads), "fresh": lambda: fresh,
        "parquet": lambda: sql("memory.parquet"), "native": lambda: sql("native.main"),
    }


def main() -> None:
    args = argparse.ArgumentParser()
    args.add_argument("names", nargs="*")
    args.add_argument("--threads", type=int, nargs="+", default=[1, 8])
    args.add_argument("--rounds", type=int, default=7)
    args = args.parse_args()
    con = prepare()
    handles = {name: bw.open(common.OUT / f"{name}.brw") for name in common.DATASETS}
    rows = []
    for threads in args.threads:
        print(f"\n{threads} thread{'s' * (threads > 1)}, milliseconds: the fastest of {args.rounds} rounds"
              f"\n{'query':<7}{'warm':>9}{'fresh':>9}{'parquet':>9}{'native':>9}{'parquet/warm':>14}{'native/warm':>13}  what")
        for query in QUERIES:
            if args.names and query.name not in args.names:
                continue
            row = {"query": query.name, "threads": threads}
            for engine, make in runs(query, con, handles, threads).items():
                least, median, _ = common.best(make(), args.rounds)
                row[engine], row[f"{engine}_median"] = least * 1e3, median * 1e3
                time.sleep(0.02)
            rows.append(row)
            print(f"{query.name:<7}" + "".join(f"{row[e]:9.2f}" for e in ENGINES)
                  + f"{row['parquet'] / row['warm']:13.1f}x{row['native'] / row['warm']:12.1f}x  {query.what}", flush=True)
    if not args.names:
        common.save("queries", rows)


if __name__ == "__main__":
    main()
