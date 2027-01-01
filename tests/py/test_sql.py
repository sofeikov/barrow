"""bw.sql gives the values, names and types of DuckDB, whichever of the two answers, and barrow answers what it can."""

import contextlib
import datetime as dt
import functools
import itertools
import math
import os
import random
import re
import subprocess
import sys
import threading
from decimal import Decimal
from pathlib import Path

import duckdb
import numpy as np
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
        rows, right = (list(zip(*((c.cast(pa.int64()) if pa.types.is_timestamp(c.type) and c.type.unit == "ns" else c).to_pylist() for c in t.columns))) for t in (got, want))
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
    "SELECT g FROM trips GROUP BY g HAVING g IN ('p', 'q') OR g IS NULL",
    "SELECT count(*) FROM trips",
    "SELECT g, b, count(*), sum(k), avg(y), min(name), max(ts) FROM trips GROUP BY g, b",
    "SELECT sum(k), g FROM trips GROUP BY g ORDER BY 1 DESC, g LIMIT 3",
    "SELECT g, s, count(*) FROM trips GROUP BY ALL ORDER BY count(*) DESC, g, s LIMIT 3 OFFSET 2",
    "SELECT g, count(*) FROM trips GROUP BY g ORDER BY g DESC",
    "SELECT g, count(*) FROM trips GROUP BY g ORDER BY count(*) DESC NULLS FIRST, g DESC",
    "SELECT g, k, sum(y) FROM trips GROUP BY ALL ORDER BY g DESC NULLS FIRST, 3 DESC, k LIMIT 5 OFFSET 2",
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
    "SELECT count(DISTINCT k) FROM trips",
    "SELECT count(DISTINCT z.name) AS n FROM trips t JOIN zones z ON t.k = z.k WHERE t.y > 1 ORDER BY n LIMIT 5",
    "SELECT z.name, count(t.k), count(z.k) FROM trips t JOIN zones z ON t.k = z.k GROUP BY z.name",         # the key is never null
    "SELECT g, count(DISTINCT k) FROM trips GROUP BY g",
    "SELECT g, count(DISTINCT x), count(DISTINCT name), sum(x), min(name), count(DISTINCT x) FROM trips GROUP BY g ORDER BY 2 DESC, 1 LIMIT 3",
    "SELECT count(DISTINCT k), sum(k), count(DISTINCT k::BIGINT), min(DISTINCT x) FROM trips",
    "SELECT z.name, count(DISTINCT t.g) FROM trips t JOIN zones z ON t.k = z.k GROUP BY z.name",
    "SELECT t.g, count(DISTINCT z.k), max(z.w) FROM trips t JOIN zones z ON t.k = z.k GROUP BY t.g",
    "SELECT k FROM trips ORDER BY k LIMIT 3",
    "SELECT k AS n, x, name FROM trips WHERE name LIKE '%a%' ORDER BY x DESC NULLS FIRST, name, 1 DESC LIMIT 7 OFFSET 2",
    "SELECT da, s FROM trips ORDER BY s::BIGINT DESC, da::TIMESTAMP LIMIT 5",
    "SELECT name FROM (SELECT * FROM trips WHERE y > 1) ORDER BY name DESC LIMIT 0",
    "SELECT ts FROM trips WHERE g = 'zz' ORDER BY k, ts LIMIT 5",
    "SELECT * FROM (SELECT g, k FROM trips ORDER BY ALL LIMIT 1000000)",
    "FROM zones LIMIT 100",
    "SELECT name, k FROM trips ORDER BY k, name DESC",
    "SELECT k FROM zones OFFSET 3",
    "SELECT k, name FROM trips LIMIT 700",                      # the first rows of the file, in both
    "SELECT k, name FROM trips WHERE y > 1 LIMIT 900 OFFSET 20",
    # values that are calculated for each row
    "SELECT k % 3, count(*) FROM trips GROUP BY 1",
    "SELECT count(DISTINCT k % 3), count(DISTINCT length(name)), count(DISTINCT s > 2) FROM trips",
    "SELECT sum(strlen(name)), avg(length(name)), max(len(name)), sum(k) FROM trips",
    "SELECT g, CASE WHEN k > 1 THEN 1 END AS c, count(*) FROM trips GROUP BY 1, 2",
    "SELECT CASE WHEN k > 5 AND b THEN name WHEN g LIKE 'p%' THEN g ELSE '' END AS c, count(*), sum(k) FROM trips GROUP BY 1 ORDER BY 2 DESC, 1 LIMIT 5",
    "SELECT sum(CASE WHEN k > 3 THEN s ELSE 0 END), avg(CASE k WHEN 1 THEN y WHEN 2 THEN -y END), max(CASE WHEN b THEN ts END), min(if(k > 3, da, DATE '2020-05-05')) FROM trips",
    "SELECT sum(k * s), sum(k + 1), sum(-k), avg(k - s), min(s - 1), max(i // 3), sum(big % 10), sum(s::BIGINT * 100000) FROM trips",
    "SELECT sum(s * 1.5), sum(d * k), avg(s / 4), sum(y / k), sum(k::DOUBLE * i::DOUBLE), sum((k * 2)::DOUBLE), sum(b::INT) FROM trips",
    "SELECT count(*) FILTER (WHERE k > 3), sum(y) FILTER (WHERE g = 'p' OR b), count(DISTINCT g) FILTER (WHERE NOT b), g FROM trips GROUP BY g",
    "SELECT year(ts), month(ts), count(*) FROM trips GROUP BY ALL ORDER BY 1, 2",
    "SELECT date_trunc('month', ts) AS m, extract(hour FROM ms) AS h, dayofweek(da), count(*) FROM trips GROUP BY ALL ORDER BY 4 DESC, 1, 2, 3 LIMIT 7",
    "SELECT epoch_ms(k::BIGINT * 100000000000) AS t, minute(epoch_ms(i * 1000)), count(*) FROM trips WHERE i < 1000 GROUP BY ALL",
    "SELECT ts::DATE, da::TIMESTAMP, count(*) FROM trips GROUP BY ALL",
    "SELECT da + 1, da - DATE '2020-01-01', ts - INTERVAL '1 day 3 seconds', time_bucket(INTERVAL '15 minutes', ts), count(*) FROM trips GROUP BY ALL",
    "SELECT coalesce(k, 0), coalesce(name, g, '?'), coalesce(k % 5, s), count(*) FROM trips GROUP BY ALL",
    "SELECT b AND k > 3, name IS NULL, name LIKE '%a%', k IN (1, 2), count(*) FROM trips GROUP BY ALL",
    "SELECT nullif(k, 3), count(nullif(g, 'p')) FROM trips GROUP BY 1",
    "SELECT DISTINCT k % 2, g FROM trips",
    "SELECT z.name, t.k // 5, sum(t.k * 2) FROM trips t JOIN zones z ON t.k = z.k GROUP BY ALL",
    "SELECT z.w * 2, count(*) FROM trips t JOIN zones z ON t.k = z.k GROUP BY ALL",
    "SELECT k + 1 AS n, count(*) FROM (SELECT k + 1 AS k, y FROM trips) WHERE y > 1 GROUP BY n",
    "SELECT CASE WHEN k > s THEN 1 END AS c, count(*) FROM trips GROUP BY 1",
    # conditions on several columns, and on values that are calculated
    "SELECT count(*) FROM trips WHERE x > y",
    "SELECT count(*), sum(k), count(*) FILTER (WHERE x >= f) FROM trips WHERE NOT x <= f OR f < y OR x = f",         # of these, x and f have NaN
    "SELECT count(*) FROM trips WHERE x <> f AND NOT (x = y OR y >= f)",
    "SELECT count(*) FROM trips WHERE k % 3 = 1 AND length(name) >= 1 AND year(ts) - 2000 <> month(da)",
    "SELECT count(*) FROM trips WHERE i = 1e2",
    "SELECT count(*) FROM trips WHERE u > i OR big = u OR s < k OR i >= big",
    "SELECT count(*) FROM trips WHERE d < d4 OR d >= s OR d * 2 > d4 + 1 OR d > y",
    "SELECT count(*) FROM trips WHERE name < g AND k > 1 OR name = g",
    "SELECT count(*) FROM trips WHERE coalesce(name, g) = g OR b = (k > 3) OR coalesce(s, 0) > 3",
    "SELECT count(*) FROM trips WHERE da < ts AND ts <= ms + INTERVAL 1 DAY OR da - DATE '2020-01-01' > k OR ts = ms",
    "SELECT count(*) FROM trips WHERE k + s IN (1, 2, 5) OR k IN (s, i) OR k * 2 IS NULL OR s + 1 BETWEEN k AND i",
    "SELECT k, s, name FROM trips WHERE k = s LIMIT 50",
    "SELECT ts, da FROM trips WHERE ts >= da + 30 ORDER BY ts, da LIMIT 5",
    "SELECT g, count(*) FROM trips WHERE CASE WHEN b THEN k ELSE s END > 2 GROUP BY g",
    # joins on several columns, and conditions on several tables
    "SELECT count(*) FROM trips t JOIN zones z ON t.k = z.k AND t.name = z.name",
    "SELECT z.name, count(*), sum(z.w) FROM trips t JOIN zones z ON t.k = z.k AND t.s = z.k GROUP BY 1",
    "SELECT t.g, count(*), sum(v.s) FROM trips t LEFT JOIN (FROM trips WHERE k > 3 AND y > 3) v ON t.k = v.k AND t.s = v.s AND t.b = v.b GROUP BY 1",
    "SELECT count(*), sum(t.k) FROM trips t WHERE EXISTS (SELECT 1 FROM trips v WHERE v.k = t.s AND v.s = t.k AND v.y > 1)",
    "SELECT count(*), sum(t.k) FROM trips t WHERE NOT EXISTS (SELECT 1 FROM trips v WHERE v.k = t.s AND v.s = t.k AND v.y > 1)",
    "SELECT count(*) FROM trips WHERE (k, s) IN (SELECT s, k FROM trips WHERE y < 1)",
    "SELECT count(*) FROM trips t JOIN zones z ON t.k = z.k JOIN trips v ON v.k = t.k AND v.s = z.k AND v.y = 2",
    "SELECT count(*) FROM trips t JOIN zones z ON t.k = z.k JOIN trips v ON v.k = t.k AND v.y = z.w AND v.b",
    "SELECT count(*) FROM trips t JOIN zones z ON t.k = z.k JOIN trips v ON v.k = t.k WHERE v.y = z.w AND t.y > v.y",
    "SELECT count(*), sum(z.w) FROM trips t JOIN zones z ON t.k = z.k AND t.x > z.w",
    "SELECT count(*), sum(z.w) FROM trips t JOIN zones z ON t.k = z.k WHERE (t.name = 'a' AND z.name = 'n1') OR (t.name = 'b' AND z.name = 'n2') OR t.name > z.name",
    "SELECT count(*), sum(z.w) FROM trips t, zones z WHERE (t.k = z.k AND t.g = 'p' AND z.w > 3) OR (t.k = z.k AND t.g = 'q' AND z.w < 5)",
    "SELECT z.name, count(*), min(t.x) FROM trips t LEFT JOIN zones z ON t.k = z.k WHERE t.x > z.w GROUP BY 1",
    "SELECT count(*) FROM trips t LEFT JOIN zones z ON t.k = z.k WHERE z.w IS NULL",
    "SELECT count(*), sum(z.w) FROM trips t LEFT JOIN zones z ON t.k = z.k WHERE z.w > 3 OR z.w IS NULL",
    "SELECT count(*), sum(z.w) FROM trips t LEFT JOIN zones z ON t.k = z.k WHERE t.x > 1 OR z.w > 3",
    "SELECT count(*), sum(z.w) FROM trips t LEFT JOIN zones z ON t.k = z.k WHERE coalesce(z.w, 3) > t.y",
    # the rows of a join
    "SELECT t.k FROM trips t JOIN zones z ON t.k = z.k ORDER BY 1 LIMIT 3",
    "SELECT t.name, z.w, z.name FROM trips t LEFT JOIN zones z ON t.k = z.k WHERE t.y > 3",
]
STEPS = [           # see test_steps.py for many more
    "SELECT g, n FROM (SELECT g, count(*) AS n FROM trips GROUP BY g ORDER BY g OFFSET 2) LIMIT 2",
    "SELECT count(*) FROM (FROM trips LIMIT 3)",
    "SELECT k FROM (SELECT k, y FROM trips ORDER BY y, k LIMIT 50) WHERE k > 3 ORDER BY k",
    "SELECT k, y FROM (SELECT k, y FROM trips ORDER BY y, k LIMIT 50) ORDER BY k, y LIMIT 3",
    "SELECT k FROM (SELECT k FROM trips ORDER BY k LIMIT 50) LIMIT 3 OFFSET 2",
    "SELECT count(*) FROM trips t JOIN (SELECT k FROM zones ORDER BY k LIMIT 3) z ON t.k = z.k",
    "SELECT avg(n) FROM (SELECT count(*) AS n FROM trips GROUP BY g)",
    "SELECT count(*) FROM trips t WHERE EXISTS (SELECT 1 FROM trips v WHERE v.k = t.k AND v.s <> t.s)",
    "SELECT count(*) FROM trips t LEFT JOIN (SELECT a.k, b.w FROM trips a JOIN zones b ON a.k = b.k WHERE a.x > b.w) z ON t.k = z.k",
    "SELECT count(*) FROM trips t JOIN (SELECT k, max(w) AS m FROM zones GROUP BY k) z ON t.k = z.k",
    "SELECT count(*) FROM trips WHERE k IN (SELECT k FROM zones GROUP BY k HAVING count(*) > 1)",
    "SELECT count(*) FROM trips WHERE x > (SELECT avg(w) FROM zones)",
]
BOTH = [
    "SELECT sum(CASE WHEN z.w > 3 THEN t.k END) + sum(CASE WHEN t.x > 3 THEN t.k END) FROM trips t JOIN zones z ON t.k = z.k",
    "SELECT t.k + z.k, count(*) FROM trips t JOIN zones z ON t.k = z.k GROUP BY 1",
    "SELECT hour(tz), count(*) FROM trips GROUP BY 1",
    "SELECT k % s, count(*) FROM trips GROUP BY 1",
    "SELECT coalesce(CASE WHEN b THEN 1 END, 2), count(*) FROM trips GROUP BY 1",
    "SELECT g, count(*) AS n FROM trips GROUP BY g HAVING n > 100 AND min(k) = 0",
    "SELECT g, sum(k) / count(*), round(avg(y), 1), count(*) + 1, coalesce(sum(y), 0) FROM trips GROUP BY g ORDER BY 2 DESC LIMIT 2",
    "SELECT k, k - 1, 'x', count(*) FROM trips GROUP BY 1, 2, 3 ORDER BY 1",
    "SELECT 7, k, count(*) + 1 FROM trips GROUP BY 1, 2 ORDER BY 1, 2",
    "SELECT max(ts) - min(ts) IS NULL, max(k) - min(k), sum(y) > 1 AND min(b) IS NOT NULL FROM trips",
    "SELECT x, f, count(*) FROM trips GROUP BY x, f HAVING x > 0 AND f < 2.5 OR f IN (0, 1) OR x IS NULL",
    "SELECT count(DISTINCT x) + 1, count(DISTINCT x) > 5 FROM trips WHERE k > 1 HAVING count(DISTINCT x) > 2",
    "SELECT g, count(*) / count(DISTINCT name) FROM trips GROUP BY g HAVING count(DISTINCT k) > 2 ORDER BY 2, 1",
    "SELECT k % 3 + 1, k % 3, count(*) + 1 FROM trips GROUP BY k % 3 ORDER BY 2",
    # DuckDB calculates the key once for each group of barrow
    "SELECT upper(g), count(*), sum(k), avg(y), min(name), max(ts), count(k), avg(k), count(DISTINCT g), avg(strlen(g)), sum(length(g)), count(g), min(g), sum(d) FROM trips GROUP BY 1",
    "SELECT regexp_replace(name, '^(.)b$', '\\1') AS n, k % 2, count(*) AS c FROM trips WHERE name <> '' GROUP BY ALL HAVING c > 3 ORDER BY c DESC, 1, 2 LIMIT 5",
    "SELECT concat(g, '-', name), count(*) FROM trips GROUP BY 1",
    "SELECT DISTINCT substring(name, 1, 1) FROM trips",
    "SELECT upper(z.name), sum(t.k) FROM trips t JOIN zones z ON t.k = z.k GROUP BY 1",
    "SELECT lower(g) || 'x' AS a, count(*) FILTER (WHERE k > 3), sum(k) FILTER (WHERE g <> 'p') FROM trips GROUP BY 1",
    "SELECT upper(t.name), z.w / 2, t.k + 1, 'x' FROM trips t LEFT JOIN zones z ON t.k = z.k WHERE t.y > 3",
    "SELECT sum(d) * 1.1, sum(d) - min(d), -sum(d), sum(s) * 1.5, sum(k) // 3, count(*) % 7, sum(y)::float, max(name) || 'x', upper(min(g)) FROM trips",
]
DUCKDB = {
    "SELECT median(k) FROM trips": "the aggregate median",
    "SELECT sum(DISTINCT k) FROM trips": "sum(DISTINCT)",
    "SELECT DISTINCT g FROM trips LIMIT 10": "the first different values",
    "SELECT sum(length(upper(name))) FROM trips": "the function upper",
    "SELECT upper(g), count(DISTINCT k) FROM trips GROUP BY 1": "count(DISTINCT) by a key that DuckDB calculates",
    "SELECT upper(g), avg(d) FROM trips GROUP BY 1": "avg by a key that DuckDB calculates",
    "SELECT round(y), count(*) FROM trips GROUP BY 1": "the function round",         # -0.0 and 0.0 may give two results
    "SELECT max(u // 2 + 1) FROM trips": "arithmetic on UBIGINT",
    "SELECT ts + INTERVAL 1 MONTH, count(*) FROM trips GROUP BY 1": "a constant of type INTERVAL",
    "SELECT y::INT, count(*) FROM trips GROUP BY 1": "a cast of DOUBLE to INTEGER",
    "SELECT sum((d * 2)::DOUBLE) FROM trips": "a cast of DECIMAL",
    "SELECT x, 1 / x, count(*) FROM trips GROUP BY 1, 2": "a calculation on a key of floats",
    "SELECT f::VARCHAR, count(*) FROM trips GROUP BY f": "a calculation on a key of floats",       # x has both zeros, and either may be the first
    "SELECT g, k, count(*) FROM trips GROUP BY g, k, k * 2": "a computed key that the result does not show",
    "SELECT count(*) FROM trips WHERE ts::date = '9999-12-31'": "a time outside of the years 1 to 9999",
    "SELECT count(*) FROM trips WHERE k < current_setting('threads')::int * 0 + 4": "depends on the connection",
    "SELECT count(*) FROM trips WHERE x IS DISTINCT FROM y": "DISTINCT FROM of an expression",
    "SELECT count(*) FROM trips WHERE upper(g) = 'P'": "the function upper",
    "SELECT count(*) FROM trips WHERE concat(g, '!') IS NULL": "the function concat",       # which is never null
    "SELECT count(*), count(x) FROM (SELECT * REPLACE (greatest(x, 0) AS x) FROM trips) WHERE x IS NOT NULL": "the function greatest",
    "SELECT count(*) FROM trips WHERE name LIKE 'a_b'": "LIKE with a pattern inside the text",
    "SELECT count(*) FROM trips WHERE name ILIKE 'a%'": "ILIKE",
    "SELECT count(*) FROM trips WHERE name = 'A' COLLATE NOCASE": "collation|VARCHAR",
    "SELECT k + 1 FROM trips": "computed columns",
    "SELECT k FROM trips ORDER BY k + 1, k LIMIT 3": "rows that are sorted by a computed column",
    "SELECT sum(f + 1) FROM trips": "+ on FLOAT",                           # which has 24 bits
    "SELECT string_agg(g, ',' ORDER BY g) FROM trips": "the aggregate string_agg",
    "SELECT g, count(*) FROM trips GROUP BY ROLLUP (g)": "GROUPING SETS",
    "SELECT count(*) FROM trips t LEFT JOIN zones z ON t.k = z.k AND t.name = z.name": "is not below a join of another kind",
    "SELECT count(*) FROM trips t LEFT JOIN zones z ON t.k = z.k AND t.x > z.w": "on something other than equal columns",
    "SELECT count(*) FROM trips t LEFT JOIN zones z ON t.k = z.k OR t.x > z.w": "a condition in ON",
    "SELECT count(*) FROM trips WHERE (k, s) NOT IN (SELECT s, k FROM trips WHERE y < 1)": "a NOT_IN on several columns",
    "SELECT count(*) FROM trips t, zones z": "a join without a column on each side",
    "SELECT count(*) FROM trips t JOIN zones z ON t.k > z.k": "a join",
    "SELECT count(*) FROM trips t JOIN zones z ON t.f = z.w": "a join on floats",
    "SELECT t.g, count(*) FROM trips t, zones z WHERE t.k = z.w GROUP BY t.g": "a join",
    "SELECT t.g, count(*) FROM trips t FULL JOIN zones z ON t.k = z.k GROUP BY t.g": "a join of type FULL",
    "SELECT count(*) FROM trips t LEFT JOIN zones z ON t.k = z.k AND t.x > 1": "a condition in ON for the table whose rows all stay",
    "SELECT count(*) FROM trips t LEFT JOIN zones z ON t.k = z.k WHERE z.k NOT IN (SELECT k FROM trips)": "NOT IN (SELECT ...) on a column that a LEFT JOIN may leave null",
    "SELECT count(*) FROM trips WHERE k IN (SELECT k FROM zones) OR x > 1": "IN (SELECT ...) or EXISTS inside of an expression",
    "SELECT k IN (SELECT k FROM zones) AS a, count(*) FROM trips GROUP BY a": "IN (SELECT ...) or EXISTS inside of an expression",
    "SELECT count(*) FROM trips WHERE k > ANY (SELECT k FROM zones)": "CASE of an expression",
    "SELECT sum(o) FROM (SELECT t.k, z.o FROM trips t LEFT JOIN (SELECT k, 1 AS o FROM zones) z ON t.k = z.k)": "a calculation below a LEFT JOIN",
    "SELECT sum(CASE WHEN z.w > 3 AND t.x > 3 THEN t.k END) FROM trips t JOIN zones z ON t.k = z.k": "a condition of `when` on columns of several tables",
    "SELECT row_number() OVER (ORDER BY k), k FROM trips": "WINDOW",
    "SELECT count(*) FROM trips UNION ALL SELECT count(*) FROM zones": "UNION",
    "SELECT DISTINCT ON (g) g, g || 'x' FROM trips": "DISTINCT ON",
    "SELECT 1": "a query without a table",
    "SELECT count(*) FROM trips WHERE x = 'nan'": "a constant that JSON does not have",
    "SELECT count(*) FROM trips TABLESAMPLE 100%": "SAMPLE",
}


