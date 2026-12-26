"""What zstd for long text buys and costs: hits, written with each profile of `text`.

    python bench/text.py [--rounds 3] [--threads 1 8] [parts, all by default]

size      bytes of the file and of each column that is not the same in all profiles, next to zstd Parquet, and the
          seconds to write the file from an Arrow table in memory, the faster of 2
queries   every query of queries.py on hits that reads a text column. "new" opens the file for each round, "open"
          has one handle, which keeps dictionaries. Next to them DuckDB on its own file and on zstd Parquet
cold      the same queries with a new handle when the file is not in the page cache, on 8 threads: see cold.py
rows      1, 100 and 10,000 random rows of the four columns of takes.py, and of the four long text columns. The
          median counts, as in takes.py
scan      all columns, and the long text columns, into an Arrow table with plain strings. The file is opened anew

All of it takes about a minute and a half. Each part may be run on its own, and `queries` for one number of threads.
In each round every engine runs once, one after the other, so that other work on the machine hits all of them. The
fastest round counts. The profiles must give equal results, and scans and rows must give the values of the table."""

import argparse
import gc
import re
import statistics
import time
import warnings

import common
import numpy as np
import pyarrow as pa
import pyarrow.parquet as pq

import barrow as bw

PROFILES = ["fast", "auto", "small"]
LONG = ["URL", "Referer", "OriginalURL", "Title"]
THREADS = [1, 8]
COUNTS = {1: 60, 100: 20, 10_000: 8}        # rows -> rounds
warnings.filterwarnings("ignore", message="Arrow output on a DB-API result")


def path(profile: str):
    return common.written(common.OUT / f"hits.text-{profile}.brw", lambda: common.dataset("hits"), text=profile)


def clock(fn) -> tuple[float, object]:
    gc.disable()
    start = time.perf_counter()
    result = fn()
    seconds = time.perf_counter() - start
    gc.enable()
    return seconds, result


def race(runs: dict, rounds: int, check, before=lambda name: None) -> dict[str, float]:
    """Milliseconds of the fastest round for each run. The first round warms up, and its results are checked. No
    result is kept, because memory that is given back makes the next round faster."""
    for name, run in runs.items():
        check(name, run())
    times = {name: [] for name in runs}
    for _ in range(rounds):
        for name, run in runs.items():
            before(name)
            times[name].append(clock(run)[0] * 1e3)
    return {name: min(t) for name, t in times.items()}


def equal(a: pa.Table, b: pa.Table) -> bool:
    """The order of many groups is not defined without `order_by`."""
    if a.equals(b):
        return True
    keys = [(n, "ascending") for n in a.column_names]
    return a.schema == b.schema and a.num_rows == b.num_rows and a.sort_by(keys).equals(b.sort_by(keys))


def ensure(ok: bool, what: str) -> None:
    if not ok:
        raise SystemExit(f"{what}: the results are not equal")


def size(rounds: int) -> list[dict]:
    from formats import file
    table = common.dataset("hits")
    print(f"{'':<8}{'MB':>8}" + "".join(f"  write {n}T" for n in THREADS))
    rows, columns = [], {}
    for profile in PROFILES:
        to = path(profile)
        seconds = {n: min(clock(lambda: bw.write_table(table, to, text=profile, threads=n))[0] for _ in range(2)) for n in THREADS}
        with bw.open(path(profile)) as f:
            columns[profile] = f.sizes()
        rows.append({"what": "file", "format": profile, "bytes": path(profile).stat().st_size, "write_seconds": seconds})
        print(f"{profile:<8}{rows[-1]['bytes'] / 1e6:8.1f}" + "".join(f"{s:10.2f}" for s in seconds.values()), flush=True)
    for name, fmt in (("parquet pyarrow", "parquet zstd"), ("parquet duckdb", "parquet zstd duckdb")):
        meta, columns[name] = pq.read_metadata(file("hits", fmt)), dict.fromkeys(table.column_names, 0)
        for chunk in (meta.row_group(g).column(c) for g in range(meta.num_row_groups) for c in range(meta.num_columns)):
            columns[name][chunk.path_in_schema] += chunk.total_compressed_size
        rows.append({"what": "file", "format": name, "bytes": file("hits", fmt).stat().st_size})
        print(f"{name:<16}{rows[-1]['bytes'] / 1e6:8.1f}")
    print(f"\n{'column, MB':<14}" + "".join(f"{c:>17}" for c in columns))
    for name in sorted(table.column_names, key=lambda n: -columns["fast"][n]):
        rows.append({"what": "column", "column": name, **{f: c[name] for f, c in columns.items()}})
        if len({columns[p][name] for p in PROFILES}) > 1:
            print(f"{name:<14}" + "".join(f"{c[name] / 1e6:17.2f}" for c in columns.values()))
    return rows


