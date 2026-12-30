"""SQL over bw.dataset gives what DuckDB finds in a table of its own, and barrow does its part of the filters."""

import datetime as dt
import functools
import operator
import subprocess
import sys
import threading
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import duckdb
import numpy as np
import polars
import pyarrow as pa
import pyarrow.compute as pc
import pytest
from hypothesis import given, settings
from hypothesis import strategies as st
from tables import DECIMALS, FLOATS, INTS, OPS, RG_ROWS, ROWS, TEXTS, TIMES, columns, int_range, table_of, values

import barrow as bw
import barrow.duckdb
from barrow import col


def connect(path, table: pa.Table, rg_rows: int = 1024, threads: int = 4) -> tuple[duckdb.DuckDBPyConnection, bw.duckdb.Dataset]:
    """A connection with the data twice: `own` is a table of DuckDB, and `bridge` a file that is written to `path`.

    An Arrow table in place of `own` would go the same way as a file: DuckDB lets pyarrow filter it. `own` has TIMESTAMP
    for seconds and milliseconds, as the bridge gives them."""
    bw.write_table(table, path, rg_rows=rg_rows)
    con = duckdb.connect()
    con.execute(f"SET threads = {threads}; SET timezone = 'Asia/Tokyo'")
    micros = [f.name for f in table.schema if f.type in (pa.timestamp("s"), pa.timestamp("ms"))]
    con.register("source", table)
    con.execute(f"CREATE TABLE own AS SELECT * {'REPLACE (' if micros else ''}{', '.join(f'{x}::TIMESTAMP AS {x}' for x in micros)}{')' if micros else ''} FROM source")
    data = bw.dataset(path, threads=threads)
    con.register("bridge", data)
    return con, data


def agree(con, sql: str, params=None) -> pa.Table:
    """Both give the same table. `sql` has {} where its name goes."""
    got, want = (con.sql(sql.format(name), params=params).to_arrow_table() for name in ("bridge", "own"))
    assert got.schema == want.schema and got.to_pylist() == want.to_pylist(), (sql, params)
    return got


# ---- random tables and filters ----

def pools(t: pa.DataType):
    """Values that a column has often. The years of dates and times are ones that DuckDB writes and reads as text."""
    if t not in TIMES:
        return values(t)
    low, high = int_range(t)
    most = 20_000 if pa.types.is_date32(t) else 10**9 * {"s": 1, "ms": 1000, "us": 10**6, "ns": 10**9}[getattr(t, "unit", "ms")]
    return st.integers(max(low, -most), min(high, most)) | st.integers(max(low, -100), min(high, 100))


SMALL_DECIMALS = [t for t in DECIMALS if t.bit_width <= 128]        # DuckDB has no larger ones


@st.composite
def tables(draw):
    n, cols = draw(ROWS), []
    for _ in range(draw(st.integers(1, 4))):
        t = draw(st.sampled_from([*INTS, *FLOATS, *FLOATS, *TEXTS, *TEXTS, pa.bool_(), *TIMES, *SMALL_DECIMALS, pa.null()]))
        shapes = ("random", "runs", "sorted", "rare") + (() if t in TIMES else ("wide",))
        cols.append(draw(columns(n, st.just(t), draw(st.lists(pools(t), min_size=1, max_size=6)), shapes)))
    return table_of(cols, "c")


@st.composite
def filters(draw, table: pa.Table, known: dict[str, tuple[str, list[str]]], params: dict):
    """A condition in SQL. `known` has the type in DuckDB of each column, and some of its values as text."""
    kind = draw(st.sampled_from(["and", "and", "or", "not", *["test"] * 6]))
    if kind == "not":
        return f"NOT ({draw(filters(table, known, params))})"
    if kind != "test":
        return f"({draw(filters(table, known, params))}) {kind} ({draw(filters(table, known, params))})"
    x = draw(st.sampled_from(table.column_names))
    t, (name, some) = table.schema.field(x).type, known[x]
    more = ["0", "-0.0", "nan", "inf", "0.1"] if t in FLOATS else ["1", "100"] if t in INTS else ["0", "0.01", "-1"] if t in DECIMALS else ["", "a"] if t in TEXTS else []

    def constant() -> str:
        params[key := f"p{len(params)}"] = draw(st.sampled_from(some + more))
        return f"CAST(${key} AS {name})"

    op = draw(st.sampled_from([*OPS.values(), *OPS.values(), "in", "in", "between", "null", "other"]))
    if op == "null" or not some + more:
        return f"{x} IS {draw(st.sampled_from(['', 'NOT ']))}NULL"
    if op == "in":
        return f"{x} {draw(st.sampled_from(['', 'NOT ']))}IN ({', '.join(constant() for _ in range(draw(st.sampled_from([1, 2, 3, 20]))))})"
    if op == "between":
        return f"{x} BETWEEN {constant()} AND {constant()}"
    if op != "other":
        return f"{x} {op} {constant()}" if draw(st.booleans()) else f"{constant()} {op} {x}"
    if t == pa.string():
        return draw(st.sampled_from([f"starts_with({x}, 'ht')", f"contains({x}, 'é')", f"{x} LIKE '%a%'", f"{x} NOT LIKE 'ht%'", f"length({x}) > 3", f"{x} ILIKE '%A'"]))
    if t in INTS:
        return draw(st.sampled_from([f"{x} > 0.5", f"{x} = 1.5", f"{x} % 2 = 0", f"{x} <> 1e0", f"{x} < 1000", f"{x} IS DISTINCT FROM 1", f"{x}::VARCHAR = '1'"]))
    if t in DECIMALS:
        return draw(st.sampled_from([f"{x} > 0.5", f"{x} = 1.00005", f"{x} <> 1e0", f"{x} < 1000", f"{x} IS DISTINCT FROM 1", f"{x} * 2 > 1", f"{x} IN (0, 0.01, 1)"]))
    if t in FLOATS:
        return draw(st.sampled_from([f"isnan({x})", f"{x} < 1", f"{x} = 0", f"{x} IN (0, 1)", f"{x} IS NOT DISTINCT FROM 'nan'"]))
    return f"{x} IS DISTINCT FROM {constant()}"


