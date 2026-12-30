"""What exact decimals cost: the money columns of an invented table like TPC-H lineitem, as decimals and as floats.

    python bench/decimals.py [--rounds 7]

size      bytes of a barrow file, of DuckDB's own file and of zstd Parquet, with decimal(15,2) and with float64
queries   milliseconds of the fastest round, on 1 and 8 threads: a sum, the filter of TPC-H Q6 and the groups of Q1, whose
          largest product has six digits behind the point. barrow computes with decimals or floats, DuckDB with decimals
          on its own file, on Parquet, and as SQL over bw.dataset. The exact results are compared, and must be equal
read      the four money columns into an Arrow table, where a decimal takes 16 bytes and a float 8

Takes about a minute, 1.5 GB of memory and 400 MB on the disk."""

import argparse
import datetime as dt
from decimal import Decimal

import common
import duckdb
import numpy as np
import pyarrow as pa
from text import ensure, race

import barrow as bw
from barrow import col

N = 4_000_000
MONEY = ["quantity", "price", "discount", "tax"]
DAY = dt.date(1994, 1, 1)


def lineitem() -> pa.Table:
    """Money as decimal(15,2)."""
    rng = np.random.default_rng(1)
    part = rng.integers(1, 200_000, N)
    quantity = rng.integers(1, 51, N)
    each = 90_000 + part // 10 % 20_001 + 100 * (part % 1000)          # cents, as TPC-H has it
    shipped = 8036 + np.sort(rng.integers(0, 2400, N)) + rng.integers(0, 121, N)
    returned = np.where(shipped > 9298, 0, rng.integers(1, 3, N))
    cents = {"quantity": 100 * quantity, "price": quantity * each, "discount": rng.integers(0, 11, N), "tax": rng.integers(0, 9, N)}
    wide = {name: np.zeros(2 * N, np.int64) for name in MONEY}
    for name, v in cents.items():
        wide[name][::2] = v
    return pa.table({
        "part": part, **{name: pa.Array.from_buffers(pa.decimal128(15, 2), N, [None, pa.py_buffer(v)]) for name, v in wide.items()},
        "flag": pa.array(["N", "A", "R"]).take(pa.array(returned)), "status": pa.array(["F", "O"]).take(pa.array((shipped > 9298).astype(int))),
        "shipped": pa.array(shipped.astype(np.int32)).view(pa.date32()),
    })


def files() -> dict:
    """Paths of the files, by format and type. They are written anew each time."""
    exact = lineitem()
    con = duckdb.connect()
    con.register("t", exact)
    cast = ", ".join(f"{name}::DOUBLE AS {name}" for name in MONEY)
    out = {}
    for kind, sql in (("decimal", "FROM t"), ("float", f"SELECT * REPLACE ({cast}) FROM t")):
        table = con.sql(sql).to_arrow_table()
        bw.write_table(table, out.setdefault(("barrow", kind), common.OUT / f"lineitem.{kind}.brw"))
        con.execute(f"COPY ({sql}) TO '{out.setdefault(('parquet', kind), common.OUT / f'lineitem.{kind}.parquet')}' (COMPRESSION zstd)")
        own = out.setdefault(("duckdb", kind), common.OUT / f"lineitem.{kind}.duckdb")
        own.unlink(missing_ok=True)
        con.execute(f"ATTACH '{own}' AS db; CREATE TABLE db.t AS {sql}; DETACH db")
    return out


def barrow(f: bw.File, threads: int, exact: bool) -> dict:
    """The queries. The constants of a filter on decimals are decimals too."""
    number = Decimal if exact else float
    net = col("price") * (1 - col("discount"))
    q1 = [bw.sum("quantity"), bw.sum("price"), bw.sum(net), bw.sum(net * (1 + col("tax"))), bw.avg("quantity"), bw.avg("price"), bw.avg("discount"), bw.count()]
    q6 = col("shipped").between(DAY, dt.date(1994, 12, 31)) & col("discount").between(number("0.05"), number("0.07")) & (col("quantity") < 24)
    return {
        "sum": lambda: f.query(bw.sum("price"), threads=threads),
        "q6": lambda: f.query(bw.sum(col("price") * col("discount")), where=q6, threads=threads),
        "q1": lambda: f.query(q1, where=col("shipped") <= dt.date(1998, 9, 2), group_by=["flag", "status"], threads=threads),
    }


