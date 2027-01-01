"""The interface of docs/PYTHON_API.md: what it accepts, what it refuses, and how long things live."""

import datetime as dt
import functools
import gc
import operator
import os
import threading
import time
from pathlib import Path

import duckdb
import numpy as np
import polars as pl
import pyarrow as pa
import pytest

import barrow as bw
from barrow import _lib, col


@pytest.fixture(scope="module")
def trips():
    n = 10_000
    rng = np.random.default_rng(1)
    return pa.table({
        "id": np.arange(n), "zone": rng.integers(1, 9, n), "fare": np.round(rng.gamma(2, 8, n), 2),
        "tip": pa.array(np.round(rng.gamma(1, 3, n), 2), mask=rng.random(n) < 0.1),
        "kind": pa.array(["cash", "credit card", None, "a dispute that takes long"]).take(pa.array(rng.integers(0, 4, n))),
        "at": pa.array(1_546_300_800_000 + np.sort(rng.integers(0, 86_400_000, n)), pa.timestamp("ms")),
    })


@pytest.fixture(scope="module")
def path(trips, tmp_path_factory):
    path = tmp_path_factory.mktemp("api") / "trips.brw"
    bw.write_table(trips, path, rg_rows=2048)
    return path


@pytest.fixture
def f(path):
    with bw.open(path) as f:
        yield f


@pytest.fixture(scope="module")
def zones(tmp_path_factory):
    path = tmp_path_factory.mktemp("api") / "zones.brw"
    bw.write_table(pa.table({"zone_id": [1, 2, 3, 3, None], "borough": ["Queens", "Bronx", "EWR", "Queens", "Nowhere"], "zone": [1, 1, 2, 2, 3]}), path)
    return bw.open(path)


