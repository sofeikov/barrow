"""A constant keeps its meaning on a column of another type, or is refused."""

import datetime as dt
import math
import operator
from decimal import Decimal
from fractions import Fraction

import numpy as np
import pyarrow as pa
import pytest
from hypothesis import example, given, settings
from hypothesis import strategies as st
from tables import DECIMALS, FLOATS, INTS, OPS, condition, decimal, int_range, stored

import barrow as bw
from barrow import col

UTC = dt.timezone.utc
STEP = {"s": 10**9, "ms": 10**6, "us": 1000, "ns": 1}
SQL = {**{k: getattr(operator, k) for k in OPS}, "between": lambda v, a, b: a <= v <= b, "isin": lambda v, *c: any(v == x for x in c)}


def passing(tmp_path, values: list, t: pa.DataType, where) -> list[int]:
    """The rows that satisfy a condition on the column x."""
    path = tmp_path / "t.brw"
    bw.write_table(pa.table({"x": pa.array(values, t), "row": range(len(values))}), path)
    with bw.open(path) as f:
        return f.scan(["row"], where).to_arrow()["row"].to_pylist()


def expected(values: list, op: str, constants: list) -> list[int]:
    # Python refuses to order a NaN and a Decimal.
    def exact(v):
        return v if not isinstance(v, Decimal) else Fraction(v) if v.is_finite() else float(v)
    constants = [exact(c) for c in constants]
    return [i for i, v in enumerate(values) if v is not None and SQL[op](exact(v), *constants)]


def as_written(x: float) -> bool:
    """Whether a float is the number that Python prints for it, or beyond all decimals."""
    return not math.isfinite(x) or abs(x) >= 1 << 64 or Fraction(x) == Fraction(repr(x))


@st.composite
def numbers(draw):
    """A numeric column, and constants of any numeric type near its values."""
    t = draw(st.sampled_from([*INTS, pa.bool_(), *FLOATS, *DECIMALS]))
    low, high = (0, 1) if t == pa.bool_() else int_range(t) if t in INTS + DECIMALS else (-(1 << 70), 1 << 70)
    edge = st.sampled_from([low, high, 0]).flatmap(lambda e: st.integers(e - 3, e + 3))
    if t in FLOATS:
        edge = edge | st.sampled_from([1 << 53, 1 << 24, 1 << 1023, 1 << 1025]).flatmap(lambda e: st.integers(e - 3, e + 3))
        as_float = np.dtype(t.to_pandas_dtype()).type
        with np.errstate(over="ignore"):
            values = [float(as_float(float(v))) for v in draw(st.lists(edge.filter(lambda v: abs(v) < 1 << 1000), min_size=1, max_size=20))]
        values += [0.5, math.nan, math.inf, -math.inf]
        constant = edge | st.floats() | st.integers(-50, 50).map(lambda i: Fraction(i, 4)) | st.integers(-50, 50).map(lambda i: Decimal(i) / 4)
    elif t in DECIMALS:
        values = [decimal(v, t) for v in draw(st.lists(st.integers(-9, 9) | st.sampled_from([low, high]), min_size=1, max_size=20))]
        # The values and their neighbours, and some that lie between two of them.
        edge = edge.map(lambda v: decimal(v, t))
        constant = edge | edge.map(Fraction) | st.fractions() | st.decimals(allow_nan=False) | st.integers() \
            | (st.floats() | edge.map(float)).filter(as_written) | st.integers(-20, 20).map(lambda i: i / 4)
    else:
        values = draw(st.lists(st.integers(max(low, -9), min(high, 9)) | st.sampled_from([low, high]), min_size=1, max_size=20))
        constant = edge | st.floats() | st.decimals(allow_nan=False) | st.fractions() | edge.map(float) | st.integers(-20, 20).map(lambda i: i / 4)
    op = draw(st.sampled_from([*OPS, "between", "isin"]))
    count = {"between": (2, 2), "isin": (0, 5)}.get(op, (1, 1))
    return t, [*values, None], op, draw(st.lists(constant, min_size=count[0], max_size=count[1]))


