"""Python DuckDB-oracle parity and edge-case tests for BRW_ENC_FP_SPLIT."""

import math
import struct

import duckdb
import numpy as np
import pyarrow as pa
import pytest

import barrow as bw
from barrow import col

FORCE_FP_SPLIT = ("const", "decimal", "rle", "sparse")
FORCE_FP_SPLIT_NO_DICT = ("const", "decimal", "dict", "rle", "sparse")
DISABLE_FP_SPLIT = ("fp_split",)


def f64_from_bits(bits: int) -> float:
    return struct.unpack("<d", struct.pack("<Q", bits))[0]


def bits_of(values) -> np.ndarray:
    arr = np.asarray(values, dtype=np.float64)
    return arr.view(np.uint64)


def rank(v) -> tuple:
    """Decision #17 total order: nulls last, NaN largest, -0.0 equals +0.0."""
    if v is None:
        return (1, False, 0.0)
    if v != v:
        return (0, True, 0.0)
    return (0, False, 0.0 if v == 0.0 else v)


def write_fp_split(path, table: pa.Table, *, rg_rows: int = 1024, force: bool = True, **kw) -> bw.File:
    disable = list(FORCE_FP_SPLIT) if force else list(kw.pop("disable", ()))
    bw.write_table(table, path, rg_rows=rg_rows, disable=disable, **kw)
    return bw.open(path)


def make_special_array() -> tuple[pa.Array, np.ndarray]:
    """IEEE-754 edge cases: signed zeros, subnormals, +/-Inf, pos/neg qNaN & sNaN payloads, bit-0 diffs."""
    base_bits = [
        0x0000000000000000,  # +0.0
        0x8000000000000000,  # -0.0
        0x0000000000000001,  # smallest positive subnormal
        0x8000000000000001,  # smallest negative subnormal
        0x000FFFFFFFFFFFFF,  # largest positive subnormal
        0x800FFFFFFFFFFFFF,  # largest negative subnormal
        0x0010000000000000,  # smallest positive normal
        0x8010000000000000,  # largest (closest to 0) negative normal
        0x7FEFFFFFFFFFFFFF,  # DBL_MAX
        0xFFEFFFFFFFFFFFFF,  # -DBL_MAX
        0x7FF0000000000000,  # +Inf
        0xFFF0000000000000,  # -Inf
        0x7FF0000000000001,  # +sNaN (shares bucket 0xfff0 with +Inf)
        0x7FF000000000FFFF,  # +sNaN (low bits)
        0x7FF8000000000000,  # +qNaN canonical
        0x7FF8000000001234,  # +qNaN payload
        0x7FFFFFFFFFFFFFFF,  # +qNaN max payload
        0xFFF0000000000001,  # -sNaN (shares bucket 0x000f with -Inf)
        0xFFF000000000FFFF,  # -sNaN (low bits)
        0xFFF8000000000000,  # -qNaN
        0xFFF8000000005678,  # -qNaN payload
        0xFFFFFFFFFFFFFFFF,  # -qNaN max payload
    ]
    # Add values differing only in bit 0, Stream-0 ties, and Stream-0+1 ties.
    for x in (1.0, -1.0, 42.5, -123.456, 1e-100, -1e100):
        b = struct.unpack("<Q", struct.pack("<d", x))[0]
        base_bits.extend([b, b ^ 1, b ^ 2, b ^ (1 << 16), b ^ (1 << 32), b ^ (1 << 47)])

    # Fill out two 4096-row groups with wide N(0, 100) floats so fp_split wins on every row group.
    rng = np.random.default_rng(21)
    extra = rng.normal(0.0, 100.0, 4096 - len(base_bits)).view(np.uint64)
    all_bits = np.concatenate([np.array(base_bits, dtype=np.uint64), extra])
    # Mask ~10% as null, keeping all base special values non-null.
    null_mask = rng.random(len(all_bits)) < 0.10
    null_mask[:len(base_bits)] = False
    arr = pa.array(all_bits.view(np.float64), type=pa.float64(), mask=null_mask)
    return arr, np.where(null_mask, False, True)