@pytest.mark.parametrize("way, text", [*(("barrow", x) for x in BARROW), *(("both", x) for x in BOTH), *(("steps", x) for x in STEPS), *(("duckdb", x) for x in DUCKDB)])
def test_who_answers(both, way, text):
    said = bw.explain(text, both.files)
    assert (both.way(text) == way and " steps" not in said) if way != "steps" else " steps" in said, said
    for threads in (0, 1):
        both.agree(text, "ORDER BY" in text.split(")")[-1] and " OVER " not in text, threads=threads)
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
    assert tested("SELECT median(k) FROM trips WHERE name LIKE '%a%'") == ["trips"]
    assert tested("SELECT median(k) FROM trips WHERE name LIKE '%a%' AND k % 2 = 1") == ["trips"]
    assert tested("SELECT median(k) FROM trips WHERE name LIKE '%a%' OR k % 2 = 1") == []
    assert tested("SELECT median(k) FROM trips WHERE k = 1") == []            # DuckDB hands this over itself
    assert tested("SELECT median(t.k + z.w) FROM trips t JOIN zones z ON t.k = z.k WHERE t.name LIKE 'a%' AND z.name LIKE '%1'") == ["trips"]
    assert tested("SELECT median(t.k + z.w) FROM trips t LEFT JOIN (FROM zones WHERE name LIKE 'n%') z ON t.k = z.k WHERE t.x > 1") == ["zones", "trips"]
    # The other reader of the same table needs all rows.
    for text in ("SELECT count(*) FROM (FROM trips WHERE name LIKE 'a%') a JOIN trips b ON a.k = b.k AND a.g = b.g", "SELECT g FROM trips WHERE name LIKE 'a%' UNION ALL SELECT g FROM trips",
                 "SELECT mode(g) FROM trips WHERE name LIKE 'a%' AND k > (SELECT avg(k) FROM trips)", "WITH a AS MATERIALIZED (FROM trips) SELECT count(DISTINCT g) FROM a WHERE name LIKE 'a%' AND k > (SELECT avg(k) FROM a)",
                 "SELECT count(*) FROM (FROM trips LIMIT 50) WHERE name LIKE 'a%'"):
        assert tested(text) == [], text