@settings(max_examples=600, deadline=None)
@given(case=numbers())
@example(case=(pa.int64(), [2, 3], "gt", [2.5]))
@example(case=(pa.int8(), [127, -128], "lt", [300]))
@example(case=(pa.decimal128(15, 2), [Decimal("2.50"), Decimal("2.51")], "gt", [2.5]))
@example(case=(pa.decimal128(15, 2), [Decimal("2.50"), Decimal("2.51")], "ge", [Decimal("2.501")]))
@example(case=(pa.decimal128(15, 2), [Decimal("2.50"), Decimal("2.51")], "eq", [Decimal("2.501")]))
@example(case=(pa.uint64(), [0, 2**64 - 1], "ge", [-1]))
@example(case=(pa.int64(), [2**53, 2**53 + 1], "eq", [float(2**53)]))
@example(case=(pa.float64(), [2.0**53, 2.0**53 + 2], "gt", [2**53 + 1]))
@example(case=(pa.float64(), [2.0**53, math.nan, None], "ne", [2**53 + 1]))
@example(case=(pa.float64(), [2.0**53, math.nan, None], "eq", [2**53 + 1]))
def test_numbers(tmp_path_factory, case):
    t, values, op, constants = case
    column = pa.array([bool(v) if v is not None else None for v in values] if t == pa.bool_() else values, t)
    where = condition("x", op, constants)
    got, others = (passing(tmp_path_factory.getbasetemp(), column, t, c) for c in (where, ~where))
    assert got == expected(column.to_pylist(), op, constants)
    assert sorted(got + others) == [i for i, v in enumerate(values) if v is not None]


@settings(max_examples=300, deadline=None)
@given(unit=st.sampled_from(list(STEP)), zone=st.sampled_from([None, "UTC", "America/New_York"]), op=st.sampled_from([*OPS, "between"]),
       micros=st.lists(st.integers(-3 * 10**6, 3 * 10**6), min_size=2, max_size=2), data=st.data())