def ieee_where_mask(vals: np.ndarray, valid: np.ndarray, op: str, c1=None, c2=None) -> np.ndarray:
    """Exact IEEE-754 filter semantics (Decision #16)."""
    if op == "is_null":
        return ~valid
    if op == "not_null":
        return valid
    with np.errstate(invalid="ignore"):
        if op == "gt":
            m = vals > c1
        elif op == "ge":
            m = vals >= c1
        elif op == "lt":
            m = vals < c1
        elif op == "le":
            m = vals <= c1
        elif op == "eq":
            m = vals == c1
        elif op == "ne":
            m = vals != c1
        elif op == "between":
            m = (vals >= c1) & (vals <= c2)
        elif op == "isin":
            m = np.zeros(len(vals), dtype=bool)
            for c in c1:
                m |= (vals == c)
        else:
            raise ValueError(op)
    return valid & m


def test_describe_selection_and_disable(tmp_path):
    """Encoder picks fp_split on wide non-decimal floats, guards clustered floats, obeys disable."""
    rng = np.random.default_rng(7)
    n = 4096
    wide = rng.normal(0.0, 1.0, n)
    clustered = 1000.0 + rng.normal(0.0, 1e-4, n)
    table = pa.table({"wide": wide, "clustered": clustered})

    p_auto = tmp_path / "auto.brw"
    bw.write_table(table, p_auto, rg_rows=n)
    with bw.open(p_auto) as f:
        d_wide = f.describe("wide", 0)
        d_clust = f.describe("clustered", 0)
        assert "fp_split" in d_wide, f"expected fp_split for wide N(0,1), got {d_wide}"
        assert "fp_split" not in d_clust, f"clustered guard should reject fp_split, got {d_clust}"
        f.verify()

    p_off = tmp_path / "no_fp_split.brw"
    bw.write_table(table, p_off, rg_rows=n, disable=DISABLE_FP_SPLIT)
    with bw.open(p_off) as f:
        assert "fp_split" not in f.describe("wide", 0)
        assert "fp_split" not in f.describe("clustered", 0)
        f.verify()

    p_force = tmp_path / "force_fp_split.brw"
    bw.write_table(table, p_force, rg_rows=n, disable=FORCE_FP_SPLIT_NO_DICT)
    with bw.open(p_force) as f:
        assert f.describe("clustered", 0).startswith("fp_split(")
        f.verify()

    p_force_wide = tmp_path / "force_fp_split_wide.brw"
    bw.write_table(table, p_force_wide, rg_rows=n, disable=FORCE_FP_SPLIT)
    with bw.open(p_force_wide) as f:
        assert f.describe("wide", 0).startswith("fp_split(")
        f.verify()


@pytest.mark.parametrize("threads", [1, 8])
def test_ieee_roundtrip_and_bits(tmp_path, threads):
    """Bit-exact round-trip of -0.0, +0.0, subnormals, +/-Inf, qNaN/sNaN payloads, bit-0 diffs."""
    arr, valid = make_special_array()
    idx = np.arange(len(arr), dtype=np.int64)
    table = pa.table({"x": arr, "r": idx})
    path = tmp_path / "special.brw"
    with write_fp_split(path, table, rg_rows=1024, force=True) as f:
        assert all(d.startswith("fp_split(") for d in f.describe("x"))
        f.verify()

        got = f.scan(threads=threads).to_arrow()
        assert got["r"].to_pylist() == idx.tolist()
        assert got["x"].is_null().to_numpy(zero_copy_only=False).tolist() == (~valid).tolist()

        want_bits = arr.to_numpy(zero_copy_only=False).view(np.uint64)
        got_bits = got["x"].to_numpy(zero_copy_only=False).view(np.uint64)
        np.testing.assert_array_equal(got_bits[valid], want_bits[valid])

        # Verify take() preserves exact bit patterns too (including duplicate & reversed indices)
        pick = [1, 0, 12, 17, 15, 20, 21, 10, 11, 2, 3, 4, 5, 22, 23, 24, 25, len(arr) - 1, 0, 1]
        taken = f.take(pick, columns=["x", "r"], threads=threads)
        assert taken["r"].to_pylist() == pick
        take_valid = valid[pick]
        take_got_bits = taken["x"].to_numpy(zero_copy_only=False).view(np.uint64)
        np.testing.assert_array_equal(take_got_bits[take_valid], want_bits[pick][take_valid])


