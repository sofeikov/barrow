"""Honest usefulness benchmark for BRW_ENC_FP_SPLIT (#21).

    python bench/fp_split.py [--rounds 7] [--cold-rounds 5] [--workloads sensor_10m,telemetry,...]

Compares:
  auto       default writer options (shows what the encoder heuristic chooses)
  no_fp      default writer with disable=["fp_split"] (baseline before #21)
  fp_split   FP_SPLIT directly (uses auto when auto picks fp_split; else forces FP_SPLIT with
             disable=["const","decimal","dict","rle","sparse"] to measure the guarded case honestly)
  raw        forced RAW (disables fp_split/decimal/dict/rle/sparse)
  decimal    exact decimal(15,2) baseline (taxi_real only)
  duckdb     in-memory DuckDB table
  parquet    zstd Parquet read by DuckDB

Measures (1 and 8 threads):
  size       file bytes and bytes/row, plus brw_describe encoding
  write      wall seconds and MB/s (raw float64 throughput)
  filters    warm & cold WHERE count(*) for >, BETWEEN at 0.1%, 10%, 50% selectivity + busiest-bucket tie filter
             cold runs test both verify=True and verify=False (BRW_OPEN_NO_VERIFY) after page-cache eviction
  minmax     unfiltered MIN/MAX (zone map) and filtered MIN/MAX
  top        f.top() K=10/1000 desc and K=10 asc
  scan       full scan materialization to Arrow
  sum_avg    exact SUM and AVG (measures full reassembly cost vs RAW)
"""

import argparse
import gc
import math
import time
from decimal import Decimal
from pathlib import Path

import cold
import common
import duckdb
import numpy as np
import pyarrow as pa
import pyarrow.parquet as pq

import barrow as bw
from barrow import col

FORCE_FP_SPLIT_NO_DICT = ["const", "decimal", "dict", "rle", "sparse"]
FORCE_RAW = ["fp_split", "decimal", "dict", "rle", "sparse"]
ALL_WORKLOADS = ["sensor_10m", "telemetry", "geo_coords", "embeddings", "ratios", "clustered", "taxi_real"]


def make_workload(name: str, n: int = 10_000_000) -> tuple[pa.Table, str]:
    """Return (table, target float64 column name)."""
    rng = np.random.default_rng(21)
    if name == "sensor_10m":
        t = np.arange(n, dtype=np.float64)
        x = 20.0 + 15.0 * np.sin(t / 100_000.0) + rng.normal(0.0, 2.5, n)
        return pa.table({"x": x}), "x"
    if name == "telemetry":
        # Multi-regime scientific telemetry: log-uniform 1e-6..1e6 + 1% nulls
        regime = rng.integers(0, 4, n)
        exp = np.where(regime == 0, rng.uniform(-6, -2, n),
              np.where(regime == 1, rng.uniform(-2, 2, n),
              np.where(regime == 2, rng.uniform(2, 5, n), rng.uniform(5, 6, n))))
        sign = np.where(rng.random(n) < 0.25, -1.0, 1.0)
        x = sign * (10.0 ** exp)
        mask = rng.random(n) < 0.01
        return pa.table({"x": pa.array(x, type=pa.float64(), mask=mask)}), "x"
    if name == "geo_coords":
        # NYC-area latitude & longitude (tightly clustered in top 16 bits)
        lat = 40.50 + rng.uniform(0.0, 0.42, n)
        lon = -74.25 + rng.uniform(0.0, 0.55, n)
        return pa.table({"x": lat, "lon": lon}), "x"
    if name == "embeddings":
        # Unit-sphere / Gaussian floats (high mantissa entropy, wide head spread)
        x = rng.normal(0.0, 1.0, n)
        return pa.table({"x": x}), "x"
    if name == "ratios":
        a = rng.uniform(1.0, 1000.0, n)
        b = rng.uniform(0.1, 50.0, n)
        return pa.table({"x": a / b}), "x"
    if name == "clustered":
        # Worst case: ~1-2 distinct bf16 heads, near-100% Stream 0 tie rate
        x = 1000.0 + rng.normal(0.0, 1e-4, n)
        return pa.table({"x": x}), "x"
    if name == "taxi_real":
        t = pq.read_table(common.DATA / "taxi_2019_01.parquet", columns=["trip_distance", "total_amount"])
        return t, "total_amount"
    raise ValueError(f"unknown workload: {name}")


