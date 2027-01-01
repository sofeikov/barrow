"""Random queries, their SQL for DuckDB, and the comparison of the results."""

import math
from dataclasses import dataclass, field

import duckdb
import pyarrow as pa
from hypothesis import strategies as st
from tables import DECIMALS, FLOATS, INTS, RG_ROWS, ROWS, TEXTS, TIMES, Column, all_tests, columns, int_range, join, stored, stored_table, table_of, values

import barrow as bw
from barrow import col

SWITCHES = ["zonemap", "pushdown", "late", "dict_group", "dict_hist"]


@dataclass
class Aggregate:
    kind: str
    x: str | None                   # the column, or an expression in SQL
    agg: bw.Agg
    inexact: bool = False           # depends on the order of additions


@dataclass
class Key:
    name: str
    dim: bool
    type: pa.DataType


@dataclass
class Case:
    """SELECT keys, aggs FROM fact [JOIN dim ON ...] WHERE ... GROUP BY keys ORDER BY ... LIMIT ..."""
    fact: list[Column]
    dim: list[Column] | None
    on: tuple[str, str] | None
    tests: list
    dim_tests: list
    keys: list[Key]
    aggs: list[Aggregate]
    order_by: int | None
    descending: bool
    limit: int | None
    rg_rows: int
    switches: dict = field(default_factory=dict)
    threads: int = 1

    def sql(self, params: dict) -> str:
        """The whole result, without order. After each aggregate comes what its error is measured by."""
        out = [k.name for k in self.keys]
        for a in self.aggs:
            out.append("count(*)" if a.x is None else f"{a.kind}({a.x})")
            out.append(f"{a.kind}(abs({a.x}::DOUBLE)) FILTER (isfinite({a.x}::DOUBLE))" if a.inexact else "0")
        where = [t.sql(params) for t in [*self.tests, *self.dim_tests]]
        source = "fact"
        if self.dim:
            a, b = self.on
            wide = "" if self.fact[int(a[1:])].type in TEXTS + DECIMALS else "::HUGEINT"
            source += f" JOIN dim ON {a}{wide} = {b}{wide}"
        return (f"SELECT {', '.join(out)} FROM {source}" + (f" WHERE {' AND '.join(f'({w})' for w in where)}" if where else "")
                + (f" GROUP BY {', '.join(k.name for k in self.keys)}" if self.keys else ""))

    def run(self, fact: bw.File, dim: bw.File | None) -> pa.Table:
        return fact.query(
            [a.agg for a in self.aggs], join(self.tests), [bw.dim(k.name) if k.dim else k.name for k in self.keys],
            order_by=self.order_by, descending=self.descending, limit=self.limit, threads=self.threads,
            join=bw.Join(dim, self.on, join(self.dim_tests)) if self.dim else None, **self.switches)


# ---- drawing them ----

@st.composite
def expressions(draw, cols: list[Column], depth: int = 3):
    """An expression over the numeric columns, for barrow and in SQL. A float in it makes it float64."""
    numeric = [i for i, c in enumerate(cols) if c.type in INTS + FLOATS + DECIMALS or c.type == pa.bool_()]
    if depth == 0 or not numeric or draw(st.integers(0, 3)) == 0:
        if numeric and draw(st.integers(0, 3)):
            i = draw(st.sampled_from(numeric))
            return col(f"c{i}"), f"c{i}::DOUBLE"
        v = draw(st.sampled_from([0.0, 1.0, -2.5, 100.0, 1e-3]))
        return v, f"{v!r}::DOUBLE"
    (a, x), (b, y) = draw(expressions(cols, depth - 1)), draw(expressions(cols, depth - 1))
    op = draw(st.sampled_from("+-*/"))
    if isinstance(a, float) and isinstance(b, float):
        a = bw.Expr(((1, a),))
    return {"+": lambda: a + b, "-": lambda: a - b, "*": lambda: a * b, "/": lambda: a / b}[op](), f"({x} {op} {y})"


def count_distinct(cols: list[Column], i: int) -> Aggregate:
    return Aggregate("count", f"DISTINCT c{i}{'::BIGINT' * (cols[i].type == pa.null())}", bw.count_distinct(f"c{i}"))


@st.composite
def aggregates(draw, cols: list[Column]):
    kind = draw(st.sampled_from(["star", "count", "sum", "min", "max", "avg", "distinct"]))
    if kind == "star":
        return Aggregate(kind, None, bw.count())
    if kind == "distinct":
        return count_distinct(cols, draw(st.sampled_from(range(len(cols)))))
    if draw(st.integers(0, 3)) == 0:
        e, sql = draw(expressions(cols))
        if isinstance(e, bw.Expr) and not isinstance(e, bw.Column):
            e, sql = e * 1.0, f"({sql} * 1::DOUBLE)"
            return Aggregate(kind, sql, getattr(bw, kind)(e), kind in ("sum", "avg"))
    i = draw(st.sampled_from(range(len(cols))))
    t, x = cols[i].type, f"c{i}"
    if kind in ("sum", "avg"):
        if t in TEXTS + TIMES:
            kind = "max"
        elif t == pa.bool_():
            x += "::INT"
    if kind in ("min", "max") and t == pa.bool_():
        x += "::INT"
    if t == pa.null():
        x += "::BIGINT"
    return Aggregate(kind, x, getattr(bw, kind)(f"c{i}"), kind == "avg" or (kind == "sum" and t in FLOATS))