@pytest.mark.parametrize("threads", [1, 8])
def test_where_predicates_ieee_and_duckdb(tmp_path, threads):
    """WHERE ops (>, >=, <, <=, BETWEEN, ==, !=, IN, NOT, IS NULL, IS NOT NULL) match IEEE-754 & DuckDB."""
    arr, valid = make_special_array()
    idx = np.arange(len(arr), dtype=np.int64)
    # Second column for sel-mask interaction & compound filters
    sel_col = (idx % 3 != 0)
    table = pa.table({"x": arr, "r": idx, "flag": sel_col})
    vals = arr.to_numpy(zero_copy_only=False)
    path = tmp_path / "where.brw"

    preds = [
        ("gt", 0.0, None, col("x") > 0.0),
        ("gt", -0.0, None, col("x") > -0.0),
        ("ge", 0.0, None, col("x") >= 0.0),
        ("ge", -0.0, None, col("x") >= -0.0),
        ("lt", 0.0, None, col("x") < 0.0),
        ("le", 0.0, None, col("x") <= 0.0),
        ("eq", 0.0, None, col("x") == 0.0),
        ("eq", -0.0, None, col("x") == -0.0),
        ("ne", 0.0, None, col("x") != 0.0),
        ("gt", math.inf, None, col("x") > math.inf),
        ("ge", math.inf, None, col("x") >= math.inf),
        ("lt", -math.inf, None, col("x") < -math.inf),
        ("le", -math.inf, None, col("x") <= -math.inf),
        ("eq", math.inf, None, col("x") == math.inf),
        ("ne", -math.inf, None, col("x") != -math.inf),
        ("eq", math.nan, None, col("x") == math.nan),
        ("ne", math.nan, None, col("x") != math.nan),
        ("gt", math.nan, None, col("x") > math.nan),
        ("le", math.nan, None, col("x") <= math.nan),
        # Values differing only in bit 0
        ("eq", math.nextafter(1.0, math.inf), None, col("x") == math.nextafter(1.0, math.inf)),
        ("gt", 1.0, None, col("x") > 1.0),
        ("lt", 1.0, None, col("x") < 1.0),
        ("between", -1.0, 1.0, col("x").between(-1.0, 1.0)),
        ("between", 0.0, 0.0, col("x").between(0.0, 0.0)),
        ("between", 1.0, math.nextafter(1.0, math.inf), col("x").between(1.0, math.nextafter(1.0, math.inf))),
        ("between", -math.inf, math.inf, col("x").between(-math.inf, math.inf)),
        ("between", 1000.0, 1000.0001, col("x").between(1000.0, 1000.0001)),
        ("between", 5.0, -5.0, col("x").between(5.0, -5.0)),  # empty interval
        ("isin", [0.0, 1.0, -math.inf, math.nan, math.nextafter(42.5, math.inf)], None,
         col("x").isin([0.0, 1.0, -math.inf, math.nan, math.nextafter(42.5, math.inf)])),
        ("isin", [math.nan], None, col("x").isin([math.nan])),
        ("is_null", None, None, col("x").is_null()),
        ("not_null", None, None, col("x").not_null()),
    ]

    with write_fp_split(path, table, rg_rows=1024, force=True) as f:
        for op, c1, c2, cond in preds:
            want_mask = ieee_where_mask(vals, valid, op, c1, c2)
            want_rows = idx[want_mask].tolist()
            got_rows = f.scan(["r"], where=cond, threads=threads).to_arrow()["r"].to_pylist()
            assert got_rows == want_rows, f"op={op} c1={c1} c2={c2}"

            # Check negation (~cond): NULLs stay excluded, NaNs pass ~(x > c) and fail ~(x != c)
            if op not in ("is_null", "not_null"):
                want_not_rows = idx[valid & ~want_mask].tolist()
                got_not_rows = f.scan(["r"], where=~cond, threads=threads).to_arrow()["r"].to_pylist()
                assert got_not_rows == want_not_rows, f"NOT op={op} c1={c1} c2={c2}"

            # Check with secondary filter (exercises sel mask path)
            want_sel_rows = idx[want_mask & sel_col].tolist()
            got_sel_rows = f.scan(["r"], where=(col("flag") == True) & cond, threads=threads).to_arrow()["r"].to_pylist()  # noqa: E712
            assert got_sel_rows == want_sel_rows, f"sel op={op} c1={c1} c2={c2}"

        # Also cross-check finite subset against DuckDB SQL directly
        con = duckdb.connect()
        con.register("t", table)
        sql_checks = [
            ("SELECT r FROM t WHERE x > 1.0 AND NOT isnan(x) ORDER BY r", col("x") > 1.0),
            ("SELECT r FROM t WHERE x <= -123.456 ORDER BY r", col("x") <= -123.456),
            ("SELECT r FROM t WHERE x BETWEEN -10.0 AND 10.0 ORDER BY r", col("x").between(-10.0, 10.0)),
            ("SELECT r FROM t WHERE x IS NULL ORDER BY r", col("x").is_null()),
            ("SELECT r FROM t WHERE x IS NOT NULL ORDER BY r", col("x").not_null()),
        ]
        for sql, cond in sql_checks:
            want = [r for (r,) in con.execute(sql).fetchall()]
            got = f.scan(["r"], where=cond, threads=threads).to_arrow()["r"].to_pylist()
            assert got == want, sql
        con.close()


