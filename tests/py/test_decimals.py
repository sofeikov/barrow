"""Decimals and columns of nulls: what goes in comes out, and arithmetic is that of Python's fractions."""

import datetime as dt
import itertools
import math
import operator
from decimal import Decimal
from fractions import Fraction

import duckdb
import numpy as np
import pyarrow as pa
import pyarrow.compute as pc
import pytest
from hypothesis import given, note, settings
from hypothesis import strategies as st
from tables import DECIMALS, decimal, int_range

import barrow as bw
from barrow import _lib, col
from barrow.expr import Expr

D, INT64 = Decimal, range(-(1 << 63), 1 << 63)


def write(path, **columns) -> bw.File:
    bw.write_table(pa.table(columns), path, rg_rows=1024)
    return bw.open(path)


def one(f: bw.File, agg, **how):
    return f.query(agg, **how).column(0)[0].as_py()


# ---- writing and reading ----

@pytest.mark.parametrize("t", DECIMALS, ids=str)
def test_what_goes_in_comes_out(tmp_path, t):
    low, high = int_range(t)
    rng = np.random.default_rng(1)
    whole = [low, high, 0, 1, -1, *map(int, rng.integers(low, high, 3000, endpoint=True)), *map(int, rng.integers(-50, 50, 3000)), *[7] * 2000]
    values = [None if i % 9 == 4 else decimal(v, t) for i, v in enumerate(whole)]
    table = pa.table({"x": pa.array(values, t), "none": pa.nulls(len(values))})
    f = write(tmp_path / "t.brw", **{name: table[name] for name in table.column_names})
    for data in (f.scan().to_arrow(), pa.table(f.scan())):
        assert data.schema.types == [t, pa.null()] and data.equals(table)
        data.validate(full=True)
    rows = [8004, 3, 4, 3, 0, 5000]
    assert f.take(rows).equals(table.take(rows))
    where = pc.greater(table["x"], pa.scalar(decimal(3, t), t))
    assert f.scan(where=col("x") > decimal(3, t)).to_arrow().equals(table.filter(where))
    assert f.scan(where=col("none").is_null()).to_arrow().equals(table) and f.scan(where=col("none") > 1).to_arrow().num_rows == 0


def test_parts_of_arrays(tmp_path):
    """Batches that start in the middle of an array, chunks, and what lies in the slots of nulls."""
    for t in DECIMALS:
        array = pa.array([decimal(i % 700 - 300, t) if i % 7 else None for i in range(5000)], t)
        part = pa.chunked_array([array[13:1500], array[1500:1500], array[1501:4999]])
        assert write(tmp_path / "t.brw", x=part).scan().to_arrow()["x"].combine_chunks().equals(part.combine_chunks())
    huge = np.full(100, (1 << 64) - 1, np.uint64)       # with 16 bytes each, 50 numbers that are 2**127 or so
    huge[1::2] >>= 1
    x = pa.Array.from_buffers(pa.decimal128(38, 2), 50, [pa.py_buffer(np.zeros(7, np.uint8)), pa.py_buffer(huge)])
    assert write(tmp_path / "t.brw", x=x).scan().to_arrow()["x"].to_pylist() == [None] * 50


@pytest.mark.parametrize("t", [pa.decimal128(38, 2), pa.decimal256(60, 2)], ids=str)
def test_too_large(tmp_path, t):
    limit = decimal(1 << 63, t)
    f = write(tmp_path / "t.brw", x=pa.array([-limit, limit - D("0.01")], t))
    assert f.scan().to_arrow()["x"].to_pylist() == [-limit, limit - D("0.01")]
    beyond = [decimal(v, t) for v in (1 << 128, 1 << 192, -(1 << 128))] if t.bit_width == 256 else []        # the second word looks fine
    for value in (limit, -limit - D("0.01"), D(10) ** 30, -D(10) ** 30, *beyond):
        with pytest.raises(bw.BarrowError, match=r"column 'x': the decimal in row 1500 .* 18 digits"):
            write(tmp_path / "t.brw", x=pa.array([D(1)] * 1500 + [value], t))
    assert bw.open(tmp_path / "t.brw").num_rows == 2         # the old file is still there


