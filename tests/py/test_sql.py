"""bw.sql gives the values, names and types of DuckDB, whichever of the two answers, and barrow answers what it can."""

import datetime as dt
import functools
import math
import random
import threading
from decimal import Decimal

import duckdb
import pyarrow as pa
import pytest
from hypothesis import given, settings
from hypothesis import strategies as st
from tables import FLOATS, INTS, TEXTS, TIMES

import barrow as bw
import barrow.translate
from barrow import col

UTC = dt.timezone.utc
day, time = dt.date, dt.datetime

# For each column: its type, values that hurt, and constants to compare it with. Sums of these floats are exact, so they do not depend
# on the order of adding.
COLUMNS = {
    "x": (pa.float64(), [1.0, 2.0, -4.0, math.nan, 0.0, -0.0, math.inf, -math.inf, 0.125, 8.0], ["1", "2.5", "0.125", "-4", "0", "0.0", "1e300", "1e400", "'2.0'", "-0.0", "'inf'", "'nan'"]),
    "f": (pa.float32(), [0.5, math.nan, -1.0, 3.0, 16777216.0], ["0.1", "0.5", "3", "2.5", "'0.1'", "16777217"]),
    "y": (pa.float64(), [1.0, 2.0, 3.5, 0.25, -8.0], ["2", "3.5", "-8.0", "0.3"]),
    "i": (pa.int64(), [1, 2, 3, -5, 0, 2**53 + 1, 100, 7], ["2", "2.5", "3.0", "9007199254740993", "9007199254740992.0", "1e2", "-5", "'7'", "100000000000000000000"]),
    "big": (pa.int64(), [2**62, -2**62, 5, 2**63 - 1], ["5", "4611686018427387904", "4611686018427387904.5", "-1", "4.6e18"]),
    "s": (pa.int16(), [1, 2, 3, 30000, -7], ["2", "3.5", "100000", "-7", "1e0"]),
    "u": (pa.uint64(), [0, 1, 2**63 + 5, 2**64 - 1], ["1", "18446744073709551615", "-1", "9223372036854775813", "0.5"]),
    "k": (pa.int32(), list(range(12)), ["3", "5", "11", "2.5"]),
    "d": (pa.decimal128(10, 2), [Decimal(v) for v in ("1.10", "-2.25", "0", "99999.99", "3.00")], ["1.1", "1.10", "-2.25", "1.105", "0", "99999.99", "'3.00'", "1e0"]),
    "d4": (pa.decimal128(12, 4), [Decimal("0.0001"), Decimal("1.5000")], ["1.5", "0.0001", "0.00005"]),
    "name": (pa.string(), ["", "a", "b", "A", "50%", "a_b", "aXb", "axb", "ab", "%", "é", "É", "google.com", "x\\y", "it's", "abc"], ["'a'", "'ab'", "''", "'google.com'", "'é'", "'it''s'"]),
    "g": (pa.string(), ["p", "q", "r", "s"], ["'p'", "'q'", "'zz'"]),
    "b": (pa.bool_(), [True, False], ["true", "false"]),
    "da": (pa.date32(), [day(2020, 1, 1), day(2020, 2, 29), day(1969, 12, 31), day(2021, 7, 4)],
           ["'2020-01-01'", "DATE '2020-02-29'", "'2020-01-01'::timestamp", "'2020-03-31'::date - interval 1 month", "'2021-7-4'"]),
    "ts": (pa.timestamp("us"), [time(2020, 1, 1), time(2020, 1, 1, 12, 30, 0, 5), time(2020, 2, 29, 23, 59, 59), time(1950, 1, 1)],
           ["'2020-01-01'", "TIMESTAMP '2020-01-01 12:30:00.000005'", "DATE '2020-02-29'", "'2020-02-29 23:59:59'"]),
    "ms": (pa.timestamp("ms"), [time(2020, 1, 1), time(2020, 3, 1, 1, 2, 3)], ["'2020-01-01'", "TIMESTAMP '2020-01-01 00:00:00.0005'", "DATE '2020-03-01'"]),
    "tz": (pa.timestamp("us", "UTC"), [time(2020, 1, 1, tzinfo=UTC), time(2020, 7, 1, 12, tzinfo=UTC)], ["'2020-01-01'", "'2020-01-01 00:00:00+00'", "'2020-07-01 14:00:00+02'::timestamptz"]),
}
NUMBERS = ["x", "f", "y", "i", "big", "s", "u", "k", "d", "d4"]
ZONES = pa.table({"k": pa.array([*range(8), 3, None], pa.int64()), "name": ["n0", "n1", "n2", "n3"] * 2 + ["n0", None], "w": [float(i) for i in range(10)]})


def trips(rows: int, seed: int) -> pa.Table:
    r = random.Random(seed)
    return pa.table({name: pa.array([None if r.random() < 0.15 else r.choice(values) for _ in range(rows)], t) for name, (t, values, _) in COLUMNS.items()})