# ---- the same as DuckDB ----

def test_no_rows(both, tmp_path):
    """Aggregates of nothing are null, and a count of nothing is 0."""
    empty = Both(tmp_path, trips(0, 1))
    for data, where in ((both, "WHERE k = 99"), (both, "WHERE k = 99 AND y > 1"), (empty, "")):
        for text in ("SELECT count(*), count(k), sum(k), sum(y), sum(d), avg(k), avg(d), min(name), max(ts), min(b), max(x) FROM trips {}", "SELECT g, count(*) FROM trips {} GROUP BY g", "SELECT * FROM trips {}",
                     "SELECT coalesce(sum(k), 0) + 1 FROM trips {}", "SELECT DISTINCT tz FROM trips {}", "SELECT count(DISTINCT k) FROM trips {}", "SELECT count(*) FROM trips t JOIN zones z ON t.k = z.k {}"):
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


def test_numbers_that_do_not_fit(both):
    """What is an error in DuckDB is one here, and not another number."""
    for x in ("s * 2", "s + 30000::SMALLINT", "(k * 4000)::SMALLINT", "big + 4611686018427387904", "big * 2", "-(big - 9223372036854775807) + 9223372036854775807", "big::INTEGER", "s::UTINYINT", "k::TINYINT * 100::TINYINT",
              "epoch_ms(big)", "epoch_us(epoch_ms(big))", "da + 2147483647", "CASE WHEN b THEN k ELSE big + big END::INTEGER"):
        for text in (f"SELECT {x} AS v, count(*) FROM trips GROUP BY 1", f"SELECT max({x}) FROM trips", f"SELECT count(DISTINCT {x}) FROM trips"):
            with pytest.raises(duckdb.Error) as want:
                both.con.sql(text).fetchall()
            with pytest.raises(want.type):
                both.agree(text)
            assert both.way(text) != "duckdb", x
            with pytest.raises(bw.BarrowError, match="does not fit|more than int64"):
                bw.sql(text, both.files, engine="barrow")
    # An error of the branch that CASE does not take is none.
    for text in ("SELECT CASE WHEN s < 100 THEN s * 100 ELSE 0 END AS v, count(*) FROM trips GROUP BY 1", "SELECT sum(CASE WHEN abs(big) < 100 THEN 1 END), max(CASE WHEN big = 5 THEN big * big ELSE 1 END) FROM trips"):
        both.agree(text, False)
    # DuckDB has 128 bits for these. barrow has 64, and hands over.
    for text in ("SELECT sum(big::HUGEINT * 4) FROM trips", "SELECT big::HUGEINT + big AS v, count(*) FROM trips GROUP BY 1"):
        assert both.way(text) == "barrow"
        both.agree(text, False)


