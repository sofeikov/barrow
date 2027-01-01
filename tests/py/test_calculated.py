"""Values that are calculated for each row, as group keys and in aggregates: through the API, against DuckDB and Python."""

import copy
import datetime as dt
import math
import operator
import pickle
from decimal import Decimal as D

import duckdb
import numpy as np
import pyarrow as pa
import pytest

import barrow as bw
from barrow import col, when

N = 20_000
UNITS = ["year", "quarter", "month", "week", "day", "hour", "minute", "second"]
PARTS = {"year": "year", "quarter": "quarter", "month": "month", "day": "day", "dayofyear": "dayofyear", "isoweekday": "isodow", "week": "week", "isoyear": "isoyear",
         "hour": "hour", "minute": "minute", "second": "second"}


@pytest.fixture(scope="module")
def data(tmp_path_factory):
    """One row for each `id`. The times are all over the years that Python knows, and close to 1970 and to the ends of years."""
    rng = np.random.default_rng(3)
    first, last = (int(np.datetime64(d, "s").astype(np.int64)) for d in ("0001-01-01", "9999-12-31T23:59:59"))
    seconds = np.concatenate([rng.integers(first, last, N // 4), rng.integers(-10**6, 10**6, N // 4), rng.integers(0, 2 * 10**9, N // 4),
                              (rng.integers(1900, 2100, N // 4) - 1970).astype("M8[Y]").astype("M8[s]").astype(np.int64) + rng.integers(-5 * 86400, 5 * 86400, N // 4)])
    mask = rng.random(N) < 0.1
    micros = seconds * 10**6 + rng.integers(0, 10**6, N)
    near = np.clip(seconds, -9 * 10**9, 9 * 10**9) * 10**9 + rng.integers(0, 10**9, N)         # nanoseconds end in 2262
    letters = np.array(["a", "é", "€", "𝄞", ""])
    table = pa.table({
        "id": np.arange(N), "s": pa.array(seconds, pa.timestamp("s"), mask=mask), "ms": pa.array(micros // 1000, pa.timestamp("ms"), mask=mask), "us": pa.array(micros, pa.timestamp("us"), mask=mask),
        "ns": pa.array(near, pa.timestamp("ns"), mask=mask), "day": pa.array((seconds // 86400).astype(np.int32), pa.date32(), mask=mask), "utc": pa.array(micros, pa.timestamp("us", "UTC"), mask=mask),
        "time": pa.array(rng.integers(0, 86400 * 10**6, N), pa.time64("us"), mask=mask), "i": pa.array(rng.integers(-1000, 1000, N), pa.int32(), mask=mask), "big": rng.integers(-2**62, 2**62, N), "x": np.round(rng.normal(0, 100, N), 2),
        "dec": pa.array([D(int(v)).scaleb(-2) for v in rng.integers(-10**6, 10**6, N)], pa.decimal128(10, 2)), "text": pa.array(["".join(rng.choice(letters, k)) for k in rng.integers(0, 6, N)], mask=mask),
        "b": pa.array(rng.random(N) < 0.5, mask=mask), "raw": pa.array([b"x"] * N, pa.binary())})
    path = tmp_path_factory.mktemp("calculated") / "t.brw"
    bw.write_table(table, path, rg_rows=4096)
    con = duckdb.connect()
    con.execute("SET TimeZone = 'UTC'")
    con.register("source", table)
    con.execute("CREATE TABLE t AS FROM source")
    with bw.open(path) as f:
        yield f, con, table


def each(data, *values, **options) -> list:
    """The values for each row: as the smallest of a group that has one row, and as keys."""
    f, _, _ = data
    out = f.query([bw.min(v) for v in values], group_by="id", order_by="id", **options)
    keys = f.query(bw.count(), group_by=["id", *values], order_by="id", **options)
    assert [c.to_pylist() for c in keys.columns[1:-1]] == [c.to_pylist() for c in out.columns[1:]]
    return out.columns[1:]


def test_parts_of_times(data):
    _, con, _ = data
    for x in ("s", "ms", "us", "ns", "day", "utc"):
        got = each(data, *(getattr(col(x), p)() for p in PARTS))
        given = f"{x}::TIMESTAMP" if x != "day" else x
        want = con.sql(f"SELECT {', '.join(f'{sql}({given}) AS {p}' for p, sql in PARTS.items())} FROM t ORDER BY id").to_arrow_table()
        for p, a, b in zip(PARTS, got, want.columns):
            assert a.type == pa.int64() and a.to_pylist() == b.to_pylist(), (x, p)
    got, want = each(data, *(getattr(col("time"), p)() for p in ("hour", "minute", "second"))), con.sql("SELECT hour(time), minute(time), second(time)::BIGINT FROM t ORDER BY id").to_arrow_table()
    assert [c.to_pylist() for c in got] == [c.to_pylist() for c in want.columns]


def test_trunc(data):
    _, con, table = data
    for x in ("s", "ms", "us", "ns", "day", "utc"):
        got = each(data, *(col(x).trunc(u) for u in UNITS))
        want = con.sql(f"SELECT {', '.join(f"date_trunc('{u}', {x}::TIMESTAMP)" for u in UNITS)} FROM t ORDER BY id").to_arrow_table()
        for u, a, b in zip(UNITS, got, want.columns):
            assert a.type == table[x].type and a.cast(pa.timestamp("us")).to_pylist() == b.to_pylist(), (x, u)
    out = each(data, col("time").trunc("hour"))[0]
    assert out.type == pa.time64("us") and out.to_pylist() == [v and v.replace(minute=0, second=0, microsecond=0) for v in table["time"].to_pylist()]


def test_cast(data):
    _, _, table = data
    times = {"s": ("timestamp[s]", 1), "ms": ("timestamp[ms]", 10**3), "us": ("timestamp[us]", 10**6), "day": ("date32", 0)}
    for x, (_, a) in times.items():
        got = each(data, *(col(x).cast(t) for t, _ in times.values()))
        given = [v if v is None else v * (1 if a else 86400) for v in table[x].cast(pa.int64() if a else pa.int32()).to_pylist()]
        for (t, b), c in zip(times.values(), got):
            assert c.type == pa.type_for_alias(t)
            assert c.cast(pa.int64() if b else pa.int32()).to_pylist() == [v if v is None else v * b // max(a, 1) if b else v // max(a, 1) // 86400 for v in given], (x, t)       # rounded down
    i, us = col("i"), col("us")
    got = each(data, us.cast("int64"), us.cast(pa.int64()).cast(pa.timestamp("us")), i.cast("int16"), i.cast("float64"), col("dec").cast("float64"), col("b").cast("int8"), (i // 2000).cast("int8"), i.cast(pa.duration("s")))
    assert [c.type for c in got] == [pa.int64(), pa.timestamp("us"), pa.int16(), pa.float64(), pa.float64(), pa.int8(), pa.int8(), pa.duration("s")]
    for a, b in zip(got, [table["us"].cast(pa.int64()), table["us"], table["i"], table["i"], pa.array([float(v) for v in table["dec"].to_pylist()]), table["b"].cast(pa.int8())]):
        assert a.to_pylist() == b.to_pylist()
    f = data[0]
    for x, error, why in ((i.cast("int8"), bw.BarrowError, "does not fit into the type 'c'"), (i.cast("uint32"), bw.BarrowError, "does not fit"), (col("us").cast("timestamp[ns]"), bw.BarrowError, "does not fit|more than int64"),
                          (col("x").cast("int64"), TypeError, "cannot become"), (col("dec").cast("int64"), TypeError, "cannot become"), (col("us").cast(pa.timestamp("us", "UTC")), TypeError, "cannot become"),
                          (col("text").cast("int64"), TypeError, "cannot become"), (i.cast("string"), TypeError, "cannot become"), (i.cast("uint64"), bw.BarrowError, "cannot become one of type 'L'"), (col("time").cast("date32"), TypeError, "cannot become")):
        with pytest.raises(error, match=why):
            f.query(bw.count(), group_by=x)


def test_whole_numbers(data):
    """// and % round down as in Python, also for the smallest and the largest numbers."""
    _, _, table = data
    i, big = table["i"].to_pylist(), table["big"].to_pylist()
    for n in (1, 2, 3, 7, 60, 1000, 10**9 + 7, 2**62, 2**63 - 1):
        a, b, c, d = each(data, col("i") // n, col("i") % n, col("big") // n, col("big") % n)
        assert a.to_pylist() == [v if v is None else v // n for v in i] and b.to_pylist() == [v if v is None else v % n for v in i]
        assert c.to_pylist() == [v // n for v in big] and d.to_pylist() == [v % n for v in big]
    a, b, c = each(data, col("i") * 3 - col("i") * col("i"), 5 - col("i"), -col("big"))
    assert a.to_pylist() == [v if v is None else v * 3 - v * v for v in i] and b.to_pylist() == [v if v is None else 5 - v for v in i] and c.to_pylist() == [-v for v in big]
    assert a.type == b.type == c.type == pa.int64()
    assert data[0].query(bw.sum(col("i") * 1.5)).column(0)[0].as_py() == sum(v for v in i if v is not None) * 1.5


def test_text(data):
    _, _, table = data
    text = table["text"].to_pylist()
    a, b, c, e = each(data, col("text").length(), col("text").byte_length(), when(col("b") == True, col("text")).otherwise("ü").length(),  # noqa: E712
                      when(col("i") > 0, "yes").when(col("i") < 0, col("text")).otherwise("nothing at all"))
    assert a.to_pylist() == [v if v is None else len(v) for v in text] and b.to_pylist() == [v if v is None else len(v.encode()) for v in text]
    assert c.to_pylist() == [(v if v is None else len(v)) if x else 1 for v, x in zip(text, table["b"].to_pylist())]
    assert e.type == pa.string() and e.to_pylist() == ["nothing at all" if x is None or x == 0 else "yes" if x > 0 else v for v, x in zip(text, table["i"].to_pylist())]


def test_when(data):
    """Constants take the type of their neighbours, and without `otherwise` the rest is null."""
    _, _, table = data
    c, chosen = col("i") > 0, [v is not None and v > 0 for v in table["i"].to_pylist()]
    day, moment = dt.date(2000, 2, 29), dt.datetime(1999, 12, 31, 23, 59, 59)
    cases = [(col("day"), day, day), (col("us"), moment, moment), (col("ms"), day, dt.datetime(2000, 2, 29)), (col("s"), np.datetime64("2000-02-29T01"), dt.datetime(2000, 2, 29, 1)), (col("time"), dt.time(1, 2), dt.time(1, 2)),
             (col("i"), 7, 7), (col("x"), 7, 7.0), (col("dec"), D("1.5"), D("1.50")), (col("i"), 0.5, 0.5), (col("b"), True, True), (col("text"), "é", "é"), (col("day"), None, None)]
    for x, given, value in cases:
        a, b, d = each(data, when(c, x).otherwise(given), when(c, given).otherwise(x), when(c, x))
        column = table[x.name].to_pylist()
        assert a.to_pylist() == [v if y else value for v, y in zip(column, chosen)], x
        assert b.to_pylist() == [value if y else v for v, y in zip(column, chosen)], x
        assert d.type == table[x.name].type and d.to_pylist() == [v if y else None for v, y in zip(column, chosen)], x
    a, b, d, e = each(data, when(c, day), when(c, 1).when(~c, 2), when(c, when(col("b") == True, 1).otherwise(2)).otherwise(3), when(c, True).otherwise(False))  # noqa: E712
    assert (a.type, b.type, d.type, e.type) == (pa.date32(), pa.int64(), pa.int64(), pa.bool_()) and e.to_pylist() == chosen
    raw = each(data, when(c, col("raw")).otherwise("a"))[0]             # a constant goes with text and with binary data
    assert raw.type == pa.binary() and raw.to_pylist() == [b"x" if y else b"a" for y in chosen]
    assert d.to_pylist() == [(1 if x else 2) if y else 3 for x, y in zip(table["b"].to_pylist(), chosen)]
    # An error counts only for the rows that choose it.
    assert data[0].query(bw.sum(when(col("big").between(-10, 10), col("big") * col("big")).otherwise(1))).column(0)[0].as_py() >= N
    f = data[0]
    for x, error, why in ((when(c, col("text")).otherwise(1), bw.BarrowError, "between a string and a number"), (when(c, col("day")).otherwise(col("us")), bw.BarrowError, "between a value of type"),
                          (when(c, col("s")).otherwise(dt.datetime(2000, 1, 1, 0, 0, 0, 5)), ValueError, "is not a value of type"), (when(c, col("us")).otherwise(dt.datetime(2000, 1, 1, tzinfo=dt.timezone.utc)), ValueError, "time zone"),
                          (when(c, col("day")).otherwise(5), bw.BarrowError, "between a value of type"),
                          (when(c, col("raw")).otherwise(col("text")), bw.BarrowError, "between text and binary")):
        with pytest.raises(error, match=why):
            f.query(bw.count(), group_by=x)


def test_comparisons(data):
    """Of columns, and of values that are calculated: in queries, scans, top and `when`."""
    f, con, _ = data
    i, x, day, us, text, c = col("i"), col("x"), col("day"), col("us"), col("text"), col("i") * 2 + 1
    for where, sql in (
            (i < x, "i < x"), (~(i < x), "NOT i < x"), (i * 2 >= x + 1, "i * 2 >= x + 1"), (col("dec") > i, "dec > i"), (col("dec") * col("dec") <= col("big"), "dec::DECIMAL(18,2) * dec <= big"),
            (c == 5, "i * 2 + 1 = 5"), (c != 5, "i * 2 + 1 <> 5"), (5 < c, "5 < i * 2 + 1"), (c.between(-3, 99), "i * 2 + 1 BETWEEN -3 AND 99"), (c.isin([1, 3, 2001]), "i * 2 + 1 IN (1, 3, 2001)"), (~c.isin([1, 3]), "i * 2 + 1 NOT IN (1, 3)"),
            (text.length() == i % 5, "length(text) = (i % 5 + 5) % 5"), (text.length() > 2, "length(text) > 2"), (us.year() == day.year(), "year(us) = year(day)"), (us.trunc("month") == dt.datetime(1970, 1, 1), "date_trunc('month', us) = '1970-01-01'"),
            (us.cast(pa.date32()) >= dt.date(1999, 12, 31), "us::DATE >= '1999-12-31'"), (day <= us, "day <= us"), (day == us, "day = us"), (col("ms") < us, "ms < us"), (us.cast(pa.date32()) == day, "us::DATE = day"),
            (text > text, "text > text"), (text == when(i > 0, "é").otherwise("a"), "text = CASE WHEN i > 0 THEN 'é' ELSE 'a' END"), (when(i > x, i).otherwise(x) > 50, "CASE WHEN i > x THEN i ELSE x END > 50"),
            ((i < x) & (col("b") == True) | (day.month() == 2), "i < x AND b OR month(day) = 2"), ((i > 0) & ~((i < x) | (text.length() == 2)), "i > 0 AND NOT (i < x OR length(text) = 2)")):  # noqa: E712
        want = [v for v, in con.sql(f"SELECT id FROM t WHERE {sql} ORDER BY id").fetchall()]
        assert f.scan("id", where).to_arrow()["id"].to_pylist() == want, sql
        assert f.query(bw.count(), where).column(0).to_pylist() == [len(want)] and f.top(7, "id", where=where)["id"].to_pylist() == want[:7], sql
        assert f.query(bw.sum(when(where, 1).otherwise(0))).column(0).to_pylist() == [len(want)], sql
        assert f.query(bw.count(), where, threads=1, late=False).column(0).to_pylist() == [len(want)], sql
    # as a key it is true, false or null
    for where, sql in ((i < x, "i < x"), (~(i < x), "NOT i < x"), (c == 5, "i * 2 + 1 = 5")):
        assert f.query(bw.count(), group_by=where).to_pydict() == {"expr": [False, True, None], "count": [n for n, in con.sql(f"SELECT count(*) FROM t GROUP BY {sql} ORDER BY {sql} NULLS LAST").fetchall()]}


def test_comparisons_of_the_same_columns(data):
    """Those that AND or OR joins become one test. Nulls, NOT, and parts that read other columns change nothing."""
    f, con, _ = data
    n, i, x = col("text").length(), col("i"), col("x")
    for where, sql in (
            ((n == 0) | (n == 2) | (n == 4), "length(text) IN (0, 2, 4)"), ((n > 0) & (n < 4) & ~(n == 2), "length(text) > 0 AND length(text) < 4 AND length(text) <> 2"),
            (~((n == 0) | (n == 2)), "NOT (length(text) = 0 OR length(text) = 2)"), (~((n > 0) & (n < 3)), "NOT (length(text) > 0 AND length(text) < 3)"),
            ((n == 1) | (i < x) | (n == 3) | ~(i < x + 50), "length(text) = 1 OR i < x OR length(text) = 3 OR NOT i < x + 50"),
            ((n == 1) | (i + 1 < x) & (n > 2) & (i * 2 > x) & (i > 0), "length(text) = 1 OR i + 1 < x AND length(text) > 2 AND i * 2 > x AND i > 0"),
            (n.isin(range(20)), "length(text) < 20"), ((i < x) & (x > i), "i < x"), ((i < x) | (x <= i), "i IS NOT NULL")):
        want = [v for v, in con.sql(f"SELECT id FROM t WHERE {sql} ORDER BY id").fetchall()]
        for threads in (0, 1):
            assert f.scan("id", where, threads=threads).to_arrow()["id"].to_pylist() == want, sql
        assert f.query(bw.sum(when(where, 1).otherwise(0))).column(0).to_pylist() == [len(want)], sql
    # a test that may fail sees only the rows that the others leave, also when it is inside of a `when`
    big = col("big")
    for part in (big * 2**40 > 0, when(big * 2**40 > 0, 1).otherwise(0) == 1):
        assert f.query(bw.count(), (abs_less(big, 2**22)) & part).column(0)[0].as_py() == sum(0 < v < 2**22 for v in data[2]["big"].to_pylist())
        with pytest.raises(bw.BarrowError, match="more than int64"):
            f.query(bw.count(), (big * 4 > 0) | part)


def abs_less(x, n: int):
    return (x + 0.0 < float(n)) & (x + 0.0 > float(-n))


def test_nulls_of_values(data):
    f, con, _ = data
    i, text = col("i"), col("text")
    for value, sql in ((i + col("x"), "i + x"), (text.length() * i, "length(text) * i"), (when(i > 0, text), "CASE WHEN i > 0 THEN text END"), (when(i > 0, i + 1).otherwise(col("id")), "CASE WHEN i > 0 THEN i + 1 ELSE id END"), (col("us").year(), "year(us)")):
        null, = con.sql(f"SELECT count(*) FROM t WHERE ({sql}) IS NULL").fetchall()[0]
        for where, want in ((value.is_null(), null), (value.not_null(), N - null), (~value.is_null(), N - null), (~value.not_null(), null), (value.is_null() | (col("id") < 0), null),
                            (value.isin([]), 0), (~value.isin([]), N - null)):
            assert f.query(bw.count(), where).column(0).to_pylist() == [want], sql
    with pytest.raises(bw.BarrowError, match="more than int64"):        # not "it has a value", as the value is not known
        f.query(bw.count(), (col("big") * 4).not_null())
    value = i
    for _ in range(25):                     # each level has the one before it once
        value = when(value.is_null(), col("id")).otherwise(i)
    assert f.query(bw.count(), value.is_null()).column(0).to_pylist() == list(con.sql("SELECT count(*) FROM t WHERE false").fetchall()[0])


def test_nulls_of_values_of_two_tables(tmp_path):
    bw.write_table(pa.table({"a": [1, 2, 3]}), tmp_path / "t.brw")
    bw.write_table(pa.table({"k": [1, 2], "z": [1, 5]}), tmp_path / "z.brw")
    with bw.open(tmp_path / "t.brw") as f, bw.open(tmp_path / "z.brw") as g:
        z = bw.Join(g, ("a", "k"), how="left")
        x = when(z["z"] > 1, col("a"))
        assert [f.query(bw.count(), c, join=z).column(0)[0].as_py() for c in (x == 2, x.is_null(), x.not_null(), (x + z["z"]).is_null(), (col("a") + z["z"]).not_null())] == [1, 2, 1, 2, 2]


def test_conditions_as_values(data):
    """A condition is a value, so a column can be compared with it."""
    f, con, _ = data
    b, c = col("b"), col("i") < col("x")
    for where, sql in ((b == c, "b = (i < x)"), (b != c, "b <> (i < x)"), (c == b, "b = (i < x)"), (b.isin([c, True]), "b IN ((i < x), true)"), (b.between(False, c), "b <= (i < x)")):
        assert f.query(bw.count(), where).column(0).to_pylist() == list(con.sql(f"SELECT count(*) FROM t WHERE {sql}").fetchall()[0]), sql


def test_comparisons_of_time_zones(tmp_path):
    """The zone is how a time is shown, and not when it is."""
    times = [dt.datetime(2020, m, 1, tzinfo=dt.timezone.utc) for m in (1, 6, 9)]
    table = pa.table({"u": pa.array(times, pa.timestamp("us", "UTC")), "p": pa.array(times[::-1], pa.timestamp("us", "Europe/Paris")), "ms": pa.array(times, pa.timestamp("ms", "Asia/Tokyo")), "local": pa.array([t.replace(tzinfo=None) for t in times], pa.timestamp("us")),
                      "name": ["a", "b", "c"]})
    bw.write_table(table, tmp_path / "t.brw")
    with bw.open(tmp_path / "t.brw") as f:
        assert [f.query(bw.count(), w).column(0)[0].as_py() for w in (col("u") < col("p"), col("u") == col("p"), col("u") == col("ms"), col("ms") >= col("p"))] == [1, 1, 3, 2]
        with pytest.raises(bw.BarrowError, match="a comparison"):
            f.query(bw.count(), col("u") == col("local"))
        for on in ("u", ["u", "name"], ["name", "u"]):          # alone, and with text, which makes the key a hash
            assert f.query(bw.count(), join=bw.Join(f, [(x, x.replace("u", "p")) for x in on] if isinstance(on, list) else ("u", "p"))).column(0).to_pylist() == [1 if isinstance(on, list) else 3]


def test_conditions_deep_in_both_ways(data):
    """32 levels of `when`, each with conditions that are 95 deep, on threads with a stack of their own."""
    f, _, _ = data
    value = col("i") + 0
    for k in range(32):
        c = value > col("x")
        for n in range(47):
            c = (c | (col("id") == n * 7 + k)) & (col("id") != n * 31 + k)
        value = when(c, col("i")).otherwise(col("x"))
    want = f.query(bw.sum(value), threads=1)
    assert f.query(bw.sum(value), threads=8).num_rows == want.num_rows == 1


def test_conditions_deep_inside_of_others(data):
    """Each level of `when` in a condition in a `when` needs some stack of a thread, so there is a limit."""
    f, _, _ = data
    def chain(n: int):
        value = col("i") + 0
        for _ in range(n):
            value = when(value > col("x"), col("i")).otherwise(col("x"))
        return value
    assert f.query(bw.sum(chain(30))) is not None
    for where in (None, chain(60) > 0):
        with pytest.raises(bw.BarrowError, match="more than 32 deep"):
            f.query(bw.sum(chain(60)), where)


def test_constants_outlive_the_scan(tmp_path):
    """A stream still compares with a string when nobody else has it."""
    n, long = 50_000, "a constant of more than twelve bytes "
    bw.write_table(pa.table({"k": [i % 2 for i in range(n)], "s": ["x"] * n, "u": [long + "1"] * n, "id": range(n)}), tmp_path / "t.brw", rg_rows=1024)
    with bw.open(tmp_path / "t.brw") as f:
        stream = pa.RecordBatchReader.from_stream(f.scan(["id"], where=when(col("k") == 1, col("s")).otherwise(long + str(1)) == col("u"), threads=1))
        junk = [("#" * len(long) + str(i % 10)).encode() for i in range(100_000)]
        assert stream.read_all().num_rows == n // 2 and junk


def test_comparisons_of_floats(tmp_path):
    """NaN satisfies only <>, as in numpy. To `bw.sql` it is the largest number, as in DuckDB."""
    nan, inf = float("nan"), float("inf")
    a, b = (np.array(v) for v in zip(*((v, w) for v in (nan, 1.0, -0.0, inf, 2**53 + 0.0) for w in (nan, 0.0, 1.0, inf))))
    bw.write_table(pa.table({"a": a, "b": b, "f": a.astype("f4"), "n": pa.array([2**53 + 1] * len(a))}), tmp_path / "t.brw")
    with bw.open(tmp_path / "t.brw") as f:
        for name, other in (("b", b), ("f", a.astype("f4"))):
            for op in ("__lt__", "__le__", "__gt__", "__ge__", "__eq__", "__ne__"):
                with np.errstate(invalid="ignore"):
                    hits = getattr(a, op)(other)
                where = getattr(col("a"), op)(col(name))
                assert [f.query(bw.count(), w).column(0)[0].as_py() for w in (where, ~where)] == [hits.sum(), (~hits).sum()], (op, name)
        for op in ("<", "<=", ">", ">=", "=", "<>"):
            text = f"SELECT count(*) FROM t WHERE a {op} b"
            source = f.scan().to_arrow()  # noqa: F841
            assert bw.sql(text, t=f, engine="barrow").column(0).to_pylist() == [duckdb.sql(text.replace(" t ", " source ")).fetchall()[0][0]], op
        assert f.query(bw.count(), col("n") > 2**53).column(0)[0].as_py() == len(a)         # as int64, and with a float as float64
        assert f.query(bw.count(), col("n") > col("b")).column(0)[0].as_py() == (b < 2**53).sum()


def test_comparisons_of_large_numbers(tmp_path):
    """They are exact: also for unsigned numbers beyond int64, and where a common scale needs more than 64 bits."""
    u, i = [0, 5, 2**63 - 1, 2**63, 2**64 - 1, None], [-1, 5, 2**63 - 1, 2**62, None, 3]
    dec = [D("92233720368547758.07"), D("-0.01"), D("5.00"), D("0.01"), D("1.00"), None]
    pairs = [(x, y, z) for x in u for y in i for z in dec]
    table = pa.table({"u": pa.array([p[0] for p in pairs], pa.uint64()), "i": [p[1] for p in pairs], "dec": pa.array([p[2] for p in pairs], pa.decimal128(19, 2)), "v": pa.array([p[0] for p in pairs][::-1], pa.uint64())})
    bw.write_table(table, tmp_path / "t.brw")
    rows = table.to_pylist()
    with bw.open(tmp_path / "t.brw") as f:
        for x, y in (("u", "i"), ("i", "u"), ("u", "v"), ("u", "dec"), ("dec", "u"), ("i", "dec"), ("dec", "i")):
            for op in ("lt", "le", "gt", "ge", "eq", "ne"):
                want = sum(r[x] is not None and r[y] is not None and getattr(operator, op)(r[x], r[y]) for r in rows)
                assert f.query(bw.count(), getattr(operator, op)(col(x), col(y))).column(0)[0].as_py() == want, (x, op, y)
        for wrong in (col("u") + 1 > col("i"), col("u").cast("int64") > col("i"), col("i") * 3 > col("v")):       # but what is calculated has to fit
            with pytest.raises(bw.BarrowError, match="does not fit|more than int64"):
                f.query(bw.count(), wrong)


def test_conditions_as_keys(data):
    """True, false, or null as in SQL."""
    f, con, _ = data
    for c, sql in ((col("i") > 5, "i > 5"), (~(col("i") > 5), "NOT i > 5"), ((col("i") > 5) | (col("x") > 0), "i > 5 OR x > 0"), (col("text").contains("é"), "contains(text, 'é')"), (col("i").is_null(), "i IS NULL")):
        got = f.query([bw.count(), bw.sum("x")], group_by=[c])
        assert got.schema.names == ["expr", "count", "sum_x"] and got.schema.types[0] == pa.bool_()
        assert f.query([bw.count(), bw.sum("x")], group_by=c.alias("k")).rename_columns(got.schema.names) == got
        want = con.sql(f"SELECT {sql} AS k, count(*), sum(x) FROM t GROUP BY 1 ORDER BY 1 NULLS LAST").fetchall()
        assert [(k, n, pytest.approx(s)) for k, n, s in want] == list(zip(*(c.to_pylist() for c in got.columns)))


def test_groups(data):
    """With conditions, threads, an order and a limit, and without each idea of the engine."""
    f, con, _ = data
    keys = [col("us").trunc("day").alias("day"), when(col("i") > 0, col("text")).otherwise("").alias("t")]
    for threads in (1, 2, 8):
        for off in ({}, {"zonemap": False}, {"pushdown": False}, {"late": False}, {"dict_group": False}):
            for where, sql in ((None, "true"), (col("x") > 50, "x > 50"), (col("id") < 10, "id < 10")):
                got = f.query([bw.count(), bw.sum(col("i") + 1), bw.max(col("text").length()), bw.count_distinct(col("i") % 10)], where, keys, order_by=1, descending=True, limit=300, threads=threads, **off)
                assert got.schema.names == ["day", "t", "count", "sum_expr", "max_expr", "count_distinct_expr"]
                want = con.sql(f"""SELECT date_trunc('day', us) AS day, CASE WHEN i > 0 THEN text ELSE '' END AS t, count(*), sum(i + 1)::BIGINT AS s, max(length(text)), count(DISTINCT i % 10 + 10 * (i % 10 < 0)::INT)
                                   FROM t WHERE {sql} GROUP BY 1, 2 ORDER BY s DESC NULLS LAST, 1 NULLS LAST, 2 NULLS LAST LIMIT 300""").to_arrow_table()
                assert [c.to_pylist() for c in got.columns] == [c.to_pylist() for c in want.columns], (threads, off, sql)
    # Groups of what only few row groups have
    assert f.query(bw.count(), col("id").between(5, 9), col("id") // 2).to_pydict() == {"expr": [2, 3, 4], "count": [1, 2, 2]}


def test_names(data):
    f, _, _ = data
    out = f.query([bw.sum(col("i").alias("n")), bw.sum(col("i") + 1), bw.min((col("i") + 1).alias("m")), bw.count()], group_by=[col("b").alias("i"), col("b"), "b", col("i") // 500, (col("i") % 2).alias("odd")])
    assert out.schema.names == ["i", "b", "b_2", "expr", "odd", "sum_n", "sum_expr", "min_m", "count"]
    assert f.query(bw.count(), group_by=(col("i") % 2).alias("odd"), order_by="odd").schema.names == ["odd", "count"]


def test_joined(data, tmp_path):
    f, con, _ = data
    zones = pa.table({"k": np.arange(-1000, 1000, 3), "zone": [f"z{i % 5}" for i in range(667)]})
    bw.write_table(zones, tmp_path / "z.brw")
    con.register("z", zones)
    with bw.open(tmp_path / "z.brw") as z:
        got = f.query([bw.count(), bw.sum(col("i") * 2)], group_by=[bw.dim("zone"), col("us").isoweekday().alias("w")], join=bw.Join(z, ("i", "k"), col("zone") != "z1"))
    want = con.sql("SELECT zone, isodow(us), count(*), sum(i * 2)::BIGINT FROM t JOIN z ON i = k WHERE zone <> 'z1' GROUP BY 1, 2 ORDER BY 1, 2 NULLS LAST").fetchall()
    assert list(zip(*(c.to_pylist() for c in got.columns))) == want


def test_length_of_binary_data(tmp_path):
    """It has bytes and no code points."""
    raw = ["é".encode(), b"\xff\xfe\x80", b"", None]
    bw.write_table(pa.table({"i": range(4), "raw": pa.array(raw, pa.binary())}), tmp_path / "r.brw")
    with bw.open(tmp_path / "r.brw") as f:
        assert f.query([bw.max(col("raw").length()), bw.max(col("raw").byte_length())], group_by="i", order_by="i").columns[1].to_pylist() == [2, 3, 0, None]


def test_times_of_numpy(data):
    """In all units that numpy has, and as the constants of Python."""
    _, _, table = data
    i = table["i"].to_pylist()
    day = dt.date(2021, 3, 1)
    for x in (np.datetime64("2021-03"), np.datetime64("2021-03-01"), np.datetime64("2021-03-01", "ns"), np.datetime64("2021-03-01T00", "h"), day):
        a, b = each(data, when(col("i") > 0, x).otherwise(col("day")), when(col("i") > 0, x).otherwise(col("us")))
        assert a.type == pa.date32() and b.type == pa.timestamp("us")
        for got, column in ((a, table["day"]), (b, table["us"])):
            first = pa.scalar(day, got.type).value if got.type == pa.date32() else pa.scalar(dt.datetime(2021, 3, 1), got.type).value
            whole = pa.int32() if got.type == pa.date32() else pa.int64()
            assert got.cast(whole).to_pylist() == [first if v is not None and v > 0 else w for v, w in zip(i, column.cast(whole).to_pylist())]
    v, = each(data, when(col("i") > 0, np.datetime64("2021-03")))
    assert v.type == pa.date32() and set(v.to_pylist()) == {day, None}
    for x in (np.timedelta64(3, "D"), np.timedelta64(72, "h"), np.timedelta64(3 * 1440, "m"), dt.timedelta(3)):
        v, = each(data, when(col("i") > 0, x))
        assert pa.types.is_duration(v.type) and set(v.to_pylist()) == {dt.timedelta(3), None}
    for x in (np.datetime64("NaT", "us"), np.array(["NaT"], "m8[s]")[0], np.datetime64("NaT", "D")):
        with pytest.raises(ValueError, match="a constant is NaT"):
            when(col("i") > 0, x)


def test_many_cases(data):
    _, _, table = data
    x = when(col("i") == -1000, 0)
    for v in range(-999, 1000):
        x = x.when(col("i") == v, v + 1000)
    got, short = each(data, x.otherwise(-1), when(col("i") > 0, "a").otherwise(None))
    assert got.to_pylist() == [-1 if v is None else v + 1000 for v in table["i"].to_pylist()]
    assert short.type == pa.string()
    inner = when(col("i") > 500, "large").otherwise(when(col("i") > 0, None).otherwise("small"))       # constants inside of constants
    assert each(data, inner)[0].to_pylist() == ["small" if v is None or v <= 0 else "large" if v > 500 else None for v in table["i"].to_pylist()]


def test_cases_inside_of_cases(data):
    """The one that is deeper is calculated first, so the depth has no limit on either side."""
    f, _, table = data
    x = table["i"].to_pylist()
    then, rest, both = col("i"), col("i"), col("i")
    for k in range(300):
        then, rest = when(col("i") > k, then).otherwise(-k), when(col("i") <= k, -k).otherwise(rest)
    for k in range(5):
        both = when(col("i") > k * 100, both).otherwise(both * 2)
    a, b, c = each(data, then, rest, both)

    def deep(v, k=4):
        return v if k < 0 else deep(v, k - 1) if v > k * 100 else 2 * deep(v, k - 1)

    assert a.to_pylist() == [then_of(v) for v in x]
    assert b.to_pylist() == [rest_of(v) for v in x] and [v for v in c.to_pylist() if v is not None] == [deep(v) for v in x if v is not None]
    nested = 1
    for k in range(1200):
        nested = when(col("i") > k, nested)
    assert f.query(bw.count(nested)).column(0)[0].as_py() == 0
    several = f.query(bw.count(), group_by=when(col("i") > 0, when(col("i") > 10, 1)))
    assert sorted(several.column(0).to_pylist(), key=str) == [1, None]


def then_of(v):
    """when(i > 299, when(i > 298, … i …) else -298) else -299: the first test that fails decides, from the outside."""
    return next((-k for k in reversed(range(300)) if v is None or not v > k), v)


def rest_of(v):
    return next((-k for k in reversed(range(300)) if v is not None and v <= k), v)


def test_types_of_chains(data):
    """A chain of constants has the type that holds all of them, in any order."""
    day, moment = dt.date(2020, 1, 2), dt.datetime(2020, 1, 2, 3, 4, 5)
    midnight = dt.datetime(2020, 1, 2)
    i = data[2]["i"].to_pylist()
    for a, b in ((day, moment), (moment, day)):
        for x in (when(col("i") > 0, a).otherwise(b), when(col("i") > 0, a).when(col("i") <= 0, b).otherwise(b)):
            got, = each(data, x)
            first, second = (midnight if v is day else v for v in (a, b))
            assert got.type == pa.timestamp("us") and got.to_pylist() == [first if v is not None and v > 0 else second for v in i]
    got, = each(data, when(col("i") > 0, np.timedelta64(5, "s")).otherwise(dt.timedelta(microseconds=5)))
    assert got.type == pa.duration("us") and set(got.to_pylist()) == {dt.timedelta(seconds=5), dt.timedelta(microseconds=5)}


def test_constants_that_do_not_fit(data):
    f, _, _ = data
    for x, column in ((dt.datetime(2300, 1, 1), "ns"), (dt.date(1, 1, 1), "ns"), (np.datetime64("400000-01-01"), "us")):
        with pytest.raises(ValueError, match="is not a value of type"):
            f.query(bw.min(when(col("i") > 2, col(column)).otherwise(x)))
    exact = pa.scalar(1_600_000_000_000_000_005, pa.timestamp("ns"))              # Python has no nanoseconds
    got = f.query(bw.count(), group_by=when(col("i") > 0, exact)).column(0)
    assert set(got.cast(pa.int64()).to_pylist()) == {exact.value, None}
    assert f.query(bw.count(), col("ns") == exact).column(0)[0].as_py() == 0 and f.query(bw.count(), col("ns") != exact).column(0)[0].as_py() > 0


def test_constants_with_nanoseconds(tmp_path):
    """Python has no nanoseconds, and numpy has no time zones and no times of day. So these stay scalars of pyarrow, more or less."""
    moments, times = pa.array([7000000001, 7000000002, None, 7000001000, -5]), pa.array([1, 2, None, 3000, 5])
    bw.write_table(pa.table({"i": range(5), "z": moments.cast(pa.timestamp("ns", "UTC")), "t": times.cast(pa.time64("ns"))}), tmp_path / "ns.brw")
    with bw.open(tmp_path / "ns.brw") as f:
        def rows(where):
            return f.scan(["i"], where).to_arrow()["i"].to_pylist()

        for name, values, x in (("z", moments, 7000000001), ("z", moments, 7000001000), ("t", times, 2), ("t", times, 3000)):
            x = pa.scalar(x).cast(f.schema.field(name).type)
            for op in ("eq", "ne", "lt", "le", "gt", "ge"):
                test = getattr(operator, op)
                assert rows(test(col(name), x)) == [i for i, v in enumerate(values.to_pylist()) if v is not None and test(v, x.value)]
            assert rows(col(name).isin([x])) == rows(col(name).between(x, x)) == rows(col(name) == x)
            chosen = pickle.loads(pickle.dumps(when(col("i") > 2, x).otherwise(col(name))))
            got = f.query(bw.max(chosen).alias("v"), group_by="i", order_by="i")["v"]
            assert got.type == x.type and got.cast(pa.int64()).to_pylist() == [x.value if i > 2 else v for i, v in enumerate(values.to_pylist())]
            assert f.query(bw.max(when(col("i") > 2, x))).column(0)[0] == x           # the type does not depend on the value
        z, t = (pa.scalar(1).cast(f.schema.field(x).type) for x in "zt")
        for name, x in (("z", t), ("t", z), ("i", z), ("i", t), ("z", pa.scalar(1).cast(pa.timestamp("ns")))):
            with pytest.raises((TypeError, ValueError), match=f"column '{name}'.*(1 ns as |datetime64)"):
                rows(col(name) == x)
        with pytest.raises(TypeError, match="an expression has columns and numbers"):
            col("i") + z


def test_copies(data):
    f, _, _ = data
    for x in (when(col("i") > 1, "x"), when(col("i") > 1, "x").when(col("i") < 0, col("text")).otherwise("y"), col("us").year() + 1):
        want = f.query(bw.count(), group_by=x)
        for y in (copy.copy(x), copy.deepcopy(x), pickle.loads(pickle.dumps(x))):
            assert f.query(bw.count(), group_by=y).equals(want)
        assert f.query(pickle.loads(pickle.dumps(bw.min(x)))).equals(f.query(bw.min(x)))


def test_a_column_without_type(tmp_path):
    """A column of nulls goes with any other value."""
    bw.write_table(pa.table({"i": range(3), "none": pa.nulls(3), "text": ["a", "b", "c"]}), tmp_path / "n.brw")
    with bw.open(tmp_path / "n.brw") as f:
        for value, want in ((col("text"), ["a", "b"]), ("x", ["x", "x"]), (col("i"), [0, 1]), (dt.date(2020, 1, 1), [dt.date(2020, 1, 1)] * 2)):
            assert f.query(bw.min(when(col("i") > 1, col("none")).otherwise(value)), group_by="i", order_by="i").column(1).to_pylist() == [*want, None]
        assert [c.to_pylist() for c in f.query([bw.count(col("none").length()), bw.sum(col("none") + 1)]).columns] == [[0], [None]]
        assert f.describe("i", 0) == f.describe("i")[0]
        for wrong in (1, -1, 2**32):
            with pytest.raises(IndexError, match="the file has 1"):
                f.describe("i", wrong)


def test_errors_name_their_cause(data):
    """Only rows that need the value count, and the message says what is wrong with them."""
    f, _, _ = data
    big = col("big")
    for why, value in (("does not fit into the type 'c'", big.cast("int8")), ("more than int64", big * 4), ("the calendar of a year that is more than 3 billion years away", big.cast("timestamp[s]").year()),
                       ("does not fit into the type 'c'", (col("i") * 2).cast("int8")), ("more than int64", (big * 4).cast("int8")),
                       ("does not fit into the type 'c'", col("i").cast("int8") * 10**16), ("into the type of one of its steps", big.cast("int16").cast("int8"))):
        with pytest.raises(bw.BarrowError, match=why):
            f.query(bw.max(value))


def test_wrong_expressions(data):
    f, _, _ = data
    i = col("i")
    for error, why, call in (
            (ValueError, "a positive constant, not 0", lambda: i // 0), (ValueError, "fits into int64", lambda: i // 2**63), (ValueError, "fits into int64", lambda: i % 2**64),
            (TypeError, "cast takes a type of pyarrow", lambda: i.cast(int)), (TypeError, "cast takes a type of pyarrow", lambda: i.cast(None)), (TypeError, "no values of type dictionary", lambda: i.cast(pa.dictionary(pa.int32(), pa.string()))), (ValueError, "not -2", lambda: i % -2), (TypeError, "integer", lambda: i // 2.5), (TypeError, "a constant on the right", lambda: i // i),
            (ValueError, "the unit is 'fortnight'; it can be year", lambda: col("us").trunc("fortnight")), (TypeError, "when takes a condition", lambda: when(True, 1)), (TypeError, "when takes a condition", lambda: when(i > 1, 1).when(i, 2)),
            (TypeError, "isin takes a list of values, not 'ab'", lambda: (i + 1).isin("ab")), (TypeError, "isin takes a list of values, not 'ab'", lambda: i.isin("ab")),
            (TypeError, "an expression has columns and numbers", lambda: when(i > 1, b"x")), (bw.BarrowError, "a comparison", lambda: f.query(bw.count(), i + 1 > col("text"))), (bw.BarrowError, "a comparison", lambda: f.query(bw.count(), col("day") > col("i"))), (TypeError, "the year of a value of type int32", lambda: f.query(bw.count(), group_by=i.year())),
            (TypeError, "the length of a value of type int32", lambda: f.query(bw.count(), group_by=i.length())), (TypeError, "the day of a value of type time64", lambda: f.query(bw.count(), group_by=col("time").trunc("day"))),
            (bw.BarrowError, "needs an integer", lambda: f.query(bw.count(), group_by=col("x") // 2)), (bw.BarrowError, "not a number", lambda: f.query(bw.sum(col("us") + 1))), (bw.BarrowError, "no column 'nope'", lambda: f.query(bw.count(), group_by=col("nope") // 2)),
            (bw.BarrowError, "more than int64 in some row", lambda: f.query(bw.sum(col("big") * 3))), (ValueError, "too long", lambda: f.query(bw.count(), group_by=weeks(20)))):
        with pytest.raises(error, match=why):
            call()
    assert f.query(bw.sum(col("big") * 3 * 1.0)).column(0)[0].as_py() is not None          # a float is the way out
    assert math.isfinite(f.query(bw.avg(col("big").cast("float64") * 3)).column(0)[0].as_py())


def weeks(n: int):
    """Each part of it needs the one inside several times."""
    x = col("us")
    for _ in range(n):
        x = x.week().cast("timestamp[us]")
    return x