class Both:
    """The tables `trips` and `zones` as barrow files, and as tables of DuckDB, which is the judge."""

    def __init__(self, path, table: pa.Table, rg_rows: int = 1024):
        bw.write_table(table, path / "trips.brw", rg_rows=rg_rows)
        bw.write_table(ZONES, path / "zones.brw")
        self.files = {"trips": bw.open(path / "trips.brw"), "zones": bw.open(path / "zones.brw")}
        self.con = duckdb.connect(config={"threads": 4})
        for name, source in (("trips", table), ("zones", ZONES)):
            self.con.register("source", source)
            coarse = [f.name for f in source.schema if f.type == pa.timestamp("ms")]        # TIMESTAMP in DuckDB: see bw.dataset
            self.con.execute(f"CREATE TABLE {name} AS SELECT * {'REPLACE (' + ', '.join(f'{x}::TIMESTAMP AS {x}' for x in coarse) + ')' if coarse else ''} FROM source")

    def way(self, text: str) -> str:
        said = bw.explain(text, self.files)
        return "both" if said.startswith("barrow makes the groups") else said.split()[0].lower()

    def agree(self, text: str, ordered: bool = True, **options) -> pa.Table:
        got, want = bw.sql(text, self.files, **options), self.con.sql(text).to_arrow_table()
        assert got.schema == want.schema and got.num_rows == want.num_rows, text
        rows, right = (list(zip(*(c.to_pylist() for c in t.columns))) for t in (got, want))
        if not ordered:
            rows, right = sorted(rows, key=place), sorted(right, key=place)
        for a, b in zip(rows, right):
            assert all(map(equal, a, b)), f"{text}\n{self.way(text)} gives {a}, and DuckDB {b}"
        return got


def equal(a, b) -> bool:
    if isinstance(a, float) and isinstance(b, float):       # an average may be rounded in another way
        return a == b or a != a and b != b or math.isclose(a, b, rel_tol=1e-13)
    return a == b


def place(row):
    """To sort rows that have nulls and NaN. Floats are rounded, as `equal` lets their last digits differ, and -0.0 is 0.0."""
    return [(v is None, v != v, "" if v is None or v != v else f"{v + 0.0:.9g}" if isinstance(v, float) else str(v)) for v in row]


@pytest.fixture(scope="module")
def both(tmp_path_factory):
    return Both(tmp_path_factory.mktemp("sql"), trips(5000, 1))


# ---- who answers ----