def test_documentation(tmp_path, monkeypatch):
    """The example of docs/PYTHON_API.md runs, on a small table with its columns."""
    monkeypatch.chdir(tmp_path)
    n = 2000
    rng = np.random.default_rng(2)
    table = pa.table({name: rng.random(n) * 20 for name in ("trip_distance", "fare_amount", "tip_amount", "extra")}
                     | {"payment_type": ["Cash", "Credit"] * (n // 2), "passenger_count": rng.integers(0, 6, n), "pickup_location_id": rng.integers(1, 4, n)})
    bw.write_table(pa.table({"zone_id": [1, 2, 3], "borough": ["EWR", "Bronx", "Queens"]}), "zones.brw")
    text = (Path(__file__).parents[2] / "docs" / "PYTHON_API.md").read_text()
    examples = [x.split("```")[0].replace("1_000_000", "1_000") for x in text.split("```python\n")[1:]]
    many, more = [x for x in examples if "2026-*" in x or "`more`" in x]
    os.mkdir("logs")
    for name in ("logs/2026-01.brw", "logs/2026-02.brw", "old.brw"):
        bw.write_table(pa.table({"city": ["Rome", "Oslo"]}), name)
    exec(examples[0], {"table": table, "zones": bw.open("zones.brw"), "polars": pl, "duckdb": duckdb})
    names = {"bw": bw, "more": table}
    exec(many, names)
    assert names["f"].num_rows == 6 and names["f"].paths == ["old.brw", "logs/2026-01.brw", "logs/2026-02.brw"]
    exec(more, names)
    assert bw.open("trips.brw").num_rows == 3 * n
    # those about joins
    two, tree = [x for x in examples if "bw.Join(zones" in x and "f.query(\n" not in x]
    bw.write_table(pa.table({"name": ["Cash"], "factor": [2], "group": ["coins"]}), "payments.brw")
    bw.write_table(pa.table({"name": ["Bronx", "Queens"], "people": [900, 2000]}), "boroughs.brw")
    names |= {"f": bw.open("trips.brw"), "col": bw.col, "zones": bw.open("zones.brw"), "payments": bw.open("payments.brw"), "boroughs": bw.open("boroughs.brw")}
    exec(two, names)
    assert names["f"].query(bw.count(), group_by=[names["zone"]["borough"], names["kind"]["group"]], join=[names["zone"], names["kind"]]).column("borough").to_pylist() == ["Bronx", "Bronx", "Queens", "Queens"]
    exec(tree, names)
    assert names["f"].query(bw.count(), group_by=names["borough"]["name"], join=names["zone"]).column("name").to_pylist() == ["Queens"]


def test_file(f, trips, path):
    assert (f.num_rows, f.num_columns, f.num_row_groups) == (10_000, 6, 5)
    assert f.schema.equals(trips.schema) and f.column_names == trips.column_names
    assert len(f.describe("kind")) == 5 and f.describe("kind")[0].startswith("dict[")
    assert set(f.sizes()) == set(trips.column_names) and 0 < sum(f.sizes().values()) < path.stat().st_size
    f.verify()
    assert "10,000 rows" in repr(f)


def test_odd_names(tmp_path):
    """The name "", a name that two columns have, and names that C would cut."""
    path = tmp_path / "t.brw"
    table = pa.Table.from_arrays([pa.array([1, 2]), pa.array([5, 1 << 40]), pa.array([0.5, 2.5])], names=["", "x", "x"])
    bw.write_table(table, path)
    f = bw.open(path)
    assert f.column_names == ["", "x", "x"] and f.schema == table.schema and f.num_columns == 3
    assert f.scan().to_arrow().equals(table)
    assert f.scan([""]).to_arrow()[""].to_pylist() == f.query(bw.count(""), group_by=[""])[""].to_pylist() == [1, 2]
    one = pa.table({"": table[0], "x": table[1], "y": table[2]})
    bw.write_table(one, tmp_path / "one.brw")
    sizes = bw.open(tmp_path / "one.brw").sizes()
    assert f.sizes() == {"": sizes[""], "x": sizes["x"] + sizes["y"]}
    with pytest.raises(ValueError, match="zero byte"):
        f.scan(["x\0y"])
    with pytest.raises(ValueError, match="zero byte"):
        bw.write_table(pa.table({"x\0y": [1]}), tmp_path / "zero.brw")
    with pytest.raises(ValueError, match="zero byte"):
        bw.write_table(table, f"{path}\0rest")
    with pytest.raises(ValueError, match="zero byte"):
        bw.open(f"{path}\0rest")
    assert not (tmp_path / "zero.brw").exists()


def test_rows_without_columns(tmp_path):
    batches = [pa.record_batch({"a": range(n)}).select([]) for n in (1500, 700, 800)]
    for data in (pa.table({"a": range(3000)}).select([]), pa.RecordBatchReader.from_batches(pa.schema([]), batches)):
        bw.write_table(data, tmp_path / "t.brw", rg_rows=1024)
        f = bw.open(tmp_path / "t.brw")
        assert (f.num_rows, f.num_row_groups, f.num_columns, f.schema) == (3000, 3, 0, pa.schema([]))
        assert f.query(bw.count()).column(0).to_pylist() == [3000]


def test_scan(f, trips):
    where = (col("fare") > 10) & col("kind").isin(["cash"])
    s = f.scan(["fare", "tip"], where)
    want = duckdb.sql("select fare, tip from trips where fare > 10 and kind = 'cash'").to_arrow_table()
    assert s.to_arrow().equals(want) and s.to_arrow().equals(want)                      # each use reads again
    assert pl.DataFrame(s).equals(pl.from_arrow(want))
    assert duckdb.sql("select max(fare), count(tip) from s").fetchall() == duckdb.sql("select max(fare), count(tip) from want").fetchall()
    assert f.scan("fare").to_arrow().equals(trips.select(["fare"]))
    assert f.scan([], where).to_arrow().num_rows == want.num_rows


def test_or_makes_lists():
    """x == 1 | x == 2 is one list, whatever stands before and between them."""
    x, s, either = col("x"), col("s"), functools.partial(functools.reduce, operator.or_)
    ids, names, both = [x == i for i in range(100)], [s == str(i) for i in range(100)], (x > 1) & (s == "a")
    for steps, parts in ((1, ids), (3, [s == "a", *ids]), (3, [c for pair in zip(ids, names) for c in pair]), (5, [both, *ids]), (5, [*ids, both]), (6, [*ids, both, *names]),
                         (3, [s.contains("a"), *ids]), (4, [~(x == 1), *ids]), (1, [x.isin([1, 2]), *ids]), (1, [x.isin([]), *ids]), (3, [either(ids + names), either(names + ids)])):
        assert len(either(parts).steps) == steps, either(parts).steps
    assert (both | (x == 2) | (s == "b") | (x == 3)).steps == (*both.steps, ("s", _lib.OP_IN, ("b",)), ("x", _lib.OP_IN, (2, 3)), (None, _lib.OP_OR, 3))


def test_libraries_agree(f, trips):
    """pyarrow, polars and DuckDB read the same stream."""
    for strings in (None, "view", "utf8", "dict", "auto"):
        s = f.scan(where=col("tip").not_null(), strings=strings)
        want = trips.filter(pa.compute.is_valid(trips["tip"]))
        assert duckdb.sql("select * from s").to_arrow_table().cast(want.schema).equals(want)
        assert pl.DataFrame(s).with_columns(pl.col("kind").cast(pl.String)).equals(pl.from_arrow(want))
        assert pa.table(s).cast(want.schema).combine_chunks().equals(want.combine_chunks())
        assert duckdb.sql("select kind, count(*), max(tip) from s group by all order by all").fetchall() == \
            duckdb.sql("select kind, count(*), max(tip) from want group by all order by all").fetchall()


def test_string_layouts(f):
    kinds = {k: f.scan(["kind"], strings=k).reader().schema.field("kind").type for k in ("view", "utf8", "dict")}
    assert kinds == {"view": pa.string_view(), "utf8": pa.string(), "dict": pa.dictionary(pa.uint32(), pa.string())}
    assert f.scan(["kind"]).reader().schema.field("kind").type == pa.string_view()
    assert f.scan(["kind"]).to_arrow().schema.field("kind").type == pa.string()
    assert pa.schema([pa.field("kind", pa.string())]) == pa.table(f.scan(["kind"]), schema=pa.schema([("kind", pa.string())])).schema


def test_take(f, trips):
    rows = [5, 9_999, 17, 5]
    for given in (rows, tuple(rows), np.array(rows), np.array(rows, np.uint16), np.array(rows)[::-1][::-1], pa.array(rows), pl.Series(rows)):
        assert f.take(given, ["kind", "fare"]).equals(trips.select(["kind", "fare"]).take(pa.array(rows)))
    assert f.take(range(3)).equals(trips.slice(0, 3).combine_chunks())
    assert f.take([]).num_rows == 0 and f.take([]).schema == trips.schema
    for wrong in ([1.5], np.array([1.5]), np.array([True, False]), np.array([[1]]), "1", [None], pa.array([1, None])):
        with pytest.raises(TypeError):
            f.take(wrong)
    for beyond in ([10_000], [-1], np.array([2**64 - 1], np.uint64)):
        with pytest.raises(bw.BarrowError, match="is not in the file"):
            f.take(beyond)
    with pytest.raises(OverflowError):
        f.take([2**64])


def test_top(f, trips):
    con = duckdb.connect()
    con.register("trips", trips)

    def want(order, where="true", n=5, offset=0):
        return con.sql(f"select id from trips where {where} order by {order}, id limit {n} offset {offset}").to_arrow_table()["id"].to_pylist()
    dear = f.top(5, col("fare").desc(), ["id", "fare"], col("kind") == "cash")
    assert dear.column_names == ["id", "fare"] and dear["id"].to_pylist() == want("fare desc", "kind = 'cash'")
    assert dear["fare"].to_pylist() == sorted(dear["fare"].to_pylist(), reverse=True)
    for order, sql in (("tip", "tip"), (col("tip"), "tip"), (col("tip").asc(nulls="first"), "tip nulls first"), (["kind", col("tip").desc()], "kind, tip desc"),
                       ((col("zone").desc(nulls="first"), "at"), 'zone desc nulls first, "at"'), ([], "id"), ((), "id")):
        for n, offset in ((5, 0), (1, 7), (2000, 0), (20_000, 9_990), (0, 0), (3, 10_000)):
            got = f.top(n, order, ["id"], offset=offset)
            assert got["id"].to_pylist() == want(sql, n=n, offset=offset), (order, n, offset)
    assert f.top(3).equals(trips.slice(0, 3).combine_chunks()) and f.top(0).schema == trips.schema
    assert f.top(3, where=col("zone") == 5)["id"].to_pylist() == want("id", "zone = 5", 3)
    assert f.top(2, "id", "kind", strings="dict").schema.field("kind").type == pa.dictionary(pa.uint32(), pa.string())
    assert f.top(10**30, "id", ["id"], offset=10**30).num_rows == 0
    assert f.top(np.uint8(200), "id", ["id"], offset=100)["id"].to_pylist() == list(range(100, 300))
    assert [repr(o) for o in (col("id"), col("id").asc(), col("id").desc(nulls="first"))] == ["col('id')", "col('id').asc()", "col('id').desc(nulls='first')"]
    for wrong, error in ((lambda: f.top(-1), "the limit is -1"), (lambda: f.top(1, offset=-1), "the offset is -1"), (lambda: col("id").desc(nulls="none"), "nulls is 'none'"),
                         (lambda: f.top(1, "none"), "no column 'none'"), (lambda: f.top(1, [5]), "5 is not the name of a column"), (lambda: f.top(1, col("id") + 1), "is not the name of a column")):
        with pytest.raises((ValueError, TypeError, bw.BarrowError), match=error):
            wrong()


def test_query(f, trips, zones):
    t = f.query(
        select=[bw.count(), bw.avg("tip"), bw.sum(col("fare") * (1 - col("tip") / 100)).alias("net"), bw.count("tip")],
        where=col("zone").between(2, 4), group_by=["kind"], order_by=0, descending=True, limit=3, threads=2)
    assert t.column_names == ["kind", "count", "avg_tip", "net", "count_tip"]
    want = duckdb.sql("""select kind, count(*), avg(tip), sum(fare * (1 - tip / 100)), count(tip) from trips where zone between 2 and 4
                         group by kind order by 2 desc limit 3""").fetchall()
    for g, w in zip(t.to_pylist(), want, strict=True):
        assert g["kind"] == w[0] and list(g.values())[1:] == pytest.approx(w[1:], rel=1e-12)
    stats = f.last_stats
    assert stats.rows_scanned == 10_000 and stats.rows_passed == sum(2 <= z <= 4 for z in trips["zone"].to_pylist())
    assert (stats.rgs_total, stats.rgs_pruned) == (5, 0) and 0 < stats.bytes_touched < sum(f.sizes().values())

    t = f.query([bw.count(), bw.sum("fare")], group_by=[bw.dim("borough"), "zone"], order_by="zone",
                join=bw.Join(zones, on=("zone", "zone_id"), where=col("borough") != "EWR"))
    assert [r["borough"] for r in t.to_pylist()] == ["Queens", "Bronx", "Queens"] and t["zone"].to_pylist() == [1, 2, 3]
    assert f.query(bw.count(), join=bw.Join(zones, on="zone")).to_pylist()[0]["count"] == sum({1: 2, 2: 2, 3: 1}.get(z, 0) for z in trips["zone"].to_pylist())


def test_count_distinct(f, trips, zones, tmp_path):
    t = f.query([bw.count_distinct("kind"), bw.count(), bw.count_distinct("tip"), bw.sum("fare")], group_by="zone", order_by=0, descending=True, limit=4)
    assert t.column_names == ["zone", "count_distinct_kind", "count", "count_distinct_tip", "sum_fare"]
    want = duckdb.sql("select zone, count(distinct kind), count(*), count(distinct tip) from trips group by zone order by 2 desc, 1 limit 4").fetchall()
    assert [tuple(r.values())[:4] for r in t.to_pylist()] == want
    # Floats beside it are added up as without it, whatever the number of threads.
    for threads in (1, 2, 8):
        plain, beside = (f.query([*more, bw.sum("fare"), bw.avg("tip")], group_by="kind", threads=threads) for more in ([], [bw.count_distinct("zone")]))
        assert beside.drop_columns("count_distinct_zone").equals(plain)
    n = 60_000
    spread = [1, 5, 20, 40, 200, 300, 2000, n // 7, n]
    r = np.random.default_rng(4)
    keys = {f"g{k}": r.integers(0, k, n) for k in spread} | {f"r{k}": np.arange(n) * k // n for k in spread}
    bw.write_table(pa.table({**keys, "x": r.integers(0, 50, n), "y": r.normal(size=n)}), tmp_path / "floats.brw", rg_rows=8192)
    floats = bw.open(tmp_path / "floats.brw")
    for key in keys:
        for threads in (1, 3, 8):
            plain, beside = (floats.query([*more, bw.sum("y")], group_by=key, threads=threads, order_by=key) for more in ([], [bw.count_distinct("x")]))
            assert beside.drop_columns("count_distinct_x").equals(plain), (key, threads)
    joined = f.query([bw.count_distinct(col("zone")), bw.count_distinct("tip")], group_by=bw.dim("borough"), join=bw.Join(zones, on=("zone", "zone_id")), order_by="borough")
    small = zones.scan().to_arrow()     # noqa: F841
    want = duckdb.sql("select borough, count(distinct t.zone), count(distinct tip) from trips t join small on t.zone = zone_id group by 1 order by 1").fetchall()
    assert [tuple(r.values()) for r in joined.to_pylist()] == want
    assert f.query(bw.count_distinct("kind"), col("fare") < -1e9).to_pylist() == [{"count_distinct_kind": 0}]
    assert f.query(bw.count_distinct("kind"), col("fare") < -1e9, "zone").num_rows == 0


def test_spread_of_values(tmp_path):
    """The time to count different values does not depend on which bits of them differ."""
    n = np.random.default_rng(3).integers(0, 20000, 200_000)
    bw.write_table(pa.table({**{f"by{k}": n << k for k in range(0, 49, 4)}, "float": n.astype("f8"), "half": n / 2}), tmp_path / "spread.brw")
    f = bw.open(tmp_path / "spread.brw")

    def seconds(name):
        times = []
        for _ in range(3):
            start = time.thread_time()
            assert f.query(bw.count_distinct(name), threads=1).column(0)[0].as_py() == len(np.unique(n))
            times.append(time.thread_time() - start)
        return min(times)
    plain = seconds("by0")
    for name in f.column_names:
        assert seconds(name) < 20 * plain + 0.05, name


def test_names(f, zones):
    """Every column of a result has a name of its own."""
    twice = f.query([bw.sum(col("fare") + 1), bw.sum(col("fare") + 2), bw.min("fare"), bw.min("fare")])
    assert twice.column_names == ["sum_expr", "sum_expr_2", "min_fare", "min_fare_2"]
    both = f.query(group_by=["zone", bw.dim("zone")], join=bw.Join(zones, on="zone"))
    assert both.column_names == ["zone", "zone_2"]
    named = f.query([bw.count().alias("n"), bw.max("fare").alias("top")], group_by="zone", order_by="top", limit=2)
    assert named["top"].to_pylist() == sorted(named["top"].to_pylist())


def test_expressions(f, trips):
    fare = trips["fare"].to_numpy()
    x = col("fare")
    for e, want in [(x + 1, fare + 1), (1 + x, fare + 1), (x - 1, fare - 1), (1 - x, 1 - fare), (x * 2, fare * 2), (2 * x, fare * 2), (x / 4, fare / 4),
                    (4 / x, 4 / fare), (-x, -fare), (x * np.array(2.5), fare * 2.5), (x * np.longdouble(2.5), fare * 2.5), ((x - 1) * (x + 1) / 2 - -x, (fare - 1) * (fare + 1) / 2 + fare), (x + np.float32(0.5), fare + 0.5)]:
        assert f.query(bw.sum(e)).column(0)[0].as_py() == pytest.approx(want.sum(), rel=1e-12)
        assert f.query(bw.max(e)).column(0)[0].as_py() == want.max()
    with pytest.raises(ValueError, match="not a float64"):
        f.query(bw.sum(x + (2**53 + 1)))
    with pytest.raises(TypeError, match="columns and numbers"):
        x * "2"
    with pytest.raises(TypeError, match="columns and numbers"):
        x + "a"
    with pytest.raises(TypeError, match="a constant is null"):
        x + None


def test_wrong_requests(f, zones):
    c = col("zone")
    for error, text, call in [
        (bw.BarrowError, "no column 'nope'", lambda: f.scan(["nope"])), (bw.BarrowError, "no column 'nope'", lambda: f.query(bw.sum("nope"))),
        (bw.BarrowError, "no column 'nope'", lambda: f.scan(where=col("nope") > 1)), (bw.BarrowError, "not a number", lambda: f.query(bw.sum("kind"))),
        (bw.BarrowError, "without output", lambda: f.query()), (bw.BarrowError, "do not go together", lambda: f.query(bw.count(), join=bw.Join(zones, ("kind", "zone_id")))),
        (TypeError, "neither true nor false", lambda: 1 < c < 5), (TypeError, "neither true nor false", lambda: (c > 1) and (c < 5)),
        (TypeError, r"unsupported operand", lambda: (c > 1) | True), (TypeError, r"unsupported operand", lambda: 1 & (c < 5)), (TypeError, "neither true nor false", lambda: (c > 1) or (c < 5)),
        (TypeError, "neither true nor false", lambda: not (c > 1)), (bw.BarrowError, "no column 'nope'", lambda: f.scan(where=~((c > 1) | (col("nope") > 1)))),
        (bw.BarrowError, "nested more than 100 deep", lambda: f.query(bw.count(), functools.reduce(lambda a, i: (a & (c != i)) | (c == i), range(51), c > 1))), (TypeError, "this test takes constants, not col\\('id'\\)", lambda: col("kind").startswith(col("id"))),
        (TypeError, "nothing equals None", lambda: c + 1 == None), (ValueError, "one value or more", lambda: (c + 1).isin([])), (TypeError, "list of values", lambda: (c + 1).isin("12")), (TypeError, "nothing equals None", lambda: c == None),  # noqa: E711
        (TypeError, "nothing equals None", lambda: c.isin([1, None])), (TypeError, "list of values", lambda: col("kind").isin("cash")),
        (TypeError, "only text", lambda: f.scan(where=c.contains(1))), (TypeError, "made with col", lambda: f.scan(where=True)),
        (TypeError, "`where` of its Join", lambda: f.scan(where=bw.dim("borough") == "EWR")), (TypeError, "not the name", lambda: f.scan([1])),
        (TypeError, "group keys are in the result", lambda: f.query(["zone"])), (TypeError, "name of a column or an expression", lambda: bw.sum(1)),
        (TypeError, "count_distinct takes the name of a column or an expression, not 5", lambda: bw.count_distinct(5)), (TypeError, "5 is not a group key", lambda: f.query(bw.count(), group_by=[5])),
        (ValueError, "there is no join", lambda: f.query(bw.count(), group_by=[bw.dim("borough")])), (TypeError, "barrow.Join", lambda: f.query(bw.count(), join=zones)),
        (ValueError, "the result has zone, count", lambda: f.query(bw.count(), group_by="zone", order_by="fare")),
        (ValueError, "1 aggregates", lambda: f.query(bw.count(), group_by="zone", order_by=1)), (ValueError, "order_by is -1", lambda: f.query(bw.count(), order_by=-1)),
        (ValueError, "the limit is -1", lambda: f.query(bw.count(), limit=-1)), (ValueError, "view, utf8, dict, auto", lambda: f.scan(strings="utf-8")),
        (ValueError, "view, utf8, dict, auto", lambda: f.take([1], strings="utf-8")), (TypeError, "a str", lambda: col(5)),
    ]:
        with pytest.raises(error, match=text):
            call()


def test_not_a_file(tmp_path, path):
    with pytest.raises(bw.BarrowError, match="No such file"):
        bw.open(tmp_path / "none.brw")
    (tmp_path / "text.brw").write_text("hello " * 100)
    with pytest.raises(bw.BarrowError, match="not a barrow file"):
        bw.open(tmp_path / "text.brw")
    with pytest.raises(TypeError):
        bw.open(None)


def damaged(path, tmp_path):
    """The file with one bit changed in every 100 bytes of its first half."""
    data = bytearray(path.read_bytes())
    data[64:len(data) // 2:100] = [b ^ 4 for b in data[64:len(data) // 2:100]]
    (tmp_path / "bad.brw").write_bytes(data)
    return tmp_path / "bad.brw"


def test_checksums(path, tmp_path):
    bad = damaged(path, tmp_path)
    with bw.open(bad) as f:
        with pytest.raises(bw.BarrowError, match="checksum"):
            f.verify()
        with pytest.raises(bw.BarrowError, match="column 0 'id', row group 0.*checksum"):
            f.scan().to_arrow()
        with pytest.raises(bw.BarrowError, match="'fare', row group ..*checksum"):
            f.query(bw.sum("fare"))
        with pytest.raises(bw.BarrowError, match="checksum"):
            f.take([0])


def test_closing(path, trips):
    f = bw.open(path)
    scan, long = f.scan(["kind"]), col("kind") == "a dispute that takes long"
    reader, table, taken = scan.reader(), pa.table(f.scan(["id", "kind"], long)), f.take([1, 2, 3], strings="view")
    f.drop_cache()
    f.close()
    f.close()
    gc.collect()
    assert reader.read_all()["kind"].cast(pa.string()).combine_chunks().equals(trips["kind"].combine_chunks())
    assert set(table["kind"].to_pylist()) == {"a dispute that takes long"} and taken["id"].to_pylist() == [1, 2, 3]
    for use in (lambda: f.scan(["kind"]), lambda: f.take([1]), lambda: f.query(bw.count()), lambda: scan.to_arrow(), lambda: f.schema, lambda: f.describe("kind"),
                lambda: f.sizes(), lambda: f.verify(), lambda: f.drop_cache()):
        with pytest.raises(ValueError, match="closed"):
            use()


def test_threads(f, trips):
    """Many Python threads on one file."""
    want = f.query([bw.sum("fare"), bw.count()], where=col("kind") == "cash", group_by="zone", order_by="zone")
    wrong = []

    def work(seed):
        rng = np.random.default_rng(seed)
        for _ in range(30):
            rows = rng.integers(0, 10_000, 20)
            if not f.take(rows, ["id"])["id"].to_pylist() == rows.tolist():
                wrong.append("take")
            if not f.query([bw.sum("fare"), bw.count()], where=col("kind") == "cash", group_by="zone", order_by="zone", threads=seed % 3).equals(want):
                wrong.append("query")
            if f.top(9, col("id").desc(), ["id"], threads=seed % 3)["id"].to_pylist() != list(range(9_999, 9_990, -1)):
                wrong.append("top")
            if f.scan(["id"], col("id") < 100, threads=2).to_arrow().num_rows != 100:
                wrong.append("scan")
    threads = [threading.Thread(target=work, args=(i,)) for i in range(8)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    assert not wrong


def test_time_columns(f, trips):
    day = dt.datetime(2019, 1, 1)
    t = f.query([bw.min("at"), bw.max("at"), bw.count()], where=(col("at") >= day + dt.timedelta(hours=1)) & (col("at") < day + dt.timedelta(hours=2)))
    inside = [v for v in trips["at"].to_pylist() if day + dt.timedelta(hours=1) <= v < day + dt.timedelta(hours=2)]
    assert t.to_pylist() == [{"min_at": min(inside), "max_at": max(inside), "count": len(inside)}]
    assert f.last_stats.rgs_pruned >= 3


def test_join_of_times(tmp_path):
    """Times with a zone do not go together with times without one. Which zone it is does not matter."""
    at = pa.array([1_600_000_000, 1_700_000_000], pa.timestamp("s"))
    files = {}
    for name, t in [("naive", at.type), ("utc", pa.timestamp("s", "UTC")), ("tokyo", pa.timestamp("s", "Asia/Tokyo"))]:
        bw.write_table(pa.table({"at": at.cast(pa.int64()).cast(t)}), tmp_path / f"{name}.brw")
        files[name] = bw.open(tmp_path / f"{name}.brw")
    assert files["utc"].query(bw.count(), join=bw.Join(files["tokyo"], on="at")).column(0).to_pylist() == [2]
    for a, b in [("naive", "utc"), ("tokyo", "naive")]:
        with pytest.raises(bw.BarrowError, match="do not go together"):
            files[a].query(bw.count(), join=bw.Join(files[b], on="at"))


def test_join_reads_what_it_needs(tmp_path):
    """Without a fact that could match, the joined table is not read. With few, nor are its other row groups."""
    n = 100_000
    facts = pa.table({"k": np.arange(n), "x": np.arange(n) % 1000, "s": [f"key {i}" for i in range(n)]})
    dims = pa.table({"k": np.arange(n), "s": facts["s"], "v": np.arange(n) * 7, "text": [f"text {i * i}" for i in range(n)]})
    bw.write_table(facts, tmp_path / "f.brw", rg_rows=8192)
    bw.write_table(dims, tmp_path / "d.brw", rg_rows=8192)
    f, d = bw.open(tmp_path / "f.brw"), bw.open(tmp_path / "d.brw")
    for on in ("k", "s"):
        for threads in (1, 4):
            join = bw.Join(d, on=on)
            none = f.query(bw.count(), col("k") > n, [bw.dim("text"), bw.dim("v")], join=join, threads=threads)
            assert none.num_rows == 0 and none.schema.types == [pa.string(), pa.int64(), pa.int64()] and f.last_stats.bytes_touched == 0
            few = f.query(bw.count(), (col("x") == 5) & (col("k") < 9000), [bw.dim("text"), bw.dim("v")], join=join, threads=threads, order_by="v")
            assert few.to_pydict() == {"text": [f"text {i * i}" for i in range(5, 9000, 1000)], "v": [7 * i for i in range(5, 9000, 1000)], "count": [1] * 9}
            if on == "k":
                assert f.last_stats.bytes_touched < 0.3 * (sum(d.sizes().values()) + sum(f.sizes().values()))


def test_joined_columns_count_once(tmp_path):
    """Two tests may read one column of the joined table, and barrow chooses which one runs first."""
    n = 20_000
    bw.write_table(pa.table({"k": np.arange(n)}), tmp_path / "f.brw")
    bw.write_table(pa.table({"k": np.arange(n), "s": [f"name {i:06}" for i in range(n)]}), tmp_path / "d.brw")
    f, d = bw.open(tmp_path / "f.brw"), bw.open(tmp_path / "d.brw")
    slow, quick, used = col("s").contains("0001"), col("s") > "name 000000", set()
    for where in (quick, slow & quick, quick & slow, slow | ~quick, ~quick | slow):
        f.query(bw.count(), join=bw.Join(d, on="k", where=where), threads=1)
        used.add(f.last_stats.bytes_touched)
    assert len(used) == 1, used


def test_quick_parts_first(tmp_path):
    """When the quick part of a filter decides about every row, barrow does not read the columns of the others."""
    n = 20_000
    table = pa.table({"i": np.arange(n) % 2 * 2, "x": np.arange(n) % 2 * 10.0, "k": np.arange(n) * 7 % 1000, "s": [f"name {i:06}" for i in range(n)]})
    bw.write_table(table, tmp_path / "t.brw")
    f = bw.open(tmp_path / "t.brw")

    def touched(where):
        rows = f.query(bw.count(), where=where, threads=1).to_pylist()[0]["count"]
        return rows, f.last_stats.bytes_touched
    # No zone map knows that no row has i = 1 or an x near 5.
    for quick, slow in ((col("i") == 1, col("s").contains("0001")), (col("x").between(4, 6), col("k").isin(range(0, 1000, 10)))):
        none, all_rows = touched(quick), touched(~quick)
        assert none[0] == 0 and all_rows[0] == n
        assert touched(quick & slow) == touched(slow & quick) == none
        assert touched(~quick | slow) == touched(slow | ~quick) == all_rows


def test_long_lists(tmp_path):
    """Lists of numbers are searched in another way when they are longer than 24, and again above 32,768."""
    x = np.random.default_rng(1).integers(-300_000, 300_000, 200_000)
    bw.write_table(pa.table({"i": x, "f": x / 4}), tmp_path / "t.brw")
    f = bw.open(tmp_path / "t.brw")
    for n in (23, 24, 25, 1000, 32_768, 32_769):
        members = np.random.default_rng(n).choice(np.arange(-150_000, 150_000), n, replace=False) * 2       # no two are neighbours
        found = int(np.isin(x, members).sum())
        for where in (col("i").isin(members.tolist()), col("f").isin((members / 4).tolist())):
            assert [f.query(bw.count(), where=w).to_pylist() for w in (where, ~where)] == [[{"count": found}], [{"count": len(x) - found}]], n


def test_join_key_types(tmp_path):
    """Keys of two integer types are equal when the numbers are, not when their bits are."""
    values = sorted({s * 2**p + d for p in (0, 7, 8, 15, 16, 31, 32, 63, 64) for s in (-1, 1) for d in (-1, 0, 1)})
    files = {}
    for name in ("int8", "int16", "int32", "int64", "uint8", "uint16", "uint32", "uint64"):
        info = np.iinfo(name)
        inside = [v for v in values if info.min <= v <= info.max]
        bw.write_table(pa.table({"k": pa.array([*inside, None] * 3, name)}), tmp_path / name)
        files[name] = bw.open(tmp_path / name), set(inside)
    for fact, a in files.values():
        for dim, b in files.values():
            t = fact.query(bw.count(), group_by=["k", bw.dim("k")], join=bw.Join(dim, on="k"))
            assert t.to_pylist() == [{"k": v, "k_2": v, "count": 9} for v in sorted(a & b)]
