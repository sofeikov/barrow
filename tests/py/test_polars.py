"""scan_polars gives what polars finds in the same data, and lets barrow do the simple parts of filters."""

import datetime as dt
import functools
import operator
from decimal import Decimal
from zoneinfo import ZoneInfo

import numpy as np
import polars as pl
import pyarrow as pa
import pytest
from hypothesis import assume, given, settings
from hypothesis import strategies as st
from polars.io.plugins import register_io_source
from polars.testing import assert_frame_equal
from tables import OPS, RG_ROWS, ROWS, columns, stored, table_of

import barrow as bw
from barrow.convert import in_128_bits
from barrow.polars import _split

c = pl.col


@st.composite
def filters(draw, frame: pl.DataFrame):
    """A tree of comparisons with values of the column, or with others like them."""
    if draw(st.integers(0, 2)) == 0:
        a, b = draw(filters(frame)), draw(filters(frame))
        return draw(st.sampled_from([a & b, a & b, a | b, ~a]))
    name = draw(st.sampled_from(frame.columns))
    x, dtype = c(name), frame.schema[name]
    known = frame[name].drop_nulls().unique(maintain_order=True)
    if dtype.is_temporal():                     # Python knows the years 1 to 9999 only
        most = 10**5 if dtype == pl.Date else 10**13
        known = known.filter(known.to_physical().is_between(-most, most))
    known = known.head(5)
    op = draw(st.sampled_from([*OPS, "between", "isin", "null", "text"]))
    if op == "null" or len(known) == 0:
        return draw(st.sampled_from([x.is_null(), x.is_not_null()]))
    some = [pl.lit(known[i], dtype=dtype) for i in draw(st.lists(st.integers(0, len(known) - 1), min_size=2, max_size=2))]
    if op == "between":
        return x.is_between(*some, closed=draw(st.sampled_from(["both", "left", "right", "none"])))
    if op == "isin":
        return x.is_in(known.to_list()) if dtype != pl.Binary else x == some[0]
    if op == "text":
        if dtype != pl.String:
            return x.is_not_null()
        part = known[0][:draw(st.integers(0, 6))]
        return draw(st.sampled_from([x.str.contains(part, literal=True), x.str.starts_with(part), x.str.ends_with(part)]))
    if dtype.is_integer() and draw(st.booleans()):
        return getattr(operator, op)(x, 0.5)
    test = getattr(operator, op)
    return test(x, some[0]) if draw(st.booleans()) else test(some[0], x)


@st.composite
def cases(draw):
    n = draw(ROWS)
    table = table_of([draw(columns(n)) for _ in range(draw(st.integers(1, 4)))], "c")
    # polars has no seconds: it multiplies them by 1,000, and large ones wrap around.
    assume(all(getattr(c.type, "unit", "") != "s" or all(v is None or abs(v) < 1 << 50 for v in stored(c).unique().to_pylist()) for c in table.columns))
    frame = pl.from_arrow(table.cast(pa.schema([(f.name, in_128_bits(f.type)) for f in table.schema])))
    names = draw(st.lists(st.sampled_from(frame.columns), min_size=1, unique=True))
    return table, frame, draw(st.none() | filters(frame)), names, draw(RG_ROWS), draw(st.none() | st.integers(0, 3000))


def check(tmp_path_factory, case):
    table, frame, where, names, rg_rows, head = case
    path = tmp_path_factory.getbasetemp() / "p.brw"
    bw.write_table(table, path, rg_rows=rg_rows)

    def run(source: pl.LazyFrame, limit: int | None) -> pl.DataFrame:
        source = source if limit is None else source.head(limit)
        return (source if where is None else source.filter(where)).select(names).collect()

    for limit in {None, head}:
        assert_frame_equal(run(bw.scan_polars(path), limit), run(frame.lazy(), limit), check_exact=True)


def scans(examples):
    return settings(max_examples=examples, deadline=None)(given(case=cases())(check))


def pushed(path, where: pl.Expr) -> tuple[int, bool]:
    """How many tests of a filter barrow does, and whether something is left for polars."""
    seen = []
    with bw.open(path) as f:
        schema = bw.scan_polars(f).collect_schema()

        def source(columns, predicate, n_rows, batch_size):
            seen.append(_split(f, schema, predicate))
            yield pl.DataFrame(schema=schema).select(columns or schema.names())

        register_io_source(source, schema=schema).filter(where).collect()
    done, rest = seen[0]
    return 0 if done is None else sum(name is not None for name, _, _ in done.steps), rest is not None