def bf16_stats(arr: np.ndarray) -> dict:
    fin = arr[np.isfinite(arr)]
    b = fin.view(np.uint64)
    u = np.where((b >> 63) != 0, ~b, b ^ (np.uint64(1) << 63))
    heads = u >> 48
    uniq, counts = np.unique(heads, return_counts=True)
    top_i = int(np.argmax(counts))
    busiest_head = int(uniq[top_i])
    busiest_vals = fin[heads == busiest_head]
    tie_thresh = float(np.median(busiest_vals))
    return {
        "bf16_distinct": int(uniq.size),
        "top_share": float(counts[top_i] / fin.size),
        "tie_thresh": tie_thresh,
        "tie_bucket_rows": int(counts[top_i]),
    }


def thresholds(arr: np.ndarray, stats: dict) -> dict:
    fin = arr[np.isfinite(arr)]
    p45, p50, p55, p90, p999 = np.quantile(fin, [0.45, 0.50, 0.55, 0.90, 0.999])
    return {
        "gt_0.1%": ("gt", float(p999), None),
        "gt_10%": ("gt", float(p90), None),
        "gt_50%": ("gt", float(p50), None),
        "btw_10%": ("btw", float(p45), float(p55)),
        "tie_gt": ("gt", stats["tie_thresh"], None),
    }


def where_expr(colname: str, spec: tuple):
    op, a, b = spec
    return col(colname) > a if op == "gt" else col(colname).between(a, b)


def where_sql(colname: str, spec: tuple) -> str:
    op, a, b = spec
    if op == "gt":
        return f"{colname} > {a!r}"
    return f"{colname} BETWEEN {a!r} AND {b!r}"


def time_ms(fn, rounds: int):
    t_min, _, res = common.best(fn, rounds=rounds)
    return t_min * 1e3, res


def cold_ms(path: Path, run_fn, rounds: int) -> tuple[float, float]:
    times, left_max = [], 0.0
    for _ in range(rounds):
        gc.collect()
        left_max = max(left_max, cold.evict(path))
        t0 = time.perf_counter()
        run_fn()
        times.append((time.perf_counter() - t0) * 1e3)
    return min(times), left_max


def _write_variant(table: pa.Table, colname: str, path: Path, opts: dict, raw_bytes: int) -> dict:
    path.unlink(missing_ok=True)
    t0 = time.perf_counter()
    bw.write_table(table, path, **opts)
    dt_s = time.perf_counter() - t0
    sz = path.stat().st_size
    nrows = table.num_rows
    with bw.open(path) as f:
        encs = f.describe(colname)
        uniq_encs = sorted(set(encs))
        sample_enc = uniq_encs[0] if len(uniq_encs) == 1 else f"{uniq_encs[0]} ({len(uniq_encs)} kinds)"
        col_bytes = f.sizes()[colname]
    return {
        "bytes": sz,
        "col_bytes": col_bytes,
        "bpr": round(col_bytes / nrows, 3),
        "write_s": round(dt_s, 4),
        "write_mbps": round((raw_bytes / 1e6) / dt_s, 1),
        "enc": sample_enc,
    }


def _run_cold_filter(path: Path, verify: bool, w, threads: int):
    with bw.open(path, verify=verify) as f:
        return f.query(bw.count(), where=w, threads=threads)


