"""Tests for histogram-deferred dictionary aggregation, unary lifting, 2D matrices, and 4-bit LUT."""

import datetime as dt
import decimal
import math

import duckdb
import numpy as np
import pyarrow as pa
import pytest

import barrow as bw
from barrow import col


def _sorted_rows(table: pa.Table, nk: int) -> list[tuple]:
    def rank(v):
        if v is None:
            return (1, False, 0)
        if isinstance(v, float) and math.isnan(v):
            return (0, True, 0)
        return (0, False, v)

    rows = list(zip(*(c.to_pylist() for c in table.columns)))
    rows.sort(key=lambda r: [rank(v) for v in r[:nk]])
    return rows


def _bit_equal(a, b) -> bool:
    if a is None or b is None:
        return a is None and b is None
    if isinstance(a, float) and isinstance(b, float):
        if math.isnan(a) and math.isnan(b):
            return True
        return math.copysign(1.0, a) == math.copysign(1.0, b) and a == b
    return a == b and type(a) is type(b)


def _assert_tables_bit_equal(a: pa.Table, b: pa.Table, nk: int = 0) -> None:
    ra, rb = _sorted_rows(a, nk), _sorted_rows(b, nk)
    assert len(ra) == len(rb)
    for x, y in zip(ra, rb, strict=True):
        assert all(_bit_equal(u, v) for u, v in zip(x, y, strict=True)), (x, y)


def _close(a, b, rel=1e-9) -> bool:
    if a is None or b is None:
        return a is None and b is None
    if isinstance(a, float) and isinstance(b, float):
        if math.isnan(a) and math.isnan(b):
            return True
        if not math.isfinite(a) or not math.isfinite(b):
            return a == b
        return math.isclose(a, b, rel_tol=rel, abs_tol=1e-12)
    return a == b


def _assert_matches_duckdb(table: pa.Table, want: list[tuple], nk: int = 0, exact: bool = False) -> None:
    got = _sorted_rows(table, nk)
    def rank(v):
        if v is None:
            return (1, False, 0)
        if isinstance(v, float) and math.isnan(v):
            return (0, True, 0)
        return (0, False, v)
    want_s = sorted(want, key=lambda r: [rank(v) for v in r[:nk]])
    assert len(got) == len(want_s), (got, want_s)
    for g, w in zip(got, want_s, strict=True):
        for i, (u, v) in enumerate(zip(g, w, strict=True)):
            if exact or i < nk:
                assert _bit_equal(u, v) or (isinstance(u, float) and isinstance(v, float) and math.isnan(u) and math.isnan(v)), (g, w)
            else:
                assert _close(u, v), (g, w)


def _make_main_table(n: int = 80_000) -> pa.Table:
    rng = np.random.default_rng(22)
    pay = rng.choice(["Credit card", "Cash", "No charge", "Dispute", "Unknown"], size=n, p=[0.6, 0.3, 0.05, 0.03, 0.02])
    fare_pool = np.round(rng.uniform(2.5, 120.0, 400), 2)
    tip_pool = np.round(rng.uniform(0.0, 25.0, 300), 2)
    fare = rng.choice(fare_pool, size=n)
    tip = rng.choice(tip_pool, size=n)
    # Mix some nulls into both key and value
    pay_list = [None if i % 97 == 0 else s for i, s in enumerate(pay.tolist())]
    fare_list = [None if i % 53 == 0 else float(v) for i, v in enumerate(fare)]
    tip_list = [None if i % 71 == 0 else float(v) for i, v in enumerate(tip)]
    # Timestamps drawn from a small dictionary so hour(ts) lifts cleanly
    base_ts = int(dt.datetime(2024, 1, 1).timestamp() * 1_000_000)
    ts_pool = base_ts + rng.integers(0, 48, 200) * 3_600_000_000 + rng.integers(0, 3_600, 200) * 1_000_000
    ts = rng.choice(ts_pool, size=n)
    ts_list = [None if i % 89 == 0 else int(v) for i, v in enumerate(ts)]
    # Strings with multibyte UTF-8 characters for length() vs byte_length()
    url_pool = [
        f"https://example.com/p/{i}" if i % 3 else f"https://example.com/café/{i}/αβ"
        for i in range(120)
    ]
    urls = [None if i % 83 == 0 else url_pool[int(k)] for i, k in enumerate(rng.integers(0, len(url_pool), size=n))]
    sel = rng.integers(0, 10, size=n, dtype=np.int32)
    return pa.table({
        "pay": pa.array(pay_list, pa.string()),
        "fare": pa.array(fare_list, pa.float64()),
        "tip": pa.array(tip_list, pa.float64()),
        "ts": pa.array(ts_list, pa.timestamp("us")),
        "url": pa.array(urls, pa.string()),
        "sel": sel,
    })