def test_timestamps(tmp_path_factory, unit, zone, op, micros, data):
    """datetime has microseconds, whatever the column has."""
    step = STEP[unit]
    values = data.draw(st.lists(st.integers(-3 * 10**9 // step, 3 * 10**9 // step), min_size=1, max_size=20))
    start = dt.datetime(1970, 1, 1, tzinfo=UTC) if zone else dt.datetime(1970, 1, 1)
    constants = [start + dt.timedelta(microseconds=m) for m in micros]
    if zone:
        constants = [c.astimezone(dt.timezone(dt.timedelta(hours=5, minutes=30))) for c in constants]
    got = passing(tmp_path_factory.getbasetemp(), values, pa.timestamp(unit, zone), condition("x", op, constants[:2 if op == "between" else 1]))
    assert got == expected([v * step for v in values], op, [m * 1000 for m in micros[:2 if op == "between" else 1]])


def test_dates_and_times(tmp_path):
    D, days = dt.date, [dt.date(2020, 1, 1), dt.date(2020, 1, 2), dt.date(2020, 1, 3), None]
    for t in (pa.date32(), pa.date64()):
        assert passing(tmp_path, days, t, col("x") > D(2020, 1, 1)) == [1, 2]
        assert passing(tmp_path, days, t, col("x") >= dt.datetime(2020, 1, 1, 12)) == [1, 2]
        assert passing(tmp_path, days, t, col("x") == dt.datetime(2020, 1, 2, 12)) == []
        assert passing(tmp_path, days, t, col("x") != dt.datetime(2020, 1, 2, 12)) == [0, 1, 2]
        assert passing(tmp_path, days, t, col("x").isin([D(2020, 1, 3), np.datetime64("2020-01-01"), dt.datetime(2020, 1, 2, 1)])) == [0, 2]
    moments = [dt.datetime(2020, 1, 1), dt.datetime(2020, 1, 1, 0, 0, 1), dt.datetime(2020, 1, 2)]
    for unit in STEP:
        assert passing(tmp_path, moments, pa.timestamp(unit), col("x") > D(2020, 1, 1)) == [1, 2]
        assert passing(tmp_path, moments, pa.timestamp(unit), col("x") < np.datetime64("2020-01-01T00:00:01.000000001")) == [0, 1]
        assert passing(tmp_path, moments, pa.timestamp(unit), col("x") >= np.datetime64("2020-01")) == [0, 1, 2]
        waits = [dt.timedelta(seconds=1), dt.timedelta(seconds=-2)]
        assert passing(tmp_path, waits, pa.duration(unit), col("x") > dt.timedelta(microseconds=-1)) == [0]
        assert passing(tmp_path, waits, pa.duration(unit), col("x") == np.timedelta64(1000, "ms")) == [0]
    times = [dt.time(1, 2, 3), dt.time(23, 59, 59)]
    for t in (pa.time32("s"), pa.time32("ms"), pa.time64("us"), pa.time64("ns")):
        assert passing(tmp_path, times, t, col("x") > dt.time(1, 2, 3, 1)) == [1]
        assert passing(tmp_path, times, t, col("x") == dt.time(1, 2, 3)) == [0]


def test_text(tmp_path):
    words = ["", "a", "a\0b", "é", "abc" * 9, None]
    assert passing(tmp_path, words, pa.string(), col("x") == "a\0b") == [2]
    assert passing(tmp_path, words, pa.string(), col("x").contains("\0")) == [2]
    assert passing(tmp_path, words, pa.string(), col("x") > "b") == [3]
    assert passing(tmp_path, words, pa.string(), col("x").not_contains("a")) == [0, 3]
    assert passing(tmp_path, [w and w.encode() for w in words], pa.binary(), col("x").isin([b"\xc3\xa9", b""])) == [0, 3]
    assert passing(tmp_path, words, pa.string(), (col("x") >= "a") & (col("x") != "é") & col("x").not_null()) == [1, 2, 4]


def test_scalars_of_other_libraries(tmp_path):
    values = [1, 2, 3]
    for two in (np.int8(2), np.float64(2), np.uint64(2), pa.scalar(2), pa.scalar(2.0), np.float32(2), Decimal(2), True + 1):
        assert passing(tmp_path, values, pa.int32(), col("x") >= two) == [1, 2]
        assert passing(tmp_path, values, pa.float32(), col("x") >= two) == [1, 2]
    assert passing(tmp_path, [0.1, 0.5], pa.float32(), col("x") == 0.1) == []                 # they differ
    assert passing(tmp_path, [0.1, 0.5], pa.float32(), col("x") == np.float32(0.1)) == [0]


@pytest.mark.parametrize("t, constant, error", [
    (pa.int64(), "5", TypeError), (pa.int64(), b"5", TypeError), (pa.int64(), dt.date(2020, 1, 1), TypeError),
    (pa.float64(), "5", TypeError), (pa.float64(), Decimal("0.1"), ValueError), (pa.float64(), Fraction(1, 3), ValueError),
    (pa.string(), 5, TypeError), (pa.string(), b"x", TypeError), (pa.string(), "\ud800", ValueError), (pa.binary(), "x", TypeError),
    (pa.timestamp("ms"), 5, TypeError), (pa.timestamp("ms"), "2020-01-01", TypeError),
    (pa.timestamp("ms"), dt.datetime(2020, 1, 1, tzinfo=UTC), ValueError), (pa.timestamp("ms", "UTC"), dt.datetime(2020, 1, 1), ValueError),
    (pa.timestamp("ms", "UTC"), dt.date(2020, 1, 1), ValueError), (pa.timestamp("ms", "UTC"), np.datetime64("2020-01-01"), ValueError),
    (pa.timestamp("ms"), np.datetime64("NaT", "s"), ValueError), (pa.timestamp("ms"), np.datetime64(5, "ps"), ValueError),
    (pa.date32(), dt.datetime(2020, 1, 1, tzinfo=UTC), ValueError), (pa.date32(), 5, TypeError),
    (pa.time32("s"), dt.time(1, tzinfo=UTC), ValueError), (pa.time32("s"), dt.timedelta(1), TypeError),
    (pa.decimal128(15, 2), 19.99, ValueError), (pa.decimal128(15, 2), np.float32(19.99), ValueError), (pa.decimal128(15, 2), "19.99", TypeError),
    (pa.decimal64(18, 0), 1e-7, ValueError), (pa.decimal128(15, 2), dt.date(2020, 1, 1), TypeError),
    (pa.duration("s"), 5, TypeError), (pa.duration("s"), np.timedelta64("NaT", "s"), ValueError), (pa.int64(), pa.scalar(None, pa.int64()), TypeError),
])
def test_refused(tmp_path, t, constant, error):
    with pytest.raises(error, match="column 'x' of type") as e:
        passing(tmp_path, [None], t, col("x") == constant)
    assert "\n" not in str(e.value)


def test_stored_helper():
    """The tests rest on this one: the integers behind dates and times."""
    assert stored(pa.array([dt.datetime(1970, 1, 1, 0, 0, 2)], pa.timestamp("ms"))).to_pylist() == [2000]