@st.composite
def queries(draw, table: pa.Table, known) -> tuple[str, str, dict]:
    """A query, a LIMIT that may follow it, and its constants."""
    params: dict = {}
    where = draw(st.just("") | filters(table, known, params).map("WHERE {}".format))
    names = draw(st.lists(st.sampled_from(table.column_names), min_size=1, unique=True))
    # As text, NaN is equal to itself, and -0.0 is not 0.0.
    what = draw(st.sampled_from([", ".join(f"{x}::VARCHAR" for x in names)] * 2 + ["count(*)", "1"]))
    return f"SELECT {what} FROM {{}} {where}", draw(st.sampled_from(["", "", "", "LIMIT 3", "LIMIT 2000 OFFSET 5"])), params


def check(tmp_path_factory, table: pa.Table, rg_rows: int, threads: int, data, whole: bool):
    """`whole`: barrow has to test all that DuckDB hands over."""
    con, bridge = connect(tmp_path_factory.getbasetemp() / "d.brw", table, rg_rows, threads)
    known = {}
    for x, kind, *_ in con.execute("DESCRIBE own").fetchall():
        known[x] = kind, [v for v, in con.execute(f"SELECT DISTINCT {x}::VARCHAR FROM (SELECT {x} FROM own WHERE {x} IS NOT NULL LIMIT 200) ORDER BY 1 LIMIT 5").fetchall()]
    for _ in range(3):
        sql, limit, params = data.draw(queries(table, known))
        # DuckDB may look up the constants of a long list with a hash join. That mixes the rows, of any dataset.
        joins = "Join" in con.execute("EXPLAIN " + sql.format("bridge"), params).fetchall()[0][1]
        agree(con, f"{sql} {'ORDER BY ALL' if joins else ''} {limit}", params)
        assert not whole or bridge.last_scan is None or bridge.last_scan.rest is None, bridge.last_scan
    con.close()


def random(examples):
    return settings(max_examples=examples, deadline=None)(given(table=tables(), rg_rows=RG_ROWS, threads=st.sampled_from([1, 4]), data=st.data(), whole=st.just(True))(check))


test_filters = random(100)
test_filters_long = pytest.mark.long(random(3000))


def knows(patch, *names: str) -> None:
    """Take comparisons from barrow, so that pyarrow has to test them. Otherwise DuckDB 2.0 hands over almost nothing that barrow cannot test."""
    patch.setattr(bw.duckdb, "_COMPARE", {name: op for name, op in bw.duckdb._COMPARE.items() if name in names})


def partly(examples):
    """The same, but pyarrow has to help."""
    def check_partly(tmp_path_factory, known, table, rg_rows, threads, data):
        with pytest.MonkeyPatch.context() as patch:
            knows(patch, *known)
            check(tmp_path_factory, table, rg_rows, threads, data, whole=False)
    names = st.lists(st.sampled_from(sorted(bw.duckdb._COMPARE)), max_size=4, unique=True)
    return settings(max_examples=examples, deadline=None)(given(known=names, table=tables(), rg_rows=RG_ROWS, threads=st.sampled_from([1, 4]), data=st.data())(check_partly))


test_partly_known = partly(100)
test_partly_known_long = pytest.mark.long(partly(3000))


# ---- who tests a filter ----

START = dt.datetime(2020, 1, 1)
SAMPLE = pa.table({
    "i": pa.array([1, 2, 3, None], pa.int32()), "l": [1, 1, 5, None], "x": [1.0, np.nan, -0.0, None], "g": pa.array([0.1, 1, 2, None], pa.float32()),
    "s": ["a", "b", "", None], "b": pa.array([b"a", b"\0", b"", None]), "o": [True, False, True, None],
    "d": pa.array([START.date()] * 3 + [None]), "ms": pa.array([START] * 3 + [None], pa.timestamp("ms")), "us": pa.array([START] * 3 + [None], pa.timestamp("us")),
    "sec": pa.array([START] * 3 + [None], pa.timestamp("s")), "ns": pa.array([START] * 3 + [None], pa.timestamp("ns")),
    "z": pa.array([START] * 3 + [None], pa.timestamp("ms", "Asia/Tokyo")), "h": pa.array([dt.time(5)] * 3 + [None], pa.time64("us")),
    "w": pa.array([dt.timedelta(1)] * 3 + [None], pa.duration("ms")),
})


@pytest.fixture(scope="module")
def sample(tmp_path_factory):
    return connect(tmp_path_factory.mktemp("sample") / "s.brw", SAMPLE)


@pytest.mark.parametrize("tests, where", [
    *[(1, w) for w in (
        "i = 1", "i <> 1", "1 < i", "i + 1 = 2", "i::BIGINT = 1", "i IN (1, 5)", "i = 1 OR i = 3", "i IN (1, 2) OR i = 3", "i IS NULL", "i IS NOT NULL", "NOT (i = 1)",
        "x = 1", "x < 2", "x <= 2", "x IN (1, 7)", "x IN (0, 1)", "x IN (0.0)", "x = 1 OR x = 0", "g = 0.1", "g IN (0.1, 1)", "s = 'a'", "s <> ''", "s > 'a'", "s IN ('a', 'b')", "s IS NULL", "b = 'a'::BLOB", "b >= '\\x00'::BLOB",
        "o = true", "d = DATE '2020-01-01'", "us > TIMESTAMP '2019-01-01'", "ms = TIMESTAMP '2020-01-01'", "ms > TIMESTAMP '2019-12-31 23:59:59.9995'", "ms < '2020-01-02'", "ms > TIMESTAMP_MS '2019-01-01'",
        "sec >= DATE '2020-01-01'", "sec <> TIMESTAMP '2020-01-01 00:00:00.5'", "sec IN (TIMESTAMP '2020-01-01', TIMESTAMP '2020-01-01 00:00:00.5')", "z = TIMESTAMPTZ '2020-01-01 00:00:00+00'", "z <> TIMESTAMPTZ '2020-01-01 00:00:00.0005+00'", "NOT (z = TIMESTAMPTZ '2020-01-01 00:00:00.0005+00')", "h > TIME '04:00:00'")],
    *[(1, w) for w in ("i NOT IN (1, 5)", f"i NOT IN {tuple(range(3, 200))}", "NOT (i IN (1, 2, 3))", "s NOT IN ('a', 'b')", "sec NOT IN (TIMESTAMP '2020-01-01', TIMESTAMP '2020-01-01 00:00:00.5')")],
    *[(2, w) for w in ("i >= 1 AND i < 3", "i BETWEEN 1 AND 2", "year(d) = 2020", "date_trunc('day', us) = TIMESTAMP '2020-01-01'", "i = 1 AND s = 'a'", "i = 1 OR s = 'b'", "x IN (0, 1) OR i = 2", "i IS NULL OR i = 3",
                       "g IN (0, 2) OR s IS NULL", "i NOT BETWEEN 1 AND 2", "i NOT IN (1, 5) OR x = 2", "NOT (i IN (1, 2) AND s = 'b')")],
    *[(3, w) for w in ("(i = 1 OR x < 1) AND s = 'a'", "s <> 'a' AND (l = 1 OR us < TIMESTAMP '2020-01-01')", "NOT (i = 1 AND (s = 'a' OR l > 3))", "(i = 1 AND s = 'a') OR l > 3")],
])
def test_barrow_tests(sample, tests, where):
    con, data = sample
    agree(con, f"SELECT count(*) FROM {{}} WHERE {where}")
    assert (data.last_scan.tests, data.last_scan.rest) == (tests, None)