def text_queries() -> list:
    """Those on hits that read a column of strings."""
    from queries import LARGE, QUERIES
    with bw.open(path("fast")) as f:
        names = [x.name for x in f.schema if pa.types.is_string(x.type)]
    reads = re.compile(rf"\b({'|'.join(names)})\b|SELECT \*")
    return [q for q in QUERIES + LARGE if q.data == "hits" and reads.search(q.sql)]


def with_new_handle(query, profile: str, threads: int):
    file = path(profile)

    def run():
        with bw.open(file) as f:
            return query.run(f, {}, threads)
    return run


def duckdb_on(threads: int):
    """A connection with hits in DuckDB's own file and in zstd Parquet, as `native.hits` and `parquet.hits`."""
    import duckdb
    from formats import file
    con = duckdb.connect()
    con.execute(f"SET threads = {threads}; SET parquet_metadata_cache = true; ATTACH '{file('hits', 'duckdb')}' AS db (READ_ONLY);"
                "CREATE SCHEMA native; CREATE VIEW native.hits AS FROM db.data;"
                f"CREATE SCHEMA parquet; CREATE VIEW parquet.hits AS FROM '{file('hits', 'parquet zstd duckdb')}'")
    return con


def in_duckdb(query, con, schema: str):
    """As in query_times.py: con.sql plans twice, and con.execute copies the result once more."""
    text = query.sql.format(t=f"{schema}.hits")
    large = con.sql(text).to_arrow_table().num_rows > 10_000
    return lambda: (con.sql if large else con.execute)(text).to_arrow_table()


def compare(query, runs: dict, rounds: int, before=lambda name: None) -> dict[str, float]:
    want = {}

    def check(name, got):
        if name.split()[-1] in PROFILES:
            ensure(equal(want.setdefault("table", got), got), f"{query.name}, {name}")
        else:                       # rows tied at a LIMIT may differ; tests/py/test_queries.py compares the values
            ensure(got.num_rows == want["table"].num_rows, f"{query.name}, {name}")
    return race(runs, rounds, check, before)


def queries(rounds: int, counts=THREADS) -> list[dict]:
    handles, rows = {p: bw.open(path(p)) for p in PROFILES}, []
    for threads in counts:
        con = duckdb_on(threads)
        print(f"\n{threads} thread{'s' * (threads > 1)}, ms{'new handle':>21}{'open handle':>30}\n{'':<7}" + "".join(f"{p:>10}" for p in 2 * PROFILES)
              + f"{'DuckDB':>10}{'Parquet':>10}   DuckDB / new: fast, auto, small")
        for query in text_queries():
            runs = {f"new {p}": with_new_handle(query, p, threads) for p in PROFILES}
            runs |= {f"open {p}": lambda p=p: query.run(handles[p], {}, threads) for p in PROFILES}
            runs |= {s: in_duckdb(query, con, s) for s in ("native", "parquet")}
            ms = compare(query, runs, rounds)
            rows.append({"data": f"queries {threads}T", "query": query.name, "threads": threads, **ms})
            print(f"{query.name:<7}" + "".join(f"{t:10.2f}" for t in ms.values()) + "   " + " ".join(f"{ms['native'] / ms[f'new {p}']:5.2f}" for p in PROFILES), flush=True)
        con.close()
    return rows


