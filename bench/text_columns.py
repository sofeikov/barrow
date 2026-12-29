"""What a text setting for each column saves and costs: hits, with zstd in the two long columns that few queries read.

    python bench/text_columns.py [--rounds 5] [parts, all by default]

size      bytes of the file in the order of the source and in random order, next to zstd Parquet, and the seconds to
          write it from an Arrow table in memory, the faster of 2
queries   those that read one of the two columns: File.query and scan of barrow, and ClickBench as SQL over bw.dataset.
          Every other column has the same bytes as with "fast" (tests/py/test_writer.py), so no other query can change.
          The file is opened anew in each round. Next to it DuckDB on its own file
random    the same with the rows in random order, where long text is in dictionaries less often
rows      1, 100 and 10,000 random rows of the long text columns. The median counts, as in takes.py
scan      the two columns, and all columns, into an Arrow table with plain strings

`text.py` compares the three settings for a whole file, on every query on hits that reads text. Each part takes about
a minute and may be run on its own. All need up to 3 GB of memory, and 2 GB on the disk for the files. `random` also
needs the 1.1 GB file queries.shuffled.duckdb, which `query_times.py` shares."""

import argparse
import re
import statistics
import warnings

import common
import numpy as np
import pyarrow as pa
import pyarrow.parquet as pq
from text import COUNTS, LONG, THREADS, clock, duckdb_on, ensure, equal, in_duckdb, race

import barrow as bw

COLUMNS = ["Referer", "OriginalURL"]
ORDERS = ["stored", "random"]
SETTINGS = {"fast": "fast", "mixed": dict.fromkeys(COLUMNS, "small"), "small": "small"}
READS = re.compile(rf"\b({'|'.join(COLUMNS)})\b|SELECT \*")
warnings.filterwarnings("ignore", message="Arrow output on a DB-API result")


def path(setting: str, order: str = "stored"):
    return common.OUT / f"hits.{'' if order == 'stored' else 'shuffled.'}setting-{setting}.brw"


def source(order: str):
    """A barrow file with the rows, whatever its settings are. Reading it takes less memory than reading the Parquet files."""
    from query_times import table
    name, options = ("hits.text-fast", {"text": "fast"}) if order == "stored" else ("hits.shuffled", {})
    file = common.OUT / f"{name}.brw"
    if not file.exists():
        bw.write_table(table("hits", order != "stored"), file, **options)
    return bw.open(file)


def write_missing() -> None:
    for order in ORDERS:
        for setting, text in SETTINGS.items():
            if not path(setting, order).exists():
                with source(order) as f:
                    bw.write_table(f.scan(), path(setting, order), text=text)


def duckdb_in(order: str, threads: int):
    """A connection with hits in DuckDB's own file as `native.hits`."""
    if order == "stored":
        return duckdb_on(threads)
    import duckdb
    from query_times import prepare
    file = common.OUT / "queries.shuffled.duckdb"
    if not file.exists():
        prepare(True, ["hits"])[0].close()
    con = duckdb.connect()
    con.execute(f"SET threads = {threads}; ATTACH '{file}' AS db (READ_ONLY); CREATE SCHEMA native; CREATE VIEW native.hits AS FROM db.hits")
    return con


def pyarrow_zstd(f: bw.File, to) -> None:
    """The file that pq.write_table makes of the whole table, with its row groups of 1,048,576 rows, one at a time."""
    groups = range(0, f.num_rows, 1 << 20)
    with pq.ParquetWriter(to, f.schema, compression="zstd", compression_level=3) as out:
        for at in groups:
            part = f.take(np.arange(at, min(at + (1 << 20), f.num_rows)), strings="utf8")
            out.write_table(part.cast(f.schema), row_group_size=1 << 20)


def size(rounds: int) -> list[dict]:
    rows = []
    for order, parquet in (("stored", "hits"), ("random", "hits.shuffled")):
        with source(order) as f:
            table = f.scan(strings="utf8").to_arrow() if order == "stored" else None
            f.drop_cache()
            for setting, text in SETTINGS.items():
                to, seconds = path(setting, order), {}
                if table:
                    seconds = {n: min(clock(lambda: bw.write_table(table, to, text=text, threads=n))[0] for _ in range(2)) for n in THREADS}
                else:
                    bw.write_table(f.scan(), to, text=text)
                rows.append({"order": order, "format": setting, "bytes": to.stat().st_size, "write_seconds": seconds})
            del table
            other = common.OUT / f"{parquet}.pyarrow-zstd.parquet"
            if not other.exists():
                pyarrow_zstd(f, other)
        for name, file in (("parquet pyarrow", other), ("parquet duckdb", common.OUT / f"{parquet}.zstd.parquet")):
            if file.exists():
                rows.append({"order": order, "format": name, "bytes": file.stat().st_size})
        for r in rows:
            if r["order"] == order:
                print(f"{order:<8}{r['format']:<16}{r['bytes'] / 1e6:8.1f} MB" + "".join(f"{s:8.2f} s on {n}" for n, s in r.get("write_seconds", {}).items()), flush=True)
    return rows