def test_refused_types(tmp_path):
    for t, why in [(pa.decimal128(5, -2), "d:5,-2"), (pa.decimal256(60, 40), "d:60,40"), (pa.list_(pa.decimal128(5, 2)), "not supported")]:
        with pytest.raises(bw.BarrowError, match=why):
            bw.write_table(pa.table({"x": pa.nulls(2, t)}), tmp_path / "t.brw")


# ---- arithmetic ----

# The columns of a table: small numbers, so that not every product is too large, and a few large ones.
COLUMNS = {
    "a": pa.decimal128(15, 2), "b": pa.decimal64(18, 0), "c": pa.decimal32(9, 4), "d": pa.decimal256(40, 11), "i": pa.int32(), "u": pa.uint64(), "t": pa.bool_(), "n": pa.null(),
}


@st.composite
def values_of(draw, t, n):
    if t == pa.null():
        return [None] * n
    if t == pa.bool_():
        return draw(st.lists(st.none() | st.booleans(), min_size=n, max_size=n))
    low, high = (0, (1 << 64) - 1) if t == pa.uint64() else (-(1 << 31), (1 << 31) - 1) if t == pa.int32() else int_range(t)
    some = st.integers(max(low, -10), 100) | st.integers(max(low, -10**6), 10**6)
    if draw(st.integers(0, 3)) == 0:
        some |= st.integers(low, high)
    whole = draw(st.lists(st.none() | some, min_size=n, max_size=n))
    return [v if v is None or t in (pa.int32(), pa.uint64()) else decimal(v, t) for v in whole]


@st.composite
def trees(draw, depth=3):
    """An expression as (barrow's, a function of a row that gives a value and its scale)."""
    if depth == 0 or draw(st.integers(0, 3)) == 0:
        if draw(st.integers(0, 3)) == 0:
            c = draw(st.integers(-20, 20) | st.integers(-300, 300).map(lambda i: D(i).scaleb(-2)) | st.sampled_from([Fraction(1, 8), Fraction(-3, 2), True, np.int8(3), D("1E+2")]))
            exact = Fraction(int(c)) if isinstance(c, np.integer) else Fraction(c)
            scale = next(s for s in range(39) if 10**s % exact.denominator == 0)
            return c, lambda row: (exact, scale)
        name = draw(st.sampled_from([*COLUMNS, *"aabbcc"]))
        return col(name), lambda row: (None if row[name] is None else Fraction(row[name]), getattr(COLUMNS[name], "scale", 0))
    (x, f), (y, g) = draw(trees(depth - 1)), draw(trees(depth - 1))
    op = draw(st.sampled_from("+-*"))
    if not isinstance(x, Expr) and not isinstance(y, Expr):
        x = col("a") * x
        f = lambda row, f=f: (None if row["a"] is None else Fraction(row["a"]) * f(row)[0], 2 + f(row)[1])     # noqa: E731

    def value(row):
        (p, s), (q, r) = f(row), g(row)
        scale = s + r if op == "*" else max(s, r)
        if op != "*" and abs(s - r) > 18:           # refused, whatever the values are
            raise OverflowError
        if p is None or q is None:
            return None, scale
        p, q = Fraction(p), Fraction(q)
        sides = [p * 10**s, q * 10**r] if op == "*" else [p * 10**scale, q * 10**scale]
        out = p * q if op == "*" else p + q if op == "+" else p - q
        if not all(int(v) in INT64 for v in (*sides, out * 10**scale)):
            raise OverflowError
        return out, scale
    return (x * y if op == "*" else x + y if op == "+" else x - y), value


