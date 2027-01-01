"""Benchmarks for vertical bit-plane encoding (BRW_ENC_BITPLANE, issue #20).

    python bench/bitplane.py

Compares BITPLANE (default), horizontal BITPACK (disable=["bitplane"]), bitplane=False ablation,
and DuckDB in-memory on Apple Silicon / x86-64 across 1 and 8 threads.
"""

import json
import statistics
import time
from pathlib import Path

import duckdb
import numpy as np
import pyarrow as pa
import pyarrow.parquet as pq

import barrow as bw
from barrow import col

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "bench" / "results" / "bitplane.json"
TMP = ROOT / ".tmp_bitplane_bench"


def bench_ms(fn, rounds: int = 7) -> float:
    times = []
    for _ in range(rounds):
        t0 = time.perf_counter()
        fn()
        times.append((time.perf_counter() - t0) * 1e3)
    return round(statistics.median(times[1:]), 3)


def make_synthetic(n: int = 4_000_000) -> pa.Table:
    rng = np.random.default_rng(7)
    w4 = rng.integers(0, 16, n, dtype=np.int64)
    w6 = rng.integers(1, 51, n, dtype=np.int64)
    w7 = rng.integers(0, 128, n, dtype=np.int64)
    w12 = rng.integers(0, 4096, n, dtype=np.int64)
    w15 = rng.integers(0, 32768, n, dtype=np.int64)
    sel = rng.integers(0, 100, n, dtype=np.int64)
    qty = rng.integers(1, 51, n, dtype=np.int64)           # 6 bits
    disc = rng.integers(0, 11, n, dtype=np.int64)          # 4 bits
    ep = rng.integers(90000, 100000, n, dtype=np.int64)    # ~14 bits (synthetic Q6 price cents)
    ship = rng.integers(8035, 10440, n, dtype=np.int64)    # ~12 bits (TPC-H shipdate days)
    commit = ship + rng.integers(-30, 60, n, dtype=np.int64)
    receipt = commit + rng.integers(-20, 40, n, dtype=np.int64)
    w7_null = pa.array(w7, mask=rng.random(n) < 0.05)
    return pa.table({
        "w4": w4, "w6": w6, "w7": w7, "w12": w12, "w15": w15, "w7_null": w7_null,
        "sel": sel, "qty": qty, "disc": disc, "ep": ep,
        "ship": ship, "commit": commit, "receipt": receipt,
    })