@st.composite
def dimension(draw, fact: list[Column]):
    """A second table, and the columns to join on: of the same type, or two types of integers."""
    joinable = [i for i, c in enumerate(fact) if c.type not in [*FLOATS, pa.null()]]
    if not joinable or draw(st.integers(0, 2)):
        return None, None
    i = draw(st.sampled_from(joinable))
    t, pool = fact[i].type, fact[i].pool
    if t in INTS and draw(st.booleans()):
        t = draw(st.sampled_from(INTS))
        low, high = int_range(t)
        wrapped = [v + k for v in pool for k in (0, 1 << 64, -(1 << 64))]      # equal in their low 64 bits only
        pool = [v for v in wrapped if low <= v <= high] or None
    n = draw(st.sampled_from([0, 1, 5, 40, 3000]))
    others = [draw(columns(n)) for _ in range(draw(st.integers(0, 2)))]
    if pool and draw(st.booleans()):
        pool = pool + draw(st.lists(values(t), max_size=20))
    key = draw(columns(n, st.just(t), pool, ["wide"] if n > 40 else ["random", "wide"]))
    return [key, *others], (f"c{i}", "d0")


@st.composite
def cases(draw, rows=ROWS):
    n = draw(rows)
    fact = [draw(columns(n)) for _ in range(draw(st.integers(1, 4)))]
    dim, on = draw(dimension(fact))
    everything = [Key(f"c{i}", False, c.type) for i, c in enumerate(fact)] + [Key(f"d{i}", True, c.type) for i, c in enumerate(dim or [])]
    keys = draw(st.lists(st.sampled_from(everything), max_size=3, unique_by=lambda k: k.name))
    aggs = draw(st.lists(aggregates(fact), min_size=0 if keys else 1, max_size=4))
    sortable = [i for i, a in enumerate(aggs) if not a.inexact]
    return Case(
        fact, dim, on, draw(all_tests(fact, "c")), draw(all_tests(dim, "d", 2)) if dim else [], keys, aggs,
        order_by=draw(st.none() | st.sampled_from(sortable)) if sortable else None, descending=draw(st.booleans()),
        limit=draw(st.none() | st.integers(0, 12)), rg_rows=draw(RG_ROWS),
        switches=dict.fromkeys(draw(st.lists(st.sampled_from(SWITCHES), unique=True)), False), threads=draw(st.sampled_from([1, 4])))


# ---- comparing ----

def rank(v) -> tuple:
    """A key to sort by: nulls last, NaN above all other numbers, and -0.0 as 0.0."""
    return (1, False, 0) if v is None else (0, True, 0) if v != v else (0, False, v)


def close(got, want, scale) -> bool:
    if got is None or want is None or got == want or (got != got and want != want):
        return got == want or (got is not None and got != got)
    if scale is not None and scale > 1e300:                 # an overflow depends on the order of additions
        return True
    return math.isfinite(got) and math.isfinite(want) and abs(got - want) <= 1e-9 * (scale or 0) + 1e-300


def in_order(case: Case, rows: list[tuple]) -> list[tuple]:
    """The rows of DuckDB as barrow promises to order and cut them: ties go by the keys, nulls are last."""
    nk = len(case.keys)
    rows = sorted(rows, key=lambda r: [rank(v) for v in r[:nk]])
    if case.order_by is not None:
        at = nk + 2 * case.order_by
        nulls = [r for r in rows if r[at] is None]
        rows = sorted((r for r in rows if r[at] is not None), key=lambda r: rank(r[at]), reverse=case.descending) + nulls
    return rows if case.limit is None else rows[:case.limit]


def check(case: Case, path) -> None:
    fact = table_of(case.fact, "c")
    bw.write_table(fact, path / "fact.brw", rg_rows=case.rg_rows)
    con = duckdb.connect()
    con.register("fact", stored_table(fact))
    if case.dim:
        dim = table_of(case.dim, "d")
        bw.write_table(dim, path / "dim.brw", rg_rows=1024)
        con.register("dim", stored_table(dim))
    params = {}
    sql = case.sql(params)
    rows = con.execute(sql, params).fetchall()
    con.close()
    nk = len(case.keys)
    sums = [r[nk + 2 * i] for r in rows for i, a in enumerate(case.aggs) if a.kind == "sum" and not a.inexact]
    sums = [s for s in sums if isinstance(s, int)]          # those of decimals have 128 bits
    with bw.open(path / "fact.brw") as f, (bw.open(path / "dim.brw") if case.dim else bw.open(path / "fact.brw")) as d:
        if any(s is not None and not -(1 << 63) <= s < 1 << 63 for s in sums):
            try:
                case.run(f, d)
            except bw.BarrowError as e:
                assert "does not fit into int64" in str(e)
                return
            raise AssertionError("a sum that overflows is not an error")
        result = case.run(f, d)
    got = list(zip(*[stored(c).to_pylist() for c in result.columns]))
    want = in_order(case, rows)
    if case.order_by is None and case.limit is None:
        got.sort(key=lambda r: [rank(v) for v in r[:nk]])
    assert len(got) == len(want), sql
    for g, w in zip(got, want):
        assert [rank(v) for v in g[:nk]] == [rank(v) for v in w[:nk]], (sql, g, w)
        for i, a in enumerate(case.aggs):
            v, scale = w[nk + 2 * i], w[nk + 2 * i + 1]
            ok = close(g[nk + i], v, scale) if a.inexact else rank(g[nk + i]) == rank(v)
            assert ok, (sql, params, a, g, w)