def queries(rounds: int, order: str = "stored") -> list[dict]:
    from clickbench import QUERIES as CLICKBENCH
    from queries import LARGE, QUERIES
    calls = [q for q in QUERIES + LARGE if q.data == "hits" and READS.search(q.sql)]
    sql = {f"Q{i} as SQL": text for i, text in enumerate(CLICKBENCH) if READS.search(text)}
    rows = []
    def in_barrow(query, setting, threads):
        def run():
            with bw.open(path(setting, order)) as f:
                return query.run(f, {}, threads)
        return run

    def over_dataset(con, text, setting, threads):
        def run():
            con.execute("USE memory.main")
            hits = bw.dataset(path(setting, order), threads=threads)       # DuckDB finds it by this name
            return con.execute(text).to_arrow_table()
        return run

    def native(con, text):
        def run():
            con.execute("USE memory.native")
            return con.execute(text).to_arrow_table()
        return run

    con = duckdb_in(order, 8)
    for name, text in sql.items():      # rows tied at a LIMIT may be any of them, so the results are compared before it
        full = re.sub(r" ORDER BY .*", "", text)
        want, *others = [over_dataset(con, full, s, 8)() for s in SETTINGS]
        ensure(all(equal(want, t) for t in others), name)
    con.close()
    print(f"\n{order} order, new handle, ms\n{'':<14}" + "".join(f"{s:>10}" for s in [*SETTINGS, "DuckDB"]) + "   DuckDB / fast, mixed, small")
    for threads in THREADS:
        con = duckdb_in(order, threads)
        todo = {q.name: {s: in_barrow(q, s, threads) for s in SETTINGS} | {"native": in_duckdb(q, con, "native")} for q in calls}
        todo |= {name: {s: over_dataset(con, text, s, threads) for s in SETTINGS} | {"native": native(con, text)} for name, text in sql.items()}
        for name, runs in todo.items():
            want = {}

            def check(setting, got):
                if setting in SETTINGS and name not in sql:
                    ensure(equal(want.setdefault("table", got), got), f"{name}, {setting}")
                else:
                    ensure(got.num_rows == want.setdefault("table", got).num_rows, f"{name}, {setting}")
            ms = race(runs, min(rounds, 3) if name in sql else rounds, check)
            rows.append({"order": order, "query": name, "threads": threads, **ms})
            print(f"{name:<11}{threads}T " + "".join(f"{t:10.2f}" for t in ms.values()) + "   " + " ".join(f"{ms['native'] / ms[s]:5.2f}" for s in SETTINGS), flush=True)
        con.close()
    return rows


def random_rows(rounds: int) -> list[dict]:
    rows = []
    print(f"\nmedian ms, 8 threads, new handle\n{'columns':<14}{'rows':>8}" + "".join(f"{s:>10}" for s in SETTINGS))

    def new(setting, columns, wanted):
        with bw.open(path(setting)) as f:
            return f.take(wanted, columns)

    for what, columns in (("the two", COLUMNS), ("long text", LONG)):
        for n, count in COUNTS.items():
            rng, times = np.random.default_rng(1), {s: [] for s in SETTINGS}
            for _ in range(count + 1):
                wanted, got = np.sort(rng.choice(2_000_000, n, replace=False)), {}
                for setting in SETTINGS:
                    seconds, got[setting] = clock(lambda: new(setting, columns, wanted))
                    times[setting].append(seconds * 1e3)
                ensure(all(g.equals(got["fast"]) for g in got.values()), f"{n} rows")
            medians = {s: statistics.median(t[1:]) for s, t in times.items()}
            rows.append({"columns": what, "rows": n, "threads": 8, **medians})
            print(f"{what:<14}{n:>8,}" + "".join(f"{m:10.3f}" for m in medians.values()), flush=True)
    return rows


def scan(rounds: int) -> list[dict]:
    rows = []
    print("\nscan, ms      " + "".join(f"{s:>10}" for s in SETTINGS))

    def read(setting, columns, threads):
        with bw.open(path(setting)) as f:
            return f.scan(columns, threads=threads).to_arrow()

    for what, columns in (("the two", COLUMNS), ("all", None)):
        want = read("fast", columns, 8)
        if not columns:                     # a second copy of the whole table would take 1.5 GB more
            want = want.nbytes
        for threads in THREADS:
            runs = {s: lambda s=s: read(s, columns, threads) for s in SETTINGS}
            ms = race(runs, min(rounds, 3), lambda setting, got: ensure((got.equals(want) if columns else got.nbytes == want), f"scan of {what}, {setting}"))
            rows.append({"columns": what, "threads": threads, **ms})
            print(f"{what:<12}{threads}T" + "".join(f"{t:10.1f}" for t in ms.values()), flush=True)
    return rows


PARTS = {"size": size, "queries": queries, "random": lambda rounds: queries(rounds, "random"), "rows": random_rows, "scan": scan}


def main() -> None:
    args = argparse.ArgumentParser()
    args.add_argument("parts", nargs="*", metavar="part", help=", ".join(PARTS))
    args.add_argument("--rounds", type=int, default=5)
    args = args.parse_args()
    if unknown := set(args.parts) - set(PARTS):
        args.error(f"there is no part {', '.join(unknown)}")
    write_missing()
    for part in args.parts or PARTS:
        common.save("text_columns", [{"data": part, **row} for row in PARTS[part](args.rounds)])


if __name__ == "__main__":
    main()