def test_what_barrow_does(tmp_path):
    start = dt.datetime(2020, 1, 1)
    table = pa.table({
        "i": pa.array([1, 2, 3], pa.int32()), "x": [1.0, 2.0, 3.0], "nan": [1.0, np.nan, 3.0], "g": pa.array([0.1, 1, 2], pa.float32()), "s": ["a", "b", "c"],
        "t": pa.array([start] * 3, pa.timestamp("ms")), "n": pa.array([start] * 3, pa.timestamp("ns")), "z": pa.array([start] * 3, pa.timestamp("us", "UTC")),
        "d": pa.array([start.date()] * 3), "w": pa.array([dt.timedelta(1)] * 3, pa.duration("ms")), "h": pa.array([dt.time(5)] * 3, pa.time64("us")),
    })
    bw.write_table(table, tmp_path / "t.brw")
    simple = [
        c("i") > 1, c("i") >= 1.5, 2 > c("i"), c("i").is_in([1, 5]), c("i").is_between(1, 2), c("i") != 2, c("x") > 1, c("x") <= 2, c("nan") < 2, c("g") == 0.1,
        c("s") == "a", c("s").is_in(["a", "b"]), c("s").str.starts_with("a"), c("s").str.contains("a", literal=True), c("s").is_null(), c("s").is_not_null(),
        c("t") >= start, c("n") > start, c("d") == start.date(), c("w") < dt.timedelta(2), c("h") > dt.time(4), c("z") > start.replace(tzinfo=dt.UTC).astimezone(ZoneInfo("UTC")),
    ]
    for where in simple:
        assert pushed(tmp_path / "t.brw", where) == (1, False), where
    assert pushed(tmp_path / "t.brw", functools.reduce(operator.and_, simple)) == (len(simple), False)
    one, two, three = simple[0], c("x") <= 2, c("s") == "a"
    for tests, where in (
            (1, (c("i") == 1) | (c("i") == 3)), (1, functools.reduce(operator.or_, (c("i") == i for i in range(3000)))), (2, (c("s") == "a") | (c("i") == 3) | (c("i") == 5)),
            (1, ~one), (1, ~c("i").is_in([1, 5])), (1, ~c("s").str.contains("a", literal=True)), (3, one | (two & three)), (3, ~(one | (two & ~three))), (1, ~(c("nan") > 1))):
        assert pushed(tmp_path / "t.brw", where) == (tests, False), where
    deep = functools.reduce(lambda e, i: (e & (c("i") != i)) | (c("x") == i), range(60), one)
    for where in (c("nan") > 1, c("nan") >= 1, c("i") > c("x"), ~(c("nan") < 2), two | (c("i") > c("x")), ~(two & (c("nan") < 2)), deep, c("s").str.contains("a|b"), c("i") * 2 > 3, c("s").str.ends_with("a"), c("x") == np.nan):
        assert pushed(tmp_path / "t.brw", where) == (0, True), where
        assert pushed(tmp_path / "t.brw", where & (c("i") > 1)) == (1, True), where


def test_decimals(tmp_path):
    """polars compares them with integers and decimals exactly, so barrow may do that. With a float it does it itself."""
    prices = [Decimal("19.98"), Decimal("19.99"), None, Decimal("-0.01")]
    types = {"a": pa.decimal128(15, 2), "b": pa.decimal256(50, 2), "c": pa.decimal32(9, 2), "d": pa.decimal64(18, 2)}
    bw.write_table(pa.table({**{x: pa.array(prices, t) for x, t in types.items()}, "none": pa.nulls(4)}), tmp_path / "t.brw")
    lazy = bw.scan_polars(tmp_path / "t.brw")
    assert lazy.collect_schema() == {"a": pl.Decimal(15, 2), "b": pl.Decimal(38, 2), "c": pl.Decimal(9, 2), "d": pl.Decimal(18, 2), "none": pl.Null}
    assert lazy.select(pl.len()).collect().item() == 4 and lazy.collect()["none"].to_list() == [None] * 4
    for x in types:
        assert lazy.collect()[x].to_list() == prices
        for where, rows in ((c(x) == Decimal("19.99"), 1), (c(x) > Decimal("19.985"), 1), (c(x) < 5, 1), (c(x).is_in([Decimal("19.98"), Decimal("-0.01")]), 2), (c(x).is_null(), 1)):
            assert pushed(tmp_path / "t.brw", where) == (1, False), (x, where)
            assert lazy.filter(where).collect().height == rows, (x, where)


def test_reading(tmp_path):
    table = pa.table({"a": range(5000), "b": [str(i % 7) for i in range(5000)]})
    bw.write_table(table, tmp_path / "t.brw", rg_rows=1024)
    file = bw.open(tmp_path / "t.brw")
    for source in (tmp_path / "t.brw", str(tmp_path / "t.brw"), file):
        lazy = bw.scan_polars(source, threads=2)
        assert lazy.collect_schema() == {"a": pl.Int64, "b": pl.String}
        assert lazy.select(pl.len()).collect().item() == 5000
        assert lazy.head(3).collect().rows() == [(0, "0"), (1, "1"), (2, "2")]
        assert lazy.group_by("b").agg(c("a").sum()).sort("b").collect().equals(pl.from_arrow(table).group_by("b").agg(c("a").sum()).sort("b"))
        assert lazy.join(lazy, on="a").filter(c("a") > 4990).collect().height == 9
        assert lazy.filter(c("a") > 4990).collect(engine="streaming").height == 9
    file.close()


test_filters = scans(200)
test_filters_long = pytest.mark.long(scans(4000))