BARROW = [
    "SELECT count(*) FROM trips",
    "SELECT g, b, count(*), sum(k), avg(y), min(name), max(ts) FROM trips GROUP BY g, b",
    "SELECT sum(k), g FROM trips GROUP BY g ORDER BY 1 DESC, g LIMIT 3",
    "SELECT g, s, count(*) FROM trips GROUP BY ALL ORDER BY count(*) DESC, g, s LIMIT 3 OFFSET 2",
    "SELECT g, count(*) FROM trips GROUP BY g ORDER BY g DESC",
    "SELECT s, g, count(*) FROM trips GROUP BY s, g ORDER BY g, s",
    "SELECT DISTINCT g, b FROM trips",
    "SELECT sum(y * (1 - y / 4)), avg(y + 1), sum(-y), sum(d * (1 - d4)), sum(d * s), avg(d * 2) FROM trips",
    "SELECT count(1), count(k), sum(k::bigint), avg(k::double), min(s::int), avg(u) FROM trips",
    "SELECT k, name FROM trips WHERE y > 1",
    "SELECT * FROM trips WHERE x > 1 AND name LIKE '%a%' AND NOT (g = 'p' OR b)",
    "SELECT name, name, k AS n FROM trips WHERE name LIKE 'a%'",
    "SELECT count(*) FROM trips WHERE year(ts) = 2020 AND ts::date = '2020-01-01' AND date_trunc('month', da) = '2020-01-01'",
    "SELECT count(*) FROM trips WHERE i BETWEEN 1.5 AND 7 OR s NOT BETWEEN 2 AND 3 OR 5 > k OR d = 1.105 OR i = 100000000000000000000.5",
    "SELECT count(*) FROM trips WHERE k + 1 > 5 AND da > DATE '2020-01-01' - INTERVAL 1 YEAR",
    "SELECT count(*) FROM trips WHERE g IS DISTINCT FROM 'p' AND NOT (b IS NOT DISTINCT FROM true)",
    "SELECT z.name, count(*), sum(t.k) FROM trips t JOIN zones z ON t.k = z.k WHERE t.y > 1 AND z.w < 6 GROUP BY z.name",
    "SELECT t.g, max(z.w) FROM trips t, zones z WHERE z.k = t.k GROUP BY t.g",
    "WITH a AS (SELECT k * 2 AS twice, g, y FROM trips WHERE y > 1) SELECT g, count(*) FROM a WHERE y < 3 GROUP BY g",
    "FROM trips SELECT g, count(*) GROUP BY g",
]
BOTH = [
    "SELECT g, count(*) AS n FROM trips GROUP BY g HAVING n > 100 AND min(k) = 0",
    "SELECT g, sum(k) / count(*), round(avg(y), 1), count(*) + 1, coalesce(sum(y), 0) FROM trips GROUP BY g ORDER BY 2 DESC LIMIT 2",
    "SELECT g, count(*) FROM trips GROUP BY g ORDER BY count(*) DESC NULLS FIRST, g DESC",
    "SELECT k, k - 1, 'x', count(*) FROM trips GROUP BY 1, 2, 3 ORDER BY 1",
    "SELECT max(ts) - min(ts) IS NULL, max(k) - min(k), sum(y) > 1 AND min(b) IS NOT NULL FROM trips",
    "SELECT g FROM trips GROUP BY g HAVING g IN ('p', 'q') OR g IS NULL",
    "SELECT sum(d) * 1.1, sum(d) - min(d), -sum(d), sum(s) * 1.5, sum(k) // 3, count(*) % 7, sum(y)::float, max(name) || 'x', upper(min(g)) FROM trips",
]
DUCKDB = {
    "SELECT count(DISTINCT k) FROM trips": "count(DISTINCT)",
    "SELECT k % 3, count(*) FROM trips GROUP BY 1": "a computed key",
    "SELECT count(*) FROM trips WHERE x > y": "> of two columns",
    "SELECT count(*) FROM trips WHERE k % 3 = 1": "= of an expression",
    "SELECT count(*) FROM trips WHERE i = 1e2": "= of an expression",        # not every int64 is a float64
    "SELECT count(*) FROM trips WHERE name LIKE 'a_b'": "LIKE with a pattern inside the text",
    "SELECT count(*) FROM trips WHERE name ILIKE 'a%'": "ILIKE",
    "SELECT count(*) FROM trips WHERE name = 'A' COLLATE NOCASE": "collation|VARCHAR",
    "SELECT k + 1 FROM trips": "computed columns",
    "SELECT k FROM trips ORDER BY k LIMIT 3": "sorted rows",
    "SELECT k FROM trips LIMIT 3": "the first rows",
    "SELECT sum(k * s) FROM trips": "sum of arithmetic on INTEGER",          # DuckDB stops at an int32 that overflows
    "SELECT sum(s * 1.5) FROM trips": "exact arithmetic without a decimal column",
    "SELECT sum(f + 1) FROM trips": "an aggregate of cast",                 # of a FLOAT, which has 24 bits
    "SELECT count(*) FILTER (WHERE k > 3) FROM trips": "BOUND_AGGREGATE with filter",
    "SELECT string_agg(g, ',' ORDER BY g) FROM trips": "the aggregate string_agg",
    "SELECT g, count(*) FROM trips GROUP BY ROLLUP (g)": "GROUPING SETS",
    "SELECT avg(n) FROM (SELECT count(*) AS n FROM trips GROUP BY g)": "groups of groups",
    "SELECT t.g, count(*) FROM trips t LEFT JOIN zones z ON t.k = z.k GROUP BY t.g": "a join of type LEFT",
    "SELECT count(*) FROM trips t JOIN zones z ON t.k = z.k AND t.name = z.name": "a join on several columns",
    "SELECT count(*) FROM trips t, zones z": "a join without a column on each side",
    "SELECT count(*) FROM trips t JOIN zones z ON t.k > z.k": "a join",
    "SELECT sum(t.y), max(z.w) FROM trips t JOIN zones z ON t.k = z.k": "columns of both tables",
    "SELECT count(*) FROM trips t JOIN trips v ON t.k = v.k JOIN zones z ON z.k = t.k": "a join of more than two files",
    "SELECT count(*) FROM trips WHERE k IN (SELECT k FROM zones)": "a join",
    "SELECT row_number() OVER (ORDER BY k), k FROM trips": "WINDOW",
    "SELECT count(*) FROM trips UNION ALL SELECT count(*) FROM zones": "UNION",
    "SELECT DISTINCT ON (g) g, g || 'x' FROM trips": "DISTINCT ON",
    "SELECT 1": "DUMMY SCAN",
    "SELECT count(*) FROM trips WHERE x = 'nan'": "JSONDecodeError",
    "SELECT count(*) FROM trips TABLESAMPLE 100%": "SAMPLE",
}


@pytest.mark.parametrize("way, text", [*(("barrow", x) for x in BARROW), *(("both", x) for x in BOTH), *(("duckdb", x) for x in DUCKDB)])
def test_who_answers(both, way, text):
    assert both.way(text) == way, bw.explain(text, both.files)
    for threads in (0, 1):
        both.agree(text, "ORDER BY" in text and " OVER " not in text, threads=threads)
    if way == "duckdb":
        assert any(part in bw.explain(text, both.files) for part in DUCKDB[text].split("|")), bw.explain(text, both.files)
        with pytest.raises(bw.BarrowError, match="barrow does not answer this query"):
            bw.sql(text, both.files, engine="barrow")
    else:
        assert bw.sql(text, both.files, engine="duckdb").schema == bw.sql(text, both.files, engine="barrow").schema