@st.composite
def cases(draw):
    n = draw(st.integers(1, 30))
    data = {name: draw(values_of(t, n)) for name, t in COLUMNS.items()}
    e, value = draw(trees().filter(lambda t: isinstance(t[0], Expr) and len(t[0].steps) > 1 and any(x in ("a", "b", "c", "d") for _, x in t[0].steps)))
    return data, draw(st.sampled_from([1, 1, 1100])), e, value, draw(st.none() | st.integers(-5, 50))


def reference(rows, e, value) -> tuple[list, int] | None:
    """What an expression gives for the rows, and its scale. None when some row without a null needs more than an int64."""
    used = {x for op, x in e.steps if op == _lib.X_COL}
    try:
        return [value(row)[0] for row in rows if all(row[x] is not None for x in used)], value(dict.fromkeys(COLUMNS))[1]
    except OverflowError:
        return None


def check(tmp_path_factory, case):
    data, times, e, value, above = case
    table = pa.table({name: pa.array(data[name] * times, t) for name, t in COLUMNS.items()})
    path = tmp_path_factory.getbasetemp() / "x.brw"
    bw.write_table(table, path, rg_rows=1024)
    rows = [row for row in pa.table({name: pa.array(data[name], t) for name, t in COLUMNS.items()}).to_pylist() if above is None or (row["i"] is not None and row["i"] > above)]
    want = reference(rows, e, value)
    note(f"{e.steps}: {'too large' if want is None else want[1]}")
    aggs = [bw.sum(e).alias("sum"), bw.min(e).alias("min"), bw.max(e).alias("max"), bw.avg(e).alias("avg"), bw.count(e).alias("count"), bw.count().alias("rows")]
    with bw.open(path) as f:
        for threads in (1, 4):
            def run(aggs=aggs, f=f, threads=threads):
                return f.query(aggs, where=None if above is None else col("i") > above, threads=threads)
            if want is None:
                with pytest.raises(bw.BarrowError, match="digits"):
                    run()
                continue
            values, scale = want
            if scale > 38:
                with pytest.raises(bw.BarrowError, match="digits"):
                    run()
                continue
            got = run()
            assert got.schema.types[:4] == [pa.decimal128(38, scale)] * 3 + [pa.float64()]
            row = got.to_pylist()[0]
            assert (row["rows"], row["count"]) == (len(rows) * times, len(values) * times)
            if not values:
                assert [row[x] for x in ("sum", "min", "max", "avg")] == [None] * 4
                continue
            assert [Fraction(row[x]) for x in ("sum", "min", "max")] == [sum(values) * times, min(values), max(values)]
            assert math.isclose(row["avg"], sum(values) / len(values), rel_tol=1e-15, abs_tol=0)


def arithmetic(examples):
    return settings(max_examples=examples, deadline=None)(given(case=cases())(check))


test_arithmetic = arithmetic(300)
test_arithmetic_long = pytest.mark.long(arithmetic(4000))


