"""Time to fetch 1, 100 and 10,000 random rows of four columns, one of them text, as an Arrow table.

    python bench/takes.py [datasets, all by default]

Each round asks for other rows, in rising order, and every engine gets the same ones. The median counts here, as
the fastest round only had lucky rows. Files are in the page cache.

    barrow warm      one handle, whose chunks were all opened before: see `kept_mb`
    barrow fresh     the file is opened for each call
    parquet pyarrow  one ParquetFile, so the footer is parsed once; reads only the row groups that hold a row, with
                     groups of 122,880 rows (DuckDB's file), which suits this better than pyarrow's of 1,048,576
    duckdb parquet   file_row_number of the same file, with the footer cached
    duckdb           rowid of a table in a database file, one connection
    vortex, lance    one open file; "fresh" opens it for each call
"""

import statistics
import sys
import time
import warnings

import common
import numpy as np
import pyarrow as pa

COLUMNS = {"hits": ["UserID", "EventTime", "ClientIP", "URL"], "taxi": ["pickup_datetime", "total_amount", "pickup_location_id", "payment_type"]}
COUNTS = {1: 200, 100: 60, 10_000: 15}      # rows -> rounds


def pyarrow_take(file, columns):
    meta = file.metadata
    ends = np.cumsum([meta.row_group(i).num_rows for i in range(meta.num_row_groups)])
    def take(rows):
        groups = np.unique(np.searchsorted(ends, rows, side="right"))
        starts = np.concatenate([[0], ends])[groups]
        kept = np.concatenate([[0], np.cumsum(ends[groups] - starts)])      # where each group begins in what is read
        at = np.searchsorted(groups, np.searchsorted(ends, rows, side="right"))
        return file.read_row_groups(groups.tolist(), columns=columns).take(pa.array(rows - starts[at] + kept[at]))
    return take


def duckdb_take(con, source: str, key: str, columns):
    names = ", ".join(f'"{c}"' for c in columns)
    def take(rows):
        if len(rows) == 1:
            return con.execute(f"SELECT {names} FROM {source} WHERE {key} = {rows[0]}").to_arrow_table()
        con.register("wanted", pa.table({"row": rows}))
        return con.sql(f"SELECT {names} FROM {source} WHERE {key} IN (SELECT row FROM wanted) ORDER BY {key}").to_arrow_table()
    return take


def takers(name: str, columns, plain: pa.Schema) -> tuple[dict, float]:
    import duckdb
    import lance
    import pyarrow.parquet as pq
    import vortex as vx
    from formats import file

    import barrow as bw
    path = {f: str(file(name, f)) for f in ("barrow", "parquet zstd duckdb", "duckdb", "vortex", "lance")}
    before = common.heap_bytes()
    warm = bw.open(path["barrow"])
    warm.take(np.arange(0, warm.num_rows, 1024), columns)
    kept = common.heap_bytes() - before
    con = duckdb.connect()
    con.execute(f"SET threads = 8; SET parquet_metadata_cache = true; ATTACH '{path['duckdb']}' AS db (READ_ONLY)")
    vortex, dataset, parquet = vx.open(path["vortex"], memory_map=True), lance.dataset(path["lance"]), pq.ParquetFile(path["parquet zstd duckdb"])

    def fresh(rows):
        with bw.open(path["barrow"]) as f:
            return f.take(rows, columns)

    def vortex_take(f):
        return lambda rows: f().to_arrow(columns, indices=vx.array(pa.array(rows, pa.uint64())), schema=plain).read_all()
    return {
        "barrow warm": lambda rows: warm.take(rows, columns), "barrow fresh": fresh,
        "parquet pyarrow": pyarrow_take(parquet, columns),
        "duckdb parquet": duckdb_take(con, f"read_parquet('{path['parquet zstd duckdb']}', file_row_number = true)", "file_row_number", columns),
        "duckdb": duckdb_take(con, "db.data", "rowid", columns),
        "vortex": vortex_take(lambda: vortex), "vortex fresh": vortex_take(lambda: vx.open(path["vortex"], memory_map=True)),
        "lance": lambda rows: dataset.take(rows, columns=columns), "lance fresh": lambda rows: lance.dataset(path["lance"]).take(rows, columns=columns),
    }, kept / 1e6


def part(threads: int, name: str) -> list[dict]:
    from formats import same
    warnings.filterwarnings("ignore", message="Arrow output on a DB-API result")
    table, rows, columns = common.dataset(name), [], COLUMNS[name]
    table = table.select(columns)
    engines, kept = takers(name, columns, table.schema)
    print(f"\n{name}: median ms for so many rows; barrow keeps {kept:.0f} MB for these four columns between calls"
          f"\n  {'':<18}" + "".join(f"{n:>10,}" for n in COUNTS))
    for engine, take in engines.items():
        rng, medians = np.random.default_rng(1), []         # the same rows for all
        for n, rounds in COUNTS.items():
            times = []
            for i in range(rounds + 2):
                wanted = np.sort(rng.choice(len(table), n, replace=False))
                start = time.perf_counter()
                got = take(wanted)
                times.append(time.perf_counter() - start)
                if i < 2 and not same(got, table.take(pa.array(wanted))):
                    raise SystemExit(f"{engine}: other values than in the table")
            times = times[2:]                               # the first two warm up
            medians.append(statistics.median(times) * 1e3)
            rows.append({"data": name, "engine": engine, "rows": n, "rounds": rounds, "ms_median": medians[-1], "ms": min(times) * 1e3,
                         "ms_p95": float(np.quantile(times, 0.95)) * 1e3, "kept_mb": kept if engine == "barrow warm" else None})
        print(f"  {engine:<18}" + "".join(f"{m:10.3f}" for m in medians), flush=True)
    return rows


def main() -> None:
    names = sys.argv[1:] or list(COLUMNS)
    rows = [row for name in names for row in common.limited(__file__, 8, name)]
    common.save("takes", rows)


if __name__ == "__main__":
    here = common.part()
    common.answer(part(here[0], *here[1])) if here else main()