def test_condition_for_duckdb(both):
    """When DuckDB answers, barrow still tests what DuckDB would not hand over, for tables that the query reads once."""
    def tested(text):
        both.agree(text, False)
        said = bw.explain(text, both.files)
        return said.split("barrow tests the WHERE of ")[1][:-1].split(", ") if "barrow tests" in said else []
    assert tested("SELECT count(DISTINCT k) FROM trips WHERE name LIKE '%a%'") == ["trips"]
    assert tested("SELECT count(DISTINCT k) FROM trips WHERE name LIKE '%a%' AND k % 2 = 1") == ["trips"]
    assert tested("SELECT count(DISTINCT k) FROM trips WHERE name LIKE '%a%' OR k % 2 = 1") == []
    assert tested("SELECT count(DISTINCT k) FROM trips WHERE k = 1") == []            # DuckDB hands this over itself
    assert tested("SELECT t.g, z.w FROM trips t JOIN zones z ON t.k = z.k WHERE t.name LIKE 'a%' AND z.name LIKE '%1'") == ["trips"]
    assert tested("SELECT t.g, z.w FROM trips t LEFT JOIN (FROM zones WHERE name LIKE 'n%') z ON t.k = z.k WHERE t.x > 1") == ["zones"]
    # The other reader of the same table needs all rows.
    for text in ("SELECT count(*) FROM (FROM trips WHERE name LIKE 'a%') a JOIN trips b ON a.k = b.k AND a.g = b.g", "SELECT g FROM trips WHERE name LIKE 'a%' UNION ALL SELECT g FROM trips",
                 "SELECT count(DISTINCT g) FROM trips WHERE name LIKE 'a%' AND k > (SELECT avg(k) FROM trips)", "WITH a AS MATERIALIZED (FROM trips) SELECT count(DISTINCT g) FROM a WHERE name LIKE 'a%' AND k > (SELECT avg(k) FROM a)",
                 "SELECT count(*) FROM (FROM trips LIMIT 50) WHERE name LIKE 'a%'"):
        assert tested(text) == [], text


# ---- the same as DuckDB ----

def test_no_rows(both, tmp_path):
    """Aggregates of nothing are null, and a count of nothing is 0."""
    empty = Both(tmp_path, trips(0, 1))
    for data, where in ((both, "WHERE k = 99"), (both, "WHERE k = 99 AND y > 1"), (empty, "")):
        for text in ("SELECT count(*), count(k), sum(k), sum(y), sum(d), avg(k), avg(d), min(name), max(ts), min(b), max(x) FROM trips {}", "SELECT g, count(*) FROM trips {} GROUP BY g", "SELECT * FROM trips {}",
                     "SELECT coalesce(sum(k), 0) + 1 FROM trips {}", "SELECT DISTINCT tz FROM trips {}", "SELECT count(*) FROM trips t JOIN zones z ON t.k = z.k {}"):
            text = text.format(where.replace("WHERE k", "WHERE t.k") if "zones" in text else where)
            assert data.way(text) in ("barrow", "both")
            data.agree(text, False)


def test_large_sums(both):
    """A sum has 128 bits in DuckDB, and 64 in barrow. DuckDB answers what does not fit."""
    text = "SELECT sum(big), sum(u), sum(i) FROM trips"
    assert both.way(text) == "barrow"           # only the values can tell
    assert abs(both.agree(text)["sum(big)"][0].as_py()) > 2**64
    with pytest.raises(bw.BarrowError, match="barrow does not answer this query: the sum of column 'big' does not fit"):
        bw.sql(text, both.files, engine="barrow")


def test_types_and_names(both):
    """Each column alone: as it is, as a key, and in every aggregate that it has."""
    for x, (t, _, _) in COLUMNS.items():
        for text in (f"SELECT {x} FROM trips", f"SELECT {x.upper()} AS \"New Name\", count(*) FROM trips GROUP BY 1", f"SELECT count({x}), min({x}), max({x}) FROM trips", f"SELECT DISTINCT {x} FROM trips ORDER BY {x} DESC"):
            assert both.way(text) == "barrow", bw.explain(text, both.files)
            both.agree(text, "ORDER BY" in text or "GROUP BY" not in text)
        if x in NUMBERS:
            both.agree(f"SELECT avg({x}), sum({x}), sum({x}) + 1, avg({x}) * 2 FROM trips WHERE {x} < 1000")


def test_every_type(tmp_path):
    """Each type that a file can have, and that DuckDB has too."""
    n = 3000
    types = [*INTS, *FLOATS, *TEXTS, pa.bool_(), *TIMES, pa.decimal128(15, 2), pa.decimal128(38, 6), pa.decimal64(18, 0), pa.decimal32(9, 4), pa.decimal256(40, 2), pa.null()]
    whole = pa.array([None if i % 7 == 0 else i % 100 for i in range(n)], pa.int64())
    source = pa.table([pa.array([None if v is None else str(v) for v in whole.to_pylist()]).cast(t) if t in TEXTS else whole.cast(pa.int32() if t.bit_width == 32 else pa.int64()).cast(t) if t in TIMES
                       else pa.array([None if v is None else v % 2 == 0 for v in whole.to_pylist()]) if t == pa.bool_() else pa.nulls(n) if t == pa.null() else whole.cast(pa.decimal128(38, 0)).cast(t) if pa.types.is_decimal(t) else whole.cast(t)
                       for t in types], names=[f"c{i}" for i in range(len(types))])
    bw.write_table(source, tmp_path / "t.brw", rg_rows=1024)
    file, con, ways = bw.open(tmp_path / "t.brw"), duckdb.connect(), []
    con.register("source", bw.dataset(file))        # DuckDB alone, on the same types
    con.execute("CREATE TABLE t AS FROM source")
    for x, t in zip(source.column_names, types):
        for text in (f"SELECT {x} FROM t", f"SELECT {x}, count(*) FROM t GROUP BY {x} ORDER BY {x}", f"SELECT min({x}), max({x}), count({x}) FROM t", f"SELECT {x}, count(*) + 1 FROM t GROUP BY {x} HAVING count(*) > 1 ORDER BY {x} DESC NULLS FIRST"):
            way = "auto" if bw.explain(text, t=file).startswith("DuckDB") else "barrow"
            got, want = bw.sql(text, t=file, engine=way), con.sql(text).to_arrow_table()
            assert got.equals(want), (t, text, got, want)
            ways.append((t, way))
    assert {t for t, way in ways if way == "auto"} == {pa.date64(), *(t for t in TIMES if pa.types.is_duration(t))}