def test_bit_exact_threads_and_duckdb(tmp_path):
    table = _make_main_table()
    path = tmp_path / "main.brw"
    bw.write_table(table, path, rg_rows=16384)
    con = duckdb.connect()
    con.register("t", table)

    cases = [
        ([bw.sum("fare"), bw.avg("fare"), bw.count("fare"), bw.count()], None, [], "SELECT sum(fare), avg(fare), count(fare), count(*) FROM t"),
        ([bw.sum("fare"), bw.avg("tip"), bw.min("fare"), bw.max("fare")], col("sel") >= 3, [],
         "SELECT sum(fare), avg(tip), min(fare), max(fare) FROM t WHERE sel >= 3"),
        ([bw.sum(col("fare") * 1.08), bw.avg(col("fare") * 1.08 + 2.5)], col("sel") < 8, [],
         "SELECT sum(fare * 1.08), avg(fare * 1.08 + 2.5) FROM t WHERE sel < 8"),
        ([bw.sum(col("ts").hour()), bw.avg(col("url").length()), bw.sum(col("url").byte_length())], col("sel") >= 2, [],
         "SELECT sum(hour(ts)), avg(length(url)), sum(octet_length(encode(url))) FROM t WHERE sel >= 2"),
        # 2D GROUP BY contingency matrix (string dict key + float/int/str aggs)
        ([bw.count(), bw.count("fare"), bw.sum("fare"), bw.avg("tip"), bw.min("fare"), bw.max("fare"),
          bw.min("url"), bw.max("url")], None, ["pay"],
         "SELECT pay, count(*), count(fare), sum(fare), avg(tip), min(fare), max(fare), min(url), max(url) FROM t GROUP BY pay"),
        ([bw.count(), bw.sum(col("fare") * 1.08 + 2.5)], col("sel") >= 2, ["pay"],
         "SELECT pay, count(*), sum(fare * 1.08 + 2.5) FROM t WHERE sel >= 2 GROUP BY pay"),
        # COUNT(*) only with 2D matrix (no active inputs)
        ([bw.count()], col("sel") >= 4, ["pay"], "SELECT pay, count(*) FROM t WHERE sel >= 4 GROUP BY pay"),
        # Unary group key lifting with collisions
        ([bw.count(), bw.sum("fare"), bw.avg("tip")], col("sel") >= 1, [col("ts").hour()],
         "SELECT hour(ts), count(*), sum(fare), avg(tip) FROM t WHERE sel >= 1 GROUP BY 1"),
        ([bw.count(), bw.sum("fare")], None, [col("url").length()],
         "SELECT length(url), count(*), sum(fare) FROM t GROUP BY 1"),
        # COUNT(DISTINCT f(col))
        ([bw.count_distinct(col("ts").hour()), bw.count_distinct(col("url").length())], col("sel") >= 2, [],
         "SELECT count(distinct hour(ts)), count(distinct length(url)) FROM t WHERE sel >= 2"),
        ([bw.count_distinct(col("ts").hour()), bw.count_distinct(col("url").byte_length()), bw.sum("fare")], None, ["pay"],
         "SELECT pay, count(distinct hour(ts)), count(distinct octet_length(encode(url))), sum(fare) FROM t GROUP BY pay"),
    ]

    with bw.open(path) as f:
        for select, where, group_by, sql in cases:
            nk = len(group_by)
            want = con.execute(sql).fetchall()
            ref = f.query(select, where=where, group_by=group_by, threads=1, dict_hist=True)
            _assert_matches_duckdb(ref, want, nk=nk)
            for threads in (2, 4, 8):
                got = f.query(select, where=where, group_by=group_by, threads=threads, dict_hist=True)
                _assert_tables_bit_equal(ref, got, nk=nk)
            off = f.query(select, where=where, group_by=group_by, threads=4, dict_hist=False)
            _assert_matches_duckdb(off, want, nk=nk)
    con.close()