def test_units_of_time(tmp_path):
    """DuckDB rounds to the nearest millisecond or second in some functions and casts, and down in others."""
    near = [s * 10**9 + sign * v for s in (0, 1, -1, 86400, -86400, 10**9, 1577836800) for sign in (1, -1) for v in (0, 1, 499, 500, 501, 499_999, 500_000, 500_001, 1_500_000, 499_999_999, 500_000_000, 500_000_001, 999_999_500, 999_999_999)]
    table = pa.table({"ns": pa.array(near, pa.timestamp("ns")), "us": pa.array([v // 1000 for v in near], pa.timestamp("us")), "ms": pa.array([v // 10**6 for v in near], pa.timestamp("ms")), "da": pa.array([v // (86400 * 10**9) for v in near], pa.int32()).cast(pa.date32())})
    data = Both(tmp_path, table)
    ways = set()
    for x in ("ns", "us", "ms", "da", "us::TIMESTAMP_S", "us::TIMESTAMP_MS", "ms::TIMESTAMP_NS"):
        for f in ("({})::TIMESTAMP_S", "({})::TIMESTAMP_MS", "({})::TIMESTAMP", "({})::TIMESTAMP_NS", "({})::DATE", "epoch({})", "epoch_ms({})", "epoch_us({})", "epoch_ns({})", "second({})", "minute({})", "hour({})", "year({})", "week({})", "dayofweek({})",
                  "date_trunc('second', {})", "date_trunc('day', {})", "date_trunc('week', {})", "time_bucket(INTERVAL '7 seconds', {})", "({})::TIMESTAMP + INTERVAL '1 second'"):
            text = f"SELECT {f.format(x)} AS v, count(*), min({x}) FROM trips GROUP BY 1 ORDER BY 1"
            try:
                data.con.sql(text).fetchall()
            except duckdb.Error:            # it does not have all of these
                continue
            ways.add((data.way(text), "bucket" if "bucket" in f else f))
            data.agree(text)
    assert {f for way, f in ways if way != "barrow"} <= {"bucket"}, ways


def test_types_and_names(both):
    """Each column alone: as it is, as a key, and in every aggregate that it has."""
    for x, (t, _, _) in COLUMNS.items():
        for text in (f"SELECT {x} FROM trips", f"SELECT {x.upper()} AS \"New Name\", count(*) FROM trips GROUP BY 1", f"SELECT count({x}), min({x}), max({x}) FROM trips", f"SELECT DISTINCT {x} FROM trips ORDER BY {x} DESC",
                     f"SELECT count(DISTINCT {x}) FROM trips", f"SELECT count(DISTINCT {x}) FROM trips LIMIT 0", f"SELECT count(DISTINCT {x}) FROM trips OFFSET 1"):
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
        for text in (f"SELECT {x} FROM t", f"SELECT {x}, count(*) FROM t GROUP BY {x} ORDER BY {x}", f"SELECT min({x}), max({x}), count({x}) FROM t", f"SELECT {x}, count(*) + 1 FROM t GROUP BY {x} HAVING count(*) > 1 ORDER BY {x} DESC NULLS FIRST",
                     f"SELECT {x}, c3 FROM t ORDER BY {x} DESC, c3 LIMIT 500"):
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

ABOVE = ["count(*)", "count({a})", "sum({n})", "avg({n})", "min({a})", "max({a})", "count(DISTINCT {a})", "count(DISTINCT {a})", "count(DISTINCT {a})", "count(DISTINCT {a}) * 2 + count(DISTINCT {n})", "sum(s + {c})", "sum(y * {c})", "sum(y * (1 - y / 4))", "sum(d * (1 - d4))", "sum(d * 2)", "sum(k * s)", "sum(y / x)",
         "count(1)", "avg(y + 1)", "count(*) + 1", "sum(k) / count(*)", "round(avg(y), 1)", "max(k) - min(k)", "sum(CASE WHEN k > 3 THEN 1 ELSE 0 END)", "count(*) FILTER (WHERE k > 3)", "min(y) IS NULL", "sum(k)::int", "sum(s) * 1.5",
         "sum(s * 1.5)", "sum(d) * 1.1", "sum(d) / count(*)", "sum(d) - min(d)", "round(sum(d), 1)", "coalesce(sum({n}), 0)", "sum(d * s)", "avg(d * 2)", "sum(d + d4)", "abs(min(i))", "sum(d - 1.25)", "greatest(max(k), 3)",
         "sum(x) > 2 AND count(*) > 1", "count(*) % 7", "sum(k) // 3", "-sum(d)", "sum(-y)", "sum(y)::float", "max(ts)::date", "sum(s::double)", "min(k::bigint)", "CAST(avg(k) AS INTEGER)", "max(name) || 'x'", "upper(min(g))"]
PATTERNS = ["'%a%'", "'a%'", "'%b'", "'a_b'", "'%'", "''", "'%oo%'", "'%.%'", "'50\\%' ESCAPE '\\'", "'%$%%' ESCAPE '$'", "'a%b'", "'%é%'", "'%''%'", "'%\\%'", "'a'"]
OTHER_TESTS = ["b", "NOT b", "y + 1 > 3", "i + 1 > 3", "year(ts) = 2020", "ts::date = '2020-01-01'", "date_trunc('month', ts) = '2020-01-01'", "length(name) > 1", "x > y", "k % 2 = 0", "1 = 1", "coalesce(s, 0) > 1", "f > x"]


def value(r: random.Random, kind: str, depth: int = 0) -> str:
    """A value that is calculated for each row: of kind int, double, decimal, text, time or bool."""
    def of(kind): return value(r, kind, depth + 1)
    def one(*some): return r.choice(some)
    if kind == "bool":
        return f"({condition(r, 2)})"
    if depth > 2 or r.random() < 0.25:
        return one(*{"int": ["s", "k", "i", "k", "s", "big", "b::INT", str(r.randint(0, 9))], "double": ["y", "x", "k::DOUBLE", "f::DOUBLE", "2.0::DOUBLE"], "decimal": ["d", "d4", "1.25", "s::DECIMAL(7,1)"],
                     "text": ["name", "g", "'a'", "''"], "time": ["ts", "ms", "da", "ts::TIMESTAMP_S", "ts::TIMESTAMP_NS"]}[kind])
    if r.random() < 0.25:
        if kind == "time":              # of one type
            a, b = one(("ts", "ms"), ("da", "ts::DATE"), ("ts", "TIMESTAMP '2020-02-02 03:04:05'"), ("da", "DATE '1969-01-01'"), ("ts", "da"))
        else:
            a, b = of(kind), one(of(kind), "NULL")
        return one(f"CASE WHEN {condition(r, 2)} THEN {a} ELSE {b} END", f"CASE WHEN {condition(r, 2)} THEN {a} WHEN {condition(r, 2)} THEN {b} END", f"coalesce({one('k', 's') if kind == 'int' else a}, {b})")
    if kind == "text":
        return one(f"upper({one('name', 'g')})", f"substring({one('name', 'g')}, {r.randint(1, 2)}, 1)", "name || g", "regexp_replace(name, 'a.*', 'z')", of(kind))
    if kind == "time":
        t = one("ts", "ms", "da", "da::TIMESTAMP", "ts::TIMESTAMP_S", "ts::DATE")
        return one(f"date_trunc('{one('year', 'quarter', 'month', 'week', 'day', 'hour', 'minute', 'second')}', {t})", f"{one('ts', 'ms')} {one('+', '-')} INTERVAL {one('3 HOUR', '2 DAY', '1 SECOND')}", f"da {one('+', '-')} {one('k', '3')}",
                   f"time_bucket(INTERVAL '{one('7 minutes', '2 days', '1 week')}', {one('ts', 'da')})", "epoch_ms(k * 86399000::BIGINT)", "epoch_ms(i * 1000)", f"{t}::{one('DATE', 'TIMESTAMP')}")
    if kind == "int" and r.random() < 0.4:
        t = one("ts", "ms", "da", of("time"))
        return one(f"{one('year', 'quarter', 'month', 'week', 'day', 'dayofweek', 'isodow', 'dayofyear', 'isoyear', 'hour', 'minute', 'second', 'epoch_ms', 'epoch_us', 'weekofyear')}({t})", f"{one('strlen', 'length')}({of('text')})", "da - DATE '2019-12-31'", f"extract(hour FROM {t})")
    if kind == "int":
        return one(f"({of(kind)} {one('+', '-', '*')} {of(kind)})", f"({of(kind)} {one('//', '%')} {r.randint(1, 7)})", f"(-{of(kind)})", f"({of(kind)})::{one('BIGINT', 'INTEGER', 'SMALLINT', 'BIGINT', 'HUGEINT')}")
    if kind == "double":                # sums stay exact
        return one(f"({of(kind)} {one('+', '-', '*')} {one('2::DOUBLE', '0.5::DOUBLE', 'y')})", f"({of(kind)} / 4)", f"(-{of(kind)})", f"({one('k', 's', 'k * 3', 's // 2', 'length(name)', 'year(da)')})::DOUBLE", f"({one('k', 's')} / 8)")
    return one(f"({of(kind)} {one('+', '-', '*')} {of(kind)})", f"({one('s', 'k')} * {one('d', '1.5')})", f"(-{of(kind)})")


def calculated(r: random.Random) -> str:
    """An aggregate of such a value."""
    kind = r.choice(["int", "int", "double", "decimal", "text", "time", "bool"])
    x = value(r, kind)
    some = [f"min({x})", f"max({x})", f"count({x})", f"count(DISTINCT {x})", f"min({x}) FILTER (WHERE {condition(r, 2)})"]
    if kind in ("int", "double", "decimal"):
        some += [f"sum({x})", f"avg({x})", f"sum({x})", f"sum({x}) FILTER (WHERE {condition(r, 2)})"]
    return r.choice(some)


def condition(r: random.Random, depth: int = 0) -> str:
    kind = r.random()
    if depth < 3 and kind < 0.25:
        return f"({r.choice([' AND ', ' OR ']).join(condition(r, depth + 1) for _ in range(r.randint(2, 3)))})"
    if depth < 3 and kind < 0.33:
        return f"NOT ({condition(r, depth + 1)})"
    if r.random() < 0.15:               # two values of one kind
        kind, op = r.choice(["int", "int", "double", "decimal", "text", "time"]), r.choice(["=", "<>", "<", "<=", ">", ">="])
        if depth < 2 and r.random() < 0.5:
            a, b = value(r, kind, 1), value(r, kind, 1)
        else:
            a, b = (r.choice({"int": ["s", "k", "i", "big", "u"], "double": ["x", "y", "f", "k", "d"], "decimal": ["d", "d4", "k"], "text": ["name", "g"], "time": ["ts", "ms", "da"]}[kind]) for _ in range(2))
        return r.choice([f"{a} {op} {b}"] * 5 + [f"{a} IS NULL", f"{a} IN ({b}, {a})", f"{a} BETWEEN {b} AND {a}"])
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
    aggs = [r.choice(["count(*)", "sum(t.y)", "min(t.da)", "max(z.w)", "sum(t.k)", "avg(t.s)", "count(DISTINCT t.name)", "count(DISTINCT z.name)"]) for _ in range(2)]
    where = r.choice(["", " WHERE t.y > 1", " WHERE z.name <> 'n1' AND t.s < 100", " WHERE z.w > 2.0", " WHERE t.y > z.w", " WHERE t.name LIKE '%a%' OR t.k = 3", " WHERE t.y > z.w OR t.name >= z.name AND t.g <> 'p'",
                      " WHERE NOT (t.k + z.w > 5 OR t.f < z.w)", " WHERE z.w IS NULL OR t.x > z.w", " WHERE (t.g = 'p' AND z.w > 2) OR (t.g = 'q' AND z.w < 5 AND t.b)", " WHERE coalesce(z.w, t.y) < 3"])
    text = f"SELECT {', '.join(keys + aggs)} FROM trips t {r.choice(['JOIN', 'INNER JOIN', 'LEFT JOIN'])} zones z ON t.k = z.k{r.choice(['', '', '', ' AND t.s = z.k', ' AND t.name = z.name', ' AND t.y > z.w'])}{where}"
    places = ", ".join(str(i + 1) for i in range(len(keys)))
    return f"{text} GROUP BY {places} ORDER BY {places}" if keys else text


def statement(r: random.Random) -> str:
    """A SELECT. One with a LIMIT has a full order, so that its rows are defined."""
    text = simple(r)
    if "ORDER BY" in text and r.random() < 0.2:
        return f"SELECT * FROM ({text}{r.choice([' OFFSET 1', '']) if 'LIMIT' not in text else ''}) LIMIT {r.randint(0, 4)}{r.choice(['', ' OFFSET 1'])}"
    return text


def first_rows(r: random.Random, where: str) -> str:
    """The order is by all columns that are shown, so rows that are equal in it look the same."""
    shown = r.sample(list(COLUMNS), r.randint(1, 3))
    orders = [f"{x}{r.choice(['', '', ' DESC'])}{r.choice(['', '', ' NULLS FIRST'])}" for x in r.sample(shown, len(shown))]
    return f"SELECT {', '.join(shown)} FROM trips{where} ORDER BY {', '.join(orders)} LIMIT {r.choice([0, 1, 5, 50, 1500, 30_000])}{r.choice(['', '', ' OFFSET 3', ' OFFSET 2000'])}"


def simple(r: random.Random) -> str:
    where, kind = f" WHERE {condition(r)}" if r.random() < 0.75 else "", r.random()
    if r.random() < 0.15:
        return first_rows(r, where)
    if kind < 0.12:
        return joined(r)
    if kind < 0.25:
        return f"SELECT {r.choice(['*', 'x, i, name', 'k AS a, g AS B, da', 'x + 1, k', 'name, name', 'DISTINCT g, b', 'DISTINCT name'])} FROM trips{where}"
    keys = r.sample(["g", "name", "k", "b", "da", "ts", "d", "x", "s", "ms", "tz", "f"], r.choice([0, 0, 1, 1, 1, 2]))
    if r.random() < 0.15:
        keys.append(r.choice(["k + 1", "year(ts)", "upper(g)", "1", "date_trunc('month', ts)", "k % 3", "-k"]))
    keys += [value(r, r.choice(["int", "int", "text", "time", "bool", "double", "decimal"])) for _ in range(r.choice([0, 0, 1, 1, 2]))]
    aggs = [calculated(r) if r.random() < 0.4 else aggregate(r, i) for i in range(r.randint(1, 3))]
    text = f"SELECT {', '.join(keys + aggs)} FROM trips{where}" if kind < 0.9 else f"WITH a AS (SELECT * FROM trips{where}) SELECT {', '.join(keys + aggs)} FROM a"
    having = r.choice([" HAVING count(*) > 100", " HAVING min(k) = 0 AND count(*) > 5", " HAVING sum(y) > 1"]) if r.random() < 0.25 else ""
    if not keys:
        return f"SELECT count(DISTINCT {r.choice(list(COLUMNS))}) FROM trips{where}{having}" if r.random() < 0.2 else text + having
    places = [str(i + 1) for i in range(len(keys))]
    text += f" GROUP BY {', '.join(places)}{having}"
    if r.random() < 0.6:
        first = r.choice([[], [""], [" DESC"], [" DESC NULLS FIRST"]])
        text += f" ORDER BY {', '.join([f'{len(keys) + 1}{x}' for x in first] + [x + r.choice(['', '', '', ' DESC', ' NULLS FIRST']) for x in places])}{r.choice(['', ' LIMIT 5', ' LIMIT 3 OFFSET 2', ' LIMIT 0'])}"
    return text


@pytest.fixture(scope="module")
def random_tables(tmp_path_factory):
    return functools.cache(lambda seed: Both(tmp_path_factory.mktemp("random"), trips([300, 3000, 20_000][seed % 3], seed), [1024, 1024, 8192][seed % 3]))


def near_ties(data, text: str) -> bool:
    """Whether the column to sort by has averages that differ in the last digit only. They may be equal, and rounded in another
    way in DuckDB than here. Then their order is open."""
    if not (first := re.search(r" ORDER BY (\d+)", text)):
        return False
    try:
        column = data.con.sql(re.sub(r" LIMIT [^)]*$", "", text)).to_arrow_table()[int(first[1]) - 1]
    except duckdb.Error:            # of a row that LIMIT leaves out
        return False
    values = sorted(v for v in column.to_pylist() if isinstance(v, float) and v == v)
    return any(a != b and math.isclose(a, b, rel_tol=1e-13) for a, b in itertools.pairwise(values))


def check(random_tables, r, seed, threads):
    data, text = random_tables(seed), statement(r)
    try:
        data.con.sql(text).fetchall()
        bw.sql(text, data.files, engine="duckdb")       # its statistics on its own tables may tell DuckDB that it needs no row
    except duckdb.Error:                    # such as a sum that does not fit
        # barrow may have no error: for a row that FILTER leaves out, for a part of a value that is null, and for a decimal of 19 digits
        # that int64 holds. See test_numbers_that_do_not_fit for those that must be there. And a query may have two: DuckDB does not always meet
        # the same one first.
        with contextlib.suppress(duckdb.Error):
            bw.sql(text, data.files, threads=threads)
        return
    if near_ties(data, text):
        return
    data.agree(text, "ORDER BY" in text, threads=threads)
    if data.way(text) != "duckdb":
        try:
            data.agree(text, "ORDER BY" in text, engine="barrow")
        except bw.BarrowError as error:     # only a number that does not fit may bring DuckDB in later
            assert "does not fit" in str(error) or "more than int64" in str(error), (text, error)



def test_explain_asks_the_engine(tmp_path):
    """Some conditions are too much for the engine only because of their types. `explain` knows it without reading a row."""
    bw.write_table(pa.table({"ts": pa.array([1, 2], pa.timestamp("us")), "ms": pa.array([1, None], pa.timestamp("ms")), "k": [1, 2]}), tmp_path / "t.brw")
    files = {"t": bw.open(tmp_path / "t.brw")}
    text = "SELECT k FROM t WHERE CASE WHEN k IN (1, 3) THEN ts ELSE TIMESTAMP '2020-02-02 03:04:05' END {} ms"
    for more in ("", " ORDER BY k LIMIT 1"):
        assert "DuckDB answers it. barrow does not do this: a condition: an IF between" in bw.explain(text.format("<=") + more, files)
        assert bw.sql(text.format("<=") + more, files).to_pylist() == bw.sql(text.format("<=") + more, files, engine="duckdb").to_pylist()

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
    for select, way in (("count(*), sum(k)", "barrow"), ("median(k)", "DuckDB"), ("sum(k) / count(*)", "barrow makes")):
        for where in ("", " AND y > 1", " AND g LIKE 'p%'", " AND k % 2 = 0"):
            text = f"SELECT {select} FROM trips WHERE true{where}"
            assert bw.explain(text, trips=some).startswith(way)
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
    """A later DuckDB may write something new into a plan, at any place. Then it answers the query itself."""
    plan = barrow.translate._Query._plan
    text = "SELECT g, sum(y + 1) AS n, sum(d) FROM trips WHERE k > 1 AND y BETWEEN 0 AND 3 AND s::int < 4 GROUP BY g HAVING count(*) > 5 ORDER BY g LIMIT 3"
    assert both.way(text) == "both"

    def places(x, path=()):
        if isinstance(x, dict):
            yield path, x
        for name, y in x.items() if isinstance(x, dict) else enumerate(x) if isinstance(x, list) else ():
            yield from places(y, (*path, name))
    paths = [path for path, _ in places(plan_of(both, text))]
    for path in paths:
        def changed(self):
            tree = plan(self)
            dict(places(tree))[path]["something_new"] = "yes"
            return tree
        monkeypatch.setattr(barrow.translate._Query, "_plan", changed)
        # The name of a function is compared as a whole, and nothing depends on the types that it was declared with.
        # The type of a column counts if the query reads the column.
        expected = {"both"} if {"arguments", "qname", "qualified_name"} & set(path) else {"both", "duckdb"} if "returned_types" in path else {"duckdb"}
        assert both.way(text) in expected, path
        both.agree(text)
    assert len(paths) > 100


def plan_of(both, text):
    with barrow.translate._Query(text, both.files, {}, 0) as query:
        query._declare()
        return query._plan()


def test_documentation(tmp_path, monkeypatch):
    """The examples in the part "SQL" of docs/PYTHON_API.md, and the table that says who answers."""
    monkeypatch.chdir(tmp_path)
    n, rng = 3000, np.random.default_rng(2)
    bw.write_table(pa.table({"payment_type": ["Cash", "Credit"] * (n // 2), "pickup_location_id": rng.integers(1, 4, n), "trip_distance": rng.random(n) * 40,
                             "fare_amount": rng.integers(0, 90, n) / 4, "extra": rng.random(n) - 0.5}), "trips.brw")
    bw.write_table(pa.table({"zone_id": [1, 2, 3], "borough": ["Bronx", "Queens", "Queens"]}), "zones.brw")
    part = (Path(__file__).parents[2] / "docs" / "PYTHON_API.md").read_text().split("\n## SQL\n")[1].split("\n### ")[0]
    code = part.split("```python\n")[1].split("```")[0]
    names = {"bw": bw}
    exec(code.replace("bw.sql(", "first = bw.sql(", 1).replace("\nbw.sql(", "\nsecond = bw.sql("), names)
    con = duckdb.connect()
    for name in ("trips", "zones"):
        con.register("source", bw.open(f"{name}.brw").scan().to_arrow())
        con.execute(f"CREATE TABLE {name} AS FROM source")
    one, two = code.split('"')[1], code.split('"""')[1]
    assert sorted(map(str, names["first"].to_pylist())) == sorted(map(str, con.sql(one.replace("'trips.brw'", "trips")).to_arrow_table().to_pylist())) and names["first"].num_rows == 2
    assert names["second"].equals(con.sql(two).to_arrow_table()) and names["second"].num_rows == 2
    assert bw.explain(one) == "barrow answers it." in part
    assert bw.explain(two, trips="trips.brw", zones="zones.brw").startswith("barrow makes the groups, and DuckDB does the rest: SELECT ")
    assert "`select median(extra) from trips`" in part
    assert bw.explain("select median(extra) from trips", trips="trips.brw").startswith("DuckDB answers it. barrow does not do this: ")


# ---- found by reviews ----

def test_far_times(both):
    for x, values in {"da": ["infinity", "-infinity", "10000-01-01", "0044-03-15 (BC)"], "ts": ["infinity", "12000-01-01"], "tz": ["-infinity", "infinity"]}.items():
        for value in values:
            for op in ("<", ">=", "<>"):
                both.agree(f"SELECT count(*) FROM trips WHERE {x} {op} '{value}'")


def test_a_cast_that_fails(both):
    """A cast to a narrower type is a check. DuckDB stops there, and so does bw.sql."""
    for text in ("SELECT sum(d::DECIMAL(4,2)) FROM trips", "SELECT avg(d::DECIMAL(4,2)) FROM trips", "SELECT sum(d * s::DECIMAL(3,0)) FROM trips", "SELECT sum(i::SMALLINT) FROM trips"):
        with pytest.raises(duckdb.ConversionException):
            bw.sql(text, both.files)


def test_two_zeros(tmp_path):
    """0.0 and -0.0 are one group, but 1 / x of them differs."""
    data = Both(tmp_path, pa.table({"x": [0.0, -0.0, 0.0, 2.0]}))
    for text in ("SELECT x, 1 / x AS v, count(*) FROM trips GROUP BY 1, 2", "SELECT DISTINCT x, x::VARCHAR FROM trips"):
        got, want = bw.sql(text, data.files), data.con.sql(text).to_arrow_table()
        assert sorted(map(str, got.to_pylist())) == sorted(map(str, want.to_pylist())) and got.num_rows == 3
    assert data.agree("SELECT count(DISTINCT x) FROM trips")[0].to_pylist() == [2]
    data = Both(tmp_path, pa.table({"x": [-0.0, -0.0, 2.0]}))
    for text in ("SELECT 1 / x AS v, count(*) FROM trips GROUP BY x ORDER BY v", "SELECT count(*) FROM trips GROUP BY x HAVING 1 / x < 0", "SELECT x::VARCHAR AS v FROM (SELECT DISTINCT x FROM trips) ORDER BY v",
                 "SELECT count(*) FROM trips GROUP BY x ORDER BY 1 / x", "SELECT count(*) FROM trips GROUP BY x HAVING x >= 0 ORDER BY 1"):
        data.agree(text)


def test_two_zeros_in_smaller_groups(tmp_path):
    """The same when DuckDB makes larger groups of barrow's."""
    n = 5000
    data = Both(tmp_path, pa.table({"g": ["a", "b"] * n, "y": [0.0, 0.0, -0.0, -0.0, 1.0] * (2 * n // 5)}))
    for text in ("SELECT upper(g) AS u, y, 1 / y AS v, count(*) FROM trips GROUP BY 1, 2, 3", "SELECT upper(g) AS u, y::VARCHAR AS v, count(*) FROM trips GROUP BY 1, 2",
                 "SELECT upper(g) AS u, y::VARCHAR AS v, y, count(*) FROM trips GROUP BY 1, 2, 3"):
        got, want = bw.sql(text, data.files), data.con.sql(text).to_arrow_table()
        assert sorted(map(str, got.drop(["y"] if "y" in got.column_names else []).to_pylist())) == sorted(map(str, want.drop(["y"] if "y" in want.column_names else []).to_pylist())), bw.explain(text, data.files)
    for text in ("SELECT upper(g) AS u, y + 0 AS z, min(1 / y), max(1 / y) FROM trips GROUP BY upper(g), y ORDER BY 1, 2", "SELECT upper(g) AS u, sum(CASE WHEN 1 / y > 0 THEN 1 ELSE 0 END) FROM trips GROUP BY upper(g), y ORDER BY 1, 2",
                 "SELECT upper(g) AS u, min(y::VARCHAR), max(y::VARCHAR) FROM trips GROUP BY upper(g), y ORDER BY 1, 2"):
        data.agree(text)
    assert data.way("SELECT upper(g) AS u, y, count(*) FROM trips GROUP BY 1, 2") == "both"         # as they are, they do no harm


def test_intervals(tmp_path):
    """A day of an interval may have 23 hours, and 24 hours are not a day."""
    begin = time(2024, 3, 29, 14, tzinfo=UTC)               # the clocks change in the night to the 31st
    data = Both(tmp_path, pa.table({"tz": pa.array([begin + dt.timedelta(hours=h) for h in range(24)], pa.timestamp("us", "UTC")), "ts": pa.array([time(2024, 3, 30) + dt.timedelta(hours=h) for h in range(24)], pa.timestamp("us")), "k": [1, 2] * 12}))
    for text in ("SELECT k, max(tz) + INTERVAL 24 HOUR AS a, max(tz) + INTERVAL 1 DAY AS b, max(tz) - INTERVAL '1 day -1 hours' AS c FROM trips GROUP BY k ORDER BY k",
                 "SELECT k, (max(tz) - min(tz) + INTERVAL 25 HOUR)::VARCHAR AS v, (INTERVAL (-1) HOUR)::VARCHAR AS w FROM trips GROUP BY k ORDER BY k"):
        assert data.way(text) == "both"
        data.agree(text)
    files = barrow.file._paths(str(tmp_path / "trips.brw"))      # with --split there are several, and a new process does not know this
    code = f"""if True:
        import barrow as bw, duckdb, pyarrow as pa
        text = "SELECT max(tz) + INTERVAL 24 HOUR AS a, max(tz) + INTERVAL 1 DAY AS b, (max(tz) + INTERVAL 1 DAY)::VARCHAR AS c FROM trips"
        con = duckdb.connect()
        con.register("trips", bw.open({files!r}).scan().to_arrow())
        got, want = bw.sql(text, {{"trips": bw.open({files!r})}}, engine="barrow"), con.sql(text).to_arrow_table()
        assert got.to_pylist() == want.to_pylist() and got["a"][0].value - got["b"][0].value == 3600 * 10**6, (got, want)"""
    subprocess.run([sys.executable, "-c", code], env={**os.environ, "TZ": "Europe/London", "PYTHONPATH": os.pathsep.join(sys.path)}, check=True)
    for text in ("SELECT max(ts + INTERVAL 25 HOUR), min(ts - INTERVAL '1 day -1 hours'), max(ts + INTERVAL '-1 hour') FROM trips", "SELECT time_bucket(INTERVAL 36 HOUR, ts) AS b, count(*) FROM trips GROUP BY 1 ORDER BY 1",
                 "SELECT time_bucket(INTERVAL '1 day 12 hours', ts) AS b, count(*) FROM trips GROUP BY 1 ORDER BY 1"):
        assert data.way(text) == "barrow"
        data.agree(text)


def test_values_of_several_units(tmp_path):
    """DuckDB has one TIME and one TIMESTAMPTZ, and a file has columns with several units of them."""
    n = 100
    data = Both(tmp_path, pa.table({"i": pa.array(range(n)), "a": pa.array(range(n), pa.time32("s")), "b": pa.array([7 * i for i in range(n)], pa.time64("us")),
                                    "c": pa.array(range(n), pa.timestamp("ms", "UTC")), "d": pa.array([None if i % 3 else i for i in range(n)], pa.timestamp("us", "UTC")),
                                    "e": pa.array([None if i % 3 else i for i in range(n)], pa.timestamp("ns", "UTC")), "f": pa.array(range(n), pa.timestamp("ns", "America/New_York"))}))
    for text in ("SELECT CASE WHEN i < 50 THEN a ELSE b END AS v, count(*) FROM trips GROUP BY 1 ORDER BY 1", "SELECT max(CASE WHEN i < 50 THEN b ELSE a END), min(coalesce(d, c)), max(coalesce(d, c)) FROM trips",
                 "SELECT coalesce(d, c) AS v, count(*) FROM trips GROUP BY 1 ORDER BY 1", "SELECT max(coalesce(e, f)) FROM trips"):
        assert data.way(text) == "barrow"
        data.agree(text)


def test_a_long_case(both):
    """Its time is linear, and the engine keeps no more than two values at once."""
    for n in (70, 3000):
        text = f"SELECT CASE {' '.join(f'WHEN i = {j} THEN {j % 7}' for j in range(n))} ELSE -1 END AS c, count(*) FROM trips GROUP BY 1 ORDER BY 1"
        if n == 70:
            assert both.way(text) == "barrow"
        both.agree(text)


def test_a_deep_case(both):
    for text in ("CASE WHEN i < {0} THEN {1} END", "CASE WHEN i > {0} THEN {0} ELSE {1} END"):
        x = "i"
        for k in range(100):
            x = text.format(k, x)
        text = f"SELECT count({x}), sum({x}) FROM trips"
        assert both.way(text) == "barrow"
        both.agree(text)


def test_what_only_the_engine_refuses(tmp_path):
    """`explain` tries the query on no rows, so it knows what the types forbid."""
    data = Both(tmp_path, pa.table({"i": [1, 2], "p": pa.array([Decimal(1), Decimal(2)], pa.decimal128(18, 0)), "q": pa.array([Decimal("0.5"), None], pa.decimal128(19, 19))}))
    deep = "i"
    for _ in range(70):
        deep = f"(i - {deep})"
    for text, why in (("SELECT min(CASE WHEN i < 2 THEN p ELSE q END) AS v FROM trips", "too far apart"), (f"SELECT sum({deep}) AS v FROM trips", "more than 64 values at once")):
        assert why in bw.explain(text, data.files) and data.way(text) == "duckdb"
        data.agree(text)
        with pytest.raises(bw.BarrowError, match=why):
            bw.sql(text, data.files, engine="barrow")


def test_a_column_that_a_join_made_null(tmp_path):
    """WHERE z.k IS NULL keeps the rows without a match. What else a condition says of that table is then about nulls."""
    data = Both(tmp_path, pa.table({"k": range(-3, 40), "x": range(7, 50)}))
    for test in ("z.k IS NULL AND z.w IS NULL", "z.k IS NULL AND z.w > 3", "z.w IS NULL AND z.k IS NULL", "z.k IS NULL AND t.x > 30", "z.k IS NULL AND t.x > z.w", "z.k IS NULL AND (z.w IS NULL OR t.x = 30)", "z.w > 3 AND z.k IS NULL", "z.k IS NULL AND NOT (z.w IS NULL)"):
        for text in (f"WITH m AS (SELECT t.x, {test} AS missing FROM trips t LEFT JOIN zones z ON t.k = z.k) SELECT count(*), sum(x) FROM m WHERE missing",
                     f"SELECT count(*), sum(x) FROM trips t LEFT JOIN zones z ON t.k = z.k WHERE {test}"):
            data.agree(text)


def test_hints_that_the_engine_refuses(tmp_path):
    """When DuckDB answers, it gets only conditions that barrow can test."""
    times = [dt.datetime(2020, m, 1, tzinfo=dt.timezone.utc) for m in (1, 6)]
    data = Both(tmp_path, pa.table({"u": pa.array(times, pa.timestamp("us", "UTC")), "p": pa.array(times, pa.timestamp("us", "Europe/Paris")), "q": pa.array([Decimal("1e-22"), Decimal(0)], pa.decimal128(38, 25)), "i": pa.array([0, 1], pa.int32())}))
    deep = "i"
    for _ in range(60):
        deep = f"CASE WHEN {deep} > q THEN i ELSE 1 END"
    for test in ("u <= p", "q <= i", f"{deep} > q"):
        for text in (f"SELECT count(*) FROM trips WHERE {test}", f"SELECT i FROM trips WHERE {test} ORDER BY i LIMIT 1", f"SELECT median(i) FROM trips WHERE {test}"):
            data.agree(text)


def test_hints_and_the_condition_of_a_dataset(both):
    """barrow tests the condition of the query, and that of the dataset stays, also when it is calculated."""
    d = bw.dataset(both.files["trips"], col("k") * 2 > 7)
    for test in ("name LIKE '%a%'", "k + 0 < 30 AND name LIKE '%a%'"):
        got = bw.sql(f"SELECT upper(g) AS u, k FROM trips WHERE {test}", trips=d)
        want = both.con.sql(f"SELECT upper(g) AS u, k FROM trips WHERE {test} AND k * 2 > 7").fetchall()
        assert sorted(got["k"].to_pylist()) == sorted(k for _, k in want) and len(want) > 0


def test_nulls_of_a_case(both):
    """A CASE in a CASE has the inner one once, and so the query stays small."""
    e = "s"
    for _ in range(16):
        e = f"CASE WHEN ({e}) IS NULL THEN k ELSE s END"
    for test, way in ((f"({e}) IS NULL", "barrow"), ("(CASE WHEN k > 3 THEN s + 1 END) IS NULL", "duckdb"), ("length(name) IS NULL", "barrow"), ("(CASE WHEN k > 3 THEN name END) IS NOT NULL", "barrow"), ("(k > s) IS NULL", "barrow"), ("s + k IS NOT NULL", "barrow")):
        text = f"SELECT count(*) FROM trips WHERE {test}"
        both.agree(text)
        said = bw.explain(text, both.files)
    assert (both.way(text) == way and " steps" not in said) if way != "steps" else " steps" in said, said


def test_many_constants(both):
    """A calculated value is compared with each of them, and DuckDB has a hash table."""
    few, many = ", ".join(map(str, range(5))), ", ".join(map(str, range(400)))
    for test, way in ((f"k % 7 IN ({few})", "barrow"), (f"k % 7 IN ({many})", "duckdb"), (f"k % 7 NOT IN ({many})", "duckdb"), (f"k IN ({many})", "barrow"), (f"k IN ({many}, s)", "barrow"), (f"k NOT IN ({few}, s)", "barrow")):
        text = f"SELECT count(*) FROM trips WHERE {test}"
        both.agree(text)
        assert both.way(text) == way, text
    for n, way in ((2, "barrow"), (3, "both")):             # each condition reads the text again, and there are few names
        text = f"SELECT CASE {' '.join(f'WHEN length(name) < {i + 2} THEN {i}' for i in range(n))} ELSE 9 END AS v, count(*) FROM trips GROUP BY 1 ORDER BY 1"
        both.agree(text)
        assert both.way(text) == way, text


def test_groups_that_are_nearly_rows(tmp_path):
    """Smaller groups help only when they are few: a and b have few values, and the pairs of them are many."""
    r = random.Random(3)
    data = Both(tmp_path, pa.table({"a": [f"a{r.randrange(200)}" for _ in range(8192)], "b": [f"b{r.randrange(200)}" for _ in range(8192)], "c": ["x", "y"] * 4096}), rg_rows=8192)
    assert data.way("SELECT upper(a) AS v, count(*) FROM trips GROUP BY 1") == data.way("SELECT upper(a) AS v, c, count(*) FROM trips GROUP BY 1, 2") == "both"
    assert data.way("SELECT upper(a) AS v, b, count(*) FROM trips GROUP BY 1, 2") == data.way("SELECT a || b AS v, count(*) FROM trips GROUP BY 1") == "duckdb"
    n, few = 1 << 17, np.arange(1 << 17) // 1024 * 1024
    mixed = np.random.default_rng(1).permuted(np.arange(n).reshape(-1, 1024), axis=1).ravel()       # each block has a small range of its own
    moment = pa.array(np.arange(n) // 64 * 10**6, pa.timestamp("us"))
    data = Both(tmp_path, pa.table({"id": mixed, "wide": mixed * 8 + few, "g": pa.array(["a", "b", "c", "d"] * (n // 4)), "ts": moment, "k": mixed % 1000}), rg_rows=n)
    for way, keys in (("duckdb", "round(id / 1000)"), ("duckdb", "round(wide / 1000)"), ("both", "strftime(ts, '%Y-%m-%d')"), ("both", "round(k / 10)"), ("duckdb", "upper(g), id + 1"), ("both", "upper(g), id % 7"),
                      ("both", "upper(g), hour(ts)"), ("both", "upper(g), date_trunc('day', ts)"), ("duckdb", "upper(g), k, date_trunc('second', ts)"), ("both", "upper(g), CASE WHEN id > 5 THEN 1 ELSE 0 END"), ("both", "upper(g), id > 7"),
                      ("both", "k % 7, round(k / 10)"), ("both", "year(ts), month(ts), strftime(ts, '%Y-%m')"), ("both", "CASE WHEN k < 10 THEN 'few' ELSE g END, length(g), upper(g), round(k / 10)"),
                      ("duckdb", "id % 7, round(id / 10)")):
        text = f"SELECT {keys}, count(*) AS n FROM trips GROUP BY ALL"
        assert data.way(text) == way, text
        data.agree(text, False)


def test_too_many_groups_for_a_float(tmp_path):
    """The number of groups that there could be is larger than any float."""
    n = 1 << 14
    values = np.random.default_rng(1).permutation(n)
    data = Both(tmp_path, pa.table({**{f"u{i}": values + i for i in range(80)}, "s": ["a", "b"] * (n // 2)}), rg_rows=n)
    text = f"SELECT {', '.join(f'u{i}' for i in range(80))}, upper(s) AS v, count(*) FROM trips GROUP BY ALL"
    assert "the function upper" in bw.explain(text, data.files)


def test_deep_conditions(both):
    """`explain` knows how deep they can be, for groups and for rows."""
    for levels, first, way in ((99, "AND", "barrow"), (99, "OR", "barrow"), (100, "OR", "barrow"), (100, "AND", "duckdb"), (101, "OR", "duckdb"), (102, "AND", "duckdb")):
        where, op = "k > 1", first
        for i in range(levels):
            where, op = f"({where} {op} i <> {i + 100})", {"AND": "OR", "OR": "AND"}[op]
        for text in (f"SELECT k FROM trips WHERE {where}", f"SELECT k FROM trips WHERE {where} ORDER BY k LIMIT 3", f"SELECT k, count(*) FROM trips WHERE {where} GROUP BY k"):
            assert both.way(text) == way, (levels, first, text[:60])
            both.agree(text, "LIMIT" in text)
            if way == "barrow":
                bw.sql(text, both.files, engine="barrow")
            else:
                with pytest.raises(bw.BarrowError, match="more than 100 deep"):
                    bw.sql(text, both.files, engine="barrow")
                assert "more than 100 deep" in bw.explain(text, both.files)
    where = "x > 0.5"           # that is NOT (x <= 0.5) here, and a NOT is no level
    for i in range(99):
        where = f"({where} {('OR', 'AND')[i % 2]} i <> {i + 100})"
    for text in (f"SELECT k FROM trips WHERE {where}", f"SELECT k, count(*) FROM trips WHERE {where} GROUP BY k"):
        assert both.way(text) == "barrow"
        both.agree(text, False, engine="barrow")


def test_keys_of_the_smaller_table(both):
    """They are calculated once for each of its rows that counts, and next to keys of the other table."""
    join = "FROM trips t JOIN zones z ON t.k = z.k"
    for keys, way in (("length(z.name)", "both"), ("CASE WHEN z.w > 3 THEN 'far' ELSE z.name END", "both"), ("hour(t.ts), length(z.name)", "both"), ("length(z.name), t.b, t.s + 1", "both"), ("z.w % 2, t.b", "duckdb"), ("t.k + z.k", "both"), ("t.k + z.w", "barrow"),
                      ("z.name", "barrow"), ("hour(t.ts)", "barrow")):
        for text in (f"SELECT {keys}, count(*) AS n, sum(t.s) AS v {join} GROUP BY ALL", f"SELECT {keys}, max(t.x) AS v {join} WHERE t.y > 1 AND z.w < 6 GROUP BY ALL"):
            assert both.way(text) == way, text
            both.agree(text, False)
    for keys in ("length(z.name)", "hour(t.ts)", "length(z.name), hour(t.ts)"):         # with an aggregate of the smaller table
        both.agree(f"SELECT {keys}, sum(z.w) AS v {join} GROUP BY ALL", False)
        both.agree(f"SELECT {keys}, count(DISTINCT t.g) AS v {join} GROUP BY ALL", False)


def test_keys_of_a_table_that_is_hardly_smaller(tmp_path):
    """Then barrow calculates them for each row, and needs no help."""
    n = 3000
    bw.write_table(pa.table({"k": np.arange(n) % 100, "a": np.arange(n) % 7}), tmp_path / "t.brw")
    for rows, way in ((n - 1, "barrow answers it."), (n // 10, "barrow answers it."), (n // 10 - 1, "barrow makes the groups")):
        bw.write_table(pa.table({"k": np.arange(rows), "name": [f"{'x' * (i % 5)}" for i in range(rows)]}), tmp_path / "s.brw")
        files = {x: tmp_path / f"{x}.brw" for x in "ts"}
        for value in ("count(*)", "sum(t.a)", "sum(t.a * s.k)"):
            text = f"SELECT length(s.name) AS v, {value} AS n FROM t JOIN s ON t.k = s.k GROUP BY 1 ORDER BY 1"
            assert bw.explain(text, files).startswith(way), (rows, text)
            assert bw.sql(text, files) == bw.sql(text, files, engine="duckdb")


def test_keys_that_nobody_sees(both):
    """A computed key that is not in the result still makes groups, or an error."""
    for text in ("SELECT g, count(*) FROM trips GROUP BY g, random()", "SELECT g FROM (SELECT DISTINCT g, uuid() AS u FROM trips)"):
        assert bw.sql(text, both.files).num_rows == 5000
    with pytest.raises(duckdb.ConversionException):
        bw.sql("SELECT i FROM trips GROUP BY i, i::TINYINT", both.files)


def test_paths_in_any_query(tmp_path, monkeypatch):
    """DuckDB cannot bind some queries before it knows the columns. The names of the files must be found without that."""
    monkeypatch.chdir(tmp_path)
    con = duckdb.connect()
    for name, k in (("a", [1, 2, 2, 3]), ("b", [2, 3, 3])):
        table = pa.table({"k": k, "v": range(len(k))})
        bw.write_table(table, f"{name}.brw")
        con.register("source", table)
        con.execute(f"CREATE TABLE {name} AS FROM source")
    for text in ("SELECT k, count(*) FROM 'a.brw' JOIN 'b.brw' USING (k) GROUP BY k ORDER BY k", "SELECT k FROM 'a.brw' SEMI JOIN 'b.brw' USING (k) ORDER BY k", "SELECT columns('k') FROM 'a.brw' ORDER BY 1",
                 "SELECT count(*) FROM (SELECT k FROM 'a.brw') NATURAL JOIN (SELECT k FROM 'b.brw')", "SELECT * FROM (UNPIVOT 'a.brw' ON k, v) ORDER BY ALL", "SELECT * FROM (PIVOT 'a.brw' ON k IN (1, 2) USING count(*)) ORDER BY ALL",
                 "WITH \"c.brw\" AS (FROM 'a.brw') SELECT count(*) FROM \"c.brw\" WHERE k IN (SELECT k FROM 'b.brw')", "SELECT (SELECT max(k) FROM 'b.brw') + min(k) AS n FROM 'a.brw'"):
        assert bw.sql(text).equals(con.sql(text.replace("'a.brw'", "a").replace("'b.brw'", "b")).to_arrow_table()), text
    # a name in WITH hides the file only where it holds
    assert bw.sql("""WITH "a.brw" AS (FROM "a.brw" WHERE k > 1) SELECT count(*) FROM "a.brw" """)[0].to_pylist() == [3]
    assert bw.sql("""SELECT k, (WITH "a.brw" AS (SELECT 7 AS z) SELECT z FROM "a.brw") AS z FROM "a.brw" JOIN "b.brw" USING (k) GROUP BY k ORDER BY k""").to_pydict() == {"k": [2, 3], "z": [7, 7]}
    assert bw.sql("""WITH "New.brw" AS (SELECT 1 AS k) SELECT count(*) FROM "new.brw" JOIN "a.brw" USING (k)""")[0].to_pylist() == [1]
    # a text that only looks like a path, and names in another case
    assert bw.sql("SELECT k FROM a JOIN b USING (k) WHERE 'x.brw' <> '' GROUP BY k ORDER BY k", a="a.brw", b="b.brw")[0].to_pylist() == [2, 3]
    assert bw.sql("SELECT count(*) FROM 'A.brw'", {"a.brw": "a.brw"})[0].to_pylist() == [4]
    with pytest.raises(bw.BarrowError, match="missing.brw: No such file"):
        bw.sql("SELECT count(*) FROM 'missing.brw'")


def test_a_large_table_below_a_small_one(tmp_path, monkeypatch):
    """barrow reads the large one row by row. After LEFT JOIN it cannot: then it holds the columns in memory, up to a limit."""
    monkeypatch.setattr("barrow.translate._MOST_LARGER", 50_000)
    n = 60_000
    bw.write_table(pa.table({"k": np.arange(n) % 9, "g": np.arange(n) % 5}), tmp_path / "large.brw")
    bw.write_table(pa.table({"k": range(8), "w": range(8)}), tmp_path / "small.brw")
    files = {x: tmp_path / f"{x}.brw" for x in ("large", "small")}
    text = "SELECT l.g, count(s.{}) AS n FROM small s {} JOIN large l ON l.k = s.k GROUP BY l.g ORDER BY l.g"
    for column, how, barrow in (("w", "", True), ("k", "", True), ("w", "LEFT", False), ("k", "RIGHT", True)):
        said = bw.explain(text.format(column, how), files)
        assert said == "barrow answers it." if barrow else "columns of a table that is much larger" in said, said
        assert bw.sql(text.format(column, how), files) == bw.sql(text.format(column, how), files, engine="duckdb")
    for where, barrow in (("s.k = 3", True), ("s.k > 3", False)):         # with few rows of the small table, barrow needs only a part of the large one
        filtered = text.format("w", "LEFT").replace("GROUP BY", f"WHERE {where} GROUP BY")
        assert (bw.explain(filtered, files) == "barrow answers it.") == barrow, where
        assert bw.sql(filtered, files) == bw.sql(filtered, files, engine="duckdb")
    monkeypatch.undo()
    assert bw.explain(text.format("w", "LEFT"), files) == "barrow answers it."
    assert bw.sql(text.format("w", "LEFT"), files) == bw.sql(text.format("w", "LEFT"), files, engine="duckdb")


def test_long_queries(both):
    """A chain of OR is as deep as it is long, and each step of a chain of subqueries may triple an expression."""
    pairs = " OR ".join(f"(k = {i % 12} AND s = {i})" for i in range(1000))
    assert both.way(f"SELECT count(*) FROM trips WHERE {pairs}") == "barrow"
    # DuckDB itself ends the process on some systems, so the judge gets the same condition in another form.
    assert bw.sql(f"SELECT count(*) FROM trips WHERE {pairs}", both.files)[0][0].as_py() == both.con.sql("SELECT count(*) FROM trips WHERE s BETWEEN 0 AND 999 AND k = s % 12").fetchall()[0][0]
    text = f"SELECT k, count(*) FROM trips GROUP BY k HAVING {' OR '.join(f'(k = {i % 12} AND count(*) > {i})' for i in range(2500))} ORDER BY k"
    assert "very long expressions" in bw.explain(text, both.files)
    assert bw.sql(text, both.files)["k"].to_pylist() == both.con.sql("SELECT k FROM trips WHERE k IS NOT NULL GROUP BY k HAVING count(*) > k ORDER BY k").to_arrow_table()["k"].to_pylist()
    steps = ["c0 AS (SELECT g, sum(y) AS s FROM trips GROUP BY g)"] + [f"c{i} AS (SELECT g, s - s * s / 100 AS s FROM c{i - 1})" for i in range(1, 12)]
    text = f"WITH {', '.join(steps)} SELECT g, s FROM c11 ORDER BY g"
    assert "a very long expression" in bw.explain(text, both.files)
    both.agree(text)


def test_a_query_inside_of_another(both):
    """A generator that is a table asks for a query of its own."""
    schema = pa.schema([("n", pa.int64())])

    def rows():
        for g in "pq":
            yield pa.record_batch([bw.sql(f"SELECT median(k)::BIGINT AS n FROM trips WHERE g = '{g}'", both.files)["n"].combine_chunks()], schema=schema)
    assert bw.sql("SELECT count(*) AS n FROM o", o=pa.RecordBatchReader.from_batches(schema, rows()))["n"].to_pylist() == [2]


def test_threads_share_connections(both):
    """A thread that asks after another one takes its connections, and does not start databases of its own."""
    bw.sql("SELECT median(k) FROM trips", both.files)
    before = len(barrow.translate._free)
    for _ in range(5):
        worker = threading.Thread(target=bw.sql, args=("SELECT median(k) FROM trips", both.files))
        worker.start()
        worker.join()
    assert len(barrow.translate._free) == before
    # nor does the pool keep the empty tables of all files that it has ever seen
    for i in range(250):
        bw.sql("SELECT 1", {f"t{i}": both.files["zones"]})
    assert sum(len(x.empty) for x in barrow.translate._free) <= 100 * len(barrow.translate._free)


@pytest.mark.skipif(not hasattr(os, "fork"), reason="needs fork")
def test_fork(both):
    """The databases have no threads in the child of a fork. It must make new ones, and it must be able to end."""
    code = f"""if True:
        import multiprocessing, os, sys, warnings
        warnings.simplefilter("ignore")
        import barrow as bw
        files = {{"trips": {both.files["trips"].path!r}}}
        ask = lambda *_: bw.sql("SELECT median(k), count(*) FROM trips", files).num_rows
        ask()
        def work(i): return ask()
        with multiprocessing.get_context("fork").Pool(2) as pool:
            assert pool.map(work, range(4)) == [1] * 4
        child = os.fork()
        if not child:
            sys.exit(ask())
        print(os.waitstatus_to_exitcode(os.waitpid(child, 0)[1]))"""
    run = subprocess.run([sys.executable, "-c", code], env={**os.environ, "PYTHONPATH": str(Path(bw.__file__).parents[1])}, capture_output=True, text=True, timeout=60)
    assert run.stdout == "1\n", run.stderr