def test_every_comparison(both):
    """Each column with constants of its own and of other types."""
    for x, (_, _, constants) in COLUMNS.items():
        for c in constants:
            for op in ("=", "<>", "<", "<=", ">", ">=", "IS DISTINCT FROM", "IS NOT DISTINCT FROM"):
                both.agree(f"SELECT count(*), count(*) + 1 FROM trips WHERE {x} {op} {c}")
                both.agree(f"SELECT count(*) FROM trips WHERE NOT ({x} {op} {c} OR k = 3)")


def test_floats_of_32_bits(tmp_path):
    """DuckDB rounds the constant to a FLOAT, so 0.1 is found. Decimals become a FLOAT or a DOUBLE."""
    data = Both(tmp_path, trips(1000, 3).set_column(1, "f", pa.array([0.1, 0.5, None, 16777216.0, math.nan] * 200, pa.float32())))
    for c in ("0.1", "0.1::float", "0.1::double", "'0.1'", "16777217", "16777217::double", "0.5", "1e40", "'inf'"):
        for op in ("=", "<>", "<", "<=", ">", ">=", "IS DISTINCT FROM"):
            data.agree(f"SELECT count(*) FROM trips WHERE f {op} {c}")
            data.agree(f"SELECT count(*) FROM trips WHERE f::double {op} {c}")
        data.agree(f"SELECT count(*) FROM trips WHERE f IN ({c}, 3)")


def test_text_with_quotes(both):
    """Text of the query that comes back in the SQL for what is above the groups."""
    for word in ("it''s", "%", "x\\y", "a; DROP TABLE groups", "é", '"', "{}"):
        both.agree(f"SELECT name, '{word}' AS w, count(*) FROM trips GROUP BY 1, 2 HAVING name <> '{word}' OR name = '{word}' ORDER BY 1")
    for value in ("0.1::double", "'inf'::double", "1e300", "0.1::float", "-7", "1.10", "'2020-01-01 00:00:00.000001'::timestamp", "'2020-01-01 12:00+03'::timestamptz", "DATE '1969-12-31'", "true", "NULL", "9223372036854775807", "''"):
        assert both.way(f"SELECT g, {value} AS v, count(*) FROM trips GROUP BY 1, 2") == "both"
        both.agree(f"SELECT g, {value} AS v, count(*) FROM trips GROUP BY 1, 2 ORDER BY 1")


def test_large_conditions(both):
    """A list of thousands, and more levels of AND and OR than barrow takes."""
    some = ", ".join(map(str, range(5, 5000)))
    assert both.way(f"SELECT count(*) FROM trips WHERE k IN ({some}) OR i NOT IN ({some})") == "barrow"
    both.agree(f"SELECT count(*) FROM trips WHERE k IN ({some}) OR i NOT IN ({some})")
    both.agree(f"SELECT count(*) FROM trips WHERE {' OR '.join(f'(k = {i} AND s > {i})' for i in range(500))}")
    for levels in (90, 99, 100, 101, 150):
        where = "y > 1"
        for i in range(levels):
            where = f"({where}) {'AND' if i % 2 else 'OR'} k {'<>' if i % 2 else '='} {i % 12}"
        both.agree(f"SELECT count(*), sum(k) FROM trips WHERE {where}")
        both.agree(f"SELECT count(DISTINCT k), sum(k) FROM trips WHERE {where}")


def test_keys_with_one_name(both):
    for order in ("1", "2", "2 DESC", "1 DESC, 2", "2, 1", "3 DESC, 1, 2", "3 DESC, 2, 1"):
        both.agree(f"SELECT t.name, z.name, count(*) FROM trips t JOIN zones z ON t.k = z.k GROUP BY 1, 2 ORDER BY {order}{'' if ',' in order else ', 1, 2'}")
        both.agree(f"SELECT z.name, t.name, count(*) FROM zones z JOIN trips t ON t.k = z.k GROUP BY 2, 1 ORDER BY {order}{'' if ',' in order else ', 1, 2'}")
    assert both.way("SELECT t.name, z.name, count(*) FROM trips t JOIN zones z ON t.k = z.k GROUP BY 1, 2 ORDER BY 2, 1") == "barrow"


# ---- random queries ----