def run_all() -> dict:
    TMP.mkdir(exist_ok=True)
    OUT.parent.mkdir(parents=True, exist_ok=True)

    tbl = make_synthetic(4_000_000)
    bp_path = TMP / "syn_bp.brw"
    hp_path = TMP / "syn_hp.brw"

    t0 = time.perf_counter()
    bw.write_table(tbl, bp_path)
    w_bp = round(time.perf_counter() - t0, 3)

    t0 = time.perf_counter()
    bw.write_table(tbl, hp_path, disable=["bitplane"])
    w_hp = round(time.perf_counter() - t0, 3)

    f_bp = bw.open(bp_path)
    f_hp = bw.open(hp_path)
    con = duckdb.connect()
    con.register("t", tbl)
    con.execute("CREATE TABLE mt AS SELECT * FROM t")

    sizes = {
        "rows": tbl.num_rows,
        "bp_mb": round(bp_path.stat().st_size / 1e6, 2),
        "hp_mb": round(hp_path.stat().st_size / 1e6, 2),
        "write_bp_s": w_bp,
        "write_hp_s": w_hp,
        "encodings": {name: f_bp.describe(name, 0) for name in tbl.column_names},
    }
    print("=== SIZES ===")
    print(json.dumps(sizes, indent=2), flush=True)

    results = {"sizes": sizes, "queries": []}

    def record(name: str, bp_fn, off_fn, hp_fn, duck_sql: str, threads_list=(1, 8)):
        row = {"name": name}
        for th in threads_list:
            con.execute(f"SET threads = {th}")
            t_bp = bench_ms(lambda: bp_fn(th))
            t_off = bench_ms(lambda: off_fn(th)) if off_fn else None
            t_hp = bench_ms(lambda: hp_fn(th))
            t_dk = bench_ms(lambda: con.sql(duck_sql).fetchall())
            row[f"t{th}"] = {"bp_ms": t_bp, "off_ms": t_off, "hp_ms": t_hp, "duck_ms": t_dk,
                             "vs_hp": round(t_hp / t_bp, 2), "vs_duck": round(t_dk / t_bp, 2)}
        results["queries"].append(row)
        t1, t8 = row["t1"], row["t8"]
        print(f"{name:<24} 1T: bp={t1['bp_ms']:6.2f} hp={t1['hp_ms']:6.2f} ({t1['vs_hp']:4.2f}x) dk={t1['duck_ms']:6.2f} ({t1['vs_duck']:4.2f}x)"
              f" | 8T: bp={t8['bp_ms']:6.2f} hp={t8['hp_ms']:6.2f} ({t8['vs_hp']:4.2f}x) dk={t8['duck_ms']:6.2f} ({t8['vs_duck']:4.2f}x)", flush=True)

    # 1. Filtered & nullable SUM
    for w in ("w4", "w7", "w12", "w15"):
        for pct in (1, 10, 50, 90):
            cond = col("sel") < pct
            record(f"sum_{w}_{pct}%",
                   lambda th, w=w, c=cond: f_bp.query(bw.sum(w), where=c, threads=th, bitplane=True),
                   lambda th, w=w, c=cond: f_bp.query(bw.sum(w), where=c, threads=th, bitplane=False),
                   lambda th, w=w, c=cond: f_hp.query(bw.sum(w), where=c, threads=th),
                   f"SELECT sum({w})::BIGINT FROM mt WHERE sel < {pct}")
    record("sum_w7_null_50%",
           lambda th: f_bp.query(bw.sum("w7_null"), where=col("sel") < 50, threads=th, bitplane=True),
           lambda th: f_bp.query(bw.sum("w7_null"), where=col("sel") < 50, threads=th, bitplane=False),
           lambda th: f_hp.query(bw.sum("w7_null"), where=col("sel") < 50, threads=th),
           "SELECT sum(w7_null)::BIGINT FROM mt WHERE sel < 50")

    # 2. Dot products SUM(a * b) and SUM(x^2)
    q6_cond = (col("ship") >= 8766) & (col("ship") < 9131) & (col("disc") >= 5) & (col("disc") <= 7) & (col("qty") < 24)
    for label, expr, cond, sql in [
        ("dot_4x4_50%", col("w4") * col("disc"), col("sel") < 50, "SELECT sum(w4 * disc)::BIGINT FROM mt WHERE sel < 50"),
        ("dot_6x4_50%", col("qty") * col("disc"), col("sel") < 50, "SELECT sum(qty * disc)::BIGINT FROM mt WHERE sel < 50"),
        ("dot_7x7_50%", col("w7") * col("w7"), col("sel") < 50, "SELECT sum(w7 * w7)::BIGINT FROM mt WHERE sel < 50"),
        ("dot_tpch_q6", col("ep") * col("disc"), q6_cond,
         "SELECT sum(ep * disc)::BIGINT FROM mt WHERE ship >= 8766 AND ship < 9131 AND disc BETWEEN 5 AND 7 AND qty < 24"),
        ("dot_12x12_50%", col("w12") * col("w12"), col("sel") < 50, "SELECT sum(w12 * w12)::BIGINT FROM mt WHERE sel < 50"),
        ("dot_a_1_minus_b", col("ep") * (100 - col("disc")), col("sel") < 50,
         "SELECT sum(ep * (100 - disc))::BIGINT FROM mt WHERE sel < 50"),
        ("dot_w6_sq_all", col("qty") * col("qty"), None, "SELECT sum(qty * qty)::BIGINT FROM mt"),
    ]:
        record(label,
               lambda th, e=expr, c=cond: f_bp.query(bw.sum(e), where=c, threads=th, bitplane=True),
               lambda th, e=expr, c=cond: f_bp.query(bw.sum(e), where=c, threads=th, bitplane=False),
               lambda th, e=expr, c=cond: f_hp.query(bw.sum(e), where=c, threads=th),
               sql)

    # 3. Exact MEDIAN (synthetic)
    for w in ("w7", "w12", "w15"):
        record(f"median_{w}_all",
               lambda th, w=w: f_bp.query(bw.median(w), threads=th, bitplane=True),
               lambda th, w=w: f_bp.query(bw.median(w), threads=th, bitplane=False),
               lambda th, w=w: f_hp.query(bw.median(w), threads=th),
               f"SELECT median({w}) FROM mt")
        record(f"median_{w}_50%",
               lambda th, w=w: f_bp.query(bw.median(w), where=col("sel") < 50, threads=th, bitplane=True),
               lambda th, w=w: f_bp.query(bw.median(w), where=col("sel") < 50, threads=th, bitplane=False),
               lambda th, w=w: f_hp.query(bw.median(w), where=col("sel") < 50, threads=th),
               f"SELECT median({w}) FROM mt WHERE sel < 50")

    # 4. TOP-K (unfiltered & filtered)
    for k in (10, 100):
        record(f"topk_w15_d{k}_all",
               lambda th, k=k: f_bp.top(k, col("w15").desc(), ["w15"], threads=th),
               None,
               lambda th, k=k: f_hp.top(k, col("w15").desc(), ["w15"], threads=th),
               f"SELECT w15 FROM mt ORDER BY w15 DESC LIMIT {k}")
        record(f"topk_w15_d{k}_50%",
               lambda th, k=k: f_bp.top(k, col("w15").desc(), ["w15"], where=col("sel") < 50, threads=th),
               None,
               lambda th, k=k: f_hp.top(k, col("w15").desc(), ["w15"], where=col("sel") < 50, threads=th),
               f"SELECT w15 FROM mt WHERE sel < 50 ORDER BY w15 DESC LIMIT {k}")

    # 5. Two-column a < b and a == b (TPC-H Q12 style)
    record("cmp_commit_lt_receipt",
           lambda th: f_bp.query(bw.count(), where=col("commit") < col("receipt"), threads=th, bitplane=True),
           lambda th: f_bp.query(bw.count(), where=col("commit") < col("receipt"), threads=th, bitplane=False),
           lambda th: f_hp.query(bw.count(), where=col("commit") < col("receipt"), threads=th),
           "SELECT count(*) FROM mt WHERE commit < receipt")
    record("cmp_tpch_q12_both",
           lambda th: f_bp.query(bw.count(), where=(col("commit") < col("receipt")) & (col("ship") < col("commit")), threads=th, bitplane=True),
           lambda th: f_bp.query(bw.count(), where=(col("commit") < col("receipt")) & (col("ship") < col("commit")), threads=th, bitplane=False),
           lambda th: f_hp.query(bw.count(), where=(col("commit") < col("receipt")) & (col("ship") < col("commit")), threads=th),
           "SELECT count(*) FROM mt WHERE commit < receipt AND ship < commit")
    record("cmp_w7_eq_qty",
           lambda th: f_bp.query(bw.count(), where=col("w7") == col("qty"), threads=th, bitplane=True),
           lambda th: f_bp.query(bw.count(), where=col("w7") == col("qty"), threads=th, bitplane=False),
           lambda th: f_hp.query(bw.count(), where=col("w7") == col("qty"), threads=th),
           "SELECT count(*) FROM mt WHERE w7 = qty")

    # 6. Full scan & random take tradeoffs
    rng = np.random.default_rng(1)
    take_idx = np.sort(rng.integers(0, tbl.num_rows, 10_000, dtype=np.int64))
    tradeoffs = []
    for w in ("w4", "w7", "w12", "w15"):
        scan_bp = bench_ms(lambda w=w: f_bp.scan([w], threads=8).to_arrow())
        scan_hp = bench_ms(lambda w=w: f_hp.scan([w], threads=8).to_arrow())
        take_bp = bench_ms(lambda w=w: f_bp.take(take_idx, [w], threads=8))
        take_hp = bench_ms(lambda w=w: f_hp.take(take_idx, [w], threads=8))
        row = {"col": w, "scan_bp_ms": scan_bp, "scan_hp_ms": scan_hp, "scan_ratio": round(scan_hp / scan_bp, 2),
               "take_bp_ms": take_bp, "take_hp_ms": take_hp, "take_ratio": round(take_hp / take_bp, 2)}
        tradeoffs.append(row)
        print(f"tradeoff {w:<4} scan: bp={scan_bp:6.2f} hp={scan_hp:6.2f} ({row['scan_ratio']:.2f}x) | take10k: bp={take_bp:6.2f} hp={take_hp:6.2f} ({row['take_ratio']:.2f}x)", flush=True)
    results["tradeoffs"] = tradeoffs

    # 7. Real Taxi fare_cents MEDIAN
    taxi_pq = ROOT / "data" / "taxi_2019_01.parquet"
    if taxi_pq.exists():
        tx = pq.read_table(taxi_pq, columns=["fare_amount", "passenger_count", "trip_distance"])
        fares = np.round(tx["fare_amount"].to_numpy(zero_copy_only=False) * 100).astype(np.int64)
        fares_clean = pa.array(fares, mask=tx["fare_amount"].is_null().to_numpy(zero_copy_only=False))
        pax = tx["passenger_count"].cast(pa.int64())
        tx_tbl = pa.table({"fare_cents": fares_clean, "pax": pax})
        tx_bp_p = TMP / "taxi_bp.brw"
        tx_hp_p = TMP / "taxi_hp.brw"
        bw.write_table(tx_tbl, tx_bp_p)
        bw.write_table(tx_tbl, tx_hp_p, disable=["bitplane"])
        tx_bp, tx_hp = bw.open(tx_bp_p), bw.open(tx_hp_p)
        con.register("tx", tx_tbl)
        con.execute("CREATE TABLE mtx AS SELECT * FROM tx")
        tx_info = {"rows": tx_tbl.num_rows, "fare_enc": tx_bp.describe("fare_cents", 0), "pax_enc": tx_bp.describe("pax", 0)}
        results["taxi"] = tx_info
        print(f"=== TAXI ({tx_info['rows']:,} rows, fare={tx_info['fare_enc']}, pax={tx_info['pax_enc']}) ===", flush=True)
        record("taxi_median_fare_all",
               lambda th: tx_bp.query(bw.median("fare_cents"), threads=th, bitplane=True),
               lambda th: tx_bp.query(bw.median("fare_cents"), threads=th, bitplane=False),
               lambda th: tx_hp.query(bw.median("fare_cents"), threads=th),
               "SELECT median(fare_cents) FROM mtx")
        record("taxi_median_fare_pax1",
               lambda th: tx_bp.query(bw.median("fare_cents"), where=col("pax") == 1, threads=th, bitplane=True),
               lambda th: tx_bp.query(bw.median("fare_cents"), where=col("pax") == 1, threads=th, bitplane=False),
               lambda th: tx_hp.query(bw.median("fare_cents"), where=col("pax") == 1, threads=th),
               "SELECT median(fare_cents) FROM mtx WHERE pax = 1")
        record("taxi_median_pax_all",
               lambda th: tx_bp.query(bw.median("pax"), threads=th, bitplane=True),
               lambda th: tx_bp.query(bw.median("pax"), threads=th, bitplane=False),
               lambda th: tx_hp.query(bw.median("pax"), threads=th),
               "SELECT median(pax) FROM mtx")
        tx_bp.close(); tx_hp.close()

    f_bp.close(); f_hp.close()
    OUT.write_text(json.dumps(results, indent=2))
    print(f"Saved {OUT}")
    import shutil
    shutil.rmtree(TMP, ignore_errors=True)
    return results


if __name__ == "__main__":
    run_all()
