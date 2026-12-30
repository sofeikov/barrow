"""Queries as SQL: bw.sql and DuckDB on barrow files, DuckDB on its own file and on Parquet (zstd). Q0 to Q42 are ClickBench, and the others
are those of queries.py.

    python bench/sql.py [--threads 1 8] [--rounds 3] [query names, all by default]

sql       bw.sql, where barrow answers what it can, with a file that is opened in each round. "way" says who answered
barrow    DuckDB on bw.dataset, opened in each round. The files were written with the default options
native    DuckDB on its own file. Its blocks stay in the buffer pool
parquet   DuckDB on Parquet, with the footer cached
call      File.query or scan of barrow for the queries that it has, without DuckDB, opened in each round. Q35, Q38, Q40
          and Q41 have a simpler form there: see queries.py

All rounds are interleaved, so that a busy moment of the computer hits every engine. Beside the time, each has the CPU
time of all its threads, which depends less on other programs. Every file is in the page cache. "tests" is the number
of conditions that DuckDB left to barrow. The results of ClickBench are compared in tests/py/test_clickbench.py. A run
replaces only what it measured in results/sql.json, so it can be done in parts."""

import argparse
import gc
import json
import math
import time
import warnings

import common
from clickbench import QUERIES as CLICKBENCH
from queries import QUERIES as CALLS
from query_times import prepare

import barrow as bw

ENGINES = ["sql", "barrow", "native", "parquet", "call"]
CALLED = {"Q29" if q.name == "adv1" else f"Q{int(q.name[2:])}" if q.name.startswith("cb") else q.name: q for q in CALLS}
QUERIES = {f"Q{i}": ("hits", sql) for i, sql in enumerate(CLICKBENCH)}
QUERIES |= {name: (q.data, q.sql.format(t=q.data)) for name, q in CALLED.items() if name not in QUERIES}
warnings.filterwarnings("ignore", message="Arrow output on a DB-API result")


def runs(name: str, con, paths: dict[str, str], threads: int, seen: dict) -> dict:
    """What to time, by the name of the engine."""
    data, sql = QUERIES[name]

    def own():
        files = {x: bw.open(paths[x]) for x in ("hits", "taxi", "sensors", "zones") if x in sql}
        try:
            return bw.sql(sql, files, threads=threads)
        finally:
            for f in files.values():
                f.close()

    def barrow():
        con.execute("USE memory.main")
        hits, taxi, sensors, zones = (bw.dataset(paths[x], threads=threads) if x in sql else None for x in ("hits", "taxi", "sensors", "zones"))
        result = con.execute(sql).to_arrow_table()
        seen["tests"] = {"hits": hits, "taxi": taxi, "sensors": sensors}[data].last_scan.tests
        return result

    def duckdb(schema: str):
        def run():
            con.execute(f"USE {schema}")
            return con.execute(sql).to_arrow_table()
        return run

    def call():
        with bw.open(paths[data]) as f, bw.open(paths["zones"]) as zones:
            return CALLED[name].run(f, {"zones": zones}, threads)
    seen["way"] = bw.explain(sql, {x: paths[x] for x in paths if x in sql}).split(".")[0].split(",")[0]
    out = {"sql": own, "barrow": barrow, "native": duckdb("native.main"), "parquet": duckdb("memory.parquet")}
    return out | ({"call": call} if name in CALLED else {})


def measure(name: str, con, paths: dict[str, str], threads: int, rounds: int) -> dict:
    row = {"query": name, "threads": threads}
    engines = runs(name, con, paths, threads, row)
    for _ in range(rounds):
        for engine, run in engines.items():
            gc.collect()
            gc.disable()
            cpu, start = time.process_time(), time.perf_counter()
            run()
            spent, cpu = (time.perf_counter() - start) * 1e3, (time.process_time() - cpu) * 1e3
            gc.enable()
            row[engine], row[f"{engine}_cpu"] = min(row.get(engine, math.inf), spent), min(row.get(f"{engine}_cpu", math.inf), cpu)
    return row


def faster(a: dict, b: dict) -> dict:
    """The smaller time of two runs of one query, for each engine."""
    return {k: min(v, b[k]) if k.removesuffix("_cpu") in ENGINES else v for k, v in a.items()}


def summary(rows: list[dict]) -> None:
    for threads, clickbench in dict.fromkeys((r["threads"], r["query"][0] == "Q") for r in rows):
        some = [r for r in rows if (r["threads"], r["query"][0] == "Q") == (threads, clickbench)]
        print(f"\n{'ClickBench' if clickbench else 'the others'}, {threads} thread{'s' * (threads > 1)}: a tie is within 10%")
        for one, other in [("sql", x) for x in ENGINES[1:]] + [("barrow", x) for x in ENGINES[2:]]:
            for what in ("", "_cpu"):
                ratio = {r["query"]: r[other + what] / r[one + what] for r in some if other in r}
                if not ratio:
                    continue
                lost = {q: x for q, x in ratio.items() if x < 1 / 1.1}
                won = {q: x for q, x in ratio.items() if x > 1.1}
                mean = math.exp(sum(map(math.log, ratio.values())) / len(ratio))
                print(f"  {'CPU ' if what else ''}{one} against {other}: won {len(won)}, lost {len(lost)}, tied {len(ratio) - len(won) - len(lost)}, geometric mean {mean:.2f}x")
                if not what:
                    print(f"    lost most: {', '.join(f'{q} {x:.2f}x' for q, x in sorted(lost.items(), key=lambda i: i[1])[:8])}")
                    print(f"    won most:  {', '.join(f'{q} {x:.2f}x' for q, x in sorted(won.items(), key=lambda i: -i[1])[:8])}")


def main() -> None:
    args = argparse.ArgumentParser()
    args.add_argument("names", nargs="*")
    args.add_argument("--threads", type=int, nargs="+", default=[1, 8])
    args.add_argument("--rounds", type=int, default=3)
    args.add_argument("--runs", type=int, default=1, help="complete runs, one after the other. The fastest round of all runs counts")
    args = args.parse_args()
    con, paths = prepare()
    best = {}
    for run in range(args.runs):
        for threads in args.threads:
            con.execute(f"SET threads = {threads}")
            print(f"\nrun {run + 1} of {args.runs}, {threads} thread{'s' * (threads > 1)}, milliseconds: the fastest of {args.rounds} rounds\nquery" + "".join(f"{e:>9}" for e in ENGINES) + "  tests")
            for name in args.names or QUERIES:
                r = measure(name, con, paths, threads, args.rounds)
                best[threads, name] = faster(best.get((threads, name), r), r)
                print(f"{name:<5}" + "".join(f"{r[e]:9.1f}" if e in r else f"{'':9}" for e in ENGINES) + f"{r['tests']:7}  {r['way']:24}{QUERIES[name][1][:60]}", flush=True)
    rows = list(best.values())
    summary(rows)
    path = common.RESULTS / "sql.json"
    every = {(r["query"], r["threads"]): r for r in (json.loads(path.read_text())["rows"] if path.exists() else []) + rows}
    common.save("sql", sorted(every.values(), key=lambda r: (r["threads"], list(QUERIES).index(r["query"]))))


if __name__ == "__main__":
    main()