ABOVE = ["count(*)", "count({a})", "sum({n})", "avg({n})", "min({a})", "max({a})", "count(DISTINCT {a})", "sum(s + {c})", "sum(y * {c})", "sum(y * (1 - y / 4))", "sum(d * (1 - d4))", "sum(d * 2)", "sum(k * s)", "sum(y / x)",
         "count(1)", "avg(y + 1)", "count(*) + 1", "sum(k) / count(*)", "round(avg(y), 1)", "max(k) - min(k)", "sum(CASE WHEN k > 3 THEN 1 ELSE 0 END)", "count(*) FILTER (WHERE k > 3)", "min(y) IS NULL", "sum(k)::int", "sum(s) * 1.5",
         "sum(s * 1.5)", "sum(d) * 1.1", "sum(d) / count(*)", "sum(d) - min(d)", "round(sum(d), 1)", "coalesce(sum({n}), 0)", "sum(d * s)", "avg(d * 2)", "sum(d + d4)", "abs(min(i))", "sum(d - 1.25)", "greatest(max(k), 3)",
         "sum(x) > 2 AND count(*) > 1", "count(*) % 7", "sum(k) // 3", "-sum(d)", "sum(-y)", "sum(y)::float", "max(ts)::date", "sum(s::double)", "min(k::bigint)", "CAST(avg(k) AS INTEGER)", "max(name) || 'x'", "upper(min(g))"]
PATTERNS = ["'%a%'", "'a%'", "'%b'", "'a_b'", "'%'", "''", "'%oo%'", "'%.%'", "'50\\%' ESCAPE '\\'", "'%$%%' ESCAPE '$'", "'a%b'", "'%é%'", "'%''%'", "'%\\%'", "'a'"]
OTHER_TESTS = ["b", "NOT b", "y + 1 > 3", "i + 1 > 3", "year(ts) = 2020", "ts::date = '2020-01-01'", "date_trunc('month', ts) = '2020-01-01'", "length(name) > 1", "x > y", "k % 2 = 0", "1 = 1", "coalesce(s, 0) > 1", "f > x"]


def condition(r: random.Random, depth: int = 0) -> str:
    kind = r.random()
    if depth < 3 and kind < 0.25:
        return f"({r.choice([' AND ', ' OR ']).join(condition(r, depth + 1) for _ in range(r.randint(2, 3)))})"
    if depth < 3 and kind < 0.33:
        return f"NOT ({condition(r, depth + 1)})"
    x = r.choice(list(COLUMNS))
    constants, name, no, kind = COLUMNS[x][2], r.choice([x, x, x.upper()]), r.choice(["", "NOT "]), r.random()
    if x == "name" and kind < 0.5:
        return f"{name} {no}{r.choice(['LIKE', 'LIKE', 'LIKE', 'ILIKE'])} {r.choice(PATTERNS)}"
    if kind < 0.6:
        return f"{name} {r.choice(['=', '<>', '<', '<=', '>', '>=', 'IS DISTINCT FROM'])} {r.choice(constants)}"
    if kind < 0.7:
        return f"{r.choice(constants)} {r.choice(['<', '>=', '='])} {name}"
    if kind < 0.8:
        return f"{name} {no}BETWEEN {r.choice(constants)} AND {r.choice(constants)}"
    if kind < 0.9:
        return f"{name} {no}IN ({', '.join([*r.sample(constants, min(len(constants), r.randint(1, 3))), *(['NULL'] if r.random() < 0.1 else [])])})"
    return f"{name} IS {no}NULL" if kind < 0.95 else r.choice(OTHER_TESTS)


def aggregate(r: random.Random, i: int) -> str:
    return r.choice(ABOVE).format(a=r.choice(list(COLUMNS)), n=r.choice(NUMBERS), c=r.randint(1, 9)) + r.choice(["", f" AS n{i}", f' AS "Column {i}"'])


def joined(r: random.Random) -> str:
    keys = r.choice([["z.name"], ["t.g"], ["z.name", "t.g"], []])
    aggs = [r.choice(["count(*)", "sum(t.y)", "min(t.da)", "max(z.w)", "sum(t.k)", "avg(t.s)"]) for _ in range(2)]
    where = r.choice(["", " WHERE t.y > 1", " WHERE z.name <> 'n1' AND t.s < 100", " WHERE z.w > 2.0", " WHERE t.y > z.w", " WHERE t.name LIKE '%a%' OR t.k = 3"])
    text = f"SELECT {', '.join(keys + aggs)} FROM trips t {r.choice(['JOIN', 'INNER JOIN', 'LEFT JOIN'])} zones z ON t.k = z.k{where}"
    places = ", ".join(str(i + 1) for i in range(len(keys)))
    return f"{text} GROUP BY {places} ORDER BY {places}" if keys else text


