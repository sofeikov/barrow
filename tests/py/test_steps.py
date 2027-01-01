"""Queries of several steps: subqueries, WITH, groups of groups, and the rows of a join. DuckDB is the judge."""

import math
import os
import random
from concurrent.futures import ThreadPoolExecutor
from contextlib import suppress
from decimal import Decimal

import duckdb
import numpy as np
import pyarrow as pa
import pytest

import barrow as bw
import barrow.translate

# ---- tables ----
#
# `t` is long, `z` has several rows for most keys, and `u` has one row for each key. Sums of these floats are exact.

KINDS = {"k": "int", "n": "int", "x": "float", "d": "dec", "g": "text", "da": "date"}
TABLES = {"t": ["k", "n", "x", "d", "g", "da"], "z": ["k", "n", "x", "d", "g", "da"], "u": ["k", "n", "x", "g"]}


def table(name: str, rows: int, seed: int) -> pa.Table:
    r = random.Random(f"{name}{seed}")

    def some(values, nulls=0.08):
        return [None if r.random() < nulls else r.choice(values) for _ in range(rows)]
    if name == "u":
        keys = r.sample(range(-2, 60), rows)
        return pa.table({"k": pa.array(keys, pa.int64()), "n": pa.array(some(range(8)), pa.int32()), "x": some([0.5 * i for i in range(1, 9)]), "g": some(["p", "q", "r", "s", "no"])})
    return pa.table({
        "k": pa.array(some(range(50)) if name == "t" else some(range(5, 70)), pa.int32() if name == "t" else pa.int64()),
        "n": pa.array(some(range(8)), pa.int16()),
        "x": pa.array(some([0.25 * i for i in range(-8, 20)] + ([-0.0, math.nan] if seed % 3 == 0 else [])), pa.float64()),
        "d": pa.array(some([Decimal(i).scaleb(-2) for i in range(-300, 2000, 37)]), pa.decimal128(12, 2)),
        "g": pa.array(some(["p", "q", "r", "s", "", "pq", "13-5"]), pa.string()),
        "da": pa.array(some(range(18000, 18030)), pa.int32()).cast(pa.date32()),
    })


