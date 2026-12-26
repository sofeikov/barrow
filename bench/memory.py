"""Memory that stays in use after each query, which makes the next round faster.

    python bench/memory.py

barrow: what malloc handed out for an open file, mostly decompressed dictionaries. DuckDB: its buffer pool, which
holds the compressed blocks of the table. Pages of files in the page cache are not counted for any of them. `chunks`
is the size in the file of the column chunks that the query used. macOS only."""

import sys

import common
import duckdb
from queries import LARGE, QUERIES

import barrow as bw


def main() -> None:
    handles, rows = {name: bw.open(common.OUT / f"{name}.brw") for name in common.DATASETS}, []
    print(f"MB kept after a query\n{'query':<7}{'chunks':>8}{'barrow':>8}{'DuckDB':>8}")
    for query in QUERIES + LARGE:
        f = handles[query.data]
        query.run(f, handles, 1)
        f.drop_cache()
        before = common.heap_bytes()
        query.run(f, handles, 1)
        kept = common.heap_bytes() - before
        con = duckdb.connect(str(common.OUT / "queries.duckdb"), read_only=True)
        con.sql(query.sql.format(t=query.data)).to_arrow_table()
        pool = con.execute("SELECT sum(memory_usage_bytes) FROM duckdb_memory()").fetchone()[0]
        con.close()
        rows.append({"query": query.name, "chunk_bytes": f.last_stats.bytes_touched if query.name not in ("adv9", "adv10") else None, "barrow_bytes": kept, "duckdb_bytes": int(pool)})
        r = rows[-1]
        print(f"{query.name:<7}{(r['chunk_bytes'] or 0) / 1e6:8.1f}{kept / 1e6:8.1f}{pool / 1e6:8.1f}", flush=True)
    for f in handles.values():
        f.drop_cache()
    before = common.heap_bytes()
    con = duckdb.connect(str(common.OUT / "queries.duckdb"), read_only=True)
    for query in QUERIES + LARGE:
        query.run(handles[query.data], handles, 8)
    kept = common.heap_bytes() - before
    for query in QUERIES + LARGE:
        con.sql(query.sql.format(t=query.data)).to_arrow_table()
    pool = con.execute("SELECT sum(memory_usage_bytes) FROM duckdb_memory()").fetchone()[0]
    rows.append({"query": "all", "chunk_bytes": None, "barrow_bytes": kept, "duckdb_bytes": int(pool)})
    print(f"all of them one after the other: barrow {kept / 1e6:.0f} MB, DuckDB {pool / 1e6:.0f} MB")
    common.save("memory", rows)


if __name__ == "__main__":
    if sys.platform != "darwin":
        raise SystemExit("memory.py uses mstats of macOS")
    main()