@pytest.mark.parametrize("tests, where", [
    (0, "i < 2 OR s = 'b'"), (1, "i < 2 AND s = 'a'"), (1, "(i = 1 OR x < 1) AND s = 'a'"), (2, "(i < 2 AND s = 'a') OR l = 5"), (0, "(i < 2 AND x <= 1) OR l = 5"), (1, "i NOT IN (2, 5) AND l < 5"),
    (2, "s = 'a' AND (l = 1 OR us < TIMESTAMP '2020-01-01') AND i IS NOT NULL"), (3, "(i = 1 AND l < 3) OR (s = 'b' AND i <> 1) OR x IS NULL"),
])
def test_pyarrow_tests_the_rest(sample, monkeypatch, tests, where):
    """All rows that satisfy a OR (b AND c) satisfy a OR b, so barrow can test this when it does not know c."""
    con, data = sample
    knows(monkeypatch, "equal")
    for what in ("count(*)", "i, s", "b, s, x::VARCHAR", "l"):
        agree(con, f"SELECT {what} FROM {{}} WHERE {where}")
        assert data.last_scan.tests == tests and data.last_scan.rest is not None


@pytest.mark.parametrize("where", [
    "x > 1", "x >= 1", "x <> 1", "x BETWEEN 1 AND 2", "x = 'nan'", "x IN (1, 'nan')", "isnan(x)", "x > 'nan'", "x <= 'nan'", "g > 0.1", "i > 0.5", "i = 1.5", "i IN (1, NULL)", "i % 2 = 1", "i = l",
    "s LIKE 'a%'", "s LIKE '%a%'", "s NOT LIKE '%a%'", "s LIKE '_'", "length(s) = 1", "i = 1 OR s LIKE 'b%'", "o", "NOT o", "i IS DISTINCT FROM 1",
    "ns = TIMESTAMP '2020-01-01'", "w = INTERVAL 1 DAY", "s || 'x' = 'ax'",
])
def test_duckdb_keeps(sample, where):
    """DuckDB 2.0 hands these over in no form, and tests them on the column."""
    con, data = sample
    agree(con, f"SELECT count(*) FROM {{}} WHERE {where}")
    assert (data.last_scan.tests, data.last_scan.rest) == (0, None)


def test_expressions(tmp_path):
    """Filters that DuckDB 2.0 does not write: they mean what they mean in pyarrow, and most are left to it."""
    table = pa.table({"i": pa.array([1, 2, None, 4], pa.int32()), "x": [1.0, np.nan, None, 9.0], "s": ["a", None, "", "b"], "t": pa.array([START] * 3 + [None], pa.timestamp("us"))})
    bw.write_table(table, tmp_path / "t.brw")
    data, i, x, s = bw.dataset(tmp_path / "t.brw"), pc.field("i"), pc.field("x"), pc.field("s")
    int32 = lambda v: pa.scalar(v, pa.int32())
    big, listed, none = i > int32(1), i.isin(pa.array([1, 7], pa.int32())), pc.scalar(pa.scalar(None, pa.bool_()))
    whole = [
        (1, x > 5.0), (1, x != 1.0), (1, x == np.nan), (1, big), (1, pc.field("t") == pa.scalar(START, pa.timestamp("ms"))), (1, ~big), (1, ~(x > 5.0)), (1, ~~(x <= 5.0)), (1, ~(x == np.nan)), (1, ~(x != np.nan)),
        (1, i.is_valid()), (1, ~i.is_valid()), (1, ~i.is_null()), (2, big | (x < 5.0)), (2, ~(big | (x < 5.0))), (2, ~(big & (x < 5.0))), (3, ~(big & ~((x < 5.0) | (s == "a")))),
        (0, pc.scalar(True)), (0, pc.scalar(False)), (1, big | pc.scalar(False)), (1, big | pc.scalar(True)), (1, ~(big & pc.scalar(True))), (0, ~(pc.scalar(False) | pc.scalar(False))),
        # Not null but false when i is null, so ~ of it is true.
        (1, pc.if_else(i.is_valid(), pc.scalar(False), none)), (1, ~pc.if_else(i.is_valid(), pc.scalar(False), none)), (1, pc.if_else(i.is_valid(), pc.scalar(True), none)), (2, pc.if_else(i.is_valid(), pc.scalar(False), none) | (x < 5.0)),
        (2, listed), (2, ~listed), (3, ~listed & (x < 5.0)), (4, ~(listed | (x < 5.0) | s.is_null())), (3, ~(listed & big)),
    ]
    part = [
        (0, x.isin([1.0, np.nan])), (0, x.is_null(nan_is_null=True)), (0, i > 1), (0, pc.less(pc.scalar(int32(1)), i)), (0, ~i.isin([1])), (0, i.isin([1, None])), (0, i + 1 > 2), (0, i > x), (0, pc.starts_with(s, "a")),
        (1, big & (i > x)), (0, big | (i > x)), (0, ~(big & (i > x))), (0, ~(big | (i > x))), (2, (big & (i > x)) | (s == "b")), (1, ~big & ~(i > x)),
        (0, i == pa.scalar(None, pa.int32())), (0, i.cast(pa.string()) == "1"), (0, none), (1, big & none), (0, pc.if_else(i.is_valid(), none, none)),
        # Almost the form of a list, but on two columns, with a part that barrow cannot test, or without the null.
        (0, pc.if_else(i.is_valid(), x == 1.0, none)), (0, pc.if_else(i.is_valid(), (i == int32(2)) & (i > x), none)), (0, ~pc.if_else(i.is_valid(), i == int32(1), pc.scalar(False))),
    ]
    for all_of_it, cases in ((True, whole), (False, part)):
        for tests, e in cases:
            got = data.scanner(["x", "s", "x"], e).to_reader().read_all()
            want = table.filter(e).select(["x", "s", "x"])
            assert str([c.to_pylist() for c in got.cast(want.schema).columns]) == str([c.to_pylist() for c in want.columns]), e       # as text, NaN is equal to itself
            assert data.last_scan.tests == tests and (data.last_scan.rest is None) == all_of_it, e


