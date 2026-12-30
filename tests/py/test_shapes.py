"""Queries, scans and takes on tables that Hypothesis draws too seldom: row groups that differ in shape, nulls and
encoding, dictionaries of any size, filters that leave a chosen share of the rows, and large second tables.

A seed decides everything. To see the queries of one: pytest -s "tests/py/test_shapes.py::test_large[3]" """

import functools
import tempfile
from dataclasses import replace
from pathlib import Path

import duckdb
import numpy as np
import polars as pl
import pyarrow as pa
import pyarrow.compute as pc
import pytest
from helper import share_all
from oracle import SWITCHES, Aggregate, Case, Key, count_distinct
from tables import DECIMALS, FLOATS, INTS, TEXTS, TIMES, Column, Test, as_python, condition, decimal, int_range, join, join_some, stored, stored_table, table_of
from test_streams import same

import barrow as bw
from barrow import col

DIR = tempfile.TemporaryDirectory(prefix="barrow-")
ENCODINGS = ["const", "bitpack", "decimal", "dict", "rle", "sparse", "fsst", "scale", "front", "zstd"]
TYPES = [*INTS, *FLOATS, *FLOATS, *TEXTS, pa.string(), pa.string(), pa.bool_(), *TIMES, *DECIMALS]
LARGE_TYPES = [pa.int32(), pa.int64(), pa.uint64(), pa.string(), pa.float64(), pa.date32(), pa.decimal128(15, 2)]


# ---- data ----

def pick(rng, values):
    return values[rng.integers(len(values))]