@pytest.mark.parametrize("threads", [1, 8])
def test_aggregates_duckdb_parity(tmp_path, threads):
    """MIN, MAX, SUM, AVG, COUNT, COUNT(DISTINCT) match DuckDB on finite and special float columns."""
    rng = np.random.default_rng(42)
    n = 5000
    x = rng.normal(5.0, 25.0, n)
    # Add ties, bit-0 diffs, and signed zeros
    x[:10] = [0.0, -0.0, 1.0, math.nextafter(1.0, math.inf), 1.0, -0.0, 0.0, 42.25, 42.25, -99.5]
    x[100:150] = x[0:50]  # repeat for distinct count
    nulls = rng.random(n) < 0.05
    nulls[:10] = False
    arr = pa.array(x, type=pa.float64(), mask=nulls)
    grp = rng.integers(0, 5, n).astype(np.int32)
    table = pa.table({"x": arr, "g": grp})

    con = duckdb.connect()
    con.register("t", table)
    path = tmp_path / "agg.brw"
    with write_fp_split(path, table, rg_rows=1024, force=True) as f:
        assert all(d.startswith("fp_split(") for d in f.describe("x"))
        # Global aggregates
        want = con.execute("SELECT min(x), max(x), sum(x), avg(x), count(x), count(*), count(DISTINCT x) FROM t").fetchone()
        got = f.query(
            [bw.min("x"), bw.max("x"), bw.sum("x"), bw.avg("x"), bw.count("x"), bw.count(), bw.count_distinct("x")],
            threads=threads,
        )
        row = list(got.to_pylist()[0].values())
        assert rank(row[0]) == rank(want[0])
        assert rank(row[1]) == rank(want[1])
        assert math.isclose(row[2], want[2], rel_tol=1e-11, abs_tol=1e-11)
        assert math.isclose(row[3], want[3], rel_tol=1e-11, abs_tol=1e-11)
        assert row[4:] == list(want[4:])

        # Filtered & grouped aggregates
        want_g = con.execute(
            "SELECT g, min(x), max(x), sum(x), avg(x), count(x), count(*), count(DISTINCT x) "
            "FROM t WHERE x >= 0.0 GROUP BY g ORDER BY g"
        ).fetchall()
        got_g = f.query(
            [bw.min("x"), bw.max("x"), bw.sum("x"), bw.avg("x"), bw.count("x"), bw.count(), bw.count_distinct("x")],
            where=col("x") >= 0.0,
            group_by=["g"],
            order_by="g",
            threads=threads,
        )
        got_rows = [tuple(r.values()) for r in got_g.to_pylist()]
        assert len(got_rows) == len(want_g)
        for gr, wr in zip(got_rows, want_g):
            assert gr[0] == wr[0]
            assert rank(gr[1]) == rank(wr[1])
            assert rank(gr[2]) == rank(wr[2])
            assert math.isclose(gr[3], wr[3], rel_tol=1e-11, abs_tol=1e-11)
            assert math.isclose(gr[4], wr[4], rel_tol=1e-11, abs_tol=1e-11)
            assert gr[5:] == wr[5:]

    # Special values including NaN and +/-Inf for MIN/MAX/COUNT/COUNT(DISTINCT)
    sp_arr, _ = make_special_array()
    sp_table = pa.table({"x": sp_arr})
    con.register("sp", sp_table)
    sp_path = tmp_path / "agg_sp.brw"
    with write_fp_split(sp_path, sp_table, rg_rows=1024, force=True) as f:
        want_sp = con.execute("SELECT min(x), max(x), count(x), count(*), count(DISTINCT x) FROM sp").fetchone()
        got_sp = list(
            f.query(
                [bw.min("x"), bw.max("x"), bw.count("x"), bw.count(), bw.count_distinct("x")],
                threads=threads,
            ).to_pylist()[0].values()
        )
        assert rank(got_sp[0]) == rank(want_sp[0])
        assert rank(got_sp[1]) == rank(want_sp[1])
        assert got_sp[2:] == list(want_sp[2:])
    con.close()