def test_nesting(tmp_path):
    """barrow leaves to pyarrow what is nested too deep for it. A list is an AND of two tests here, and a constant one of none.
    Both need one level more than a test."""
    table = pa.table({"i": pa.array([1, 2, None, 4, 5], pa.int32())})
    bw.write_table(table, tmp_path / "t.brw")
    data, i = bw.dataset(tmp_path / "t.brw"), pc.field("i")
    for innermost in (i == pa.scalar(1, pa.int32()), i.isin(pa.array([1, 4], pa.int32())), pc.scalar(True), pc.scalar(False)):
        for start in (0, 1):
            e, whole = innermost, []
            for depth in range(1, 105):
                e = e & (i != pa.scalar(5, pa.int32())) if (start + depth) % 2 else e | (i == pa.scalar(2, pa.int32()))
                assert data.scanner(["i"], e).to_reader().read_all().equals(table.filter(e))
                whole.append(data.last_scan.rest is None)
            assert whole == [depth <= sum(whole) for depth in range(1, 105)] and sum(whole) in (99, 100)


def test_unknown_pickles(sample, monkeypatch):
    """When another pyarrow writes expressions in another way, it tests them itself."""
    con, data = sample
    for pairs in ([], [("call", "equal"), ("field_ref", "i")], [("root", "0")]):
        monkeypatch.setattr(bw.duckdb, "_metadata", lambda schema: list(pairs))
        agree(con, "SELECT s, i FROM {} WHERE i = 1 AND s = 'a'")
        assert data.last_scan.tests == 0 and data.last_scan.rest is not None


# ---- traps ----

def test_types(tmp_path):
    """Every type of a file is the one that DuckDB gives to the same Arrow type."""
    n = 3000
    some = {"int": lambda t: pa.array(range(n), pa.int64()).cast(t), "text": lambda t: pa.array([f"a text that is not short {i}" for i in range(n)]).cast(t)}
    types = [*(t for t in INTS if t.bit_width > 8), *FLOATS, *TEXTS, *TIMES]
    arrays = [some["text"](t) if t in TEXTS else some["int"](pa.int32() if t.bit_width == 32 else pa.int64()).cast(t) if t in TIMES else some["int"](t) for t in types]
    table = pa.table([a.take(pa.array([None if i % 7 == 0 else i for i in range(n)])) for a in arrays], names=[f"c{i}" for i in range(len(types))])
    con, _ = connect(tmp_path / "t.brw", table)
    assert con.sql("DESCRIBE bridge").fetchall() == con.sql("DESCRIBE own").fetchall()
    agree(con, "SELECT COLUMNS(*)::VARCHAR FROM {}")
    for x in table.column_names:
        agree(con, f"SELECT {x}::VARCHAR FROM {{}} WHERE {x} = (SELECT {x} FROM own WHERE {x} IS NOT NULL LIMIT 1 OFFSET 1500)")
        agree(con, f"SELECT count(*) FROM {{}} WHERE {x} IS NULL")


def test_nulls(tmp_path):
    con, _ = connect(tmp_path / "t.brw", pa.table({"a": [1, 2, None] * 900, "b": pa.array([None, 1, 2, None] * 675), "none": pa.array([None] * 2700, pa.int32())}))
    for where in ("a <> 1", "NOT (a = 1)", "a NOT IN (1)", "NOT (a = 1 OR b = 1)", "NOT (a = 1 AND b = 1)", "a = 1 OR b IS NULL", "(a = 1) IS NULL", "a = b", "none = 1", "none IS NULL", "none IS NULL AND a = 1",
                  "NOT (a NOT IN (1, 2))", "a IS NOT NULL OR b = 2", f"a NOT IN {tuple(range(2, 200))}", f"NOT (a IN {tuple(range(2, 200))} OR b = 1)", "a = NULL", "coalesce(a, 7) = 7"):
        agree(con, f"SELECT * FROM {{}} WHERE {where}")


def test_floats(tmp_path):
    table = pa.table({"x": [1.0, np.nan, 0.0, -0.0, np.inf, -np.inf, 0.1, None], "f": pa.array([1.0, np.nan, 0.0, -0.0, np.inf, -np.inf, 0.1, None], pa.float32()), "k": range(8)})
    con, _ = connect(tmp_path / "t.brw", table)
    constants = ["1", "'nan'", "0", "-0.0", "'-0.0'::DOUBLE", "'inf'", "'-inf'", "0.1", "0.1::FLOAT", "0.1::DOUBLE"]
    for x in ("x", "f"):
        for c in constants:
            for test in [f"{x} {op} {c}" for op in OPS.values()] + [f"{x} IN ({c}, 7)", f"{x} NOT IN ({c}, 7)", f"{x} IN ({c}, 7) OR k = 5"]:
                agree(con, f"SELECT k FROM {{}} WHERE {test}")
    agree(con, "SELECT x::VARCHAR, count(*) FROM {} GROUP BY 1 ORDER BY 1")
    agree(con, "SELECT k FROM {} ORDER BY x, k")


