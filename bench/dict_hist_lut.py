"""Benchmark histogram-deferred dictionary aggregation, unary lifting, 2D matrices, and 4-bit LUT.

    python bench/dict_hist_lut.py [--threads 1 8] [--rounds 5]

Compares barrow dict_hist=True vs dict_hist=False (and DuckDB native files when present) on
NYC Taxi (taxi.brw) and ClickBench (hits.brw), and saves results to bench/results/dict_hist_lut.json.
"""

import argparse
import json
import sys
from pathlib import Path

import common
import duckdb

import barrow as bw
from barrow import col


def _duckdb_table(con: duckdb.DuckDBPyConnection, db_path: Path, name: str) -> str | None:
    if not db_path.exists():
        return None
    alias = f"db_{name}"
    con.execute(f"ATTACH '{db_path}' AS {alias} (READ_ONLY)")
    tables = [r[0] for r in con.execute(f"SELECT table_name FROM information_schema.tables WHERE table_catalog = '{alias}'").fetchall()]
    if not tables:
        return None
    return f"{alias}.{tables[0]}"


def _bench_cases(hits: bw.File):
    et_type = hits.schema.field("EventTime").type
    if "timestamp" in str(et_type):
        hour_expr = col("EventTime").hour()
        hour_sql = "hour(EventTime)"
    else:
        hour_expr = (col("EventTime") // 3600) % 24
        hour_sql = "(EventTime // 3600) % 24"

    return [
        # NYC Taxi
        ("taxi", "sum_total", "SELECT sum(total_amount) FROM {t}",
         [bw.sum("total_amount")], None, []),
        ("taxi", "sum_total_filt", "SELECT sum(total_amount) FROM {t} WHERE passenger_count > 1",
         [bw.sum("total_amount")], col("passenger_count") > 1, []),
        ("taxi", "sum_fare_x108", "SELECT sum(fare_amount * 1.08) FROM {t}",
         [bw.sum(col("fare_amount") * 1.08)], None, []),
        ("taxi", "sum_fare_x108_filt", "SELECT sum(fare_amount * 1.08) FROM {t} WHERE passenger_count > 1",
         [bw.sum(col("fare_amount") * 1.08)], col("passenger_count") > 1, []),
        ("taxi", "gb_pay_total_fare_tip",
         "SELECT payment_type, sum(total_amount), sum(fare_amount), avg(tip_amount) FROM {t} GROUP BY payment_type",
         [bw.sum("total_amount"), bw.sum("fare_amount"), bw.avg("tip_amount")], None, ["payment_type"]),
        ("taxi", "gb_pay_expr",
         "SELECT payment_type, sum(fare_amount * 1.08 + tip_amount) FROM {t} GROUP BY payment_type",
         [bw.sum(col("fare_amount") * 1.08 + col("tip_amount"))], None, ["payment_type"]),
        # ClickBench
        ("hits", "avg_len_url", "SELECT avg(length(URL)) FROM {t}",
         [bw.avg(col("URL").length())], None, []),
        ("hits", "sum_bytelen_url", "SELECT sum(octet_length(encode(URL))) FROM {t}",
         [bw.sum(col("URL").byte_length())], None, []),
        ("hits", "gb_hour_et", f"SELECT {hour_sql}, count(*), sum(ResolutionWidth) FROM {{t}} GROUP BY 1",
         [bw.count(), bw.sum("ResolutionWidth")], None, [hour_expr]),
        ("hits", "sum_adv_isref", "SELECT sum(AdvEngineID), sum(IsRefresh) FROM {t}",
         [bw.sum("AdvEngineID"), bw.sum("IsRefresh")], None, []),
        ("hits", "sum_adv_expr_filt", "SELECT sum(AdvEngineID * 3 + 1) FROM {t} WHERE IsRefresh = 0",
         [bw.sum(col("AdvEngineID") * 3 + 1)], col("IsRefresh") == 0, []),
        ("hits", "gb_adv_isref", "SELECT AdvEngineID, count(*), sum(IsRefresh) FROM {t} GROUP BY AdvEngineID",
         [bw.count(), bw.sum("IsRefresh")], None, ["AdvEngineID"]),
        ("hits", "sum_adv_where_isref", "SELECT sum(AdvEngineID) FROM {t} WHERE IsRefresh = 1",
         [bw.sum("AdvEngineID")], col("IsRefresh") == 1, []),
    ]


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--threads", type=int, nargs="+", default=[1, 8])
    ap.add_argument("--rounds", type=int, default=5)
    ap.add_argument("--out", type=Path, default=common.RESULTS / "dict_hist_lut.json")
    args = ap.parse_args()

    taxi_path = common.OUT / "taxi.brw"
    hits_path = common.OUT / "hits.brw"
    if not taxi_path.exists() or not hits_path.exists():
        raise SystemExit(f"Missing {taxi_path} or {hits_path}")

    files = {"taxi": bw.open(taxi_path), "hits": bw.open(hits_path)}
    con = duckdb.connect()
    ddb_tables = {
        "taxi": _duckdb_table(con, common.OUT / "taxi.one.duckdb", "taxi"),
        "hits": _duckdb_table(con, common.OUT / "hits.one.duckdb", "hits"),
    }

    cases = _bench_cases(files["hits"])
    rows = []
    print(f"{'data':<6}{'query':<24}{'th':>3}{'on ms':>9}{'off ms':>9}{'speedup':>9}{'ddb ms':>9}{'vs ddb':>9}")
    for data, name, sql_tpl, select, where, group_by in cases:
        f = files[data]
        tbl = ddb_tables[data]
        for th in args.threads:
            on_s, on_med, _ = common.best(lambda: f.query(select, where=where, group_by=group_by, threads=th, dict_hist=True), args.rounds)
            off_s, off_med, _ = common.best(lambda: f.query(select, where=where, group_by=group_by, threads=th, dict_hist=False), args.rounds)
            ddb_ms = None
            if tbl is not None:
                con.execute(f"SET threads={th}")
                sql = sql_tpl.format(t=tbl)
                try:
                    ddb_s, _, _ = common.best(lambda: con.execute(sql).fetchall(), max(3, args.rounds // 2))
                    ddb_ms = ddb_s * 1e3
                except Exception as exc:
                    print(f"  [duckdb skip {name}: {exc}]", file=sys.stderr)
            on_ms, off_ms = on_s * 1e3, off_s * 1e3
            spd = off_ms / on_ms if on_ms > 0 else 0.0
            vs_ddb = (ddb_ms / on_ms) if (ddb_ms is not None and on_ms > 0) else None
            rows.append({
                "data": data,
                "query": name,
                "threads": th,
                "on_ms": on_ms,
                "on_median_ms": on_med * 1e3,
                "off_ms": off_ms,
                "off_median_ms": off_med * 1e3,
                "speedup": spd,
                "duckdb_ms": ddb_ms,
                "vs_duckdb": vs_ddb,
            })
            ddb_str = f"{ddb_ms:9.2f}" if ddb_ms is not None else f"{'-':>9}"
            vs_str = f"{vs_ddb:8.2f}x" if vs_ddb is not None else f"{'-':>9}"
            print(f"{data:<6}{name:<24}{th:3d}{on_ms:9.2f}{off_ms:9.2f}{spd:8.2f}x{ddb_str}{vs_str}", flush=True)

    for f in files.values():
        f.close()
    con.close()

    existing = {}
    if args.out.exists():
        try:
            existing = json.loads(args.out.read_text())
        except Exception:
            existing = {}
    existing["machine"] = common.machine()
    existing["queries"] = rows
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(existing, indent=2, default=str))
    print(f"Wrote {args.out}")


if __name__ == "__main__":
    main()