@pytest.mark.parametrize("threads", [1, 8])
def test_top_k_duckdb_parity(tmp_path, threads):
    """f.top() matches DuckDB ORDER BY ... LIMIT K OFFSET ... (asc/desc, nulls first/last, ties)."""
    arr, _ = make_special_array()
    idx = np.arange(len(arr), dtype=np.int64)
    table = pa.table({"x": arr, "r": idx})
    path = tmp_path / "top.brw"

    con = duckdb.connect()
    con.register("t", table)
    with write_fp_split(path, table, rg_rows=1024, force=True) as f:
        assert all(d.startswith("fp_split(") for d in f.describe("x"))
        for desc in (False, True):
            for nulls in ("last", "first"):
                order = col("x").desc(nulls=nulls) if desc else col("x").asc(nulls=nulls)
                order_sql = f"x {'DESC' if desc else 'ASC'} NULLS {nulls.upper()}, r ASC"
                for k, offset in [(0, 0), (1, 0), (10, 0), (10, 5), (len(arr), 0), (len(arr) + 5, 0)]:
                    want = [r for (r,) in con.execute(f"SELECT r FROM t ORDER BY {order_sql} LIMIT {k} OFFSET {offset}").fetchall()]
                    got = f.top(k, order, columns=["r"], offset=offset, threads=threads)["r"].to_pylist()
                    assert got == want, f"desc={desc} nulls={nulls} k={k} offset={offset}"

        # Boundary ties where top-K cuts directly inside a heavily tied Stream-0 bucket
        tied_vals = np.concatenate([
            np.full(600, 1000.0) + np.arange(600) * 1e-12,
            np.full(600, -1000.0) - np.arange(600) * 1e-12,
            np.full(150, 1000.0),  # exact ties too
            np.random.default_rng(77).uniform(-500.0, 500.0, 698),
        ])
        rng = np.random.default_rng(99)
        perm = rng.permutation(len(tied_vals))
        tied_tbl = pa.table({"x": tied_vals[perm], "r": np.arange(len(tied_vals), dtype=np.int64)})
        con.register("tied", tied_tbl)
        tp = tmp_path / "top_ties.brw"
        bw.write_table(tied_tbl, tp, rg_rows=1024, disable=list(FORCE_FP_SPLIT))
        with bw.open(tp) as tf:
            assert all(d.startswith("fp_split(") for d in tf.describe("x"))
            for desc in (False, True):
                order = col("x").desc() if desc else col("x").asc()
                order_sql = f"x {'DESC' if desc else 'ASC'}, r ASC"
                for k in (10, 100, 350, 700):
                    want = [r for (r,) in con.execute(f"SELECT r FROM tied ORDER BY {order_sql} LIMIT {k}").fetchall()]
                    got = tf.top(k, order, columns=["r"], threads=threads)["r"].to_pylist()
                    assert got == want, f"ties desc={desc} k={k}"
    con.close()