def test_constants_of_other_types(tmp_path):
    table = pa.table({"i": pa.array([-128, 1, 127], pa.int8()), "u": pa.array([0, 1, 2**64 - 1], pa.uint64()), "s": ["1", "01", "x"],
                      "t": pa.array([START, START + dt.timedelta(milliseconds=1), None], pa.timestamp("ms")), "z": pa.array([START, START + dt.timedelta(milliseconds=1), None], pa.timestamp("ms", "UTC"))})
    con, _ = connect(tmp_path / "t.brw", table)
    for where in ("i < 1000", "i > -1000", "i = 1000", "i > 0.5", "i <= 1.0", "i = 1::DECIMAL(9, 3)", "i = '1'", "i::DOUBLE = 1", "u > -1", "u = 18446744073709551615", "u >= 1e0", "u < 2::HUGEINT", "s = 1::VARCHAR",
                  "t > '2020-01-01'", "t = DATE '2020-01-01'", "t < TIMESTAMP '2020-01-01 00:00:00.0005'", "t::DATE = DATE '2020-01-01'", "z > TIMESTAMPTZ '2020-01-01 00:00:00.0005+00'",
                  "z = TIMESTAMPTZ '2020-01-01 09:00:00+09'", "z = '2020-01-01 09:00:00'", "z::DATE = DATE '2020-01-01'"):
        agree(con, f"SELECT count(*), min(s) FROM {{}} WHERE {where}")


def test_times(tmp_path):
    """Constants that fall between two values of the column: an exact one, and ones that a coarser type would round."""
    second = dt.timedelta(seconds=1)
    stamps = [START - second, START, START + second, None]
    table = pa.table({f"{unit}{'z' if zone else ''}": pa.array(stamps, pa.timestamp(unit, zone)) for unit in ("s", "ms", "us", "ns") for zone in (None, "UTC")}
                     | {f"h_{t.unit}": pa.array([s and (s + 5 * second).time() for s in stamps], t) for t in (pa.time32("s"), pa.time32("ms"), pa.time64("us"))})
    con, _ = connect(tmp_path / "t.brw", table)
    for x in table.column_names:
        kinds = ["TIME"] if x[0] == "h" else ["TIMESTAMPTZ"] if x[-1] == "z" else ["TIMESTAMP", "TIMESTAMP_S", "TIMESTAMP_MS", "TIMESTAMP_NS"]
        moments = [f"{h}{part}" for h in (["00:00:05", "00:00:04"] if x[0] == "h" else ["2020-01-01 09:00:00", "2020-01-01 08:59:59"] if x[-1] == "z" else ["2020-01-01 00:00:00", "2019-12-31 23:59:59"]) for part in ("", ".0005", ".5")]
        for kind in kinds:
            for moment in moments:
                for op in ("=", ">=", "<"):
                    agree(con, f"SELECT count(*) FROM {{}} WHERE {x} {op} {kind} '{moment}'")


def test_text(tmp_path):
    """The batches have views, long and short, and stay valid after the file is closed."""
    n = 5000
    words = ["", "é", "twelve bytes", "thirteen byte", "a longer text with a \0 in it", "x" * 5000]
    table = pa.table({"s": [None if i % 11 == 0 else words[i % 6] + str(i % 40) for i in range(n)], "b": [None if i % 13 == 0 else bytes([i % 256]) * (i % 30) for i in range(n)], "i": range(n)})
    con, data = connect(tmp_path / "t.brw", table)
    assert data.schema == table.schema
    for where in ("true", "s > 'thirteen'", "s = '2' OR b < 'a'::BLOB", "s LIKE '%longer%7'", "s ILIKE 'É%'", "b NOT IN ('\\x01'::BLOB, ''::BLOB)", "s IN ('6', 'twelve bytes2') OR i = 7"):
        agree(con, f"SELECT * FROM {{}} WHERE {where}")
        agree(con, f"SELECT s, count(*), max(b) FROM {{}} WHERE {where} GROUP BY s ORDER BY s NULLS FIRST")
    result = con.sql("SELECT s, b FROM bridge WHERE i > 100")
    kept = result.to_arrow_table()
    data.file.close()
    assert kept.equals(table.slice(101).select(["s", "b"]).combine_chunks())
    with pytest.raises(duckdb.Error, match="the file is closed"):
        con.sql("SELECT s FROM bridge").fetchall()


def test_names(tmp_path):
    """DuckDB ignores case, and gives names to columns that have none or the one of another."""
    names = ["x", "x", "X", "", 'a "b".c', "select", "é", "x_1", "", "É"]
    table = pa.Table.from_arrays([pa.array([i, i + 10]) for i in range(len(names))], names=names)
    con, _ = connect(tmp_path / "t.brw", table)
    seen = [row[0] for row in con.sql("DESCRIBE bridge").fetchall()]
    assert seen == ["x", "x_1", "X_2", "v3", 'a "b".c', "select", "é", "x_1_1", "v8", "É"]
    assert con.sql("FROM bridge").fetchall() == [tuple(range(10)), tuple(range(10, 20))]
    for i, name in enumerate(seen):
        quoted = '"' + name.replace('"', '""') + '"'
        assert con.sql(f"SELECT {quoted} FROM bridge WHERE {quoted} > {i}").fetchall() == [(i + 10,)]
        assert con.sql(f"SELECT count(*) FROM bridge WHERE {quoted} = {i} OR x = 10").fetchall() == [(2,)]