def cold(rounds: int) -> list[dict]:
    from cold import evict
    from formats import file
    rows, left = [], 0.0
    print(f"\nnot in the page cache, 8 threads, ms\n{'':<7}" + "".join(f"{p:>10}" for p in PROFILES) + f"{'DuckDB':>10}")
    for query in text_queries():
        con = None

        def before(name):
            nonlocal con, left
            if con:
                con.close()
            con = duckdb_on(8) if name == "native" else None        # with an empty buffer pool
            left = max(left, evict(file("hits", "duckdb") if con else path(name)))

        def native():
            return (con or duckdb_on(8)).sql(query.sql.format(t="native.hits")).to_arrow_table()
        ms = compare(query, {**{p: with_new_handle(query, p, 8) for p in PROFILES}, "native": native}, rounds, before)
        rows.append({"query": query.name, "threads": 8, **ms, "left": left})
        print(f"{query.name:<7}" + "".join(f"{t:10.2f}" for t in ms.values()), flush=True)
    print(f"at most {left:.0%} of a file was still in the page cache")
    return rows


def random_rows(rounds: int) -> list[dict]:
    from takes import COLUMNS
    table = common.dataset("hits")
    handles, rows = {p: bw.open(path(p)) for p in PROFILES}, []

    files = {p: path(p) for p in PROFILES}

    def new(profile, columns, wanted):
        with bw.open(files[profile]) as f:
            return f.take(wanted, columns)

    print(f"\nmedian ms, 8 threads  {'new handle':>20}{'open handle':>30}\n{'columns':<12}{'rows':>10}" + "".join(f"{p:>10}" for p in 2 * PROFILES))
    for what, columns in (("as takes.py", COLUMNS["hits"]), ("long text", LONG)):
        want = table.select(columns)
        for f in handles.values():
            f.take(np.arange(0, len(table), 64), columns)       # opens every chunk, and every frame of text
        for n, count in COUNTS.items():
            rng, times = np.random.default_rng(1), {f"{h} {p}": [] for h in ("new", "open") for p in PROFILES}
            for i in range(count + 1):
                wanted = np.sort(rng.choice(len(table), n, replace=False))
                for name in times:
                    kind, profile = name.split()
                    seconds, got = clock(lambda: new(profile, columns, wanted) if kind == "new" else handles[profile].take(wanted, columns))
                    times[name].append(seconds * 1e3)
                    ensure(i > 0 or got.equals(want.take(pa.array(wanted))), f"{n} rows, {name}")
            medians = {name: statistics.median(t[1:]) for name, t in times.items()}
            rows.append({"columns": what, "rows": n, "threads": 8, **medians})
            print(f"{what:<12}{n:>10,}" + "".join(f"{m:10.3f}" for m in medians.values()), flush=True)
    return rows


def scan(rounds: int) -> list[dict]:
    table, rows = common.dataset("hits"), []

    files = {p: path(p) for p in PROFILES}

    def read(profile, columns, threads):
        with bw.open(files[profile]) as f:
            return f.scan(columns, threads=threads).to_arrow()

    print("\nscan, ms    " + "".join(f"{p:>10}" for p in PROFILES))
    for what, columns in (("all", None), ("long text", LONG)):
        want = table.select(columns) if columns else table
        for threads in THREADS:
            runs = {p: lambda p=p: read(p, columns, threads) for p in PROFILES}
            ms = race(runs, rounds, lambda name, got: ensure(got.equals(want), f"scan of {what}, {name}"))
            rows.append({"columns": what, "threads": threads, **ms})
            print(f"{what:<10}{threads}T" + "".join(f"{t:10.1f}" for t in ms.values()), flush=True)
    return rows


PARTS = {"size": size, "queries": queries, "cold": cold, "rows": random_rows, "scan": scan}


def main() -> None:
    args = argparse.ArgumentParser()
    args.add_argument("parts", nargs="*", metavar="part", help=", ".join(PARTS))
    args.add_argument("--rounds", type=int, default=3)
    args.add_argument("--threads", type=int, nargs="+", default=THREADS, help="for queries")
    args = args.parse_args()
    if unknown := set(args.parts) - set(PARTS):
        args.error(f"there is no part {', '.join(unknown)}")
    for part in args.parts or PARTS:
        more = {"counts": args.threads} if part == "queries" else {}
        common.save("text", [{"data": part, **row} for row in PARTS[part](args.rounds, **more)])


if __name__ == "__main__":
    main()