def test_append_and_mixed_row_groups(tmp_path):
    """append_table across row groups preserves exact values and mixes fp_split / non-fp_split safely."""
    rng = np.random.default_rng(123)
    t1 = pa.table({"x": rng.normal(0.0, 10.0, 2048), "id": np.arange(2048, dtype=np.int64)})
    t2 = pa.table({"x": rng.normal(50.0, 5.0, 2048), "id": np.arange(2048, 4096, dtype=np.int64)})
    t3 = pa.table({"x": np.full(1000, 3.141592653589793), "id": np.arange(4096, 5096, dtype=np.int64)})

    path = tmp_path / "append.brw"
    bw.write_table(t1, path, rg_rows=2048, disable=FORCE_FP_SPLIT)
    bw.append_table(t2, path, disable=DISABLE_FP_SPLIT)  # second RG without fp_split
    bw.append_table(t3, path)  # third RG const

    full = pa.concat_tables([t1, t2, t3])
    with bw.open(path) as f:
        desc = f.describe("x")
        assert desc[0].startswith("fp_split(")
        assert "fp_split" not in desc[1]
        assert desc[2] == "const"
        f.verify()
        for threads in (1, 8):
            assert f.scan(threads=threads).to_arrow().equals(full)
            got = f.scan(["id"], where=col("x") > 5.0, threads=threads).to_arrow()["id"].to_pylist()
            want = full["id"].to_numpy()[full["x"].to_numpy() > 5.0].tolist()
            assert got == want


def test_high_tie_and_sparse_tie_paths(tmp_path):
    """Verify high-tie block fallback (tie_count >= count/4) and sparse-tie resolution."""
    rng = np.random.default_rng(314)
    n = 4096
    # Block 0: almost all values share top 16 bits of 100.0 (high-tie fallback)
    b0 = 100.0 + rng.uniform(-0.1, 0.1, 1024)
    # Block 1: wide distribution with a handful of exact Stream-0 ties at 100.0
    b1 = rng.uniform(-1000.0, 1000.0, 1024)
    b1[[5, 50, 500]] = [100.0, math.nextafter(100.0, math.inf), math.nextafter(100.0, -math.inf)]
    # Block 2: half ties at 100.0, half far away
    b2 = np.concatenate([100.0 + rng.uniform(-0.05, 0.05, 512), rng.uniform(500.0, 1000.0, 512)])
    # Block 3: exact Stream-0+1 ties (differing only in s2)
    base = struct.unpack("<Q", struct.pack("<d", 100.0))[0]
    b3 = np.array([f64_from_bits(base + (i % 16) - 8) for i in range(1024)], dtype=np.float64)

    x = np.concatenate([b0, b1, b2, b3])
    idx = np.arange(n, dtype=np.int64)
    table = pa.table({"x": x, "r": idx})
    path = tmp_path / "ties.brw"
    with write_fp_split(path, table, rg_rows=n, force=True) as f:
        for thresh in (100.0, math.nextafter(100.0, math.inf), math.nextafter(100.0, -math.inf), 100.02, 99.98):
            for op, cond, want_m in [
                (">", col("x") > thresh, x > thresh),
                (">=", col("x") >= thresh, x >= thresh),
                ("<", col("x") < thresh, x < thresh),
                ("<=", col("x") <= thresh, x <= thresh),
                ("==", col("x") == thresh, x == thresh),
                ("!=", col("x") != thresh, x != thresh),
            ]:
                for threads in (1, 8):
                    got = f.scan(["r"], where=cond, threads=threads).to_arrow()["r"].to_pylist()
                    assert got == idx[want_m].tolist(), f"{op} {thresh} t={threads}"