def test_no_columns(tmp_path):
    con, data = connect(tmp_path / "t.brw", pa.table({"s": ["a", None, "b"] * 1000, "i": range(3000)}))
    for sql in ("SELECT count(*) FROM {}", "SELECT count(*) FROM {} WHERE i > 2990", "SELECT 1 FROM {} WHERE i < 5", "SELECT count(*) FROM {} WHERE i = 1 OR s = 'b'", "SELECT count(*) FROM {} WHERE i < 0", "SELECT 1 FROM {} WHERE false"):
        agree(con, sql)
    con, _ = connect(tmp_path / "empty.brw", pa.table({"s": pa.array([], pa.string()), "i": pa.array([], pa.int64())}))
    for sql in ("SELECT count(*), min(s) FROM {}", "SELECT * FROM {} WHERE i = 1", "SELECT s FROM {} WHERE i = 1 OR s = 'a'"):
        agree(con, sql)


def test_no_columns_of_a_scanner(sample):
    """DuckDB 2.0 always names a column. An empty list still has to give the right number of rows."""
    data, i, s = sample[1], pc.field("i"), pc.field("s")
    for e, n in ((None, 4), (i == pa.scalar(1, pa.int32()), 1), ((i == pa.scalar(1, pa.int32())) | (s == "b"), 2), (pc.scalar(True), 4), (pc.scalar(False), 0)):
        table = data.scanner([], e).to_reader().read_all()
        assert (table.num_rows, table.num_columns) == (n, 0)


@pytest.mark.parametrize("threads", [1, 4])
def test_long_filters(tmp_path, threads):
    """pyarrow tests an expression by recursion, and ended the process at 700 conditions joined by OR. DuckDB makes the
    expression by recursion too, and keeps a filter that is too deep for Python: at 1000 calls in all."""
    n = 5000
    con, data = connect(tmp_path / "t.brw", pa.table({"i": pa.array(range(n), pa.int32()), "k": range(n), "s": [str(i % 50) for i in range(n)]}), threads=threads)
    nested = "i = 1"
    for i in range(400):
        nested = f"({nested} OR s = '{i}') AND i <> {i + 2}"
    pairs, either = " OR ".join(f"(i = {i} AND k = {i})" for i in range(700)), " OR ".join(f"i = {i}" if i % 2 else f"s = '{i}'" for i in range(850))
    for where, tests in ((pairs, 1400), (either, 2), (nested, 0)):
        agree(con, f"SELECT count(*), sum(i) FROM {{}} WHERE {where}")
        seen = data.last_scan
        assert (seen.tests >= tests and seen.rest is None) if tests else seen.rest is not None, seen.tests
        with pytest.MonkeyPatch.context() as patch:
            knows(patch)
            agree(con, f"SELECT count(*), sum(i) FROM {{}} WHERE {where}")
            assert data.last_scan.rest is not None
    # Not on `own`: with so many conditions, a table of DuckDB can end the process too.
    where = " AND ".join(f"i <> {i}" for i in range(3000))
    assert con.sql(f"SELECT count(*), min(i) FROM bridge WHERE {where}").fetchall() == [(2000, 3000)] and data.last_scan.tests == 3000

    def deeper(calls: int):
        return deeper(calls - 1) if calls else con.sql(f"SELECT count(*) FROM bridge WHERE {nested}").fetchall()
    want = deeper(0)
    assert want != [(0,)] and all(deeper(calls) == want for calls in range(50, 900, 50))


@pytest.mark.parametrize("known", [("equal", "not_equal"), ()])
def test_small_stack(sample, monkeypatch, known):
    """DuckDB may call from its own threads, which have a small stack on macOS."""
    knows(monkeypatch, *known)
    data, i, got = sample[1], pc.field("i"), []
    both = functools.reduce(operator.and_, (i != pa.scalar(k, pa.int32()) for k in range(3, 3000)))
    either = functools.reduce(operator.or_, ((i == pa.scalar(k, pa.int32())) | (pc.field("s") == "b") for k in range(3, 1000)))

    def scan():
        got.extend(data.scanner(["i"], e).to_reader().read_all()["i"].to_pylist() for e in (both, either))
    before = threading.stack_size(512 << 10)
    thread = threading.Thread(target=scan)
    thread.start()
    threading.stack_size(before)
    thread.join()
    assert got == [[1, 2], [2, 3]] and (data.last_scan.rest is None) == bool(known)


def test_dictionaries(tmp_path):
    """Text with few different strings goes out as dictionaries. Whether it has few must hold for every row group."""
    n = 30_000
    few = [None if i % 9 == 0 else ("a longer text %d" if i % 2 else "%d") % (i % 40) for i in range(n)]
    table = pa.table({"few": few, "bytes": pa.array(few).cast(pa.binary()), "same": ["x"] * n, "none": pa.array([None] * n, pa.string()), "many": [f"text number {i * 7919 % n}" for i in range(n)],
                      "later": few[:25_000] + [f"text number {i * 7919 % n}" for i in range(25_000, n)], "i": range(n)})
    con, data = connect(tmp_path / "t.brw", table, rg_rows=8192)
    kinds = dict(zip(table.column_names, data.scanner().to_reader().schema.types))
    assert [x for x, t in kinds.items() if pa.types.is_dictionary(t)] == ["few", "bytes", "same", "none"] and kinds["many"] == kinds["later"] == pa.string_view()
    for where in ("true", "few = '4'", "few IN ('4', 'a longer text 5') OR i = 3", "few IS NULL OR many < 'text number 2'", "few > 'a' AND later <> few", "none IS NULL AND i < 9000", "bytes = '4'::BLOB OR i = 9", "i = 29999"):
        agree(con, f"SELECT * FROM {{}} WHERE {where}")
        agree(con, f"SELECT few, count(*), min(later), max(bytes), count(DISTINCT same), count(none) FROM {{}} WHERE {where} GROUP BY few ORDER BY few NULLS FIRST")
        agree(con, f"SELECT count(*) FROM {{}} WHERE ({where}) AND (few LIKE '%1%' OR same = 'y')")


