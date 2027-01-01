"""End-to-end DuckDB-oracle tests for vertical bit-plane encoding (BRW_ENC_BITPLANE)."""

import math

import duckdb
import numpy as np
import pyarrow as pa
import pytest

import barrow as bw
from barrow import col


def _close(a, b) -> bool:
    if a is None or b is None:
        return a is b
    if isinstance(a, float) and isinstance(b, float):
        if math.isnan(a) and math.isnan(b):
            return True
        return math.isclose(a, b, rel_tol=1e-12, abs_tol=1e-12)
    return a == b


@pytest.fixture(scope="module")
def data(tmp_path_factory):
    root = tmp_path_factory.mktemp("bitplane")
    rng = np.random.default_rng(42)
    n = 150_000  # spans > 1 row group (131,072 + tail)

    qty = rng.integers(1, 51, size=n, dtype=np.int64)           # 6 bits
    disc = rng.integers(0, 11, size=n, dtype=np.int64)          # 4 bits
    price = rng.integers(100, 10000, size=n, dtype=np.int64)    # 14 bits
    wide = rng.integers(0, 1 << 22, size=n, dtype=np.int64)     # 22 bits (fallback dot)
    d1 = rng.integers(10_000, 10_500, size=n, dtype=np.int64)   # 9 bits
    d2 = d1 + rng.integers(-50, 51, size=n, dtype=np.int64)     # overlapping differing bases
    neg = rng.integers(-200, 200, size=n, dtype=np.int64)       # signed negative base
    u64 = rng.integers(0, 1000, size=n, dtype=np.uint64)
    flt = rng.normal(50.0, 10.0, size=n)
    flt[0] = -0.0
    flt[1] = 0.0
    flt[2] = float("nan")
    scaled = 1_000_000 + 1000 * rng.integers(0, 64, size=n, dtype=np.int64)

    # Nullable variants (~10% nulls)
    mask_q = rng.random(n) < 0.10
    mask_d = rng.random(n) < 0.12
    qty_null = pa.array(qty, mask=mask_q)
    disc_null = pa.array(disc, mask=mask_d)
    d1_null = pa.array(d1, mask=rng.random(n) < 0.08)
    d2_null = pa.array(d2, mask=rng.random(n) < 0.08)
    all_null = pa.array([None] * n, type=pa.int64())

    table = pa.table({
        "qty": qty,
        "disc": disc,
        "price": price,
        "wide": wide,
        "d1": d1,
        "d2": d2,
        "neg": neg,
        "u64": u64,
        "flt": flt,
        "scaled": scaled,
        "qty_null": qty_null,
        "disc_null": disc_null,
        "d1_null": d1_null,
        "d2_null": d2_null,
        "all_null": all_null,
    })

    bp_path = root / "bp.brw"
    hp_path = root / "hp.brw"
    bw.write_table(table, bp_path)
    bw.write_table(table, hp_path, disable=["bitplane"])

    con = duckdb.connect()
    con.register("t", table)
    return {"bp": bw.open(bp_path), "hp": bw.open(hp_path), "con": con, "bp_path": bp_path, "hp_path": hp_path, "table": table}


def test_auto_selects_bitplane_and_version_4(data):
    f = data["bp"]
    assert "bitplane" in f.describe("qty", 0)
    assert "bitplane" in f.describe("disc", 0)
    assert "bitplane" in f.describe("d1", 0)
    assert "bitplane" in f.describe("scaled", 0)
    assert "bitplane" not in data["hp"].describe("qty", 0)
    assert data["bp_path"].read_bytes()[4] == 4
    assert data["hp_path"].read_bytes()[4] == 1


@pytest.mark.parametrize("threads", [1, 8])
def test_filtered_and_nullable_sum_avg(data, threads):
    f_bp, f_hp, con = data["bp"], data["hp"], data["con"]
    cases = [
        ("qty", None, "SELECT sum(qty)::BIGINT, avg(qty), count(qty) FROM t"),
        ("qty", col("disc") >= 5, "SELECT sum(qty)::BIGINT, avg(qty), count(qty) FROM t WHERE disc >= 5"),
        ("qty", col("d1") < 10100, "SELECT sum(qty)::BIGINT, avg(qty), count(qty) FROM t WHERE d1 < 10100"),
        ("qty_null", col("disc") <= 3, "SELECT sum(qty_null)::BIGINT, avg(qty_null), count(qty_null) FROM t WHERE disc <= 3"),
        ("neg", col("qty") > 25, "SELECT sum(neg)::BIGINT, avg(neg), count(neg) FROM t WHERE qty > 25"),
        ("scaled", col("disc") == 2, "SELECT sum(scaled)::BIGINT, avg(scaled), count(scaled) FROM t WHERE disc = 2"),
        ("u64", col("qty") < 20, "SELECT sum(u64)::BIGINT, avg(u64), count(u64) FROM t WHERE qty < 20"),
    ]
    for cname, cond, sql in cases:
        want = con.sql(sql).fetchall()[0]
        aggs = [bw.sum(cname), bw.avg(cname), bw.count(cname)]
        got_on = [r[0] for r in f_bp.query(aggs, where=cond, threads=threads, bitplane=True).to_pydict().values()]
        got_off = [r[0] for r in f_bp.query(aggs, where=cond, threads=threads, bitplane=False).to_pydict().values()]
        got_hp = [r[0] for r in f_hp.query(aggs, where=cond, threads=threads).to_pydict().values()]
        assert all(_close(a, b) for a, b in zip(got_on, want)), (cname, got_on, want)
        assert all(_close(a, b) for a, b in zip(got_off, want))
        assert all(_close(a, b) for a, b in zip(got_hp, want))