def statement(r: random.Random) -> str:
    """A SELECT. One with a LIMIT has a full order, so that its rows are defined."""
    where, kind = f" WHERE {condition(r)}" if r.random() < 0.75 else "", r.random()
    if kind < 0.12:
        return joined(r)
    if kind < 0.25:
        return f"SELECT {r.choice(['*', 'x, i, name', 'k AS a, g AS B, da', 'x + 1, k', 'name, name', 'DISTINCT g, b', 'DISTINCT name'])} FROM trips{where}"
    keys = r.sample(["g", "name", "k", "b", "da", "ts", "d", "x", "s", "ms", "tz", "f"], r.choice([0, 0, 1, 1, 1, 2]))
    if r.random() < 0.15:
        keys.append(r.choice(["k + 1", "year(ts)", "upper(g)", "1", "date_trunc('month', ts)", "k % 3", "-k"]))
    aggs = [aggregate(r, i) for i in range(r.randint(1, 3))]
    text = f"SELECT {', '.join(keys + aggs)} FROM trips{where}" if kind < 0.9 else f"WITH a AS (SELECT * FROM trips{where}) SELECT {', '.join(keys + aggs)} FROM a"
    having = r.choice([" HAVING count(*) > 100", " HAVING min(k) = 0 AND count(*) > 5", " HAVING sum(y) > 1"]) if r.random() < 0.25 else ""
    if not keys:
        return text + having
    places = [str(i + 1) for i in range(len(keys))]
    text += f" GROUP BY {', '.join(places)}{having}"
    if r.random() < 0.6:
        first = r.choice([[], [""], [" DESC"], [" DESC NULLS FIRST"]])
        text += f" ORDER BY {', '.join([f'{len(keys) + 1}{x}' for x in first] + [x + r.choice(['', '', '', ' DESC', ' NULLS FIRST']) for x in places])}{r.choice(['', ' LIMIT 5', ' LIMIT 3 OFFSET 2', ' LIMIT 0'])}"
    return text


@pytest.fixture(scope="module")
def random_tables(tmp_path_factory):
    return functools.cache(lambda seed: Both(tmp_path_factory.mktemp("random"), trips([300, 3000, 20_000][seed % 3], seed), [1024, 1024, 8192][seed % 3]))


def check(random_tables, r, seed, threads):
    data, text = random_tables(seed), statement(r)
    try:
        data.con.sql(text).fetchall()
    except duckdb.Error as error:           # such as a sum that does not fit
        with pytest.raises(type(error)):
            bw.sql(text, data.files, threads=threads)
        return
    data.agree(text, "ORDER BY" in text, threads=threads)
    if data.way(text) != "duckdb":
        try:
            data.agree(text, "ORDER BY" in text, engine="barrow")
        except bw.BarrowError as error:     # only a number that does not fit may bring DuckDB in later
            assert "does not fit" in str(error), (text, error)


queries = given(r=st.randoms(use_true_random=True), seed=st.integers(0, 5), threads=st.sampled_from([1, 4]))


@settings(max_examples=300, deadline=None)
@queries
def test_random(random_tables, r, seed, threads):
    check(random_tables, r, seed, threads)


@pytest.mark.long
@pytest.mark.parametrize("part", range(4))      # for several processes: test_random_long[2]
@settings(max_examples=2500, deadline=None)
@queries
def test_random_long(random_tables, part, r, seed, threads):
    check(random_tables, r, seed, threads)


# ---- the interface ----

def test_tables(both, tmp_path):
    files, text = both.files, "SELECT count(*) FROM trips"
    paths = {name: f.path for name, f in files.items()}
    assert bw.sql(text, trips=files["trips"]).to_pydict() == bw.sql(text, trips=paths["trips"]).to_pydict() == bw.sql(text, {"trips": bw.dataset(paths["trips"])}).to_pydict() == {"count_star()": [5000]}
    assert bw.sql("SELECT count(*) FROM TRIPS", Trips=files["trips"]).num_rows == 1
    assert bw.sql(f"SELECT count(*) FROM '{paths['trips']}' t JOIN \"{paths['zones']}\" z ON t.k = z.k").equals(bw.sql("SELECT count(*) FROM trips t JOIN zones z ON t.k = z.k", files))
    assert bw.explain(f"SELECT count(*) FROM '{paths['trips']}'") == "barrow answers it."
    # a name that SQL would not take without quotes, and one of a parameter
    assert bw.sql('SELECT count(*) FROM "a ""b"" c", threads', {'a "b" c': files["zones"], "threads": files["zones"]}, threads=1).to_pydict() == {"count_star()": [100]}
    # what is not a file of barrow goes to DuckDB
    other = pa.table({"k": [3], "label": ["three"]})
    assert "other is not a barrow file" in bw.explain("SELECT label, count(*) FROM trips JOIN other USING (k) GROUP BY label", trips=files["trips"], other=other)
    assert bw.sql("SELECT label, count(*) AS n FROM trips JOIN other USING (k) GROUP BY label", trips=files["trips"], other=other).to_pylist() \
        == both.con.sql("SELECT 'three' AS label, count(*) AS n FROM trips WHERE k = 3").to_arrow_table().to_pylist()


def test_a_table_with_a_condition(both):
    """bw.dataset(file, where) has only these rows, whoever answers."""
    some = bw.dataset(both.files["trips"], where=col("name").contains("a"))
    for select, way in (("count(*), sum(k)", "barrow"), ("count(DISTINCT k)", "DuckDB"), ("sum(k) / count(*)", "barrow makes")):
        for where in ("", " AND y > 1", " AND g LIKE 'p%'", " AND k % 2 = 0"):
            text = f"SELECT {select} FROM trips WHERE true{where}"
            assert bw.explain(text, trips=some).startswith(way if where != " AND k % 2 = 0" else "DuckDB")
            assert bw.sql(text, trips=some).to_pylist() == both.con.sql(text.replace("true", "name LIKE '%a%'")).to_arrow_table().to_pylist(), text