SQL = {
    "sum": "SELECT sum(price) FROM t",
    "q6": "SELECT sum(price * discount) FROM t WHERE shipped BETWEEN DATE '1994-01-01' AND DATE '1994-12-31' AND discount BETWEEN 0.05 AND 0.07 AND quantity < 24",
    "q1": """SELECT flag, status, sum(quantity), sum(price), sum(price * (1 - discount)), sum(price * (1 - discount) * (1 + tax)), avg(quantity), avg(price),
             avg(discount), count(*) FROM t WHERE shipped <= DATE '1998-09-02' GROUP BY ALL ORDER BY ALL""",
}


def connect(threads: int, view: str) -> duckdb.DuckDBPyConnection:
    con = duckdb.connect()
    con.execute(f"SET threads = {threads}; {view}")
    return con


def queries(paths: dict, rounds: int) -> list[dict]:
    rows = []
    for threads in (1, 8):
        native = connect(threads, f"ATTACH '{paths['duckdb', 'decimal']}' AS db (READ_ONLY); USE db")
        parquet = connect(threads, f"CREATE VIEW t AS FROM '{paths['parquet', 'decimal']}'")
        bridge = connect(threads, "")
        with bw.open(paths["barrow", "decimal"]) as exact, bw.open(paths["barrow", "float"]) as floats:
            bridge.register("t", bw.dataset(exact, threads=threads))
            own, fast = barrow(exact, threads, True), barrow(floats, threads, False)
            for q, sql in SQL.items():
                want = native.sql(sql).fetchall()
                runs = {"barrow decimal": own[q], "barrow float": fast[q]} \
                    | {name: lambda con=con: con.sql(sql).to_arrow_table() for name, con in (("duckdb", native), ("duckdb on parquet", parquet), ("duckdb on barrow", bridge))}

                def check(name, result):
                    got = [tuple(r.values()) for r in result.to_pylist()]
                    same = len(got) == len(want) and all(abs(a - b) <= 1e-9 * abs(b) if isinstance(a, float) and b else a == b
                                                         for x, y in zip(got, want) for a, b in zip(x, [float(v) if isinstance(v, Decimal) and "float" in name else v for v in y]))
                    ensure(same, f"{q}, {name}")
                rows.append({"part": "queries", "query": q, "threads": threads, "ms": race(runs, rounds, check)})
                print(threads, q, {k: round(v, 2) for k, v in rows[-1]["ms"].items()}, flush=True)
    return rows


def read(paths: dict, rounds: int) -> list[dict]:
    rows = []
    for threads in (1, 8):
        with bw.open(paths["barrow", "decimal"]) as exact, bw.open(paths["barrow", "float"]) as floats:
            runs = {kind: lambda f=f: f.scan(MONEY, threads=threads).to_arrow() for kind, f in (("decimal", exact), ("float", floats))}
            rows.append({"part": "read", "threads": threads, "ms": race(runs, rounds, lambda name, t: ensure(t.num_rows == N, name))})
            print(threads, "read", rows[-1]["ms"], flush=True)
    return rows


def main() -> None:
    args = argparse.ArgumentParser()
    args.add_argument("--rounds", type=int, default=7)
    args = args.parse_args()
    paths = files()
    sizes = [{"part": "size", "format": f, "type": kind, "bytes": p.stat().st_size} for (f, kind), p in paths.items()]
    for row in sizes:
        print(row["format"], row["type"], f"{row['bytes'] / 1e6:.1f} MB")
    common.save("decimals", sizes + queries(paths, args.rounds) + read(paths, args.rounds))


if __name__ == "__main__":
    main()