def run_workload(name: str, n: int, rounds: int, cold_rounds: int, workdir: Path) -> dict:
    table, colname = make_workload(name, n)
    nrows = table.num_rows
    raw_bytes = nrows * 8
    arr = table[colname].to_numpy(zero_copy_only=False)
    stats = bf16_stats(arr)
    thres = thresholds(arr, stats)

    print(f"\n=== {name} ({nrows:,} rows, col={colname}, bf16_distinct={stats['bf16_distinct']}, top_share={stats['top_share']:.3f}) ===", flush=True)

    paths: dict[str, Path] = {}
    meta: dict[str, dict] = {}

    for vname, opts in (("auto", {}), ("no_fp", {"disable": ["fp_split"]}), ("raw", {"disable": FORCE_RAW})):
        p = workdir / f"{name}.{vname}.brw"
        m = _write_variant(table, colname, p, opts, raw_bytes)
        paths[vname] = p
        meta[vname] = m
        print(f"  write {vname:<9} {m['col_bytes']/1e6:6.1f} MB ({m['bpr']:5.2f} B/row)  {m['write_s']*1e3:6.0f} ms ({m['write_mbps']:6.0f} MB/s)  enc={m['enc']}", flush=True)

    # Alias fp_split to auto if auto already chose fp_split; otherwise write forced fp_split (no dict)
    # so we honestly measure guarded workloads (geo_coords, clustered) and taxi_real too.
    if meta["auto"]["enc"].startswith("fp_split("):
        paths["fp_split"] = paths["auto"]
        meta["fp_split"] = meta["auto"]
    else:
        p_fp = workdir / f"{name}.fp_split.brw"
        m_fp = _write_variant(table, colname, p_fp, {"disable": FORCE_FP_SPLIT_NO_DICT}, raw_bytes)
        paths["fp_split"] = p_fp
        meta["fp_split"] = m_fp
        print(f"  write {'fp_split':<9} {m_fp['col_bytes']/1e6:6.1f} MB ({m_fp['bpr']:5.2f} B/row)  {m_fp['write_s']*1e3:6.0f} ms ({m_fp['write_mbps']:6.0f} MB/s)  enc={m_fp['enc']}", flush=True)

    # Optional exact DECIMAL(15,2) baseline for taxi_real
    if name == "taxi_real":
        con_d = duckdb.connect()
        con_d.register("t_src", table)
        dec_tbl = con_d.sql("SELECT trip_distance::DECIMAL(15,2) AS trip_distance, total_amount::DECIMAL(15,2) AS total_amount FROM t_src").to_arrow_table()
        p_dec = workdir / f"{name}.decimal.brw"
        m_dec = _write_variant(dec_tbl, colname, p_dec, {}, raw_bytes)
        paths["decimal"] = p_dec
        meta["decimal"] = m_dec
        print(f"  write {'decimal':<9} {m_dec['col_bytes']/1e6:6.1f} MB ({m_dec['bpr']:5.2f} B/row)  {m_dec['write_s']*1e3:6.0f} ms ({m_dec['write_mbps']:6.0f} MB/s)  enc={m_dec['enc']}", flush=True)
        con_d.close()

    # Write zstd Parquet for DuckDB comparison
    p_pq = workdir / f"{name}.zstd.parquet"
    p_pq.unlink(missing_ok=True)
    t0 = time.perf_counter()
    pq.write_table(table, p_pq, compression="zstd")
    pq_dt = time.perf_counter() - t0
    pq_sz = p_pq.stat().st_size
    meta["parquet"] = {"bytes": pq_sz, "col_bytes": pq_sz, "bpr": round(pq_sz / nrows, 3),
                       "write_s": round(pq_dt, 4), "write_mbps": round((raw_bytes / 1e6) / pq_dt, 1), "enc": "zstd"}
    print(f"  write {'parquet':<9} {pq_sz/1e6:6.1f} MB ({pq_sz/nrows:5.2f} B/row)  {pq_dt*1e3:6.0f} ms ({meta['parquet']['write_mbps']:6.0f} MB/s)", flush=True)

    # Reference answers from DuckDB in-memory
    con_ref = duckdb.connect()
    con_ref.register("t", table)
    want_counts = {qname: con_ref.sql(f"SELECT count(*) FROM t WHERE {where_sql(colname, spec)}").fetchall()[0][0]
                   for qname, spec in thres.items()}
    want_sum, want_avg, want_min, want_max = con_ref.sql(
        f"SELECT sum({colname}), avg({colname}), min({colname}), max({colname}) FROM t"
    ).fetchall()[0]
    con_ref.close()

    warm: dict[str, dict] = {}
    cold_res: dict[str, dict] = {}
    handle_keys = ["auto", "no_fp", "raw", *(["fp_split"] if paths["fp_split"] != paths["auto"] else []), *(["decimal"] if "decimal" in paths else [])]

    for threads in (1, 8):
        tk = f"t{threads}"
        warm[tk] = {}
        con_mem = duckdb.connect()
        con_mem.execute(f"SET threads = {threads}")
        con_mem.register("t", table)
        con_pq = duckdb.connect()
        con_pq.execute(f"SET threads = {threads}; CREATE VIEW t AS FROM '{p_pq}'")

        handles = {k: bw.open(paths[k]) for k in handle_keys}
        if paths["fp_split"] == paths["auto"]:
            handles["fp_split"] = handles["auto"]

        def measure_all(qname: str, brw_fn, duck_sql: str, check_fn=None):
            row = {}
            for k in handle_keys:
                f = handles[k]
                ms, res = time_ms(lambda f=f, k=k: brw_fn(f, k == "decimal"), rounds)
                if check_fn is not None:
                    check_fn(k, res)
                row[k] = round(ms, 3)
            if "fp_split" not in row:
                row["fp_split"] = row["auto"]
            ms_d, _ = time_ms(lambda: con_mem.sql(duck_sql).fetchall(), rounds)
            row["duckdb"] = round(ms_d, 3)
            ms_p, _ = time_ms(lambda: con_pq.sql(duck_sql).fetchall(), rounds)
            row["parquet"] = round(ms_p, 3)
            warm[tk][qname] = row
            ratio = row["raw"] / row["fp_split"] if row["fp_split"] > 0 else 0.0
            print(f"  warm {tk} {qname:<12} fp={row['fp_split']:6.2f} raw={row['raw']:6.2f} no_fp={row['no_fp']:6.2f}"
                  + (f" dec={row['decimal']:6.2f}" if "decimal" in row else "")
                  + f" duck={row['duckdb']:6.2f} pq={row['parquet']:6.2f}  raw/fp={ratio:.2f}x", flush=True)

        # Range filters
        for qname, spec in thres.items():
            sql = f"SELECT count(*) FROM t WHERE {where_sql(colname, spec)}"
            def brw_q(f, is_dec, spec=spec):
                if is_dec:
                    op, a, b = spec
                    w = col(colname) > Decimal(f"{a:.2f}") if op == "gt" else col(colname).between(Decimal(f"{a:.2f}"), Decimal(f"{b:.2f}"))
                else:
                    w = where_expr(colname, spec)
                return f.query(bw.count(), where=w, threads=threads)
            def chk(k, res, qname=qname):
                if k != "decimal":
                    got = res.column(0)[0].as_py()
                    assert got == want_counts[qname], f"{name} {qname} {k}: {got} != {want_counts[qname]}"
            measure_all(qname, brw_q, sql, chk)

        # MIN/MAX unfiltered (zone map) and filtered (gt_10%)
        measure_all("minmax", lambda f, _: f.query([bw.min(colname), bw.max(colname)], threads=threads),
                    f"SELECT min({colname}), max({colname}) FROM t")
        sp10 = thres["gt_10%"]
        measure_all("minmax_10%", lambda f, is_dec: f.query(
            [bw.min(colname), bw.max(colname)],
            where=(col(colname) > Decimal(f"{sp10[1]:.2f}")) if is_dec else where_expr(colname, sp10),
            threads=threads),
            f"SELECT min({colname}), max({colname}) FROM t WHERE {where_sql(colname, sp10)}")

        # TOP-K
        for qname, k_lim, desc in [("top_d10", 10, True), ("top_d1000", 1000, True), ("top_a10", 10, False)]:
            order = col(colname).desc() if desc else col(colname).asc()
            sql = f"SELECT {colname} FROM t ORDER BY {colname} {'DESC' if desc else 'ASC'} LIMIT {k_lim}"
            measure_all(qname, lambda f, _, order=order, k_lim=k_lim: f.top(k_lim, order, columns=[colname], threads=threads), sql)

        # Full scan materialization
        measure_all("scan", lambda f, _: f.scan([colname], threads=threads).to_arrow(),
                    f"SELECT {colname} FROM t")

        # SUM / AVG
        def chk_sa(k, res):
            if k != "decimal":
                gs, ga = res.column(0)[0].as_py(), res.column(1)[0].as_py()
                assert math.isclose(gs, want_sum, rel_tol=1e-9, abs_tol=1e-9), (name, k, gs, want_sum)
                assert math.isclose(ga, want_avg, rel_tol=1e-9, abs_tol=1e-9), (name, k, ga, want_avg)
        measure_all("sum_avg", lambda f, _: f.query([bw.sum(colname), bw.avg(colname)], threads=threads),
                    f"SELECT sum({colname}), avg({colname}) FROM t", chk_sa)

        for k in handle_keys:
            handles[k].close()
        con_mem.close()
        con_pq.close()

    # Cold filters (8 threads, verify=True and verify=False)
    for qname in ("gt_0.1%", "gt_10%", "gt_50%"):
        spec = thres[qname]
        w = where_expr(colname, spec)
        row = {}
        for vname in ("fp_split", "raw"):
            p = paths[vname]
            for ver in (True, False):
                tag = f"{vname}_{'v' if ver else 'nv'}"
                ms, left = cold_ms(p, lambda p=p, ver=ver, w=w: _run_cold_filter(p, ver, w, 8), cold_rounds)
                row[tag] = round(ms, 2)
                row[f"{tag}_left"] = round(left, 2)
        cold_res[qname] = row
        print(f"  cold t8 {qname:<10} fp_v={row['fp_split_v']:6.1f} raw_v={row['raw_v']:6.1f} | fp_nv={row['fp_split_nv']:6.1f} raw_nv={row['raw_nv']:6.1f}  (nv raw/fp={row['raw_nv']/row['fp_split_nv']:.2f}x, left={max(row['fp_split_nv_left'], row['raw_nv_left']):.2f})", flush=True)

    for p in {*paths.values(), p_pq}:
        p.unlink(missing_ok=True)

    return {
        "data": name,
        "rows": nrows,
        "column": colname,
        "bf16": stats,
        "meta": meta,
        "warm": warm,
        "cold_t8": cold_res,
    }


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--n", type=int, default=10_000_000)
    ap.add_argument("--rounds", type=int, default=7)
    ap.add_argument("--cold-rounds", type=int, default=5)
    ap.add_argument("--workloads", type=str, default=",".join(ALL_WORKLOADS))
    args = ap.parse_args()

    workloads = [w.strip() for w in args.workloads.split(",") if w.strip()]
    workdir = common.OUT / "fp_split"
    workdir.mkdir(parents=True, exist_ok=True)

    rows = [run_workload(w, args.n, args.rounds, args.cold_rounds, workdir) for w in workloads]
    common.save("fp_split", rows)
    print(f"\nSaved results to {common.RESULTS / 'fp_split.json'}")


if __name__ == "__main__":
    main()