@pytest.mark.parametrize("threads", [1, 8])
def test_dot_products_and_squares(data, threads):
    f_bp, f_hp, con = data["bp"], data["hp"], data["con"]
    cases = [
        (col("qty") * col("disc"), None, "SELECT sum(qty * disc)::BIGINT FROM t"),
        (col("qty") * col("disc"), (col("disc") >= 4) & (col("disc") <= 7) & (col("qty") < 24),
         "SELECT sum(qty * disc)::BIGINT FROM t WHERE disc BETWEEN 4 AND 7 AND qty < 24"),
        (col("price") * (10 - col("disc")), col("qty") <= 30,
         "SELECT sum(price * (10 - disc))::BIGINT FROM t WHERE qty <= 30"),
        (col("qty") * col("qty"), col("disc") == 3,
         "SELECT sum(qty * qty)::BIGINT FROM t WHERE disc = 3"),
        (col("qty_null") * col("disc_null"), col("d1") < 10250,
         "SELECT sum(qty_null * disc_null)::BIGINT FROM t WHERE d1 < 10250"),
        (col("neg") * (col("qty") + 2), col("disc") >= 5,
         "SELECT sum(neg * (qty + 2))::BIGINT FROM t WHERE disc >= 5"),
        (col("wide") * col("disc"), col("qty") < 15,
         "SELECT sum(wide * disc)::BIGINT FROM t WHERE qty < 15"),
    ]
    for expr, cond, sql in cases:
        want = con.sql(sql).fetchall()[0][0]
        got_on = f_bp.query(bw.sum(expr), where=cond, threads=threads, bitplane=True).column(0)[0].as_py()
        got_off = f_bp.query(bw.sum(expr), where=cond, threads=threads, bitplane=False).column(0)[0].as_py()
        got_hp = f_hp.query(bw.sum(expr), where=cond, threads=threads).column(0)[0].as_py()
        assert got_on == want, (sql, got_on, want)
        assert got_off == want
        assert got_hp == want


@pytest.mark.parametrize("threads", [1, 8])
def test_exact_median(data, threads):
    f_bp, f_hp, con = data["bp"], data["hp"], data["con"]
    cases = [
        ("qty", None, "SELECT median(qty) FROM t"),
        ("qty", col("disc") >= 7, "SELECT median(qty) FROM t WHERE disc >= 7"),
        ("qty_null", col("d1") < 10200, "SELECT median(qty_null) FROM t WHERE d1 < 10200"),
        ("neg", col("qty") > 10, "SELECT median(neg) FROM t WHERE qty > 10"),
        ("scaled", col("disc") < 6, "SELECT median(scaled) FROM t WHERE disc < 6"),
        ("u64", col("qty") <= 25, "SELECT median(u64) FROM t WHERE qty <= 25"),
        ("flt", None, "SELECT median(flt) FROM t"),
        ("all_null", None, "SELECT median(all_null) FROM t"),
        ("qty", col("disc") == 999, "SELECT median(qty) FROM t WHERE disc = 999"),
        ("wide", col("qty") < 30, "SELECT median(wide) FROM t WHERE qty < 30"),
    ]
    for cname, cond, sql in cases:
        want = con.sql(sql).fetchall()[0][0]
        got_on = f_bp.query(bw.median(cname), where=cond, threads=threads, bitplane=True).column(0)[0].as_py()
        got_off = f_bp.query(bw.median(cname), where=cond, threads=threads, bitplane=False).column(0)[0].as_py()
        got_hp = f_hp.query(bw.median(cname), where=cond, threads=threads).column(0)[0].as_py()
        assert _close(got_on, want), (sql, got_on, want)
        assert _close(got_off, want), (sql, got_off, want)
        assert _close(got_hp, want), (sql, got_hp, want)