def test_every_corner(tmp_path):
    """The bounds of the chunks tell whether int64 can be left. Here one pair of extreme values decides, and each time another one."""
    t, m = pa.decimal128(38, 0), 1 << 32
    for op, a, b in [
        ("*", (-m, -1), (1, m)), ("*", (1, m), (-m, -1)), ("*", (1, m), (1, m)), ("*", (-m, -1), (-m, -1)), ("*", (-m, 0), (0, m // 2)), ("*", (-m, 0), (0, m // 2 + 1)),
        ("-", (0, 1 << 62), (-(1 << 62), 0)), ("-", (-(1 << 62) - 1, 0), (0, 1 << 62)), ("-", (-(1 << 62), 0), (0, 1 << 62)),
        ("+", (0, (1 << 63) - 1), (0, 1)), ("+", (-(1 << 63), 0), (-1, 0)), ("+", (1 - (1 << 63), (1 << 63) - 2), (0, 1)), ("+", (-(1 << 62), -(1 << 62)), (-(1 << 62), 1 - (1 << 62))),
        ("+", (0, 1), (1, (1 << 63) + 5)), ("*", (0, 1), (1, (1 << 63) - 1)), ("*", (0, 1), (1, 1 << 63)),
    ]:
        pairs = list(itertools.product(a, b))
        unsigned = b[1] >= (1 << 63) - 1
        f = write(tmp_path / "t.brw", a=pa.array([D(x) for x, _ in pairs], t), b=pa.array([y if unsigned else D(y) for _, y in pairs], pa.uint64() if unsigned else t))
        do = {"*": operator.mul, "-": operator.sub, "+": operator.add}[op]
        query, want = bw.sum(do(col("a"), col("b"))), [do(x, y) for x, y in pairs]
        if all(v in INT64 for v in [*want, *a, *b]):
            assert one(f, query) == sum(want), (op, a, b)
        else:
            with pytest.raises(bw.BarrowError, match="18 digits"):
                f.query(query)


def test_digits_behind_the_point(tmp_path):
    f = write(tmp_path / "t.brw", d=pa.array([D(1)], pa.decimal128(38, 0)), p=pa.array([D("0.01")], pa.decimal128(15, 2)))
    for e, want in ((col("d") * D("1e-38"), "1e-38"), (col("p") * D("1e-36"), "1e-38"), (col("d") + D("1e-18"), "1.000000000000000001")):
        assert one(f, bw.sum(e)) == D(want)
    for e in (col("p") * D("1e-37"), col("d") + D("1e-19")):
        with pytest.raises(bw.BarrowError, match=r"digits behind the point.* makes it float64"):
            f.query(bw.sum(e))
    # Two constants that are the same float64.
    got = f.query([bw.sum(col("d") * (2**60 + 1)), bw.sum(col("d") * 2**60)])
    assert [c[0].as_py() for c in got.columns] == [2**60 + 1, 2**60]


def test_nearest_float(tmp_path):
    """In float64, a decimal is the nearest float, also when it has more digits than a float can hold."""
    rng = np.random.default_rng(3)
    for scale in (0, 1, 2, 6, 10, 17, 18, 19, 20, 22, 23, 27, 28, 33, 38):
        whole = [*range(-20, 20), *rng.integers(-10**6, 10**6, 100).tolist(), -(1 << 63), (1 << 63) - 1, *[s * ((1 << 53) + i) for s in (1, -1) for i in range(-3, 4)]] + [int(v) for digits in (15, 16, 17, 19) for v in rng.integers(-min(10**digits, 1 << 63), min(10**digits, (1 << 63) - 1), 700)]
        values = [D(v).scaleb(-scale) for v in whole]
        f = write(tmp_path / "t.brw", x=pa.array(values, pa.decimal128(38, scale)), k=np.arange(len(values)))
        assert f.query(bw.min(col("x") * 1.0), group_by="k")["min_expr"].to_pylist() == [float(v) for v in values]


def test_results(tmp_path):
    """Sums have 128 bits. Smallest and largest keep the type. An average is a float64."""
    top = [D("92233720368547758.07")] * 3000
    f = write(tmp_path / "t.brw", x=pa.array(top, pa.decimal128(19, 2)), s=pa.array([D("0.5")] * 3000, pa.decimal32(5, 1)), k=pa.array([1, 2, 3] * 1000), n=pa.nulls(3000), y=[0.5] * 3000)
    got = f.query([bw.sum("x"), bw.min("x"), bw.avg("x"), bw.min("s"), bw.sum("s"), bw.sum("n"), bw.min("n"), bw.avg("n"), bw.count("n")])
    assert got.schema.types == [pa.decimal128(38, 2), pa.decimal128(19, 2), pa.float64(), pa.decimal32(5, 1), pa.decimal128(38, 1), pa.int64(), pa.null(), pa.float64(), pa.int64()]
    assert list(got.to_pylist()[0].values()) == [sum(top), top[0], 92233720368547758.07, D("0.5"), D(1500), None, None, None, 0]
    # The order is that of all 128 bits, also of two sums that are both above an int64, or both below.
    times = {0: 40, 1: -40, 4: 41, 5: -41}
    x = pa.array([top[0].copy_sign(n) for n in times.values() for _ in range(abs(n))] + [D("0.02"), None], pa.decimal128(38, 2))
    f = write(tmp_path / "o.brw", x=x, k=[k for k, n in times.items() for _ in range(abs(n))] + [2, 3])
    for down, order in ((True, [4, 0, 2, 1, 5, 3]), (False, [5, 1, 2, 0, 4, 3])):
        got = f.query(bw.sum("x"), group_by="k", order_by="sum_x", descending=down)
        assert got["k"].to_pylist() == order
        assert f.query(bw.sum("x"), group_by="k", order_by="sum_x", descending=down, limit=2).equals(got[:2])


def test_float64_on_request(tmp_path):
    """A float in an expression, a column of floats and a division have the result of float64."""
    f = write(tmp_path / "t.brw", p=pa.array([D("0.10"), D("0.20"), None], pa.decimal128(15, 2)), y=[0.5, 0.25, 1.0], big=pa.array([D(9 * 10**17), D(1), None], pa.decimal128(38, 0)))
    for e, want in ((col("p") * 1.0, 0.1 + 0.2), (col("p") + col("y"), 0.1 + 0.5 + 0.2 + 0.25), (col("p") / 1, 0.1 + 0.2), (1 / col("p"), 15.0)):
        out = f.query(bw.sum(e))
        assert out.schema.types == [pa.float64()] and out.column(0)[0].as_py() == pytest.approx(want, rel=1e-15)
    with pytest.raises(bw.BarrowError, match="a float constant in it makes it float64"):
        f.query(bw.sum(col("big") * col("big")))
    assert one(f, bw.sum(col("big") * col("big") * 1.0)) == 81e34 + 1
    # An error is only for rows that count.
    assert one(f, bw.sum(col("big") * col("big")), where=col("big") < 2) == 1
    with pytest.raises(bw.BarrowError, match="more than int64"):
        f.query(bw.count(col("big") * col("big")))
    for wrong, why in ((D("0.1") * D("1e-40"), "38 digits"), (Fraction(1, 3), "38 digits"), (10**19, "18 digits"), (D("nan"), "no decimal"), (D("inf"), "no decimal")):
        with pytest.raises(ValueError, match=why):
            f.query(bw.sum(col("p") * wrong))
    with pytest.raises(ValueError, match="not a float64"):
        f.query(bw.sum(col("p") * D("0.1") * 1.0))
    with pytest.raises(TypeError, match="columns and numbers"):
        col("p") * dt.date(2020, 1, 1)


# ---- comparing and joining ----

def test_constants(tmp_path):
    f = write(tmp_path / "t.brw", p=pa.array([D("19.98"), D("19.99"), D("20.00"), None], pa.decimal128(15, 2)))
    for where, rows in ((col("p") == D("19.99"), 1), (col("p") == D("19.9900"), 1), (col("p") == D("19.991"), 0), (col("p") != D("19.991"), 3), (col("p") > D("19.985"), 2), (col("p") < 20, 2),
                        (col("p") >= 19.5, 3), (col("p") <= Fraction(59, 3), 0), (col("p").isin([20, D("19.98"), D("1.234")]), 2), (col("p").between(D("19.981"), 20), 2), (col("p") < math.inf, 3)):
        assert f.scan(where=where).to_arrow().num_rows == rows, where
    for wrong in (19.99, np.float64(19.99), np.float32(19.99), np.float16(19.99), pa.scalar(19.99, pa.float32()), pa.scalar(19.99)):
        text = "19.98" if isinstance(wrong, np.float16) else "19.99"          # 11 bits are too few for more
        for where in (lambda: col("p") >= wrong, lambda: col("p").isin([1, wrong])):
            with pytest.raises(ValueError, match=rf"the float {text} is not exactly {text}; write Decimal\('{text}'\)"):
                f.scan(where=where())
    for right in (np.float32(19.5), np.float16(19.5), pa.scalar(19.5, pa.float32())):
        assert f.scan(where=col("p") >= right).to_arrow().num_rows == 3
    # What is beyond all decimals, and what is no number.
    assert [f.scan(where=w).to_arrow().num_rows for w in (col("p") < Fraction(10**400), col("p") > D("1E+400"), col("p") < 1e300, col("p") == D("sNaN"), col("p") == math.nan)] == [3, 0, 3, 0, 0]


def test_mean(tmp_path):
    """The last digit is that of DuckDB, which calculates the mean of a whole table and that of a group in two orders."""
    for price in ([D("0.05")] + 6 * [D("0.00")], [D("1183506.66")] + 2342 * [D(0)]):
        prices = pa.table({"price": pa.array(price, pa.decimal128(9, 2)), "k": [1] * len(price)})
        f = write(tmp_path / "mean.brw", price=prices["price"], k=prices["k"])
        for text in ("SELECT avg(price) FROM f", "SELECT k, avg(price) FROM f GROUP BY k"):
            assert bw.sql(text, {"f": f}, engine="barrow") == duckdb.sql(text.replace("FROM f", "FROM prices")).to_arrow_table()


def test_join(tmp_path):
    """Equal numbers join, so both sides need the same scale. An integer has the scale 0."""
    keys = [D(1), D(2), None, D(5), D(2)]
    fact = write(tmp_path / "f.brw", d0=pa.array(keys, pa.decimal128(38, 0)), d2=pa.array(keys, pa.decimal64(12, 2)), i=pa.array([1, 2, None, 5, 2]), n=pa.nulls(5))
    dim = write(tmp_path / "d.brw", d0=pa.array([D(2), D(5), D(7)], pa.decimal32(5, 0)), d2=pa.array([D(2), D(5), D(7)], pa.decimal256(50, 2)), i=[2, 5, 7], n=pa.nulls(3), name=["two", "five", "seven"])
    for on in (("d0", "d0"), ("d2", "d2"), ("d0", "i"), ("i", "d0"), ("i", "i")):
        got = fact.query(bw.count(), group_by=bw.dim("name"), join=bw.Join(dim, on))
        assert got.to_pydict() == {"name": ["five", "two"], "count": [1, 2]}, on
    for on in (("d0", "d2"), ("d2", "i"), ("n", "n"), ("n", "i"), ("d2", "name")):
        with pytest.raises(bw.BarrowError, match="cannot be a join key" if "n" in on else "do not go together"):
            fact.query(bw.count(), join=bw.Join(dim, on))


def test_sql(tmp_path):
    """DuckDB has decimals of up to 128 bits, and barrow does its comparisons."""
    prices = [D(i) / 100 for i in range(4000)] + [None]
    types = {"p": pa.decimal256(50, 2), "q": pa.decimal128(15, 2), "r": pa.decimal64(18, 2), "s": pa.decimal32(9, 2)}
    bw.write_table(pa.table({**{x: pa.array(prices, t) for x, t in types.items()}, "none": pa.nulls(4001)}), tmp_path / "t.brw")
    con, data = duckdb.connect(), bw.dataset(tmp_path / "t.brw")
    con.register("t", data)
    for x in types:
        assert con.sql(f"SELECT sum({x}), count(*) FROM t WHERE {x} >= 19.99 AND {x} < 20.01").fetchall() == [(D("39.99"), 2)]
        assert data.last_scan.tests == 2 and data.last_scan.rest is None
        assert con.sql(f"SELECT {x} FROM t WHERE {x} = 19.99 OR q = 1").fetchall() == [(D(1),), (D("19.99"),)]          # pyarrow tests this
    assert con.sql("SELECT count(*), count(none) FROM t WHERE none IS NULL").fetchall() == [(4001, 0)]