def test_all_null_rg_and_nulls(tmp_path):
    n = 12_000
    k = [None if i < 4096 else f"k{i % 4}" for i in range(n)]
    v = [None if i < 4096 else float(i % 7) for i in range(n)]
    table = pa.table({"k": pa.array(k, pa.string()), "v": pa.array(v, pa.float64()), "g": pa.array([i // 4096 for i in range(n)], pa.int32())})
    path = tmp_path / "nulls.brw"
    bw.write_table(table, path, rg_rows=4096)

    with bw.open(path) as f:
        for th in (1, 4):
            r1 = f.query([bw.count(), bw.count("v"), bw.sum("v"), bw.min("v"), bw.max("v")], where=col("g") == 0, threads=th, dict_hist=True)
            assert r1.to_pylist() == [{"count": 4096, "count_v": 0, "sum_v": None, "min_v": None, "max_v": None}]
            r2 = f.query([bw.count(), bw.count("v"), bw.sum(col("v") * 2.0)], group_by="k", threads=th, dict_hist=True)
            r2_off = f.query([bw.count(), bw.count("v"), bw.sum(col("v") * 2.0)], group_by="k", threads=th, dict_hist=False)
            _assert_tables_bit_equal(r2, r2_off, nk=1)


def test_float_specials_and_unhit_inf_nan(tmp_path):
    rng = np.random.default_rng(7)
    n = 20_000
    # Codes 0..3 are finite; codes 4..6 are +Inf, -Inf, NaN, only present when sel == 9
    vals = np.array([1.5, -0.0, 2.25, 0.5, float("inf"), float("-inf"), float("nan")], dtype=np.float64)
    sel = rng.integers(0, 9, size=n, dtype=np.int32)
    idx = rng.integers(0, 4, size=n)
    # Inject +Inf, -Inf, NaN only in rows where sel == 9
    sel[0], idx[0] = 9, 4
    sel[1], idx[1] = 9, 5
    sel[2], idx[2] = 9, 6
    table = pa.table({"x": vals[idx], "sel": sel, "k": (rng.integers(0, 3, size=n)).astype(np.int32)})
    path = tmp_path / "specials.brw"
    bw.write_table(table, path, rg_rows=4096)

    with bw.open(path) as f:
        # Filtered out: must NOT produce NaN or Inf from 0.0 * Inf / 0.0 * NaN
        want = float(vals[idx[sel < 9]].sum())
        for th in (1, 2, 4, 8):
            r = f.query([bw.sum("x"), bw.sum(col("x") * 1.5), bw.min("x"), bw.max("x")], where=col("sel") < 9, threads=th, dict_hist=True)
            row = r.to_pylist()[0]
            assert math.isfinite(row["sum_x"]) and math.isclose(row["sum_x"], want, rel_tol=1e-12)
            assert math.isfinite(row["sum_expr"]) and math.isclose(row["sum_expr"], want * 1.5, rel_tol=1e-12)
            assert row["min_x"] == -0.0 and row["max_x"] == 2.25
        # Hit: NaN must propagate
        r_hit = f.query(bw.sum("x"), where=col("sel") >= 0, threads=4, dict_hist=True)
        assert math.isnan(r_hit.column(0)[0].as_py())
        # Group by key with unhit NaN/Inf in filtered subset
        g_ref = f.query([bw.sum("x"), bw.min("x"), bw.max("x")], where=col("sel") < 9, group_by="k", threads=1, dict_hist=True)
        g_par = f.query([bw.sum("x"), bw.min("x"), bw.max("x")], where=col("sel") < 9, group_by="k", threads=4, dict_hist=True)
        _assert_tables_bit_equal(g_ref, g_par, nk=1)
        assert all(math.isfinite(v) for v in g_ref["sum_x"].to_pylist())
        # -0.0 only sum
        only_neg_zero = pa.table({"x": np.full(4096, -0.0, dtype=np.float64), "sel": np.zeros(4096, dtype=np.int32)})
        bw.write_table(only_neg_zero, tmp_path / "nz.brw", rg_rows=2048)
        with bw.open(tmp_path / "nz.brw") as fz:
            a = fz.query(bw.sum("x"), dict_hist=True).column(0)[0].as_py()
            b = fz.query(bw.sum("x"), dict_hist=False).column(0)[0].as_py()
            assert a == 0.0 and b == 0.0 and math.copysign(1.0, a) == math.copysign(1.0, b)


def test_float32_uint64_decimal128(tmp_path):
    rng = np.random.default_rng(11)
    n = 24_000
    f32_pool = np.array([1.25, -3.5, 0.125, 10.5, 2.75, 0.0, -0.0, 4.0], dtype=np.float32)
    f32 = f32_pool[rng.integers(0, len(f32_pool), size=n)]
    u64_pool = np.array([0, 1, 10, (1 << 63) + 5, (1 << 64) - 10, (1 << 63) + 12345], dtype=np.uint64)
    u64 = u64_pool[rng.integers(0, len(u64_pool), size=n)]
    u64_fit_mask = u64 <= 10
    dec_pool = [decimal.Decimal(s) for s in ["0.00", "1.25", "-2.50", "999999999999.99", "-500000000000.01", "12.34"]]
    dec = pa.array([dec_pool[i] for i in rng.integers(0, len(dec_pool), size=n)], pa.decimal128(20, 2))
    k = rng.integers(0, 4, size=n, dtype=np.int32)
    sel = rng.integers(0, 10, size=n, dtype=np.int32)
    table = pa.table({"f": f32, "u": u64, "u_ok": u64_fit_mask.astype(np.int32), "d": dec, "k": k, "sel": sel})
    path = tmp_path / "types.brw"
    bw.write_table(table, path, rg_rows=8192)

    con = duckdb.connect()
    con.register("t", table)
    queries = [
        ([bw.sum("f"), bw.avg("f"), bw.min("f"), bw.max("f"), bw.sum(col("f") * 2.0)], col("sel") >= 3, [],
         "SELECT sum(f::DOUBLE), avg(f::DOUBLE), min(f::DOUBLE), max(f::DOUBLE), sum(f::DOUBLE * 2.0) FROM t WHERE sel >= 3"),
        ([bw.sum("f"), bw.min("f"), bw.max("f"), bw.min("u"), bw.max("u"), bw.avg("u"), bw.sum("d")], None, ["k"],
         "SELECT k, sum(f::DOUBLE), min(f::DOUBLE), max(f::DOUBLE), min(u), max(u), avg(u), sum(d) FROM t GROUP BY k"),
        ([bw.sum("d"), bw.sum(col("d") * 1.5)], col("sel") < 7, [],
         "SELECT sum(d), sum(d::DOUBLE * 1.5) FROM t WHERE sel < 7"),
        ([bw.min("u"), bw.max("u"), bw.avg("u"), bw.count("u")], col("sel") >= 2, [],
         "SELECT min(u), max(u), avg(u), count(u) FROM t WHERE sel >= 2"),
        ([bw.sum("u"), bw.min("u"), bw.max("u")], col("u_ok") == 1, [],
         "SELECT sum(u), min(u), max(u) FROM t WHERE u_ok = 1"),
        ([bw.sum("u")], col("u_ok") == 1, ["k"],
         "SELECT k, sum(u) FROM t WHERE u_ok = 1 GROUP BY k"),
    ]
    with bw.open(path) as f:
        for select, where, group_by, sql in queries:
            want = con.execute(sql).fetchall()
            ref = f.query(select, where=where, group_by=group_by, threads=1, dict_hist=True)
            _assert_matches_duckdb(ref, want, nk=len(group_by))
            got = f.query(select, where=where, group_by=group_by, threads=4, dict_hist=True)
            _assert_tables_bit_equal(ref, got, nk=len(group_by))
            off = f.query(select, where=where, group_by=group_by, threads=4, dict_hist=False)
            _assert_matches_duckdb(off, want, nk=len(group_by))
        # Unbiased sum overflowing int64 must raise BarrowError
        with pytest.raises(bw.BarrowError, match="does not fit into int64"):
            f.query(bw.sum("u"), threads=4, dict_hist=True)
        with pytest.raises(bw.BarrowError, match="does not fit into int64"):
            f.query(bw.sum("u"), group_by="k", threads=4, dict_hist=True)
    con.close()


def test_deferred_errors_unhit_vs_hit(tmp_path):
    n = 16_000
    # 1. uint64 > INT64_MAX used inside unary expression (BAD_ROW)
    u = np.full(n, 10, dtype=np.uint64)
    u[0] = (1 << 64) - 1
    # 2. int64 outside int8 range for cast (BAD_TYPE)
    i = np.full(n, 5, dtype=np.int64)
    i[0] = 500
    # 3. overflow in i * 10^15 (BAD_ROW)
    big = np.full(n, 2, dtype=np.int64)
    big[0] = 10**10
    # 4. date out of range (BAD_DATE: > 3 billion years away)
    ts = np.full(n, 0, dtype=np.int64)
    ts[0] = 10**18
    sel = np.ones(n, dtype=np.int32)
    sel[0] = 0
    k = np.arange(n, dtype=np.int32) % 4
    table = pa.table({"u": u, "i": i, "big": big, "ts": pa.array(ts, pa.timestamp("s")), "sel": sel, "k": k})
    path = tmp_path / "errs.brw"
    bw.write_table(table, path, rg_rows=8192)

    bad_exprs = [
        col("u") + 1,
        col("i").cast("int8"),
        col("big") * (10**12),
        col("ts").year(),
    ]
    with bw.open(path) as f:
        for e in bad_exprs:
            # Filtered out -> must NOT error (scalar, grouped key, grouped agg)
            for th in (1, 4):
                r = f.query(bw.sum(e), where=col("sel") == 1, threads=th, dict_hist=True)
                assert r.num_rows == 1
                g = f.query(bw.count(), where=col("sel") == 1, group_by=e, threads=th, dict_hist=True)
                assert g.num_rows == 1
                ga = f.query(bw.sum(e), where=col("sel") == 1, group_by="k", threads=th, dict_hist=True)
                assert ga.num_rows == 4
            # Hit -> MUST error with BarrowError
            with pytest.raises(bw.BarrowError):
                f.query(bw.sum(e), threads=4, dict_hist=True)
            with pytest.raises(bw.BarrowError):
                f.query(bw.count(), group_by=e, threads=4, dict_hist=True)
            with pytest.raises(bw.BarrowError):
                f.query(bw.sum(e), group_by="k", threads=4, dict_hist=True)


def test_three_valued_null_or_and(tmp_path):
    n = 16_000
    a = [None if i % 3 == 0 else (i % 5) for i in range(n)]
    sel = [i % 4 for i in range(n)]
    table = pa.table({"a": pa.array(a, pa.int64()), "sel": pa.array(sel, pa.int32())})
    path = tmp_path / "tvl.brw"
    bw.write_table(table, path, rg_rows=4096)
    con = duckdb.connect()
    con.register("t", table)

    # (a > 2) OR (a IS NOT NULL) -> wait: test NULL OR 1 and NULL AND 0 directly via Condition expressions
    exprs = [
        ((col("a") > 2) | (col("a") > 0), "a > 2 OR a > 0"),
        ((col("a") > 2) | col("a").is_null(), "a > 2 OR a IS NULL"),        # NULL OR 1 = TRUE
        ((col("a") > 2) & col("a").not_null(), "a > 2 AND a IS NOT NULL"),   # NULL AND 0 = FALSE
    ]
    with bw.open(path) as f:
        for e, sql in exprs:
            want_g = con.execute(f"SELECT {sql}, count(*) FROM t GROUP BY 1").fetchall()
            for th in (1, 4):
                got_g = f.query(bw.count(), group_by=e, threads=th, dict_hist=True)
                _assert_matches_duckdb(got_g, want_g, nk=1, exact=True)
            off_g = f.query(bw.count(), group_by=e, threads=4, dict_hist=False)
            _assert_tables_bit_equal(got_g, off_g, nk=1)
    con.close()


def test_four_bit_blocks_partial_tail_and_base_gt_zero(tmp_path):
    rng = np.random.default_rng(19)
    # Odd row count forces partial tail block (1024 + 1024 + 513 = 2561)
    n = 2561
    cols = {}
    for w, d in ((1, 2), (2, 4), (3, 7), (4, 15)):
        cols[f"w{w}"] = rng.integers(0, d, size=n, dtype=np.int64)
        cols[f"s{w}"] = pa.array([f"val_{k}" for k in cols[f"w{w}"]], pa.string())
    # Large dictionary (300 entries) where each block only uses codes in a local 16-code window with base > 0
    big_vals = np.empty(3075, dtype=np.int64)
    big_vals[:1024] = rng.integers(10, 20, size=1024)
    big_vals[1024:2048] = rng.integers(150, 165, size=1024)
    big_vals[2048:] = rng.integers(260, 275, size=1027)
    cols["local4"] = big_vals[:n]
    cols["sel"] = rng.integers(0, 10, size=n, dtype=np.int32)
    table = pa.table(cols)
    path = tmp_path / "lut4.brw"
    bw.write_table(table, path, rg_rows=4096)

    con = duckdb.connect()
    con.register("t", table)
    with bw.open(path) as f:
        for w in (1, 2, 3, 4):
            c = f"w{w}"
            for where, wsql in ((None, ""), (col("sel") >= 3, "WHERE sel >= 3"), (col("sel") == 9, "WHERE sel = 9")):
                sql = f"SELECT sum({c}), sum({c} * 2 + 5), sum({c}::DOUBLE * 1.25) FROM t {wsql}"
                want = con.execute(sql).fetchall()
                on = f.query([bw.sum(c), bw.sum(col(c) * 2 + 5), bw.sum(col(c) * 1.25)], where=where, threads=4, dict_hist=True)
                off = f.query([bw.sum(c), bw.sum(col(c) * 2 + 5), bw.sum(col(c) * 1.25)], where=where, threads=4, dict_hist=False)
                _assert_matches_duckdb(on, want)
                _assert_matches_duckdb(off, want)
        # Local 4-bit window (base > 0) inside large dict
        for where, wsql in ((None, ""), (col("sel") < 6, "WHERE sel < 6")):
            want = con.execute(f"SELECT sum(local4), sum(local4::DOUBLE * 1.1) FROM t {wsql}").fetchall()
            on = f.query([bw.sum("local4"), bw.sum(col("local4") * 1.1)], where=where, threads=4, dict_hist=True)
            off = f.query([bw.sum("local4"), bw.sum(col("local4") * 1.1)], where=where, threads=4, dict_hist=False)
            _assert_matches_duckdb(on, want)
            _assert_matches_duckdb(off, want)
    con.close()


def test_rle_and_sparse_dict_codes(tmp_path):
    n = 30_000
    # RLE-friendly string dict column
    rle_vals = np.repeat(np.array([f"grp_{i % 6}" for i in range(60)]), 500)
    # Sparse-friendly dict column (mostly one value, rare others)
    sparse_vals = np.full(n, 100.0, dtype=np.float64)
    sparse_vals[::300] = 250.5
    sparse_vals[17::500] = 12.25
    sel = np.arange(n, dtype=np.int32) % 10
    table = pa.table({"rle_s": pa.array(rle_vals), "sp_f": sparse_vals, "sel": sel})
    path = tmp_path / "rle_sparse.brw"
    bw.write_table(table, path, rg_rows=10240)
    con = duckdb.connect()
    con.register("t", table)

    with bw.open(path) as f:
        for where, wsql in ((None, ""), (col("sel") >= 2, "WHERE sel >= 2")):
            want = con.execute(f"SELECT sum(sp_f), sum(sp_f * 1.08), avg(length(rle_s)) FROM t {wsql}").fetchall()
            ref = f.query([bw.sum("sp_f"), bw.sum(col("sp_f") * 1.08), bw.avg(col("rle_s").length())], where=where, threads=1, dict_hist=True)
            par = f.query([bw.sum("sp_f"), bw.sum(col("sp_f") * 1.08), bw.avg(col("rle_s").length())], where=where, threads=4, dict_hist=True)
            off = f.query([bw.sum("sp_f"), bw.sum(col("sp_f") * 1.08), bw.avg(col("rle_s").length())], where=where, threads=4, dict_hist=False)
            _assert_tables_bit_equal(ref, par)
            _assert_matches_duckdb(ref, want)
            _assert_matches_duckdb(off, want)
        want_g = con.execute("SELECT rle_s, count(*), sum(sp_f) FROM t WHERE sel >= 1 GROUP BY rle_s").fetchall()
        g_ref = f.query([bw.count(), bw.sum("sp_f")], where=col("sel") >= 1, group_by="rle_s", threads=1, dict_hist=True)
        g_par = f.query([bw.count(), bw.sum("sp_f")], where=col("sel") >= 1, group_by="rle_s", threads=4, dict_hist=True)
        _assert_tables_bit_equal(g_ref, g_par, nk=1)
        _assert_matches_duckdb(g_ref, want_g, nk=1)
    con.close()


def test_dict_hist_vs_no_late_and_sparse_filter(tmp_path):
    rng = np.random.default_rng(31)
    n = 32_768
    pay = rng.choice(["A", "B", "C", "D"], size=n)
    fare = rng.choice(np.round(rng.uniform(1.0, 200.0, 2000), 2), size=n)
    sel = np.arange(n, dtype=np.int32)
    table = pa.table({"pay": pa.array(pay), "fare": fare, "sel": sel})
    path = tmp_path / "sparse_sel.brw"
    bw.write_table(table, path, rg_rows=16384)
    con = duckdb.connect()
    con.register("t", table)
    with bw.open(path) as f:
        # Very selective filter: w->left < 2 * D
        want = con.execute("SELECT sum(fare), avg(fare) FROM t WHERE sel < 500").fetchall()
        for kwargs in ({"dict_hist": True}, {"dict_hist": False}, {"late": False, "dict_hist": True}):
            got = f.query([bw.sum("fare"), bw.avg("fare")], where=col("sel") < 500, threads=4, **kwargs)
            _assert_matches_duckdb(got, want)
    con.close()