def test_median_even_duplicate_ties(tmp_path):
    """Edge case: [1, 1, 2, 3] has r1=1, r2=2, v1=1 (count=2), v2=2 => median=1.5."""
    t = pa.table({"x": pa.array([1, 1, 2, 3], type=pa.int64()),
                  "y": pa.array([1, 1, 1, 2], type=pa.int64())})
    t_one = pa.table({"z": pa.array([10], type=pa.int64())})
    t_nan = pa.table({"f": pa.array([1.0, float("nan"), 2.0], type=pa.float64())})
    p = tmp_path / "ties.brw"
    p_one = tmp_path / "one.brw"
    p_nan = tmp_path / "nan.brw"
    bw.write_table(t, p, disable=["dict", "rle", "sparse", "bitpack"])
    bw.write_table(t_one, p_one, disable=["dict", "rle", "sparse", "bitpack"])
    bw.write_table(t_nan, p_nan, disable=["dict", "rle", "sparse", "bitpack"])
    with bw.open(p) as f, bw.open(p_one) as f1, bw.open(p_nan) as fn:
        assert f.query(bw.median("x")).column(0)[0].as_py() == 1.5
        assert f.query(bw.median("y")).column(0)[0].as_py() == 1.0
        assert f1.query(bw.median("z")).column(0)[0].as_py() == 10.0
        assert fn.query(bw.median("f")).column(0)[0].as_py() == 2.0


def test_median_integer_dict_regression(tmp_path):
    """Non-null integer DICT must not fall into whole_column's string-dict MIN/MAX branch."""
    vals = np.array([101, 203, 307, 409, 521] * 1000, dtype=np.int64)
    t = pa.table({"d": pa.array(vals)})
    p = tmp_path / "dict_med.brw"
    bw.write_table(t, p, disable=["scale", "bitplane", "bitpack", "rle", "sparse"])
    with bw.open(p) as f:
        assert f.describe("d", 0).startswith("dict[")
        for th in (1, 8):
            assert f.query(bw.median("d"), threads=th, bitplane=True).column(0)[0].as_py() == 307.0
            assert f.query(bw.median("d"), threads=th, bitplane=False).column(0)[0].as_py() == 307.0


@pytest.mark.parametrize("threads", [1, 8])
def test_sql_median(data, threads):
    con = data["con"]
    p = str(data["bp_path"])
    for sql in [
        "SELECT median(qty) FROM t",
        "SELECT median(qty), count(*) FROM t WHERE disc >= 5",
        "SELECT median(neg) FROM t WHERE qty < 20",
        "SELECT median(flt) FROM t",
    ]:
        assert bw.explain(sql, t=p).startswith("barrow answers")
        got = bw.sql(sql, t=p, threads=threads).column(0)[0].as_py()
        want = con.sql(sql).fetchall()[0][0]
        assert _close(got, want), (sql, got, want)


@pytest.mark.parametrize("threads", [1, 8])
def test_two_column_comparisons(data, threads):
    f_bp, f_hp, con = data["bp"], data["hp"], data["con"]
    cases = [
        (col("d1") < col("d2"), "SELECT count(*) FROM t WHERE d1 < d2"),
        (col("d1") <= col("d2"), "SELECT count(*) FROM t WHERE d1 <= d2"),
        (col("d1") > col("d2"), "SELECT count(*) FROM t WHERE d1 > d2"),
        (col("d1") >= col("d2"), "SELECT count(*) FROM t WHERE d1 >= d2"),
        (col("d1") == col("d2"), "SELECT count(*) FROM t WHERE d1 = d2"),
        (col("d1") != col("d2"), "SELECT count(*) FROM t WHERE d1 <> d2"),
        (~(col("d1") < col("d2")), "SELECT count(*) FROM t WHERE NOT (d1 < d2)"),
        (col("d1_null") < col("d2_null"), "SELECT count(*) FROM t WHERE d1_null < d2_null"),
        (~(col("d1_null") < col("d2_null")), "SELECT count(*) FROM t WHERE NOT (d1_null < d2_null)"),
        ((col("d1") < col("d2")) & (col("qty") < 20), "SELECT count(*) FROM t WHERE d1 < d2 AND qty < 20"),
    ]
    for cond, sql in cases:
        want = con.sql(sql).fetchall()[0][0]
        got_on = f_bp.query(bw.count(), where=cond, threads=threads, bitplane=True).column(0)[0].as_py()
        got_off = f_bp.query(bw.count(), where=cond, threads=threads, bitplane=False).column(0)[0].as_py()
        got_hp = f_hp.query(bw.count(), where=cond, threads=threads).column(0)[0].as_py()
        assert got_on == want, (sql, got_on, want)
        assert got_off == want
        assert got_hp == want


@pytest.mark.parametrize("threads", [1, 8])
def test_radix_topk(data, threads):
    f_bp, f_hp = data["bp"], data["hp"]
    for order in [
        col("price").desc(),
        col("price").asc(),
        [col("qty").desc(), col("disc").asc()],
        [col("qty_null").asc(nulls="first")],
        [col("qty_null").desc(nulls="last")],
    ]:
        for where in [None, col("disc") <= 4]:
            got_bp = f_bp.top(25, order, columns=["price", "qty", "disc"], where=where, threads=threads)
            got_hp = f_hp.top(25, order, columns=["price", "qty", "disc"], where=where, threads=threads)
            assert got_bp.equals(got_hp), (order, where)