class Both:
    def __init__(self, path, seed: int, rows: int = 1200):
        self.files, self.con = {}, duckdb.connect(config={"threads": 2})
        for name, n in (("t", rows), ("z", rows // 4), ("u", 40)):
            source = table(name, n, seed)
            bw.write_table(source, path / f"{name}.brw", rg_rows=1024)
            self.files[name] = bw.open(path / f"{name}.brw")
            self.con.register("source", source)
            self.con.execute(f"CREATE TABLE {name} AS FROM source")

    def steps(self, text: str) -> int:
        """In how many steps barrow answers a query, and 0 if DuckDB does."""
        said = bw.explain(text, self.files)
        if said.startswith("DuckDB"):
            return 0
        return int(said.split(" in ")[1].split(" steps")[0]) if " steps" in said else 1

    def agree(self, text: str, **options) -> pa.Table:
        try:
            want = self.con.sql(text).to_arrow_table()
        except duckdb.Error as why:
            with pytest.raises(type(why)):
                bw.sql(text, self.files, **options)
            return pa.table({})
        try:
            got = bw.sql(text, self.files, **options)
        except duckdb.InvalidInputException:    # DuckDB sees that a subquery has several rows only if it gets that far, and with files it may
            with pytest.raises(duckdb.InvalidInputException, match="More than one row"):
                bw.sql(text, self.files, engine="duckdb")
            return want
        assert got.schema == want.schema, text
        rows, right = (sorted(zip(*(c.to_pylist() for c in t.columns)), key=place) for t in (got, want))
        assert len(rows) == len(right) and all(map(equal, rows, right)), \
            f"{text}\n{bw.explain(text, self.files)}\n{len(rows)} and {len(right)} rows\n" + "\n".join(f"{a} and not {b}" for a, b in zip(rows, right) if not equal(a, b))[:500]
        return got


def place(row):
    return [(v is None, v != v, "" if v is None or v != v else f"{v + 0.0:.9g}" if isinstance(v, float) else str(v)) for v in row]


def equal(a, b) -> bool:
    """Floats may differ in the last digits, as averages are rounded in another way, and 0 may be -0."""
    return all(x == y or x != x and y != y or isinstance(x, float) and isinstance(y, float) and math.isclose(x, y, rel_tol=1e-12) for x, y in zip(a, b))


# ---- one test for each rule ----

@pytest.fixture(scope="module")
def few(tmp_path_factory):
    """Tables that one can check by hand. Customer 3 has no order, and customer 9 of an order is not in `c`."""
    path, files = tmp_path_factory.mktemp("few"), {}
    for name, data in {
        "c": pa.table({"id": pa.array([1, 2, 3, 4], pa.int32()), "name": ["Ann", "Bob", "Cid", "Dee"], "town": ["x", "y", "x", None]}),
        "o": pa.table({"cust": pa.array([1, 1, 1, 2, 2, 4, 9, None], pa.int32()), "price": pa.array([Decimal(p) for p in ("5.00", "7.50", "1.00", "20.00", "20.00", "3.00", "8.00", "9.00")], pa.decimal128(12, 2)),
                       "shop": [1, 2, 2, 5, 5, 7, 7, 7], "w": [0.5, None, 0.0, 2.0, 4.0, 1.0, 1.0, 1.0]}),
    }.items():
        bw.write_table(data, path / f"{name}.brw")
        files[name] = bw.open(path / f"{name}.brw")
    return files


def rows(text: str, files: dict, steps: int | None = None) -> list[tuple]:
    """The sorted rows of a query that barrow answers, in this number of steps, and DuckDB gives the same."""
    found = [sorted((tuple(r.values()) for r in bw.sql(text, files, engine=e).to_pylist()), key=place) for e in ("barrow", "duckdb")]
    assert found[0] == found[1]
    if steps:
        said = bw.explain(text, files)
        assert (f" in {steps} steps" in said) if steps > 1 else " steps" not in said, said
    return found[0]


def test_one_value(few):
    """A subquery that stands for one value. What has no row is null, and a count of nothing is 0."""
    assert rows("SELECT count(*) FROM o WHERE price > (SELECT avg(price) FROM o)", few, 2) == [(2,)]
    assert rows("SELECT cust FROM o WHERE price = (SELECT max(price) FROM o WHERE cust = 1)", few, 2) == [(1,)]
    assert rows("SELECT shop FROM o WHERE cust = (SELECT id FROM c WHERE name = 'Dee')", few, 2) == [(7,)]
    assert rows("SELECT cust, sum(price) FROM o GROUP BY cust HAVING sum(price) > (SELECT 2 * avg(price) FROM o)", few, 2) == [(2, Decimal("40.00"))]
    assert rows("SELECT name, (SELECT count(*) FROM o WHERE cust = id) FROM c", few) == [("Ann", 3), ("Bob", 2), ("Cid", 0), ("Dee", 1)]
    assert rows("SELECT name, (SELECT max(price) FROM o WHERE cust = id) FROM c", few) == [("Ann", Decimal("7.50")), ("Bob", Decimal("20.00")), ("Cid", None), ("Dee", Decimal("3.00"))]
    assert rows("SELECT name FROM c WHERE (SELECT count(*) FROM o WHERE cust = id) < 2", few) == [("Cid",), ("Dee",)]
    assert rows("SELECT name FROM c WHERE (SELECT count(*) FROM o WHERE cust = id) > 1 AND (SELECT count(*) FROM o WHERE cust = id AND shop = 1) <> id", few) == [("Bob",)]
    assert rows("SELECT count(*) FROM o a WHERE price < (SELECT avg(price) FROM o b WHERE b.cust = a.cust)", few) == [(1,)]          # 4.5 for customer 1
    assert rows("SELECT price, (SELECT name FROM c WHERE id = cust) FROM o WHERE shop = 7", few) == [(Decimal("3.00"), "Dee"), (Decimal("8.00"), None), (Decimal("9.00"), None)]


def test_several_rows_for_one_value(few):
    """DuckDB says what is wrong with it."""
    for text in ("SELECT count(*) FROM c WHERE id = (SELECT cust FROM o WHERE shop = 2)", "SELECT (SELECT price FROM o WHERE cust = id) FROM c"):
        with pytest.raises(duckdb.InvalidInputException, match="More than one row"):
            bw.sql(text, few)
        with pytest.raises(bw.BarrowError, match="several rows"):
            bw.sql(text, few, engine="barrow")


def test_an_aggregate_always_has_a_row(few):
    """So EXISTS with one is true for all rows, and an aggregate of it sees the 0 or the null of customer 3."""
    for text, right in {
        "SELECT count(*) FROM c WHERE EXISTS (SELECT count(*) FROM o WHERE cust = id)": 4,
        "SELECT count(*) FROM c WHERE EXISTS (SELECT sum(price) FROM o WHERE cust = id)": 4,
        "SELECT sum((SELECT count(s) FROM (SELECT sum(price) AS s FROM o WHERE cust = id))) FROM c": 3,
        "SELECT sum((SELECT count(*) FROM (SELECT sum(price) AS s FROM o WHERE cust = id))) FROM c": 4,
        "SELECT sum((SELECT sum(n) + 1 FROM (SELECT count(*) AS n FROM o WHERE cust = id))) FROM c": 10,
        "SELECT count((SELECT count(*) FROM o WHERE cust = id HAVING count(*) < 2)) FROM c": 2,
    }.items():
        assert bw.sql(text, few).column(0).to_pylist() == bw.sql(text, few, engine="duckdb").column(0).to_pylist() == [right], text


def test_groups_as_a_table(few):
    assert rows("SELECT n, count(*) FROM (SELECT cust, count(*) AS n FROM o GROUP BY cust) GROUP BY n", few, 2) == [(1, 3), (2, 1), (3, 1)]
    assert rows("SELECT name, s FROM c JOIN (SELECT cust, sum(price) AS s FROM o GROUP BY cust) ON id = cust", few, 2) == [("Ann", Decimal("13.50")), ("Bob", Decimal("40.00")), ("Dee", Decimal("3.00"))]
    assert rows("SELECT name, s FROM c LEFT JOIN (SELECT cust, sum(price) AS s FROM o GROUP BY cust) ON id = cust WHERE town = 'x'", few, 2) == [("Ann", Decimal("13.50")), ("Cid", None)]
    assert rows("SELECT name FROM c WHERE id IN (SELECT cust FROM o GROUP BY cust HAVING count(*) > 1)", few, 2) == [("Ann",), ("Bob",)]
    assert rows("SELECT name FROM c WHERE id NOT IN (SELECT cust FROM o WHERE cust > 0 GROUP BY cust HAVING count(*) > 1)", few, 2) == [("Cid",), ("Dee",)]
    assert rows("SELECT name, upper(name), s / 2 FROM c JOIN (SELECT cust, sum(price) AS s FROM o GROUP BY cust) ON id = cust WHERE s > 30", few, 2) == [("Bob", "BOB", 20.0)]


def test_with(few):
    """One step makes the groups for all who use them, and each of them may change its columns."""
    text = "WITH s AS (SELECT cust, sum(price) AS s, count(*) AS n FROM o GROUP BY cust) "
    assert rows(text + "SELECT cust FROM s WHERE s = (SELECT max(s) FROM s)", few, 3) == [(2,)]
    assert rows(text + "SELECT a.cust, b.cust AS other FROM s a JOIN s b ON a.n = b.n WHERE a.cust < b.cust", few, 2) == [(4, 9)]
    assert rows(text + "SELECT a.twice, b.s FROM (SELECT n * 2 AS twice, cust AS k FROM s) a JOIN s b ON a.k = b.cust WHERE b.s > (SELECT avg(s) FROM s)", few) == [(4, Decimal("40.00"))]
    assert rows("WITH x AS (FROM o WHERE price > 4) SELECT count(*) FROM x a JOIN x b ON a.cust = b.cust", few, 1) == [(4 + 4 + 1,)]
    # one with a condition on two tables
    pairs = "WITH x AS (SELECT id, shop, name FROM c JOIN o ON id = cust WHERE shop > id) "
    assert rows(pairs + "SELECT a.name, count(*), sum(b.shop) FROM x a JOIN x b ON a.id = b.id GROUP BY a.name", few, 1) == [("Ann", 4, 8), ("Bob", 4, 20), ("Dee", 1, 7)]
    # Each WITH uses the one before it twice. So many tables are for DuckDB.
    deep = "WITH a0 AS (SELECT id FROM c)" + "".join(f", a{i + 1} AS MATERIALIZED (SELECT x.id FROM a{i} x JOIN a{i} y ON x.id = y.id)" for i in range(8))
    with pytest.raises(bw.BarrowError, match="more than 200 tables"):
        bw.sql(deep + " SELECT count(*) FROM a8 WHERE id > 1", few, engine="barrow")
    assert bw.sql(deep + " SELECT count(*) FROM a8 WHERE id > 1", few).column(0).to_pylist() == [3]


def test_exists(few):
    """EXISTS with something else than = asks for the smallest and the largest value of each group."""
    def names(condition):
        return "".join(x[0] for x, in rows(f"SELECT name FROM c WHERE {condition}", few))
    assert names("EXISTS (SELECT 1 FROM o WHERE cust = id AND shop <> id)") == "ABD"
    assert names("NOT EXISTS (SELECT 1 FROM o WHERE cust = id AND shop <> id)") == "C"
    assert names("EXISTS (SELECT 1 FROM o WHERE cust = id AND shop > id + 1)") == "BD"
    assert names("EXISTS (SELECT 1 FROM o WHERE cust = id AND shop * 2 <= id * 2)") == "A"
    assert names("NOT EXISTS (SELECT 1 FROM o WHERE cust = id AND shop >= id + 3)") == "AC"
    assert names("EXISTS (SELECT 1 FROM o) AND id > 3") == "D"
    assert names("EXISTS (SELECT 1 FROM o WHERE price > 100)") == ""
    assert names("NOT EXISTS (SELECT 1 FROM o WHERE price > 100) AND id < 3") == "AB"


def test_equal_later(few):
    """The query around is compared twice with the same column. Only both conditions together are right."""
    text = "SELECT count(*) FROM o a WHERE price >= (SELECT max(price) FROM o b WHERE {} AND {})"
    for x, y in (("b.shop < a.cust + 1", "a.cust = b.cust"), ("a.cust = b.cust", "b.shop < a.cust + 1")):
        assert rows(text.format(x, y), few) == [(3,)]


def test_rows_of_a_join(few):
    """They come as often as they are there, also when they are equal."""
    assert rows("SELECT name, shop FROM c JOIN o ON id = cust", few, 1) == [("Ann", 1), ("Ann", 2), ("Ann", 2), ("Bob", 5), ("Bob", 5), ("Dee", 7)]
    assert rows("SELECT upper(name), w * 2 FROM c JOIN o ON id = cust WHERE shop <> 5", few, 1) == [("ANN", 0.0), ("ANN", 1.0), ("ANN", None), ("DEE", 2.0)]
    got = bw.sql("SELECT name, price FROM c JOIN o ON id = cust ORDER BY price DESC, name LIMIT 3 OFFSET 1", few, engine="barrow").to_pylist()
    assert [tuple(r.values()) for r in got] == [("Bob", Decimal("20.00")), ("Ann", Decimal("7.50")), ("Ann", Decimal("5.00"))]


def test_first_rows_of_a_join(tmp_path):
    """They come from the first rows of the table that is sorted, if the join leaves enough of them. If not, the join reads the whole table."""
    n = 50_000
    bw.write_table(pa.table({"k": np.arange(n) % 1000, "v": np.arange(n)[::-1], "part": np.arange(n) // 50}), tmp_path / "t.brw")
    bw.write_table(pa.table({"k": range(1000), "s": [f"s{i % 7}" for i in range(1000)], "rare": [int(i == 500) for i in range(1000)]}), tmp_path / "z.brw")
    files = {x: bw.open(tmp_path / f"{x}.brw") for x in ("t", "z")}
    text = "SELECT v, s FROM t JOIN z ON t.k = z.k {} ORDER BY v DESC LIMIT 5{}"
    for where, offset, steps in (("", "", 2), ("WHERE s = 's3'", " OFFSET 7", 2), ("WHERE v < 900", "", 2), ("WHERE rare = 1", "", 1), ("WHERE rare = 1 AND v < 900", "", 1)):
        said = bw.explain(text.format(where, offset), files)
        assert f"in {steps} steps" in said if steps > 1 else said == "barrow answers it.", said
        assert bw.sql(text.format(where, offset), files, engine="barrow").equals(bw.sql(text.format(where, offset), files, engine="duckdb")), where
    # Half of `z` satisfies this, but no row that belongs to the first ones of `t`. barrow sees it after the join, and joins again.
    for where, right in {"WHERE z.k >= 500": [24999, 24998, 24997, 24996, 24995], "WHERE z.k >= 500 AND t.k <> 1": [24999, 24997, 24996, 24995, 24994]}.items():
        last = f"SELECT v, s FROM t JOIN z ON t.part = z.k {where} ORDER BY v DESC LIMIT 5"
        assert "in 2 steps" in bw.explain(last, files)
        assert bw.sql(last, files, engine="barrow").column(0).to_pylist() == right == bw.sql(last, files, engine="duckdb").column(0).to_pylist()


def test_too_many_rows(tmp_path, monkeypatch):
    """barrow counts the rows of a join before it makes them."""
    monkeypatch.setattr("barrow.translate._MOST_ROWS", 100)
    bw.write_table(pa.table({"k": [1] * 11 + [2]}), tmp_path / "t.brw")
    files = {"t": bw.open(tmp_path / "t.brw")}
    text = "SELECT a.k FROM t a JOIN t b ON a.k = b.k WHERE a.k = {}"
    with pytest.raises(bw.BarrowError, match="more than 100 rows of a join"):
        bw.sql(text.format(1), files, engine="barrow")
    assert bw.sql(text.format(1), files).num_rows == 121 and bw.sql(text.format(2), files, engine="barrow").num_rows == 1


def test_zeros(tmp_path):
    """0.0 and -0.0 are one group, so a column that has both is for DuckDB when such a group is a row of something."""
    for name, x in (("plain", [0.0, 0.0, 1.0]), ("two", [0.0, -0.0, 1.0])):
        bw.write_table(pa.table({"k": [1, 2, 3], "x": x}), tmp_path / f"{name}.brw")
    files = {name: bw.open(tmp_path / f"{name}.brw") for name in ("plain", "two")}
    for text in ("SELECT a.x FROM {} a JOIN plain b ON a.k = b.k", "SELECT count(*), max(a.x) FROM plain b JOIN (SELECT x, max(k) AS k FROM {} GROUP BY x) a ON a.k = b.k WHERE a.x < 1"):
        for name in files:
            if name == "two":
                with pytest.raises(bw.BarrowError, match="the floats 0 and -0"):
                    bw.sql(text.format(name), files, engine="barrow")
            else:
                bw.sql(text.format(name), files, engine="barrow")
            got, want = (sorted(map(repr, bw.sql(text.format(name), files, engine=e).to_pylist())) for e in ("auto", "duckdb"))
            assert got == want


def test_large_numbers(tmp_path):
    """A step keeps sums with up to 18 digits. Others are for DuckDB, and so is the division of a sum beyond 2^53."""
    half = Decimal("50000000000000.00")
    bw.write_table(pa.table({"g": [1, 1, 2, 3], "d": pa.array([half, half, Decimal("-0.07"), Decimal(1)], pa.decimal128(18, 2)), "i": [2**62, 2**62, 1, 2]}), tmp_path / "t.brw")
    files = {"t": bw.open(tmp_path / "t.brw")}
    for text, barrow in {
        "SELECT max(s), min(s) FROM (SELECT g, sum(d) AS s FROM t GROUP BY g)": True,
        "SELECT count(*) FROM t JOIN (SELECT g AS h, sum(d) AS s FROM t GROUP BY g) ON g = h WHERE s / 3 > 0.1": False,
        "SELECT count(*) FROM t JOIN (SELECT g AS h, sum(d) AS s FROM t WHERE g > 1 GROUP BY g) ON g = h WHERE s / 3 > 0.1": True,
        "SELECT max(s) FROM (SELECT g, sum(i) AS s FROM t GROUP BY g)": False,
        "SELECT max(s) FROM (SELECT g, sum(i) AS s FROM t WHERE g > 1 GROUP BY g)": True,
        "SELECT count(*) FROM t WHERE i < (SELECT sum(i) FROM t WHERE g = 1)": False,
    }.items():
        assert bw.explain(text, files).startswith("barrow") == barrow, bw.explain(text, files)
        assert bw.sql(text, files) == bw.sql(text, files, engine="duckdb"), text


def test_no_step_for_duckdb(few, monkeypatch):
    """What barrow cannot do in the last step shows before the first one runs."""
    ran = []
    run = barrow.translate._Query.run
    monkeypatch.setattr(barrow.translate._Query, "run", lambda self, x, trial=False, step=False: ran.append(trial) or run(self, x, trial, step))
    assert "the aggregate median" in bw.explain("SELECT median(price) FROM o WHERE price > (SELECT avg(price) FROM o)", few)
    assert "the function upper" in bw.explain("SELECT count(*) FROM c JOIN (SELECT cust, count(*) AS n FROM o GROUP BY cust) ON id = cust WHERE upper(name) = 'ANN'", few)
    assert ran and all(ran)


@pytest.fixture
def made(monkeypatch):
    """All steps that run, without those of a trial."""
    steps = []
    run = barrow.translate._Query.run

    def spy(self, x, trial=False, step=False):
        if not trial:
            steps.append(x)
        return run(self, x, trial, step)
    monkeypatch.setattr(barrow.translate._Query, "run", spy)
    return steps


def first_step(text: str, files: dict, made: list):
    made.clear()
    got = sorted((tuple(r.values()) for r in bw.sql(text, files, engine="barrow").to_pylist()), key=place)
    assert got == sorted((tuple(r.values()) for r in bw.sql(text, files, engine="duckdb").to_pylist()), key=place), text
    return made[0]


def test_only_what_is_used(few, made):
    """A step leaves out the columns that nobody reads, also through a second WITH."""
    text = "WITH s AS (SELECT cust, shop, sum(price) AS s, count(*) AS n, max(price) AS m, min(w) AS w FROM o GROUP BY cust, shop) "
    assert len(first_step(text + "SELECT cust, s FROM s JOIN c ON id = cust", few, made).aggs) == 1
    assert len(first_step(text + "SELECT max(m), min(n) FROM s", few, made).aggs) == 2
    assert len(first_step(text + "SELECT cust FROM s JOIN c ON id = cust WHERE n > 1", few, made).aggs) == 1
    assert len(first_step(text + ", r AS (SELECT cust, max(s) AS a, max(w) AS b FROM s GROUP BY cust) SELECT name, a FROM r JOIN c ON id = cust", few, made).aggs) == 1
    both = first_step(text + "SELECT (SELECT max(s) FROM s), (SELECT max(n) FROM s), count(*) FROM c", few, made)
    assert len(both.aggs) == 2 and len(both.keys) == 2
    assert first_step(text + "SELECT count(*) FROM s JOIN s z ON s.cust = z.cust", few, made).aggs == []


def test_conditions_before_the_groups(few, made):
    """A condition on a key leaves out the rows before the groups are made. It must hold for everybody who reads the step."""
    text = "WITH s AS (SELECT cust, shop, count(*) AS n FROM o GROUP BY cust, shop) "

    def read(rest: str) -> bool:
        """Whether the first step reads only a part of the rows."""
        return bool(first_step(text + rest, few, made).rows.where)
    assert read("SELECT n FROM s JOIN c ON id = cust WHERE cust = 2")
    assert read("SELECT n, name FROM s JOIN c ON id = cust WHERE id = 2")             # the same value
    assert read("SELECT name, n FROM c LEFT JOIN s ON id = cust WHERE id < 3")         # only these can have a match
    assert read("SELECT name FROM c WHERE id < 3 AND id IN (SELECT cust FROM s WHERE n > 1)")
    assert read("SELECT name FROM c WHERE id > 1 AND NOT EXISTS (FROM s WHERE cust = id)")
    assert read("SELECT a.n FROM s a JOIN s b ON a.cust = b.shop WHERE a.cust < 3 AND b.cust = 1")          # one or the other
    assert not read("SELECT name, n FROM s LEFT JOIN c ON id = cust AND id < 3")         # all groups stay
    assert read("SELECT a.n FROM s a JOIN s b ON a.cust = b.shop WHERE a.cust < 3")
    assert not read("SELECT a.n FROM s a JOIN s b ON a.n = b.n WHERE a.cust < 3")         # b needs all rows
    # A table that may have no match: its nulls come from the join, and not from the file.
    missing = "SELECT * FROM (SELECT shop, c.id, count(*) AS n FROM o LEFT JOIN c ON cust = c.id GROUP BY shop, c.id) WHERE id IS NULL"
    assert rows(missing, few) == [(7, None, 2)]
    assert rows("SELECT shop, c.id, count(*) FROM o LEFT JOIN c ON cust = c.id GROUP BY shop, c.id HAVING c.id IS NULL", few) == [(7, None, 2)]
    missing = "WITH m AS (SELECT shop, c.id, count(*) AS n, min(cust) AS a FROM o LEFT JOIN c ON cust = c.id WHERE shop < 7 GROUP BY shop, c.id) SELECT m.n FROM m JOIN c ON c.id = m.shop WHERE m.id IS NULL"
    assert rows(missing, few) == [] == rows(missing.replace("m.id IS NULL", "(m.id < 1 OR m.id IS NULL)"), few)
    # A null in the groups, so nothing is known to be not in them.
    assert rows(text + "SELECT name FROM c WHERE id > 2 AND id NOT IN (SELECT cust FROM s WHERE n = 1)", few) == []
    # A WITH that makes its groups again for each use, and the uses have different conditions.
    twice = "WITH j AS MATERIALIZED (SELECT id, n FROM c JOIN (SELECT cust, count(*) AS n FROM o GROUP BY cust) ON id = cust) SELECT (SELECT sum(n) FROM j WHERE id = 1), (SELECT sum(n) FROM j WHERE id = 2)"
    assert rows(twice, few) == [(3, 2)]
    assert not read("SELECT max(n) FROM s WHERE n > 1")
    assert not read("SELECT n FROM s JOIN c ON id = cust WHERE cust > shop")
    # With a limit, the condition comes after it.
    last = "WITH s AS (SELECT cust, count(*) AS n FROM o GROUP BY cust ORDER BY cust LIMIT 2) SELECT n, name FROM s JOIN c ON id = cust WHERE cust > 1"
    assert not first_step(last, few, made).rows.where
    # A trial only guesses the value of a subquery. The guess must not get into another step.
    assert rows(text + "SELECT name, n FROM s JOIN c ON id = cust WHERE id > (SELECT min(id) FROM c)", few) == [("Bob", 2), ("Dee", 1)]
    assert rows(text + "SELECT name, n FROM s JOIN c ON id = cust WHERE cust < (SELECT max(id) FROM c)", few) == [("Ann", 1), ("Ann", 2), ("Bob", 2)]
    assert rows("SELECT cust, count(*) FROM o GROUP BY cust HAVING cust < 3 AND count(*) > 1", few, 1) == [(1, 3), (2, 2)]
    assert rows("SELECT cust, count(*) AS n FROM o GROUP BY cust HAVING count(*) > 2 OR cust = 4", few, 1) == [(1, 3), (4, 1)]
    assert rows("SELECT cust, count(*) AS n FROM o GROUP BY cust HAVING cust > count(*)", few, 1) == [(4, 1), (9, 1)]


def test_only_rows_that_match(few, made, monkeypatch):
    """One that is joined with few rows of a file reads only the rows with these values."""
    text = "SELECT name, n FROM c JOIN (SELECT cust, count(*) AS n FROM o GROUP BY cust) ON id = cust WHERE {}"
    assert [e.kind for e in first_step(text.format("name = 'Bob'"), few, made).rows.edges] == ["semi"]
    assert first_step(text.format("n > 1"), few, made).rows.edges == []
    assert first_step(text.format("name <> 'Bob'"), few, made).rows.edges == []           # most rows of c
    both = "WITH s AS (SELECT cust, count(*) AS n FROM o GROUP BY cust) SELECT name, a.n, (SELECT max(n) FROM s) AS m FROM c JOIN s a ON id = cust WHERE name = 'Bob'"
    assert first_step(both, few, made).rows.edges == [] and rows(both, few) == [("Bob", 2, 3)]


def test_with_that_is_read_often(few, made):
    """The rows of a join become a table when they are read three times."""
    text = "WITH j AS (SELECT cust, price, name FROM o JOIN c ON id = cust) SELECT (SELECT max(price) FROM j), (SELECT count(*) FROM j)"
    assert len(first_step(text + ", count(*) FROM c", few, made).rows.tables) == 2 and [len(x.rows.tables) for x in made] == [2, 2, 1]
    assert first_step(text + ", (SELECT sum(price) FROM j), count(*) FROM c", few, made).repeated and [len(x.rows.tables) for x in made] == [2, 1, 1, 1, 1]


def test_with_of_one_row(few):
    """Each subquery gets its value from the same step."""
    text = "WITH s AS (SELECT avg(price) AS a, max(price) AS m FROM o) "
    assert rows(text + "SELECT count(*) FROM o WHERE price > (SELECT a FROM s) AND price < (SELECT m FROM s)", few) == [(0,)]
    assert rows(text + "SELECT (SELECT m FROM s), (SELECT count(*) FROM s), count(*) FROM c", few) == [(Decimal("20.00"), 1, 4)]


def test_a_row_that_is_not_there(few):
    """A condition on a query with one row: if it is false, there is no row, a count of 0, and a value is null."""
    text = "WITH s AS (SELECT max(price) AS m FROM o) SELECT "
    for rest, right in {"(SELECT count(*) FROM s WHERE m > 100), (SELECT m FROM s)": [(0, Decimal("20.00"))], "(SELECT m FROM s WHERE m > 100), (SELECT m FROM s)": [(None, Decimal("20.00"))],
                        "count(*) FROM s a, s b WHERE a.m > 100": [(0,)], "count(*) FROM s a, s b WHERE a.m > 10": [(1,)], "name FROM c WHERE id < (SELECT m FROM s WHERE m > 100) AND id < (SELECT m FROM s)": [],
                        "(SELECT m FROM (FROM s LIMIT 0)), (SELECT m FROM s)": [(None, Decimal("20.00"))], "(SELECT m FROM (FROM s LIMIT 1)), (SELECT m FROM s)": [(Decimal("20.00"), Decimal("20.00"))],
                        "(SELECT m FROM (FROM s OFFSET 1)), (SELECT m FROM s)": [(None, Decimal("20.00"))], "name, m FROM c LEFT JOIN (FROM s LIMIT 0) ON true WHERE id = 1": [("Ann", None)]}.items():
        for engine in ("auto", "duckdb"):
            assert sorted(tuple(r.values()) for r in bw.sql(text + rest, few, engine=engine).to_pylist()) == right, rest
    assert rows("SELECT name FROM c WHERE id < 2 AND EXISTS (SELECT 1 FROM (SELECT max(price) AS m FROM o) WHERE m > 5)", few) == [("Ann",)]
    assert rows("SELECT name FROM c WHERE id < 2 AND EXISTS (SELECT 1 FROM (SELECT max(price) AS m FROM o) WHERE m > 50)", few) == []
    assert rows("SELECT name FROM c WHERE id > (SELECT max(cust) FROM o WHERE price > 100)", few) == []           # null


def test_null_from_a_subquery(few):
    """All that is calculated with it is null, and a comparison with it is never true."""
    for where in ("id > (SELECT max(cust) FROM o WHERE false)", "id + (SELECT max(cust) FROM o WHERE price > 100) > 3", "id * 2 <= (SELECT max(cust) FROM o WHERE price > 100) - 1", "NOT id < (SELECT max(cust) FROM o WHERE false)"):
        assert rows(f"SELECT count(*) FROM c WHERE {where}", few) == [(0,)], where
    assert rows("SELECT max(id), (SELECT count_if(shop > 1) FROM o WHERE false), (SELECT count(shop) FROM o WHERE false) FROM c", few) == [(4, None, 0)]
    assert rows("SELECT id FROM (SELECT 2 AS e, id FROM c GROUP BY id) WHERE id > CAST(e AS TINYINT)", few) == [(3,), (4,)]
    assert "a calculation on constants" in bw.explain("SELECT count(*) FROM o WHERE cust * 1000000000 * 1000000000 > 3", few)


def test_order_inside_of_with(few):
    """Its first rows are those of its own order, also when several queries read it."""
    for how in ("", "MATERIALIZED "):
        for text, right in {"SELECT (SELECT max(price) FROM (FROM s LIMIT 1)), (SELECT min(price) FROM (FROM s LIMIT 2))": [(Decimal("20.00"), Decimal("20.00"))], "SELECT price FROM s LIMIT 3": [(Decimal("20.00"),), (Decimal("20.00"),), (Decimal("9.00"),)],
                            "SELECT price FROM s WHERE price < 9 LIMIT 2": [(Decimal("8.00"),), (Decimal("7.50"),)], "SELECT count(*), max(price) FROM s": [(8, Decimal("20.00"))]}.items():
            text = f"WITH s AS {how}(SELECT price FROM o ORDER BY price DESC) {text}"
            got = bw.sql(text, few, engine="barrow")
            assert [tuple(x.values()) for x in got.to_pylist()] == right and got.equals(bw.sql(text, few, engine="duckdb")), text
    text = "WITH s AS (SELECT cust, count(*) AS n FROM o GROUP BY cust ORDER BY n DESC, cust) SELECT cust, n FROM s WHERE n < (SELECT sum(n) FROM s) LIMIT 2"
    assert bw.sql(text, few, engine="barrow").to_pylist() == [{"cust": 1, "n": 3}, {"cust": 2, "n": 2}]


def test_zeros_before_the_first_step(tmp_path, made):
    """0.0 and -0.0 are one group, and DuckDB may show the other one. barrow knows from the file that a column has both, and from the conditions whether it matters."""
    bw.write_table(pa.table({"z": [-0.0, 0.0, 1.5, 2.5], "k": [1, 1, 2, 2]}), tmp_path / "t.brw")
    bw.write_table(pa.table({"k": [1, 2], "name": ["a", "b"]}), tmp_path / "c.brw")
    files = {x: bw.open(tmp_path / f"{x}.brw") for x in ("t", "c")}
    for text in ("SELECT z, name FROM t JOIN c ON t.k = c.k{}", "SELECT count(*) FROM (SELECT DISTINCT z, k FROM t{}) t WHERE k < (SELECT max(k) + 1 FROM c)"):
        assert "0 and -0" in bw.explain(text.format(""), files) and not made, text
        assert bw.explain(text.format(" WHERE z > 1"), files).startswith("barrow") and bw.sql(text.format(" WHERE z > 1"), files, engine="barrow").num_rows in (1, 2)
        made.clear()


def test_ctrl_c_in_a_table(few, monkeypatch):
    """DuckDB asks Python for the tables, and makes an error of its own from Ctrl-C there. The query must stop, and not begin again in DuckDB."""
    def stopped(self, *_):
        raise barrow.translate.Unknown("Invalid Input Error: reading the schema of the object registered as 't' failed: KeyboardInterrupt: ")
    monkeypatch.setattr("barrow.translate._Query._declare", stopped)
    for ask in (bw.sql, bw.explain):
        with pytest.raises(KeyboardInterrupt):
            ask("SELECT count(*) FROM o", few)


def test_guesses_stay_guesses(few):
    """A trial guesses that the subquery is true. Without it, `(false AND x) = false` would become `x = false`, and a step would leave out rows."""
    no = "(SELECT max(price) FROM o) > 100"
    groups = "(SELECT cust, w > 0.9 AS large, count(*) AS n FROM o GROUP BY ALL)"
    for where, names in {f"({no} AND large) = false": "AABD", f"({no} AND id <> 2) = false": "AABD", f"large <> ({no} AND {no.replace('max', 'min')})": "BD", f"({no} OR large) = true": "BD"}.items():
        assert "".join(x[0] for x, in rows(f"SELECT name FROM c JOIN {groups} ON id = cust WHERE {where}", few)) == names, where
    # these two are for DuckDB
    left = f"SELECT cust, n, name FROM (SELECT cust, count(*) AS n FROM o WHERE cust > 1 GROUP BY cust) LEFT JOIN c ON id = cust AND id < 3 WHERE ({no} AND town = 'y') IS NOT NULL ORDER BY cust"
    last = f"SELECT name FROM c JOIN {groups} ON id = cust WHERE ({no} AND large) IS NOT TRUE ORDER BY name"
    for engine in ("auto", "duckdb"):
        assert bw.sql(left, few, engine=engine).column(0).to_pylist() == [2, 4, 9] and bw.sql(last, few, engine=engine).column(0).to_pylist() == ["Ann", "Ann", "Bob", "Dee"]
    # DuckDB answers this one. But barrow hands over the conditions that it has understood, and a guess must not be one of them.
    for how in ("= false", "IS NOT TRUE"):
        text = f"SELECT median(id) FROM c WHERE ({no} AND town = 'y') {how} AND name LIKE '%n%'"
        assert bw.sql(text, few).column(0).to_pylist() == [1.0] == bw.sql(text, few, engine="duckdb").column(0).to_pylist()


def test_with_of_with(few):
    """Each WITH reads the one before it twice. It is translated once for all uses, or 20 of them would take a million times as long."""
    values = "WITH a0 AS (SELECT max(shop) AS m FROM o)" + "".join(f", a{i + 1} AS (SELECT x.m + y.m * 0 AS m FROM a{i} x, a{i} y)" for i in range(20)) + " SELECT m FROM a20"
    assert rows(values, few) == [(7,)]
    many = "WITH s AS (SELECT avg(price) AS a, max(price) AS m FROM o), r AS (SELECT (SELECT a FROM s) * 0.5 AS low, (SELECT m FROM s) AS high) SELECT " + ", ".join(f"(SELECT count(*) FROM o, r WHERE price > low * {i})" for i in range(12))
    assert rows(many, few) == [(8, 6, 2, 2, 2, 0, 0, 0, 0, 0, 0, 0)]


def test_only_values(few):
    """A query without a table of its own."""
    assert rows("SELECT (SELECT max(price) FROM o), (SELECT count(*) FROM c)", few, 2) == [(Decimal("20.00"), 4)]
    assert rows("SELECT (SELECT max(price) FROM o) - (SELECT min(price) FROM o), 'x'", few, 2) == [(Decimal("19.00"), "x")]
    assert rows("SELECT (SELECT max(price) FROM o WHERE price > 100), (SELECT max(name) FROM c)", few) == [(None, "Dee")]
    assert rows("WITH s AS (SELECT avg(w) AS a, max(w) AS m FROM o) SELECT (SELECT m FROM s), (SELECT m FROM s) > (SELECT a FROM s)", few) == [(4.0, True)]
    for more in ("LIMIT 0", "OFFSET 1"):
        assert rows(f"SELECT (SELECT max(price) FROM o), (SELECT max(name) FROM c) {more}", few) == []
    assert "a query without a table" in bw.explain("SELECT 1", few)


def test_a_table_that_is_no_file(few):
    """DuckDB answers what reads a function."""
    for text in ("WITH r AS (SELECT range AS i FROM range(5)) SELECT count(*) FROM r a JOIN r b ON a.i = b.i", "SELECT count(*) FROM c JOIN range(3) r ON id = r.range"):
        assert bw.explain(text, few).startswith("DuckDB")
        assert bw.sql(text, few).equals(bw.sql(text, few, engine="duckdb"))


def test_what_does_not_pay(few, tmp_path, monkeypatch):
    """DuckDB gets what it does much faster."""
    monkeypatch.setattr("barrow.translate._MOST_COMPARED", 1000)
    n = 3000
    bw.write_table(pa.table({"shop": np.arange(n) % 30, "day": np.arange(n) // 30, "v": np.arange(n) * 7 % 1000}), tmp_path / "t.brw")
    files = {"t": bw.open(tmp_path / "t.brw")}
    before = "SELECT count(*), sum(a.v - b.v) FROM t a JOIN t b ON a.shop = b.shop AND a.day = b.day + 1"
    assert "a join on a calculated value" in bw.explain(before, files)          # each row has 100 matches for the shop
    assert bw.explain(before + " AND a.v = b.v", files).startswith("barrow")
    assert bw.sql(before, files).equals(bw.sql(before, files, engine="duckdb"))

    monkeypatch.setattr("barrow.translate._MANY_GROUPS", 1000)
    assert "nearly as many groups as rows" in bw.explain("SELECT count(*) FROM (SELECT DISTINCT shop, day FROM t)", files)
    assert bw.explain("SELECT count(*) FROM (SELECT DISTINCT shop, v FROM t WHERE day < 20)", files).startswith("barrow")
    assert "nearly as many groups as rows" in bw.explain("SELECT count(*) FROM (SELECT DISTINCT shop, v FROM t WHERE day < 50)", files)
    assert bw.explain("SELECT max(s) FROM (SELECT day, sum(v) AS s FROM t GROUP BY day)", files).startswith("barrow")

    # a few months, and a condition that needs two values for each row: then it is for the groups
    before = "SELECT day % 20 AS d, day % 3 AS e, count(*) FROM t GROUP BY d, e HAVING (d = 1 AND e = 1) OR (d = 2 AND e = 0)"
    assert "DuckDB does the rest" in bw.explain(before, files) and bw.explain(before.replace("(d = 1 AND e = 1) OR (d = 2 AND e = 0)", "d = 1"), files) == "barrow answers it."


def test_rows_that_duckdb_sorts(tmp_path, monkeypatch):
    """barrow sorts on one thread. So DuckDB sorts many rows of a join, after barrow has made them."""
    monkeypatch.setattr("barrow.translate._MOST_SORTED", 100)
    n = 3000
    bw.write_table(pa.table({"shop": np.arange(n) % 30, "day": np.arange(n) // 30, "v": np.arange(n) * 7 % 1000}), tmp_path / "t.brw")
    files = {"t": bw.open(tmp_path / "t.brw")}
    text = "SELECT a.v, b.day, b.shop % 2 AS x FROM t a JOIN t b ON a.shop = b.shop AND a.day = b.day WHERE a.v < 300"
    for more, left in {" ORDER BY a.v DESC, b.day": 900, " ORDER BY a.v, b.day DESC LIMIT 50": 50, " ORDER BY a.v, b.day LIMIT 500 OFFSET 30": 500, " ORDER BY a.v, b.day OFFSET 880": 20, " ORDER BY x DESC, b.day, a.v LIMIT 200": 200}.items():
        got = bw.sql(text + more, files, engine="barrow")
        assert got.num_rows == left and got.equals(bw.sql(text + more, files, engine="duckdb")), more
    assert bw.sql(text, files, engine="barrow").num_rows == 900


def test_too_many_rows_of_a_join(tmp_path, monkeypatch, made):
    """DuckDB gives them faster. With long texts there may be fewer of them, and for a WITH that is read three times as well."""
    n = 3000
    bw.write_table(pa.table({"k": np.arange(n), "few": np.arange(n) % 7, "s": [f"text number {i * 7919 % n}" for i in range(n)], "town": [f"town {i % 9}" for i in range(n)]}), tmp_path / "t.brw")
    files = {"t": bw.open(tmp_path / "t.brw")}
    monkeypatch.setattr("barrow.translate._MOST_ROWS", 2000)
    monkeypatch.setattr("barrow.translate._MOST_TEXTS", 500)
    monkeypatch.setattr("barrow.translate._MANY_TEXTS", 1000)
    monkeypatch.setattr("barrow.translate._ROWS_FOR_USE", 100)
    text = "SELECT a.{}, b.k FROM t a JOIN t b ON a.k = b.k WHERE b.k < {}"
    for column, rows_, why in (("s", 400, ""), ("s", 600, "more than 500 rows of a join with long texts"), ("town", 600, ""), ("town", 2100, "more than 2,000 rows of a join")):
        said = bw.explain(text.format(column, rows_), files)
        assert why in said and said.startswith("DuckDB" if why else "barrow"), said
        assert bw.sql(text.format(column, rows_), files).num_rows == rows_
    # a step with so many groups, and nothing that leaves out any: known before the step runs
    made.clear()
    assert "more than 2,000 rows of a join" in bw.explain("SELECT a.k, a.few FROM t a JOIN (SELECT k, max(few) AS m FROM t GROUP BY k) b ON a.k = b.k AND a.few = b.m", files) and not made
    often = "WITH w AS (SELECT a.k, a.few FROM t a JOIN t b ON a.k = b.k WHERE b.k < {}) SELECT (SELECT sum(k) FROM w), (SELECT max(few) FROM w), (SELECT min(k) FROM w)"
    assert bw.explain(often.format(290), files).startswith("barrow") and "more than 300 rows of a join" in bw.explain(often.format(310), files)
    for most in (290, 310):
        assert bw.sql(often.format(most), files).equals(bw.sql(often.format(most), files, engine="duckdb"))


def test_a_refusal_before_the_first_step(tmp_path, monkeypatch, made):
    """DuckDB has to calculate the key of the last step. That is fine for a few groups of the first one, and not for many."""
    monkeypatch.setattr("barrow.translate._MOST_SORTED", 1000)
    n = 20_000
    bw.write_table(pa.table({"k": np.arange(n) // 3, "few": np.arange(n) % 50, "v": np.arange(n) * 7 % 1000}), tmp_path / "t.brw")
    files = {"t": bw.open(tmp_path / "t.brw")}
    text = "SELECT floor(s / 1000) AS f, count(*) FROM (SELECT {}, sum(v) AS s FROM t GROUP BY 1) GROUP BY f"
    assert "the function floor" in bw.explain(text.format("k"), files) and not made
    assert "DuckDB does the rest" in bw.explain(text.format("few"), files)
    assert sorted(bw.sql(text.format("few"), files, engine="barrow").to_pylist(), key=str) == sorted(bw.sql(text.format("few"), files, engine="duckdb").to_pylist(), key=str)


def test_threads(some_tables):
    """Several queries of several steps at once."""
    want = {}
    for i in range(40):
        text = Writer(i).query()
        with suppress(duckdb.Error):            # such as a subquery with two rows
            want[text] = some_tables[0].con.sql(text).to_arrow_table().num_rows
    with ThreadPoolExecutor(6) as pool:
        got = list(pool.map(lambda x: bw.sql(x, some_tables[0].files, threads=2).num_rows, want))
    assert got == list(want.values()) and len(got) > 35


# ---- random queries ----

class Writer:
    """Writes one query. A source is the text for FROM and its columns: {name: kind}."""

    def __init__(self, seed):
        self.r, self.names, self.withs, self.single = random.Random(seed), 0, {}, {}     # a WITH in `single` has one row

    def one(self, *some): return self.r.choice(some)
    def often(self, p: float) -> bool: return self.r.random() < p

    def name(self) -> str:
        self.names += 1
        return f"a{self.names}"

    def column(self, scope: dict, kind: str | None = None) -> tuple[str, str] | None:
        """A column of one of the tables in `scope`, which is {alias: columns}, and its kind."""
        some = [(f"{alias}.{c}", k) for alias, columns in scope.items() for c, k in columns.items() if kind in (None, k)]
        return self.r.choice(some) if some else None

    def constant(self, kind: str) -> str:
        return {"int": str(self.r.randint(-1, 45)), "float": str(self.r.randint(-8, 20) / 4), "dec": f"{self.r.randint(-300, 2000) / 100}", "text": self.one("'p'", "'q'", "''", "'no'"),
                "date": f"DATE '2019-04-{self.r.randint(14, 30)}'"}[kind]

    def test(self, scope: dict) -> str:
        """A condition without a subquery."""
        c, kind = self.column(scope)
        p = self.r.random()
        if p < 0.1:
            return f"{c} IS {self.one('', 'NOT ')}NULL"
        if kind == "text" and p < 0.4:
            n = self.r.randint(1, 2)
            values = ", ".join(self.r.sample(["'p'", "'q'", "'13'", "'1'", "''"], 2))
            return f"{self.one(f'substring({c}, 1, {n})', f'left({c}, {n})')} {self.one(f'IN ({values})', f'NOT IN ({values})', '= ' + self.constant(kind), '<> ' + self.constant(kind))}"
        if p < 0.25:
            other = self.column(scope, kind)[0]
            return f"{c} {self.one('<', '<=', '<>', '=')} {other}"
        return f"{c} {self.one('<', '<=', '>', '>=', '=', '<>')} {self.constant(kind)}"

    def aggregate(self, scope: dict) -> tuple[str, str]:
        p = self.r.random()
        if p < 0.3:
            return "count(*)", "int"
        c, kind = self.column(scope)
        name = self.one("min", "max", "count") if kind in ("text", "date") else self.one("sum", "min", "max", "avg", "count", "sum", "avg")
        if kind in ("int", "float") and self.often(0.2):
            c = f"{c} {self.one('+', '*', '-')} {self.one('1', '2')}"
        if self.often(0.1):
            return f"{name}({c}) FILTER (WHERE {self.test(scope)})", {"count": "int", "avg": "float"}.get(name, kind)
        out = {"count": "int", "avg": "float"}.get(name, kind)
        text = f"{name}({'DISTINCT ' if name == 'count' and self.often(0.2) else ''}{c})"
        if kind in ("int", "float", "dec") and name != "count" and self.often(0.15):
            return f"{self.one('0.5', '2', '0.25')} * {text}", "float" if out == "float" else "dec"
        return text, out

    def source(self, depth: int) -> tuple[str, dict]:
        """A table, a WITH, or a subquery, with its alias."""
        alias, p = self.name(), self.r.random()
        if depth <= 0 or p < 0.5:
            name = self.one("t", "t", "z", "z", "u")
            return f"{name} {alias}", {alias: {c: KINDS[c] for c in TABLES[name]}}
        if p < 0.65 and self.withs:
            name = self.one(*self.withs)
            return f"{name} {alias}", {alias: self.withs[name]}
        text, columns = self.subquery(depth - 1)
        return f"({text}) {alias}", {alias: columns}

    def subquery(self, depth: int) -> tuple[str, dict]:
        """SELECT with names for its columns."""
        kind = self.one("groups", "groups", "groups", "first", "distinct", "rows", "all")
        text, scope = self.tables(depth)
        where = self.where(scope, depth)
        if kind == "all":
            aggs = [self.aggregate(scope) for _ in range(self.r.randint(1, 2))]
            return f"SELECT {', '.join(f'{a} AS v{i}' for i, (a, _) in enumerate(aggs))} FROM {text}{where}", {f"v{i}": k for i, (_, k) in enumerate(aggs)}
        cols = [x for x in (self.column(scope, "int"), self.column(scope)) if x][:self.r.randint(1, 2)]
        out = {f"c{i}": k for i, (_, k) in enumerate(cols)}
        listed = ", ".join(f"{c} AS c{i}" for i, (c, _) in enumerate(cols))
        if kind == "groups":
            aggs = [self.aggregate(scope) for _ in range(self.r.randint(1, 2))]
            having = f" HAVING {self.having(scope, depth)}" if self.often(0.35) else ""
            return f"SELECT {listed}, {', '.join(f'{a} AS v{i}' for i, (a, _) in enumerate(aggs))} FROM {text}{where} GROUP BY {', '.join(c for c, _ in cols)}{having}", \
                out | {f"v{i}": k for i, (_, k) in enumerate(aggs)}
        if kind == "first":
            return f"SELECT {listed} FROM {text}{where} ORDER BY {', '.join(f'{i + 1}{self.one('', ' DESC', ' NULLS FIRST')}' for i in range(len(cols)))} LIMIT {self.r.randint(0, 30)}", out
        return f"SELECT {'DISTINCT ' * (kind == 'distinct')}{listed} FROM {text}{where}", out

    def having(self, scope: dict, depth: int) -> str:
        a, kind = self.aggregate(scope)
        other = self.scalar(kind, depth - 1) if depth > 0 and self.often(0.5) else self.constant(kind)
        return f"{a} {self.one('<', '>', '>=', '<>')} {other}"

    def scalar(self, kind: str, depth: int, around: dict | None = None) -> str:
        """A subquery with one value of a kind. With `around`, it uses columns of that."""
        if self.single and self.often(0.4):     # a value of a WITH with one row, or null if a condition leaves it out
            alias, name = self.name(), self.one(*self.single)
            scope = {alias: self.single[name]}
            if c := self.column(scope, kind):
                return f"(SELECT {c[0]} FROM {name} {alias}{f' WHERE {self.test(scope)}' if self.often(0.5) else ''}{self.one('', '', '', ' LIMIT 1', ' LIMIT 0')})"
        if self.often(0.2):                     # one row without an aggregate, or an error of DuckDB
            alias, name = self.name(), self.one("u", "u", "u", "u", "z")
            scope = {alias: {c: KINDS[c] for c in TABLES[name]}}
            if c := self.column(scope, kind):
                key = self.column(around, "int") if around else None
                return f"(SELECT {c[0]} FROM {name} {alias} WHERE {alias}.k = {key[0] if key else self.constant('int')}{f' AND {self.test(scope)}' if self.often(0.4) else ''})"
        for _ in range(20):
            text, scope = self.tables(depth, short=around is not None)
            a, found = self.aggregate(scope)
            if (found in ("int", "float", "dec")) == (kind in ("int", "float", "dec")) and (kind == found or kind in ("int", "float", "dec")):
                having = f" HAVING {self.having(scope, 0)}" if self.often(0.08) else ""
                return f"(SELECT {a} FROM {text}{self.where(scope, depth - 1, around)}{having})"
        return self.constant(kind)

    def tables(self, depth: int, short: bool = False) -> tuple[str, dict]:
        """What follows FROM, and its scope."""
        text, scope = self.source(depth)
        for _ in range(self.one(0, 0, 0, 1) if short else self.one(0, 0, 1, 1, 2)):
            more, new = self.source(depth)
            pair = self.column(scope, "int"), self.column(new, "int")
            if None in pair:
                continue
            on = f"{pair[0][0]} = {pair[1][0]}"
            if self.often(0.2) and (a := self.column(scope, "text")) and (b := self.column(new, "text")):
                on += f" AND {a[0]} = {b[0]}"
            how = self.one("JOIN", "JOIN", "LEFT JOIN")
            if how == "JOIN" and self.often(0.15):
                on += f" AND {self.one('', 'NOT ')}({self.test(scope | new)} OR {self.test(new)})"
            text += f" {how} {more} ON {on}"
            scope |= new
        return text, scope

    def where(self, scope: dict, depth: int, around: dict | None = None) -> str:
        parts = []
        if around:
            for _ in range(self.one(1, 1, 1, 2)):
                kind = self.one("int", "int", "int", "text")
                a, b = self.column(scope, kind), self.column(around, kind)
                if a and b:
                    parts.append(f"{a[0]} = {b[0]}" if self.often(0.5) else f"{b[0]} = {a[0]}")
            if self.often(0.25) and (b := self.column(around)) and (a := self.column(scope, b[1])):
                more = self.one("", "", " + 1", " * 2") if b[1] in ("int", "dec") else " + 1" if b[1] == "date" and self.often(0.3) else ""
                parts.append(f"{a[0]} {self.one('<>', '<>', '<', '<=', '>', '>=')} {b[0]}{more}")
        parts += [self.test(scope) for _ in range(self.one(0, 0, 1, 1, 2))]
        if depth > 0 and self.often(0.45):
            parts.append(self.hard(scope, depth))
        if depth > 0 and self.often(0.1):
            parts.append(f"({self.test(scope)} OR {self.hard(scope, depth)})")
        if depth > 0 and self.often(0.12):      # the value of a subquery inside of a boolean expression
            kind = self.one("int", "float", "dec")
            inner = f"{self.scalar(kind, 0)} {self.one('<', '>')} {self.constant(kind)}"
            parts.append(f"({self.one('', 'NOT ')}({inner}) {self.one('AND', 'OR')} {self.test(scope)}) {self.one('= false', '= true', '<> true', 'IS NOT TRUE', 'IS NOT NULL')}")
        self.r.shuffle(parts)
        return " WHERE " + " AND ".join(parts) if parts else ""

    def hard(self, scope: dict, depth: int) -> str:
        """A condition with a subquery."""
        c, kind = self.column(scope)
        p = self.r.random()
        if p < 0.25:
            return f"{c} {self.one('<', '>', '<=', '>=', '=', '<>')} {self.scalar(kind, depth - 1)}"
        if p < 0.55:
            return f"{c} {self.one('<', '>', '<=', '>=', '=', '<>')} {self.scalar(kind, depth - 1, scope)}"
        if p < 0.8:
            text, inner = self.tables(depth - 1, short=True)
            return f"{self.one('', 'NOT ')}EXISTS (SELECT {self.one('1', '*')} FROM {text}{self.where(inner, depth - 1, scope)})"
        for _ in range(20):
            text, columns = self.subquery(depth - 1)
            fit = [x for x, k in columns.items() if k == kind]
            if fit:
                return f"{c} {self.one('', '', 'NOT ')}IN (SELECT {self.r.choice(fit)} FROM ({text}) {self.name()})"
        return self.test(scope)

    def key_test(self, scope: dict, alias: str) -> str:
        """A condition on the columns of one table, mostly on those that are joined."""
        columns = scope[alias]
        keys = [c for c in ("c0", "c0", "c1", "k", "k", "n") if c in columns]
        c = self.one(*keys) if keys and self.often(0.8) else self.one(*columns)
        name, kind, p = f"{alias}.{c}", columns[c], self.r.random()
        if p < 0.1:
            return f"{name} IS {self.one('', 'NOT ')}NULL"
        if kind == "int" and p < 0.3:
            low = self.r.randint(0, 40)
            return self.one(f"{name} BETWEEN {low} AND {low + self.r.randint(0, 9)}", f"{name} IN ({low}, {low + 1}, {low + 7})", f"({name} < {low} OR {name} > {low + 5})", f"{name} + 1 > {low}")
        if kind == "int" and p < 0.4:
            return f"{name} {self.one('<', '>')} {self.scalar('int', 0)}"
        if p < 0.5 and (other := self.column({alias: columns}, kind)):
            return f"({name} {self.one('<', '>=', '=')} {other[0]}{self.one('', f' OR {self.test({alias: columns})}')})"
        return f"{name} {self.one('<', '<=', '>', '>=', '=', '<>')} {self.constant(kind)}"

    def reuse(self) -> str:
        """A WITH that is read several times, and has more columns than anybody reads. Its conditions may leave out rows before its groups are made."""
        begin = []
        for i in range(self.one(1, 1, 2)):
            text, scope = self.tables(i)
            if not self.column(scope, "int"):
                text, scope = self.tables(0)
            where = self.where(scope, 0)
            cols = [self.column(scope, "int"), self.column(scope)][:self.one(1, 2, 2)]
            out = {f"c{j}": kind for j, (_, kind) in enumerate(cols)}
            listed = ", ".join(f"{c} AS c{j}" for j, (c, _) in enumerate(cols))
            if self.often(0.75):
                aggs = [self.aggregate(scope) for _ in range(self.r.randint(1, 4))]
                out |= {f"v{j}": kind for j, (_, kind) in enumerate(aggs)}
                text = f"SELECT {listed}, {', '.join(f'{a} AS v{j}' for j, (a, _) in enumerate(aggs))} FROM {text}{where} GROUP BY {', '.join(c for c, _ in cols)}"
                text += f" HAVING {self.having(scope, 0)}" if self.often(0.2) else ""
                text += f" ORDER BY ALL{self.one('', ' DESC')} LIMIT {self.r.randint(1, 30)}" if self.often(0.15) else ""
            else:
                text = f"SELECT {self.one('', '', 'DISTINCT ')}{listed} FROM {text}{where}"
            self.withs[f"w{i}"] = out
            begin.append(f"w{i} AS {self.one('', '', 'MATERIALIZED ')}({text})")

        def read() -> tuple[str, dict]:
            alias, name = self.name(), self.one(*self.withs, *self.withs, "t", "z", "u")
            return f"{name} {alias}", {alias: self.withs.get(name) or {c: KINDS[c] for c in TABLES[name]}}

        def key(alias: str, columns: dict) -> str:
            return f"{alias}.{self.one(*(c for c, kind in columns.items() if kind == 'int' and c in ('c0', 'c1', 'k', 'n')))}"
        text, scope = read()
        for _ in range(self.one(0, 1, 1, 1, 2)):
            more, new = read()
            (a, x), (b, y) = self.one(*scope.items()), *new.items()
            on = f"{key(a, x)} = {key(b, y)}"
            text += f" {self.one('JOIN', 'JOIN', 'LEFT JOIN', 'SEMI JOIN', 'ANTI JOIN')} {more} ON {on}"
            scope |= {} if text.rsplit(" JOIN ", 1)[0].endswith(("SEMI", "ANTI")) else new
        where = [self.key_test(scope, self.one(*scope)) for _ in range(self.one(0, 1, 1, 2, 2))]
        for _ in range(self.one(0, 0, 1, 1, 2)):
            (a, x), (inner, new) = self.one(*scope.items()), read()
            (b, y), = new.items()
            test = f"{self.key_test(new, b)} AND " if self.often(0.7) else ""
            where.append(self.one(f"{key(a, x)} {self.one('', 'NOT ')}IN (SELECT {key(b, y)} FROM {inner} WHERE {test}{key(b, y)} IS NOT NULL)", f"{key(a, x)} NOT IN (SELECT {key(b, y)} FROM {inner} WHERE {test}true)",
                                  f"{self.one('', 'NOT ')}EXISTS (FROM {inner} WHERE {test}{key(b, y)} = {key(a, x)})"))
        out = [self.column(scope)[0] for _ in range(self.r.randint(1, 3))]
        groups = self.often(0.5)
        if groups:
            out = [*out[:self.one(0, 1)], *(self.aggregate(scope)[0] for _ in range(2))]
        if self.often(0.3):
            inner, new = read()
            out.append(f"(SELECT {self.aggregate(new)[0]} FROM {inner} WHERE {self.key_test(new, *new)})")
        body = f"SELECT {', '.join(out)} FROM {text}{' WHERE ' * bool(where)}{' AND '.join(where)}"
        return f"WITH {', '.join(begin)} {body}{' GROUP BY ALL' * groups}"

    def query(self) -> str:
        if self.often(0.35):
            return self.reuse()
        begin = []
        for _ in range(self.one(0, 0, 0, 1, 2)):
            text, columns = self.subquery(1)
            name = f"w{len(self.withs)}"
            begin.append(f"{name} AS ({text})")
            self.withs[name] = columns
            if all(c.startswith("v") for c in columns):
                self.single[name] = columns
        depth = self.one(1, 2, 2)
        text, scope = self.tables(depth)
        where, p = self.where(scope, depth), self.r.random()
        if p < 0.05:
            body = f"SELECT {', '.join(self.scalar(self.one('int', 'float', 'dec'), 1) for _ in range(self.r.randint(1, 3)))}{self.one('', '', '', ' LIMIT 1', ' OFFSET 1')}"
        elif p < 0.35:
            out = [self.aggregate(scope)[0] for _ in range(self.r.randint(1, 3))]
            body = f"SELECT {', '.join(out)} FROM {text}{where}"
        elif p < 0.65:
            keys = [self.column(scope)[0] for _ in range(self.r.randint(1, 2))]
            having = f" HAVING {self.having(scope, depth)}" if self.often(0.3) else ""
            body = f"SELECT {', '.join(keys + [self.aggregate(scope)[0] for _ in range(self.r.randint(1, 2))])} FROM {text}{where} GROUP BY {', '.join(keys)}{having}"
            if self.often(0.3):
                body += f" ORDER BY ALL LIMIT {self.r.randint(1, 20)}"
        elif p < 0.75:                          # the first rows by columns of one table
            alias = self.one(*scope)
            out = [self.column({alias: scope[alias]})[0] for _ in range(self.r.randint(1, 3))]
            body = f"SELECT {', '.join(out)} FROM {text}{where} ORDER BY ALL{self.one('', ' DESC')} LIMIT {self.r.randint(0, 9)}{self.one('', ' OFFSET 3')}"
        else:
            out = [self.column(scope)[0] for _ in range(self.r.randint(1, 3))]
            if self.often(0.4):
                out.append(self.scalar(self.one("int", "float"), depth - 1, scope if self.often(0.7) else None))
            body = f"SELECT {', '.join(out)} FROM {text}{where}"
            if self.often(0.4):
                body += f" ORDER BY ALL{self.one('', ' DESC')} LIMIT {self.r.randint(1, 50)}{self.one('', ' OFFSET 3')}"
        return (f"WITH {', '.join(begin)} " if begin else "") + body


@pytest.fixture
def eager(monkeypatch):
    """Steps that pay for large tables only, for these small ones too."""
    monkeypatch.setattr("barrow.translate._FEWER", 1)
    monkeypatch.setattr("barrow.translate._AT_FIRST", 5)


@pytest.fixture(scope="module")
def some_tables(tmp_path_factory):
    return [Both(tmp_path_factory.mktemp("steps"), seed, rows) for seed, rows in ((0, 1200), (1, 1200), (2, 300))]


@pytest.mark.parametrize("part", range(8))
def test_random(some_tables, eager, part):
    rounds = int(os.environ.get("BARROW_ROUNDS", 40))
    for i in range(part * rounds, (part + 1) * rounds):
        some_tables[i % 3].agree(Writer(i).query(), threads=1 + i % 3)