def test_names_that_change(tmp_path):
    """DuckDB does not tell x and X apart, so it gets other names, and answers itself."""
    bw.write_table(pa.table({"x": [1, 2], "X": [3, 4]}), tmp_path / "t.brw")
    assert bw.sql("SELECT sum(x), sum(\"X_1\") FROM t", t=tmp_path / "t.brw").to_pylist() == [{"sum(x)": 3, "sum(X_1)": 7}]
    assert "names" in bw.explain("SELECT sum(x) FROM t", t=tmp_path / "t.brw")


def test_errors(both):
    """What is wrong with a query is told by DuckDB, in its words."""
    for error, text in ((duckdb.ParserException, "SELEC 1"), (duckdb.BinderException, "SELECT nothing FROM trips"), (duckdb.CatalogException, "SELECT * FROM nowhere"), (duckdb.BinderException, "SELECT sum(name) FROM trips"),
                        (duckdb.CatalogException, "SELECT * FROM found"), (duckdb.CatalogException, "SELECT * FROM tables"), (duckdb.ConversionException, "SELECT name::int FROM trips")):
        with pytest.raises(error):
            bw.sql(text, both.files)
    for text in ("SELECT nothing FROM trips", "SELECT * FROM nowhere"):
        with pytest.raises(duckdb.Error):
            bw.explain(text, both.files)
    for text in ("CREATE TABLE a AS SELECT 1", "SELECT 1; SELECT 2", "COPY trips TO 'x.csv'", "", "SET threads = 1", "EXPLAIN SELECT 1"):
        with pytest.raises(ValueError, match="sql takes one SELECT"):
            bw.sql(text, both.files)
    with pytest.raises(ValueError, match="engine is 'spark'"):
        bw.sql("SELECT 1", engine="spark")
    with pytest.raises(ValueError, match="two tables have the name"):
        bw.sql("SELECT 1", trips=both.files["trips"], TRIPS=both.files["trips"])
    with pytest.raises(bw.BarrowError):
        bw.sql("SELECT count(*) FROM 'nowhere.brw'")


def test_closed_and_changed_files(tmp_path):
    """A path is opened for one query. The empty tables that DuckDB plans with follow the columns of a file."""
    path = tmp_path / "t.brw"
    for table in (pa.table({"a": [1, 2]}), pa.table({"a": ["x", "y"]}), pa.table({"b": [1.5], "a": [3]})):
        bw.write_table(table, path)
        assert bw.sql("SELECT * FROM t", t=path).equals(table)
        assert bw.sql("SELECT max(a) AS a FROM t", t=path)["a"].to_pylist() == [max(table["a"].to_pylist())]
    file = bw.open(path)
    file.close()
    with pytest.raises(ValueError, match="the file is closed"):
        bw.sql("SELECT count(*) FROM t", t=file)
    with pytest.raises(duckdb.CatalogException):        # the table of an earlier query
        bw.sql("SELECT count(*) FROM t")


def test_a_damaged_file(tmp_path):
    path = tmp_path / "t.brw"
    bw.write_table(pa.table({"a": range(100_000)}), path)
    data = bytearray(path.read_bytes())
    data[len(data) // 2] ^= 1
    path.write_bytes(data)
    for text in ("SELECT sum(a) FROM t", "SELECT count(DISTINCT a) FROM t"):
        with pytest.raises((bw.BarrowError, duckdb.Error), match="checksum"):
            bw.sql(text, t=path)


def test_threads(both):
    """Several threads ask at once, each through connections of its own."""
    texts = [BARROW[1], BOTH[0], next(iter(DUCKDB)), "SELECT k, count(*) FROM trips GROUP BY k ORDER BY k"]
    want, wrong = [sorted(map(str, bw.sql(x, both.files).to_pylist())) for x in texts], []

    def work(i):
        for j in range(20):
            x = (i + j) % len(texts)
            if sorted(map(str, bw.sql(texts[x], both.files, threads=1 + j % 2).to_pylist())) != want[x]:
                wrong.append((i, j))
    workers = [threading.Thread(target=work, args=(i,)) for i in range(6)]
    for w in workers:
        w.start()
    for w in workers:
        w.join()
    assert wrong == []


def test_a_plan_with_news(both, monkeypatch):
    """A later DuckDB may write something new into a plan. Then it answers the query itself."""
    plan = barrow.translate._Query._plan
    text = "SELECT g, sum(y + 1) AS n FROM trips WHERE k > 1 GROUP BY g HAVING count(*) > 5 ORDER BY g LIMIT 3"
    assert both.way(text) == "both"

    def nodes(x):
        if isinstance(x, dict) and "type" in x and not isinstance(x["type"], dict):
            yield x
        for y in x.values() if isinstance(x, dict) else x if isinstance(x, list) else ():
            yield from nodes(y)
    count = len(list(nodes(both.files and plan_of(both, text))))
    assert count > 15
    seen = 0
    for i in range(count):
        def changed(self):
            tree = plan(self)
            list(nodes(tree))[i]["something_new"] = "yes"
            return tree
        monkeypatch.setattr(barrow.translate._Query, "_plan", changed)
        seen += both.way(text) == "duckdb"
        both.agree(text)
    assert seen >= count - 6, seen           # the fields of a type are not looked at


def plan_of(both, text):
    with barrow.translate._Query(text, both.files, {}, 0) as query:
        query._declare()
        return query._plan()