def test_short_views(tmp_path):
    """Views always come with a buffer of text, also when all strings lie in the views. pyarrow 24 ends the process when it
    hands over views without one."""
    con, data = connect(tmp_path / "t.brw", pa.table({"s": [str(i * 79_190_007 % 10**9) for i in range(5000)], "i": range(5000)}))
    for where in ("i > 5", "i = 5 OR s > '5'", "s = '7' OR i = 9"):
        agree(con, f"SELECT * FROM {{}} WHERE {where}")
        batches = list(data.scanner(["s"], data.last_scan.rest).to_reader())
        assert all(b["s"].type == pa.string_view() and len(b["s"].buffers()) > 2 for b in batches)


@pytest.mark.parametrize("where, sql", [
    (col("s").contains("7"), "s LIKE '%7%'"), (col("s").not_contains("7") & (col("x") > 0.5), "s NOT LIKE '%7%' AND x > 0.5 AND NOT isnan(x)"), (col("k").is_null(), "k IS NULL"),
    (col("t") > START + dt.timedelta(seconds=300.5), f"t > TIMESTAMP '{START}' + INTERVAL 300.5 SECOND"), (col("k") < 0, "k < 0"),
])
def test_where(tmp_path, where, sql):
    """A dataset with a condition is a table with fewer rows, for each kind of filter of the query."""
    n = 5000
    con, data = connect(tmp_path / "t.brw", pa.table({"k": [None if i % 13 == 0 else i for i in range(n)], "s": [str(i) for i in range(n)], "x": [np.nan if i % 5 == 0 else i / n for i in range(n)],
                                                       "t": pa.array([START + dt.timedelta(seconds=i) for i in range(n)], pa.timestamp("s"))}))
    con.register("bridge", bw.dataset(data.file, where))
    con.execute(f"DELETE FROM own WHERE ({sql}) IS NOT TRUE")
    for query in ("SELECT count(*) FROM {}", "SELECT * FROM {}", "SELECT s FROM {} WHERE k < 1000", "SELECT count(*), max(x) FROM {} WHERE k = 17 OR s = '35' OR s LIKE '%9'", "SELECT t FROM {} WHERE t >= '2020-01-01 00:10:00' LIMIT 3"):
        got, want = (con.sql(query.format(name)).to_arrow_table() for name in ("bridge", "own"))
        assert str(got.to_pylist()) == str(want.to_pylist())        # as text, NaN is equal to itself


@pytest.mark.long
def test_more_than_2_gb(tmp_path, monkeypatch):
    """pyarrow tests a filter beside text that does not fit into a string array, and on this text."""
    table = pa.table({"s": pa.chunked_array([["x" * (1 << 30)]] * 3), "i": range(3), "k": [5, 5, 6]})
    bw.write_table(table, tmp_path / "t.brw")
    data = bw.dataset(tmp_path / "t.brw")
    for known in (("equal", "greater"), ()):
        knows(monkeypatch, *known)
        for where, rows in (("i = 0 OR k = 6", 2), ("i = 1 OR s = 'y'", 1), ("k = 5 OR i > 1", 3)):
            assert duckdb.sql(f"SELECT count(*), sum(strlen(s)) FROM data WHERE {where}").fetchall() == [(rows, rows << 30)] and (data.last_scan.rest is None) == bool(known)


def test_limit(tmp_path):
    """DuckDB stops reading when it has enough rows, also in the middle of a stream that Python filters."""
    n = 200 * 1024
    con, data = connect(tmp_path / "t.brw", pa.table({"i": range(n), "s": [f"a text of some length {i}" for i in range(n)]}), threads=2)
    read, original = [], bw.duckdb._batches

    def counted(*args):
        for batch in original(*args):
            read.append(batch.num_rows)
            yield batch
    for _ in range(20):
        assert len(con.sql("SELECT * FROM bridge LIMIT 3").fetchall()) == 3
        assert con.sql("SELECT i FROM bridge WHERE i > 5 LIMIT 2 OFFSET 1").fetchall() == [(7,), (8,)]
    with pytest.MonkeyPatch.context() as patch:
        patch.setattr(bw.duckdb, "_batches", counted)
        knows(patch, "equal")
        assert con.sql("SELECT s FROM bridge WHERE i > 5 OR s = 'a' LIMIT 1").fetchall() == [("a text of some length 6",)]
    assert 0 < len(read) < 100
    agree(con, "SELECT * FROM {} ORDER BY i DESC LIMIT 5")
    agree(con, "SELECT i FROM {} WHERE i % 7 = 3 ORDER BY s LIMIT 5 OFFSET 100")


def test_joins(tmp_path):
    """Joins and top-N give DuckDB filters that it finds while it runs. They must not change a result."""
    n = 50_000
    con, _ = connect(tmp_path / "t.brw", pa.table({"k": range(n), "v": [i * 7919 % 1000 for i in range(n)], "s": [str(i % 77) for i in range(n)]}))
    con.execute("CREATE TABLE few AS SELECT * FROM (VALUES (5, 'a'), (40000, 'b'), (NULL, 'c')) few(k, n)")
    for sql in ("SELECT sum(v), count(*) FROM {0} JOIN few USING (k)", "SELECT sum(v) FROM {0} WHERE k IN (SELECT k FROM few)", "SELECT count(*) FROM {0} WHERE k NOT IN (SELECT k FROM few WHERE k IS NOT NULL)",
                "SELECT n, v FROM few LEFT JOIN {0} USING (k) ORDER BY n", "SELECT count(*), sum(a.v * b.v) FROM {0} a JOIN {0} b ON a.k = b.v WHERE a.s = '5' AND b.k < 9000",
                "SELECT k FROM {0} ORDER BY v DESC, k LIMIT 7", "SELECT * FROM {0} WHERE v = (SELECT max(v) FROM {0} WHERE s = '3') ORDER BY k",
                "WITH a AS (FROM {0} WHERE v < 100) SELECT (SELECT count(*) FROM a), (SELECT sum(k) FROM a WHERE s = '1')",
                "SELECT count(*) FROM (SELECT k FROM {0} WHERE v = 1 UNION ALL SELECT k FROM {0} WHERE v = 2 OR s = '2')", "SELECT s, count(DISTINCT v) FROM {0} GROUP BY s HAVING count(*) > 649 ORDER BY s"):
        agree(con, sql)