def numbers(rng, k: int, low: int, high: int) -> list[int]:
    """k integers, mostly distinct: near each other, in steps, at the ends of the range, or anywhere in it."""
    step = pick(rng, [2, 7, 1000, 86400])
    middle = max(1, high // pick(rng, [1000, 20_000, 400_000]))
    v = pick(rng, [
        lambda: rng.integers(-1000, 1000) + np.arange(k, dtype=object), lambda: step * (np.arange(k, dtype=object) - 5),
        lambda: low + np.arange(k, dtype=object), lambda: high - np.arange(k, dtype=object), lambda: middle - np.arange(k, dtype=object),
        lambda: rng.integers(low, high, k, endpoint=True, dtype=np.uint64 if high >= 1 << 63 else np.int64),
        lambda: rng.integers(0, 10, k).cumsum(),
    ])()
    return [min(max(int(x), low), high) for x in v]


def floats(rng, k: int, t) -> np.ndarray:
    v = pick(rng, [
        lambda: np.round(rng.normal(0, 1000, k), 2), lambda: rng.normal(0, 1, k) * 10.0 ** rng.integers(-20, 20, k),
        lambda: rng.integers(-50, k, k).astype(float), lambda: rng.integers(0, 4 * k, k) / 100, lambda: rng.random(k),
    ])().astype(t.to_pandas_dtype())
    if rng.random() < 0.5:
        some = rng.integers(0, k, rng.integers(1, 12))
        v[some] = rng.choice([0.0, -0.0, np.nan, np.inf, -np.inf], len(some))
    return v


def texts(rng, k: int) -> list[bytes]:
    """k strings: of all lengths around 12, where a view changes, with a common start, or with bytes such as zero."""
    form = pick(rng, [
        lambda i: str(i), lambda i: f"https://example.com/path/{i % 97}/item-{i}", lambda i: "x" * (i % 30) + str(i),
        lambda i: f"abcdefgh{i:04d}", lambda i: f"{i:x}" + "é\0" * (i % 4), lambda i: f"{i * 7919 % 100000007:08d}" * (1 + i % 9),
        lambda i: f"a start that all share {i}" if i else "",
    ])
    return [form(int(i)).encode() for i in rng.permutation(k)]


def domain(rng, t: pa.DataType, k: int) -> pa.Array:
    """k values, mostly distinct."""
    if t == pa.bool_():
        return pa.array(rng.integers(0, 2, k).astype(bool))
    if t in FLOATS:
        return pa.array(floats(rng, k, t), from_pandas=False)
    if t in TEXTS:
        return pa.array(texts(rng, k), pa.binary()).cast(t)
    v = numbers(rng, k, *int_range(t))
    if t in DECIMALS:
        return pa.array([decimal(x, t) for x in v], t)
    return pa.array(v, t) if t in INTS else pa.array(v, pa.int32() if t.bit_width == 32 else pa.int64()).view(t)


def positions(rng, m: int, k: int, at: int) -> np.ndarray:
    """Which of k values each of m rows has. The rows begin at row `at` of the table."""
    run, rare, start = pick(rng, [4, 50, 300, 2000]), pick(rng, [0.0005, 0.005, 0.03]), rng.integers(k)
    return pick(rng, [
        lambda: np.full(m, start), lambda: np.repeat(rng.integers(0, k, m // run + 1), run)[:m],
        lambda: np.where(rng.random(m) < rare, rng.integers(0, k, m), start), lambda: rng.integers(0, k, m),
        lambda: np.minimum(rng.zipf(1.3, m) - 1, k - 1), lambda: np.sort(rng.integers(0, k, m)),
        lambda: (start + rng.integers(0, min(k, 40), m)) % k, lambda: (np.arange(m) + at) % k,
    ])()


def null_mask(rng, m: int) -> np.ndarray:
    share = pick(rng, [0, 0.003, 0.1, 0.5, 0.98, 1, None])
    return np.repeat(rng.random(m // 700 + 1) < 0.3, 700)[:m] if share is None else rng.random(m) < share


def column(rng, n: int, rg_rows: int, large: bool, types: list | None = None) -> Column:
    """Its values come from one domain, but every row group has them in another way."""
    t = pick(rng, types or (LARGE_TYPES if large and rng.random() < 0.6 else TYPES))
    k = pick(rng, [1, 2, 5, 40, 300, 3000, *([70_000, 300_000, 300_000] if large else [9000])])
    values, nullable, at, mask = domain(rng, t, k), rng.random() < 0.5, np.empty(n, np.int64), np.zeros(n, bool)
    for a in range(0, n, rg_rows):
        m = min(rg_rows, n - a)
        at[a:a + m] = positions(rng, m, k, a)
        if nullable:
            mask[a:a + m] = null_mask(rng, m)
    return Column(t, [], values.take(pa.array(at, mask=mask)))


# ---- queries ----

def a_test(rng, name: str, c: Column) -> Test:
    """A condition whose constants cut off a chosen share of the rows."""
    ops = ["gt", "ge", "lt", "le", "between", "eq", "ne", "isin", "is_null", "not_null"]
    op = pick(rng, ops + (["startswith", "contains", "not_contains"] if c.type == pa.string() else []))
    values = stored(c.array).drop_null()

    def some(m: int) -> list:
        if len(values) == 0 or rng.random() < 0.1:
            return stored(domain(rng, c.type, max(m, 1))).to_pylist()[:m]
        return values.take(pa.array(rng.integers(0, len(values), m))).to_pylist()
    count = {"is_null": 0, "not_null": 0, "isin": pick(rng, [0, 1, 2, 5, 40])}.get(op, 1)
    given = some(count)
    if op in ("gt", "ge", "lt", "le", "between"):
        ranked = sorted(some(1000), key=lambda v: (v != v, v))
        low, share = rng.random(), pick(rng, [0, 0.001, 0.01, 0.1, 0.5, 0.9, 1])
        at = [low, min(low + share, 1)] if op == "between" else [share]
        given = [ranked[min(int(q * len(ranked)), len(ranked) - 1)] for q in at]
    if op in ("startswith", "contains", "not_contains"):
        a = 0 if op == "startswith" else rng.integers(0, len(given[0]) + 1)
        given = [given[0][a:a + rng.integers(0, 12)]]
    pairs = [as_python(c.type, v) for v in given]
    return Test(name, op, [p[1] for p in pairs], condition(name, op, [p[0] for p in pairs]), c.type in FLOATS)


def some_tests(rng, fact: list[Column]) -> list[Test]:
    """The last two columns of the facts are a random number below a million, and the number of the row."""
    tests, n = [], len(fact[0].array)
    share = pick(rng, [None, None, 0, 1 / n, 0.001, 0.01, 0.05, 0.099, 0.101, 0.12, 0.13, 0.3, 0.5, 0.62, 0.9, 1])
    if share is not None and rng.random() < 0.5:
        limit = int(share * 1_000_000)
        tests.append(Test(f"c{len(fact) - 2}", "lt", [limit], col(f"c{len(fact) - 2}") < limit))
    elif share is not None:
        a = int(rng.integers(n))
        b = min(n, a + max(1, int(share * n))) - 1
        tests.append(Test(f"c{len(fact) - 1}", "between", [a, b], col(f"c{len(fact) - 1}").between(a, b)))
    for i in rng.integers(0, len(fact), pick(rng, [0, 0, 1, 2, 3])):
        tests.append(a_test(rng, f"c{i}", fact[i]))
    return join_some(tests, functools.partial(pick, rng))


def expression(rng, numeric: list[str], depth: int = 2):
    if depth == 0 or rng.random() < 0.25:
        name, v = pick(rng, numeric), pick(rng, [0.0, 1.0, -2.5, 100.0, 1e-3])
        return (col(name), f"{name}::DOUBLE") if rng.random() < 0.8 else (v, f"({v!r}::DOUBLE)")
    (a, x), (b, y), op = expression(rng, numeric, depth - 1), expression(rng, numeric, depth - 1), pick(rng, "+-*/")
    if isinstance(a, float) and isinstance(b, float):
        a = bw.Expr(((1, a),))
    return {"+": lambda: a + b, "-": lambda: a - b, "*": lambda: a * b, "/": lambda: a / b}[op](), f"({x} {op} {y})"


def an_aggregate(rng, fact: list[Column]) -> Aggregate:
    kind = pick(rng, ["star", "count", "sum", "min", "max", "avg", "min", "max", "distinct", "distinct"])
    if kind == "star":
        return Aggregate(kind, None, bw.count())
    if kind == "distinct":
        return count_distinct(fact, rng.integers(len(fact)))
    if rng.random() < 0.2:
        e, sql = expression(rng, [f"c{i}" for i, c in enumerate(fact) if c.type in INTS + FLOATS])
        if isinstance(e, bw.Expr) and not isinstance(e, bw.Column):
            return Aggregate(kind, f"({sql} * 1::DOUBLE)", getattr(bw, kind)(e * 1.0), kind in ("sum", "avg"))       # the float makes it float64
    i = rng.integers(len(fact))
    t = fact[i].type
    if kind in ("sum", "avg") and t in TEXTS + TIMES:
        kind = "max"
    cast = "::INT" if t == pa.bool_() and kind != "count" else "::DOUBLE" if t in FLOATS else ""
    return Aggregate(kind, f"c{i}{cast}", getattr(bw, kind)(f"c{i}"), kind == "avg" or (kind == "sum" and t in FLOATS))


def second_table(rng, fact: list[Column], large: bool):
    """A table whose first column goes with some column of the facts, and that one. Its keys are among those of the
    facts, once or several times, or others too. They may have another type of integers, with values that are equal
    in their low 64 bits only."""
    able = [i for i, c in enumerate(fact) if c.type not in FLOATS]
    i = max(able[:-1], key=lambda i: pc.count_distinct(stored(fact[i].array)).as_py()) if large and rng.random() < 0.7 else pick(rng, able)
    t = fact[i].type
    distinct = pc.unique(stored(fact[i].array)).cast(t) if t in DECIMALS else pc.unique(fact[i].array)      # pyarrow cannot do it for all of them
    n = pick(rng, [20_000, 130_000, 200_000, 1000, 20] if large else [0, 1, 20, 1000, 5000])
    way = rng.integers(3)
    if way == 0:
        keys = distinct.take(pa.array(rng.permutation(len(distinct))[:n]))
    elif way == 1 and len(fact[0].array) * n < 3_000_000 * len(distinct):
        keys = distinct.take(pa.array(rng.integers(0, len(distinct), n)))
    else:
        keys = pa.concat_arrays([distinct.slice(0, n // 2), domain(rng, t, max(n - n // 2, 1))])
    if rng.random() < 0.4:
        keys = keys.take(pa.array(np.arange(len(keys)), mask=rng.random(len(keys)) < 0.1))
    if t in INTS and rng.random() < 0.4:
        t = pick(rng, [*INTS, pa.int64(), pa.uint64()])
        low, high = int_range(t)
        shifts = [0, 1 << 64, -(1 << 64), 1 << 63, -(1 << 63)][:pick(rng, [1, 5])]
        keys = pa.array([next((v + s for s in shifts if v is not None and low <= v + s <= high), None) for v in keys.to_pylist()], t)
    others = [column(rng, len(keys), 1024, False) for _ in range(rng.integers(1, 3))] if len(keys) else []
    return [Column(t, [], keys), *others], (f"c{i}", "d0")


def a_case(rng, fact, dim, on) -> Case:
    dim = dim if rng.random() < 0.6 else None
    tests = some_tests(rng, fact)
    dim_tests = [a_test(rng, f"d{i}", dim[i]) for i in rng.integers(0, len(dim), pick(rng, [0, 0, 1, 2]))] if dim else []
    dim_tests = join_some(dim_tests, functools.partial(pick, rng))
    keys = [Key(f"c{i}", False, c.type) for i, c in enumerate(fact)] + [Key(f"d{i}", True, c.type) for i, c in enumerate(dim or [])]
    keys = [keys[i] for i in rng.permutation(len(keys))[:pick(rng, [0, 1, 1, 1, 2, 2, 3])]]
    aggs = [an_aggregate(rng, fact) for _ in range(rng.integers(0 if keys else 1, 5))]
    return Case(fact, dim, on, tests, dim_tests, keys, aggs, None, False, None, 0)


def ways_to_run(rng, case: Case, count: int):
    """The same query with other switches, threads, orders and limits."""
    sortable = [i for i, a in enumerate(case.aggs) if not a.inexact]
    for _ in range(count):
        yield replace(
            case, order_by=pick(rng, sortable) if sortable and rng.random() < 0.5 else None, descending=bool(rng.random() < 0.5),
            limit=pick(rng, [None, None, None, 0, 1, 3, 10, 1000]), threads=pick(rng, [1, 1, 3, 8]),
            switches={s: False for s in SWITCHES if rng.random() < 0.25})


# ---- comparing ----

def plain(c) -> pl.Series:
    """All integers as int128, all decimals with 38 digits, and only one zero and one NaN, so that equal values compare as equal."""
    s = pl.Series(stored(c))
    if s.dtype.is_float():
        s = s.cast(pl.Float64) + 0.0
        return pl.select(pl.when(s.is_nan()).then(float("nan")).otherwise(s)).to_series()
    if s.dtype.is_decimal() and s.dtype.scale:
        return s.cast(pl.Decimal(38, s.dtype.scale))
    return s.cast(pl.Int128) if s.dtype.is_integer() or s.dtype.is_decimal() or s.dtype == pl.Boolean else s


def frame(table: pa.Table) -> pl.DataFrame:
    return pl.DataFrame([plain(c).alias(f"x{i}") for i, c in enumerate(table.columns)])


def in_order(case: Case, rows: pl.DataFrame, value: str | None) -> pl.DataFrame:
    """As barrow promises: by the aggregate `value`, then by the keys, with nulls last."""
    by = ([value] if value else []) + [f"x{i}" for i in range(len(case.keys))]
    down = ([case.descending] if value else []) + [False] * len(case.keys)
    return rows.sort(by, descending=down, nulls_last=True, maintain_order=True) if by else rows


def close(got: pl.Series, want: pl.Series, scale: pl.Series) -> bool:
    a, b, s = (x.cast(pl.Float64).fill_null(0).to_numpy() for x in (got, want, scale))
    with np.errstate(all="ignore"):
        near = (a == b) | (np.isnan(a) & np.isnan(b)) | (np.abs(a - b) <= 1e-9 * s + 1e-300) | (s > 1e300)
    return bool(near.all() and (got.is_null() == want.is_null()).all())


def check_query(rng, case: Case, f: bw.File, d: bw.File, con, count: int) -> None:
    params = {}
    sql = case.sql(params)
    want, nk = frame(con.sql(sql, params=params).to_arrow_table()), len(case.keys)      # each aggregate, then its scale
    exact = [want[f"x{nk + 2 * i}"] for i, a in enumerate(case.aggs) if a.kind == "sum" and not a.inexact and case.fact[int(a.x[1:].split(":")[0])].type not in DECIMALS]
    overflow = any(s.min() is not None and not -(1 << 63) <= s.min() <= s.max() < 1 << 63 for s in exact)
    for c in ways_to_run(rng, case, count):
        what = f"{sql} {params} order by {c.order_by} {c.descending} limit {c.limit} threads {c.threads} {c.switches}"
        print(what)
        if overflow:
            with pytest.raises(bw.BarrowError, match="does not fit into int64"):
                c.run(f, d)
            continue
        got = frame(c.run(f, d))
        if c.order_by is None and c.limit is None:
            got = in_order(c, got, None)
        w = in_order(c, want, None if c.order_by is None else f"x{nk + 2 * c.order_by}").head(want.height if c.limit is None else c.limit)
        assert got.height == w.height, what
        for i in range(nk + len(c.aggs)):
            g, at = got[f"x{i}"], i if i < nk else nk + 2 * (i - nk)
            inexact = i >= nk and c.aggs[i - nk].inexact
            assert close(g, w[f"x{at}"], w[f"x{at + 1}"]) if inexact else g.eq_missing(w[f"x{at}"].cast(g.dtype)).all(), f"column {i}: {what}"
    if not overflow and case.aggs:
        check_threads(rng, case, f, d, sql)


def check_threads(rng, case: Case, f, d, what: str) -> None:
    """The number of threads changes no bit, also where the order goes by a sum of floats."""
    c = replace(case, order_by=int(rng.integers(len(case.aggs))), descending=bool(rng.random() < 0.5), limit=pick(rng, [None, 7]))
    one, many = c.run(f, d), replace(c, threads=pick(rng, [2, 3, 5, 8, 16])).run(f, d)
    names = [f"x{i}" for i in range(one.num_columns)]
    same(pa.table(many.columns, names), pa.table(one.columns, names))
    rows = frame(one).with_row_index("row")
    assert in_order(c, rows, f"x{len(c.keys) + c.order_by}")["row"].is_sorted(), f"not in its own order: {what}"


def check_scan(rng, table: pa.Table, fact: list[Column], f: bw.File, con) -> None:
    tests, params = some_tests(rng, fact), {}
    where = " AND ".join(f"({t.sql(params)})" for t in tests)
    number = f"c{len(fact) - 1}"
    sql = f"SELECT {number} FROM fact" + (f" WHERE {where}" if where else "") + f" ORDER BY {number}"
    rows = con.sql(sql, params=params).to_arrow_table()[0]
    names = [table.column_names[i] for i in rng.permutation(len(fact))[:rng.integers(1, len(fact) + 1)]]
    how = {"strings": pick(rng, ["view", "utf8", "dict", "auto"]), "threads": pick(rng, [1, 3, 8])}
    got = f.scan(names, join(tests), **how).reader().read_all()
    same(got.unify_dictionaries(), table.select(names).take(rows))
    rows = rng.integers(0, len(table), pick(rng, [0, 1, 50, 5000, 100_000]))
    rows = pick(rng, [lambda: rows, lambda: rows, lambda: np.sort(rows), lambda: np.arange(len(table))[::-1]])()
    same(f.take(rows, names, **how), table.select(names).take(pa.array(rows)))


@pytest.fixture(autouse=True)
def shared(request):
    """For every second seed, and where a test asks for it, threads share all they can."""
    given = request.node.callspec.params
    share_all(given.get("all_shared", given.get("seed", 0) % 2 == 1))
    yield
    share_all(False)


def check(seed: int, large: bool) -> None:
    rng = np.random.default_rng(seed)
    n = pick(rng, [150_000, 300_000, 420_000] if large else [1, 1000, 1024, 5000, 20_000, 40_000])
    rg_rows = pick(rng, [16384, 65536, 131072] if large else [1024, 2048, 8192, 16384, 131072])
    fact = [column(rng, n, rg_rows, large) for _ in range(rng.integers(2, 6))]
    own = rng.random() < 0.3       # each column has its own setting for text
    fact += [column(rng, n, rg_rows, large, TEXTS) for _ in range(2 if own else 0)]
    fact += [Column(pa.int64(), [], pa.array(v)) for v in (rng.integers(0, 1_000_000, n), np.arange(n))]
    dim, on = second_table(rng, fact, large)
    path, table = Path(DIR.name), table_of(fact, "c")
    without = [e for e in ENCODINGS if rng.random() < pick(rng, [0, 0, 0.25])]
    text = pick(rng, ["auto", "auto", "fast", "small", "small"])
    if text == "small" and rng.random() < 0.5:
        without = [e for e in without if e != "zstd"] + ["dict", "fsst"]      # most text is zstd then
    if own:
        strings = [f.name for f in table.schema if f.type in (pa.string(), pa.string_view(), pa.binary(), pa.binary_view())]
        text = {"*": text} | {name: pick(rng, ["auto", "fast", "small"]) for name in strings if rng.random() < 0.7}
    bw.write_table(table, path / "fact.brw", rg_rows=rg_rows, disable=without, max_depth=pick(rng, [0, 1, 2, 2, 2, 3]), text=text)
    bw.write_table(table_of(dim, "d"), path / "dim.brw", rg_rows=pick(rng, [1024, 131072]), text="auto")
    with duckdb.connect() as con, bw.open(path / "fact.brw") as f, bw.open(path / "dim.brw") as d:
        con.execute("SET threads = 2")
        for name, cols in (("fact", fact), ("dim", dim)):
            con.register("arrow", stored_table(table_of(cols, name[0] if name == "dim" else "c")))
            con.execute(f"CREATE TABLE {name} AS FROM arrow")
        for _ in range(8 if large else 20):
            check_query(rng, a_case(rng, fact, dim, on), f, d, con, 2)
        for _ in range(1 if large else 4):
            check_scan(rng, table, fact, f, con)


@pytest.mark.parametrize("seed", range(50))
def test_small(seed): check(seed, False)


@pytest.mark.parametrize("seed", range(8))
def test_large(seed): check(seed, True)


@pytest.mark.parametrize("all_shared", [False, True])
def test_order(tmp_path, all_shared):
    """Without `order_by` and `limit`, up to 16,384 groups go by their keys, with nulls last, on any number of threads."""
    rng, n = np.random.default_rng(1), 400_000
    text = pa.array([None if x == 7 else f"key {x}" for x in rng.integers(0, 3000, n)])
    keys = {"text": text, "large": rng.integers(0, 5000, n) * 1_000_003, "more": rng.integers(0, 12_000, n) * 7919, "most": np.arange(n) % 16384}
    bw.write_table(pa.table({**keys, "v": rng.integers(0, 9, n), "f": rng.random(n)}), tmp_path / "t.brw", rg_rows=65536, text="auto")
    with bw.open(tmp_path / "t.brw") as f:
        for key, value in ((k, v) for k in keys for v in ("v", "f")):
            one = f.query(select=[bw.sum(value)], group_by=[key], threads=1)
            assert one.num_rows == {"text": 3000, "large": 5000, "more": 12_000, "most": 16384}[key]
            assert one.equals(one.sort_by(key)), f"{key} is not in order"
            for threads in (2, 3, 4, 8, 16):
                assert f.query(select=[bw.sum(value)], group_by=[key], threads=threads).equals(one), f"{key}, {value}, {threads} threads"


@pytest.mark.long
@pytest.mark.parametrize("seed", range(100, 1100))
def test_small_long(seed): check(seed, False)


@pytest.mark.long
@pytest.mark.parametrize("seed", range(100, 300))
def test_large_long(seed): check(seed, True)
