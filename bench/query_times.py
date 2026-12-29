"""The queries of queries.py in barrow, and in DuckDB on Parquet (zstd) and on its own database file.

    python bench/query_times.py [--threads 1 8] [--rounds 7] [--shuffled] [query names, all by default]

Every result is fetched as an Arrow table, and every file is in the page cache: see cold.py for the other case.

warm      one barrow handle for all rounds. It keeps dictionaries decompressed in memory: see memory.py
fresh     the barrow file is opened in each round, so nothing is kept
parquet   DuckDB on Parquet, with the footers cached
native    DuckDB on its own file. Its compressed blocks stay in the buffer pool, also when barrow is "fresh"
plan      the part of `native` that is parsing and planning. barrow has no SQL, so this cost has no counterpart

So "fresh" against "native" is the careful comparison, and the summary counts by it. With --shuffled, the rows of
hits, taxi and sensors are in random order, in all files.
"""

import argparse
import math
import time
import warnings

import common
import duckdb
import numpy as np
from queries import LARGE, QUERIES

import barrow as bw

ENGINES = ["warm", "fresh", "parquet", "native", "plan"]
warnings.filterwarnings("ignore", message="Arrow output on a DB-API result")


def table(name: str, shuffled: bool):
    t = common.dataset(name)
    return t.take(np.random.default_rng(1).permutation(len(t))).combine_chunks() if shuffled and name != "zones" else t


def prepare(shuffled: bool = False, names=tuple(common.DATASETS)) -> tuple[duckdb.DuckDBPyConnection, dict[str, str]]:
    """Write the files of these datasets that are missing. Returns a connection with a schema for each kind of file, and
    the paths of the barrow files."""
    end = ".shuffled" if shuffled else ""
    con = duckdb.connect()
    con.execute(f"SET parquet_metadata_cache = true; ATTACH '{common.OUT / f'queries{end}.duckdb'}' AS native; CREATE SCHEMA parquet")
    there = {name for name, in con.execute("SELECT table_name FROM duckdb_tables() WHERE database_name = 'native'").fetchall()}
    paths = {}
    for name in names:
        brw = common.written(common.OUT / f"{name}{end}.brw", lambda: table(name, shuffled))
        parquet = common.OUT / f"{name}{end}.zstd.parquet"
        if not parquet.exists():
            con.register("source", table(name, shuffled))
            con.execute(f"COPY source TO '{parquet}' (FORMAT parquet, COMPRESSION zstd)")
        if name not in there:
            con.execute(f"CREATE TABLE native.{name} AS FROM '{parquet}'; CHECKPOINT native")
        con.execute(f"CREATE VIEW parquet.{name} AS FROM '{parquet}'")
        paths[name] = brw
    return con, paths


def runs(query, con, handles, paths, threads: int) -> dict:
    """What to time, by the name of the engine."""
    dims = {"zones": handles["zones"]}

    def fresh():
        with bw.open(paths[query.data]) as f:
            return query.run(f, dims, threads)

    def sql(schema):
        con.execute(f"SET threads = {threads}; USE {schema}")
        text = query.sql.format(t=query.data)
        # con.sql plans twice, and con.execute copies the result once more. So each is used where it is the faster.
        if con.sql(text).to_arrow_table().num_rows > 10_000:
            return lambda: con.sql(text).to_arrow_table()
        return lambda: con.execute(text).to_arrow_table()

    def plan():
        con.execute("USE native.main")
        return lambda: con.execute("EXPLAIN " + query.sql.format(t=query.data)).fetchall()
    return {
        "warm": lambda: lambda: query.run(handles[query.data], dims, threads), "fresh": lambda: fresh,
        "parquet": lambda: sql("memory.parquet"), "native": lambda: sql("native.main"), "plan": plan,
    }


def summary(rows: list[dict]) -> None:
    for threads in dict.fromkeys(r["threads"] for r in rows):
        print(f"\n{threads} thread{'s' * (threads > 1)}: how barrow did against DuckDB; a tie is within 10%")
        for kind, some in (("ours and ClickBench", [r for r in rows if not r["query"].startswith("adv")]), ("adv", [r for r in rows if r["query"].startswith("adv")])):
            some = [r for r in some if r["threads"] == threads]
            for mine, other in (("fresh", "native"), ("warm", "native"), ("fresh", "parquet")):
                ratios = [r[other] / r[mine] for r in some]
                if ratios:
                    won, lost = sum(x > 1.1 for x in ratios), sum(x < 1 / 1.1 for x in ratios)
                    print(f"  {kind:<20} {mine} against {other:<8} won {won:2}, lost {lost:2}, tied {len(ratios) - won - lost:2};"
                          f" geometric mean {math.exp(sum(map(math.log, ratios)) / len(ratios)):5.1f}x, worst {min(ratios):5.2f}x")


def main() -> None:
    args = argparse.ArgumentParser()
    args.add_argument("names", nargs="*")
    args.add_argument("--threads", type=int, nargs="+", default=[1, 8])
    args.add_argument("--rounds", type=int, default=7)
    args.add_argument("--shuffled", action="store_true")
    args = args.parse_args()
    con, paths = prepare(args.shuffled)
    handles = {name: bw.open(path) for name, path in paths.items()}
    rows = []
    for threads in args.threads:
        print(f"\n{threads} thread{'s' * (threads > 1)}, milliseconds: the fastest of {args.rounds} rounds"
              f"\n{'query':<7}{'warm':>9}{'fresh':>9}{'parquet':>9}{'native':>9}{'plan':>7}{'parquet/fresh':>15}{'native/fresh':>14}{'native/warm':>13}  what")
        for query in QUERIES + LARGE:
            if args.names and query.name not in args.names:
                continue
            row = {"query": query.name, "threads": threads}
            sizes = {}
            for engine, make in runs(query, con, handles, paths, threads).items():
                least, median, result = common.best(make(), args.rounds)
                row[engine], row[f"{engine}_median"] = least * 1e3, median * 1e3
                if engine != "plan":
                    sizes[engine] = result.num_rows
                time.sleep(0.02)
            if len(set(sizes.values())) != 1:
                raise SystemExit(f"{query.name}: the results have different numbers of rows, {sizes}")
            rows.append(row)
            print(f"{query.name:<7}" + "".join(f"{row[e]:9.2f}" for e in ENGINES[:4]) + f"{row['plan']:7.2f}{row['parquet'] / row['fresh']:14.1f}x"
                  f"{row['native'] / row['fresh']:13.1f}x{row['native'] / row['warm']:12.1f}x  {query.what}", flush=True)
    summary(rows)
    if not args.names:
        common.save("queries_shuffled" if args.shuffled else "queries", rows)


if __name__ == "__main__":
    main()