def test_many_readers(tmp_path):
    """One dataset in several queries, connections and threads at once, and one query that runs again."""
    n = 40_000
    con, data = connect(tmp_path / "t.brw", pa.table({"k": range(n), "s": [str(i % 100) for i in range(n)]}))
    relation = con.sql("SELECT count(*), min(k) FROM bridge WHERE s = '7'")
    for _ in range(3):
        assert relation.to_arrow_table().to_pylist() == [{"count_star()": 400, "min(k)": 7}]
    con.execute("PREPARE q AS SELECT count(*) FROM bridge WHERE k < $1 AND (s = $2 OR k = 0)")
    assert [con.execute(f"EXECUTE q({k}, '{s}')").fetchall() for k, s in ((1000, 5), (50, 7), (0, 1))] == [[(11,)], [(2,)], [(0,)]]
    scanner = data.scanner(["k"], pc.field("s") == "3")
    assert scanner.to_reader().read_all().num_rows == scanner.to_reader().read_all().num_rows == 400
    with bw.open(tmp_path / "t.brw") as f:
        streams = [bw.dataset(f).scanner(["s"], e).to_reader() for e in (pc.field("s") == "3", (pc.field("s") == "3") | (pc.field("k") == 3))]
    assert [stream.read_all().num_rows for stream in streams] == [400, 400]        # they outlive the file

    def work(seed: int) -> None:
        own = duckdb.connect()
        own.register("bridge", data)
        for i in range(seed, seed + 15):
            assert own.execute("SELECT count(*), sum(k) FROM bridge WHERE s = $1", [str(i)]).fetchall() == [(400, sum(range(i, n, 100)))]
            assert own.execute("SELECT count(*) FROM bridge WHERE s = $1 OR k < 10", [str(i)]).fetchall() == [(409 if i < 10 else 410,)]
    with ThreadPoolExecutor(8) as pool:
        assert list(pool.map(work, range(0, 64, 8))) == [None] * 8


def test_errors(tmp_path):
    """What fails while DuckDB reads is an error there, and no short result."""
    path = tmp_path / "t.brw"
    bw.write_table(pa.table({"i": np.random.default_rng(1).integers(0, 1 << 60, 50_000), "s": [str(i) for i in range(50_000)]}), path, rg_rows=4096)
    damaged = bytearray(path.read_bytes())
    damaged[len(damaged) // 2] ^= 1
    path.write_bytes(damaged)
    data = bw.dataset(bw.open(path, verify=True))
    for known in (("less", "not_equal"), ()):
        with pytest.MonkeyPatch.context() as patch:
            knows(patch, *known)
            for where in ("true", "i < 5 OR s <> '7'"):
                with pytest.raises(duckdb.Error, match="checksum"):
                    duckdb.sql(f"SELECT max(i), max(s) FROM data WHERE {where}").fetchall()
    for call in (lambda: data.join(data, "i"), lambda: data.filter(pc.field("i") > 1), lambda: data.sort_by("i"), lambda: data.get_fragments(), lambda: data.replace_schema(data.schema),
                 data.to_table, data.to_batches, data.count_rows, lambda: data.head(3), lambda: data.take([0]), lambda: polars.scan_pyarrow_dataset(data).collect()):
        with pytest.raises(NotImplementedError, match="only DuckDB"):
            call()
    with pytest.raises(bw.BarrowError):
        bw.dataset(tmp_path / "missing.brw")
    with pytest.raises(bw.BarrowError, match="nope"):
        bw.dataset(path, col("nope") > 1)
    far = tmp_path / "far.brw"
    bw.write_table(pa.table({"ms": pa.array([1 << 62], pa.timestamp("ms"))}), far)
    data = bw.dataset(far)
    with pytest.raises(duckdb.Error, match="out of bounds"):
        duckdb.sql("FROM data").fetchall()


def test_documentation(tmp_path, monkeypatch):
    """The example in the part "Files in a connection of DuckDB" of docs/PYTHON_API.md."""
    monkeypatch.chdir(tmp_path)
    n = 2000
    rng = np.random.default_rng(2)
    table = pa.table({"payment_type": ["Cash", "Credit"] * (n // 2), "passenger_count": rng.integers(0, 6, n), "pickup_location_id": rng.integers(1, 40, n),
                      "tip_amount": rng.random(n) * 9, "extra": pa.array(rng.random(n), mask=rng.random(n) < 0.1)})
    bw.write_table(table, "trips.brw")
    text = (Path(__file__).parents[2] / "docs" / "PYTHON_API.md").read_text()
    code = text.split("\n### Files in a connection of DuckDB\n")[1].split("```python\n")[1].split("```")[0]
    names = {"bw": bw}
    exec(code.replace("duckdb.sql(", "result = duckdb.sql("), names)
    con = duckdb.connect()
    con.register("source", table)
    con.execute("CREATE TABLE trips AS FROM source")
    want = con.sql(code.split('"""')[1]).to_arrow_table()
    assert sorted(map(str, names["result"].drop_columns("avg(tip_amount)").to_pylist())) == sorted(map(str, want.drop_columns("avg(tip_amount)").to_pylist())) and want.num_rows == 2
    assert sum(names["result"]["avg(tip_amount)"].to_pylist()) == pytest.approx(sum(want["avg(tip_amount)"].to_pylist()))
    assert names["trips"].last_scan.tests == 3 and names["trips"].last_scan.rest is None


def test_repr(sample):
    assert str(sample[1].file.path) in repr(sample[1]) and "4 rows" in repr(sample[1])


def test_imports():
    """barrow loads neither duckdb nor pyarrow.dataset before they are needed, and does not hide the real duckdb."""
    code = ("import sys; sys.path.insert(0, 'python'); import barrow; assert not {'duckdb', 'polars', 'pyarrow.dataset'} & set(sys.modules)\n"
            "import barrow.duckdb, duckdb; assert 'duckdb' in sys.modules and duckdb is not barrow.duckdb; print(duckdb.sql('select 42').fetchall()[0][0])")
    run = subprocess.run([sys.executable, "-c", code], cwd=Path(__file__).parents[2], capture_output=True, text=True)
    assert run.stdout == "42\n", run.stderr
