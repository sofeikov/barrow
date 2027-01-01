"""Queries over several tables: random ones against DuckDB, and the cases that are worth a name."""

import datetime
import functools
import gc
import itertools
import operator
import random
import re
from decimal import Decimal

import duckdb
import numpy as np
import pyarrow as pa
import pytest

import barrow as bw
from barrow import col

KEYS = {"int32": pa.int32(), "int64": pa.int64(), "uint64": pa.uint64(), "text": pa.string(), "dec": pa.decimal128(9, 2), "day": pa.date32()}


def keys(rng, kind: str, n: int, values: int, how: str, spread: int) -> pa.Array:
    """Join keys, drawn from `values` different ones. A large `spread` makes numbers that need a hash table."""
    x = {"random": lambda: rng.integers(0, values, n), "sorted": lambda: np.sort(rng.integers(0, values, n)), "runs": lambda: np.repeat(rng.integers(0, values, n // 50 + 1), 50)[:n],
         "constant": lambda: np.full(n, rng.integers(0, values)), "one each": lambda: rng.permutation(max(n, values))[:n]}[how]() * spread
    if kind == "text":
        v = [f"{'a long name of more than twelve bytes ' if i % 3 else ''}{i}" for i in x.tolist()]
    elif kind == "dec":
        v = [Decimal(i).scaleb(-2) for i in x.tolist()]
    elif kind == "day":
        v = (x % 40000).astype("int32")
    else:
        v = x.astype("uint64") + np.uint64((1 << 63) - 5 if spread > 1 else 0) if kind == "uint64" else x
    share = random.Random(int(rng.integers(1 << 30))).choice([0, 0, 0.05, 1 if rng.random() < 0.1 else 0.3])
    mask = rng.random(n) < share
    if isinstance(v, np.ndarray):
        return pa.array(v, KEYS[kind] if kind != "int32" else None, mask=mask).cast(KEYS[kind], safe=False)
    return pa.array([None if m else i for i, m in zip(v, mask.tolist())], KEYS[kind])


def a_table(rng, r: random.Random, n: int, kinds: dict[str, tuple]) -> pa.Table:
    """The join keys that are asked for, by name, and columns to select and group by."""
    cols = {name: keys(rng, kind, n, values, r.choice(["random", "random", "sorted", "runs", "constant"]) if how is None else how, spread) for name, (kind, values, how, spread) in kinds.items()}
    cols["x"] = pa.array(rng.integers(-100, 100, n).astype("int32"), mask=rng.random(n) < r.choice([0, 0.2]))
    cols["f"] = pa.array(rng.integers(-50, 50, n) / 4, mask=rng.random(n) < r.choice([0, 0.2]))
    cols["g"] = pa.array([None if v == 0 else f"group {v}" for v in rng.integers(r.choice([0, 1]), 7, n).tolist()], pa.string())
    cols["d"] = pa.array([Decimal(int(v)).scaleb(-2) for v in rng.integers(-999, 999, n)], pa.decimal128(7, 2))
    return pa.table(cols)


# A condition as barrow has it and as SQL. `c` gives a column by its name, and `t` is what the names begin with in SQL.
CONDITIONS = [lambda r, c, t: ((k := r.randrange(-100, 100)), (c("x") > k, f"{t}x > {k}"))[1], lambda r, c, t: (c("g") == "group 3", f"{t}g = 'group 3'"),
              lambda r, c, t: (c("g").isin(["group 1", "group 2", "group 5"]), f"{t}g IN ('group 1', 'group 2', 'group 5')"), lambda r, c, t: (c("x").is_null(), f"{t}x IS NULL"),
              lambda r, c, t: ((c("f") < 0) | (c("g") == "group 4"), f"({t}f < 0 OR {t}g = 'group 4')"), lambda r, c, t: (c("x") > 1000, f"{t}x > 1000"),
              lambda r, c, t: (c("x") < c("f"), f"{t}x < {t}f"), lambda r, c, t: (c("d") * 3 >= c("x"), f"{t}d * 3 >= {t}x"), lambda r, c, t: (c("g").length() != c("x"), f"length({t}g) <> {t}x"),
              lambda r, c, t: (~(c("x") * 2 == c("d")) | (c("f") <= c("d")), f"(NOT {t}x * 2 = {t}d OR {t}f <= {t}d)"),
              lambda r, c, t: (c("x").between(-90, 95), f"{t}x BETWEEN -90 AND 95"), lambda r, c, t: (~((c("x") > 5) & c("g").not_null()), f"NOT ({t}x > 5 AND {t}g IS NOT NULL)")]


# The same for columns `a` and `b` of two tables.
BETWEEN = [lambda r, a, b, s, t: (a("x") < b("x"), f"{s}x < {t}x"), lambda r, a, b, s, t: (a("x") + 7 >= b("d"), f"{s}x + 7 >= {t}d"), lambda r, a, b, s, t: (a("g") == b("g"), f"{s}g = {t}g"),
           lambda r, a, b, s, t: (a("f") != b("x"), f"{s}f <> {t}x"), lambda r, a, b, s, t: (a("g") > b("g"), f"{s}g > {t}g"), lambda r, a, b, s, t: (a("d") * b("x") <= 50, f"{s}d * {t}x <= 50")]


class Case:
    """A random tree of joins, as a query of barrow and as SQL."""

    def __init__(self, seed: int, folder, large: bool = False):
        r, rng = random.Random(seed), np.random.default_rng(seed)
        self.r, self.con, self.large = r, duckdb.connect(), large
        self.tables = 1 + r.choice([1, 1, 2, 2, 3, 4])
        kinds, self.links, self.pairs = [{} for _ in range(self.tables)], [], {}
        for t in range(1, self.tables):
            up = 0 if r.random() < 0.6 else r.randrange(t)
            values, kind, spread = r.choice([1, 3, 40, 400] + [30000] * large), r.choice(list(KEYS)), r.choice([1, 1, 1, 7, 10**9])
            how = r.choice(["inner"] * 4 + ["left"] * 3 + ["semi", "anti", "not in"])
            spread = min(spread, 10**4 if kind == "dec" else 10**6) if kind in ("int32", "dec", "day") else spread
            kinds[up][f"to{t}"] = (kind, values, None, spread)
            kinds[t]["id"] = (kind, values, r.choice(["one each", "one each", "one each", "random"]), spread)
            self.links.append((t, up, how))
            self.pairs[t] = [(f"to{t}", "id")]
            for k in range(r.choice([0, 0, 1, 1, 2]) if how == "inner" or how != "not in" and kind != "text" else 0):
                other, few = r.choice(list(KEYS) if how == "inner" else ["int32", "int64", "uint64", "day", "dec"]), r.choice([1, 2, 5, 30])
                far = r.choice([1, 1, 10**9]) if other in ("int64", "uint64") and how == "inner" else 1
                kinds[up][f"to{t}_{k}"] = kinds[t][f"id_{k}"] = (other, few, None, far)
                self.pairs[t].append((f"to{t}_{k}", f"id_{k}"))
        self.data, self.files = [], []
        for t, k in enumerate(kinds):
            n = r.choice([0, 1, 700, 3000, 9000]) if t == 0 else r.choice([0, 1, 5, 40, 40, 400, 1500] + [20000, 40000] * large)
            if t and k["id"][2] == "random":
                n = min(n, 3 * k["id"][1])              # not too many rows for each key
            table = a_table(rng, r, n, k)
            path = f"{folder}/{seed}-{t}.brw"
            bw.write_table(table, path, rg_rows=r.choice([1024, 2048, 4096, 65536]))
            self.data.append(table)
            self.files.append(bw.open(path))
            self.con.register(f"t{t}", table)

    def condition(self, often: float) -> tuple:
        return self.r.choice(CONDITIONS)(self.r, col, "") if self.r.random() < often else (None, "true")

    def relation(self, t: int) -> tuple[list[bw.Join], str]:
        """What is joined to table t, and t with all of that as SQL. Its columns have names such as t2_x."""
        cols = ", ".join(f"{c} AS t{t}_{c}" for c in self.data[t].column_names)
        joins, where, text = [], "true", ""
        if t:
            self.where[t], where = self.condition(0.5)
        text = f"(SELECT {cols} FROM t{t} WHERE {where if t else self.fact_where[1]})"
        for k, up, how in self.links:
            if up != t:
                continue
            below, sql = self.relation(k)
            pairs = self.pairs[k]
            joins.append(bw.Join(self.files[k], pairs if len(pairs) > 1 or self.r.random() < 0.5 else pairs[0], self.where[k], how, below))
            self.join[k] = joins[-1]
            a, b = f"t{t}_to{k}", f"t{k}_id"
            if how == "not in":
                text = f"(SELECT * FROM {text} WHERE {a} NOT IN (SELECT {b} FROM {sql}))"
            else:
                text = f"(SELECT * FROM {text} {how.upper()} JOIN {sql} ON {' AND '.join(f't{t}_{a} = t{k}_{b}' for a, b in pairs)})"
        return joins, text

    def seen(self) -> list[int]:
        """The tables whose columns can be used."""
        out = [0]
        for t, up, how in self.links:
            if up in out and how in ("inner", "left"):
                out.append(t)
        return out

    def above(self, tables: list[int]) -> tuple:
        """A condition on all tables, which is tested for the joined rows."""
        r, parts = self.r, []
        for _ in range(r.choice([1, 2, 2, 3, 4])):
            (a, s), (b, t) = ((functools.partial(lambda t, name: self.column(t, name)[0], t), f"t{t}_") for t in (r.choice(tables), r.choice(tables)))
            parts.append(r.choice(CONDITIONS)(r, a, s) if r.random() < 0.5 else r.choice(BETWEEN)(r, a, b, s, t))
            if r.random() < 0.2:
                c, text = parts.pop()
                parts.append((~c, f"NOT ({text})"))
            while len(parts) > 1 and r.random() < 0.6:
                (c, text), (d, more) = parts.pop(), parts.pop()
                parts.append((c & d, f"({text} AND {more})") if r.random() < 0.5 else (c | d, f"({text} OR {more})"))
        return functools.reduce(operator.and_, [c for c, _ in parts]), " AND ".join(text for _, text in parts)

    def column(self, t: int, name: str):
        return (col(name) if t == 0 else self.join[t][name]), f"t{t}_{name}"

    def query(self) -> tuple[dict, str]:
        r = self.r
        self.where, self.join = {}, {}
        self.fact_where = self.condition(0.5)
        joins, source = self.relation(0)
        tables = self.seen()
        where = self.fact_where[0]
        if r.random() < 0.5:
            c, text = self.above(tables)
            where, source = c if where is None else where & c, f"{source} WHERE {text}"
        keys, aggs = [], [(bw.count(), "count(*)")]
        for _ in range(r.choice([0, 1, 1, 2, 3])):
            c, name = self.column(r.choice(tables), r.choice(["x", "g", "d", "g"]))
            keys.append((c * 2 + 1, f"{name} * 2 + 1") if name.endswith("_x") and r.random() < 0.3 else (c, name))
        if r.random() < 0.2:
            tested = r.choice(tables)
            keys.append(r.choice(CONDITIONS)(r, lambda name: self.column(tested, name)[0], f"t{tested}_"))
        for _ in range(r.choice([0, 1, 2, 3])):
            c, name = self.column(r.choice(tables), r.choice(["x", "f", "d"]))
            d, other = self.column(r.choice(tables), "x")
            s, text = self.column(r.choice(tables), "g")
            tested = r.choice(tables)
            c0, test = r.choice(CONDITIONS)(r, lambda name: self.column(tested, name)[0], f"t{tested}_")
            aggs.append(r.choice([(bw.sum(c), f"sum({name})"), (bw.min(c), f"min({name})"), (bw.max(s), f"max({text})"), (bw.count(s), f"count({text})"), (bw.count(c), f"count({name})"),
                                  (bw.sum(c * d), f"sum({name} * {other})"), (bw.count_distinct(s), f"count(DISTINCT {text})"), (bw.count_distinct(d), f"count(DISTINCT {other})"),
                                  (bw.max(s.length()), f"max(length({text}))"), (bw.avg(c), f"avg({name})"),
                                  *[(bw.sum(bw.when(c0, c).otherwise(0)), f"sum(CASE WHEN {test} THEN {name} ELSE 0 END)"), (bw.count(bw.when(c0, 1)), f"count(*) FILTER (WHERE {test})")] * 2]))
        aggs = [(a.alias(f"a{i}"), text) for i, (a, text) in enumerate(aggs)]
        sql = f"SELECT {', '.join([k for _, k in keys] + [a for _, a in aggs])} FROM {source}" + (f" GROUP BY {', '.join(str(i + 1) for i in range(len(keys)))}" if keys else "")
        flags = {f: False for f in ("zonemap", "pushdown", "late", "dict_group") if r.random() < 0.1}
        return dict(select=[a for a, _ in aggs], where=where, group_by=[k for k, _ in keys], join=joins, threads=r.choice([0, 1, 3]), **flags), sql


def rows(result) -> list[tuple]:
    def plain(v):
        return (0, 0) if v is None else (1, round(float(v), 9)) if isinstance(v, (int, float, Decimal)) else (2, v)
    return sorted(tuple(plain(v) for v in row.values()) for row in result.rename_columns([f"c{i}" for i in range(result.num_columns)]).to_pylist())


def check(seed: int, folder, large: bool = False) -> None:
    case = Case(seed, folder, large)
    for _ in range(4):
        asked, sql = case.query()
        try:
            got = rows(case.files[0].query(**asked))
        except bw.BarrowError as e:         # with text in one of the pairs
            assert "is not below a join of another kind" in str(e) and any(len(p) > 1 for p in case.pairs.values()) and any(how != "inner" for _, _, how in case.links), f"seed {seed}: {e}"
            continue
        want = rows(case.con.sql(sql).to_arrow_table())
        assert got == want, f"seed {seed}: {sql}\n{asked}\n{len(got)} rows, not {len(want)}\n{got[:3]}\n{want[:3]}"
    for f in case.files:
        f.close()


@pytest.mark.parametrize("part", range(8))
def test_random(part, tmp_path):
    for seed in range(part * 1000, part * 1000 + 40):
        check(seed, tmp_path)


@pytest.mark.parametrize("part", range(4))
def test_random_large(part, tmp_path):
    """Tables that are large enough for a look at the facts first."""
    for seed in range(part * 1000, part * 1000 + 10):
        check(seed, tmp_path, large=True)


# ---- SQL ----

class Texts:
    """Random SELECTs over a few tables."""

    def __init__(self, seed: int, folder):
        self.r = r = random.Random(seed)
        rng = np.random.default_rng(seed)
        self.con, self.files, self.count = duckdb.connect(), {}, 0
        nulls = r.choice([0, 0, 0.1])
        for i in range(4):
            n = r.choice([0, 3000, 3000]) if i == 0 else r.choice([0, 1, 30, 60, 60, 400])
            cols = {}
            for k in ("k", "l", "m"):
                numbers = rng.integers(0, r.choice([10, 60, 60, 400]), n) if r.random() < 0.5 or n > 400 else rng.permutation(max(n, 60))[:n]
                cols[k] = pa.array(numbers.astype(r.choice(["int32", "int64", "int16"])), mask=rng.random(n) < nulls)
            cols["x"] = pa.array(rng.integers(-9, 10, n).astype("int32"), mask=rng.random(n) < 0.1)
            cols["f"] = pa.array(rng.integers(-50, 50, n) / 4, mask=rng.random(n) < 0.1)
            cols["g"] = pa.array([None if v == 0 else f"g{v}" for v in rng.integers(0, 7, n).tolist()], pa.string())
            table = pa.table(cols)
            bw.write_table(table, f"{folder}/{seed}-{i}.brw", rg_rows=r.choice([1024, 2048, 65536]))
            self.files[f"t{i}"] = bw.open(f"{folder}/{seed}-{i}.brw")
            self.con.register("source", table)
            self.con.execute(f"CREATE TABLE t{i} AS FROM source")

    def condition(self, a: str) -> str:
        r = self.r
        return r.choice([f"{a}.x > {r.randint(-9, 9)}", f"{a}.x IS NOT NULL", f"{a}.g = 'g{r.randint(1, 6)}'", f"{a}.g IN ('g1', 'g2', 'g4')", f"NOT ({a}.x < 0 OR {a}.g = 'g3')", f"{a}.x IS NULL",
                         f"({a}.f > 0 OR {a}.g IS NULL)", f"{a}.k < 50", f"{a}.g LIKE '%2%'", f"{a}.k IS NULL", f"{a}.l IS NULL", f"{a}.m IS NULL", f"{a}.l IS NOT NULL"])

    def between(self, a: str, b: str) -> str:
        """A condition on two tables."""
        r = self.r
        one = lambda: r.choice([f"{a}.x {r.choice(['<', '>=', '<>', '='])} {b}.x", f"{a}.f > {b}.x", f"{a}.g = {b}.g", f"{a}.g < {b}.g", f"{a}.{r.choice('klm')} = {b}.{r.choice('klm')}", f"{a}.x + {b}.x > 3", f"coalesce({a}.x, {b}.x) < 5",  # noqa: E731
                                f"({self.condition(a)} AND {self.condition(b)})"])
        return r.choice([one(), one(), f"({one()} OR {one()})", f"({one()} OR {self.condition(a)})", f"NOT ({one()} AND {one()})", f"({one()} OR ({self.condition(b)} AND {one()}))"])

    def table(self) -> tuple[str, str]:
        self.count += 1
        name, alias = f"t{self.r.choice([0, 1, 1, 2, 2, 3, 3]) if self.count > 1 else 0}", f"a{self.count}"
        given = self.r.choice(["*"] * 5 + ["* REPLACE (greatest(x, 0) AS x)", "* REPLACE (x + 1 AS x, concat(g, '!') AS g)"])
        return alias, f"{name} {alias}" if self.r.random() < 0.8 else f"(SELECT {given} FROM {name} b WHERE {self.condition('b')}) {alias}"

    def source(self, joins: int) -> tuple[list[str], str, list[str]]:
        """The tables that can be used, FROM, and conditions for WHERE."""
        r = self.r
        first, text = self.table()
        seen, where = [first], []
        while joins:
            joins -= 1
            if joins and r.random() < 0.2:
                more, other, tests = self.source(1)
                other, where, joins, hidden = f"({other})", where + tests, joins - 1, bool(tests)       # WHERE does not see tables that are only tested
            else:
                alias, other = self.table()
                more, hidden = [alias], False
            on = f"{r.choice(seen)}.{r.choice('klm')} = {r.choice(more)}.{r.choice('klm')}"
            how = r.choice(["JOIN", "JOIN", "JOIN", ",", "LEFT JOIN", "LEFT JOIN", "RIGHT JOIN", *["SEMI JOIN", "ANTI JOIN"] * (not hidden)])
            if how == ",":
                text, seen, where = f"{text} CROSS JOIN {other}", seen + more, where + [on]
                continue
            text += f" {how} {other} ON {on}"
            while r.random() < 0.2:
                text += f" AND {r.choice(seen)}.{r.choice('klm')} = {r.choice(more)}.{r.choice('klm')}"
            if r.random() < 0.25:
                text += f" AND {self.condition(r.choice(more if r.random() < 0.8 else seen))}"
            if r.random() < (0.15 if how == "JOIN" else 0.03):
                text += f" AND {self.between(r.choice(seen), r.choice(more))}"
            seen += [] if how in ("SEMI JOIN", "ANTI JOIN") else more
        return seen, text, where

    def subquery(self, a: str) -> str:
        r = self.r
        self.count += 1
        s, k, no = f"a{self.count}", r.choice("klm"), r.choice(["", "", "NOT "])
        where = [self.condition(s)] if r.random() < 0.6 else []
        source = f"t{r.randint(1, 3)} {s}"
        if r.random() < 0.2:
            self.count += 1
            source += f" JOIN t{r.randint(1, 3)} a{self.count} ON {s}.{r.choice('klm')} = a{self.count}.{r.choice('klm')}"
        if r.random() < 0.6:
            if r.random() < 0.2:
                return f"({a}.{r.choice('klm')}, {a}.{r.choice('klmx')}) {no}IN (SELECT {s}.{k}, {s}.{r.choice('klmx')} FROM {source}{' WHERE ' + where[0] if where else ''})"
            return f"{a}.{r.choice('klm')} {no}IN (SELECT {r.choice(['', '', 'DISTINCT '])}{s}.{k} FROM {source}{' WHERE ' + where[0] if where else ''})"
        where += [f"{s}.{r.choice('klmxg')} {r.choice(['=', '=', '=', '<>'])} {a}.{r.choice('klmxg')}".replace(".g = ", ".k = ").replace(".g <> ", ".k <> ").replace(f"{a}.g", f"{a}.k") for _ in range(r.choice([0, 0, 1]))]
        return f"{no}EXISTS (SELECT 1 FROM {source} WHERE {' AND '.join([f'{s}.{k} = {a}.{r.choice("klm")}', *where])})"

    def text(self) -> str:
        r, self.count = self.r, 0
        seen, source, where = self.source(r.choice([0, 1, 1, 2, 2, 3]))
        if source.count("JOIN") == source.count("CROSS JOIN") and "(" not in source:
            source = source.replace(" CROSS JOIN", ",")
        where += [self.condition(r.choice(seen)) for _ in range(r.choice([0, 0, 1, 2]))]
        where += [self.subquery(r.choice(seen)) for _ in range(r.choice([0, 0, 1, 1, 2]))]
        where += [self.between(r.choice(seen), r.choice(seen)) for _ in range(r.choice([0, 0, 0, 1, 1, 2]))]
        r.shuffle(where)
        keys = [f"{r.choice(seen)}.{r.choice('gggxkl')}" for _ in range(r.choice([0, 1, 1, 2]))]
        keys += [f"{r.choice(['length', 'upper'])}({r.choice(seen)}.g)"] if r.random() < 0.1 else []
        a, b, c = (r.choice(seen) for _ in range(3))
        aggs = r.sample(["count(*)", f"sum({a}.x)", f"count({b}.k)", f"count(DISTINCT {b}.g)", f"max({c}.g)", f"sum({a}.x * {b}.x)", f"avg({c}.f)", f"min({b}.k + {c}.l)", f"sum(CASE WHEN {a}.x > 0 THEN {b}.f ELSE {c}.k END)",
                         f"count(*) FILTER (WHERE {b}.g = 'g1')", f"sum(coalesce({a}.x, {b}.x, 5))", f"count(CASE WHEN {a}.x IS NULL OR {a}.g = 'g2' THEN {c}.x END)"], r.choice([1, 2, 3]))
        return f"SELECT {', '.join(keys + aggs)} FROM {source}{' WHERE ' + ' AND '.join(where) if where else ''}{' GROUP BY ALL' if keys else ''}{' HAVING count(*) > 1' if keys and r.random() < 0.1 else ''}"


def check_texts(seed: int, folder, count: int = 12) -> list[str]:
    """What answered each of them."""
    t, said = Texts(seed, folder), []
    for _ in range(count):
        text = t.text()
        try:
            want = t.con.sql(text).to_arrow_table()
        except duckdb.Error:                # a few of these queries end in an internal error, also on its own tables
            continue
        for engine in ("auto", "duckdb") if t.r.random() < 0.1 else ("auto",):
            got = bw.sql(text, t.files, engine=engine)
            assert got.schema == want.schema, text
            assert rows(got) == rows(want), f"seed {seed}: {text}\n{bw.explain(text, t.files)}\n{rows(got)[:3]}\n{rows(want)[:3]}"
        said.append(bw.explain(text, t.files))
    for f in t.files.values():
        f.close()
    return said


@pytest.mark.parametrize("part", range(4))
def test_random_sql(part, tmp_path):
    said = [x for seed in range(part * 1000, part * 1000 + 25) for x in check_texts(seed, tmp_path)]
    assert sum(x.startswith("barrow") for x in said) > 0.6 * len(said)


# ---- which columns join the tables, when there are more equal ones than it takes ----

def check_circles(seed: int, folder, count: int = 10) -> int:
    """Random queries where most pairs of tables have equal columns, so that the conditions go round in circles. How many barrow answers."""
    r, con, files, done = random.Random(seed), duckdb.connect(), {}, 0
    rng = np.random.default_rng(seed)
    values = {"i": 400, "j": 3, "s": 200, "t": 4, "w": 50}
    for name, n in zip("abcd", (r.choice([1, 300, 3000]), r.choice([0, 40, 400]), r.choice([5, 90]), r.choice([20, 700]))):
        columns = {c: np.minimum(rng.integers(0, v, n), rng.integers(0, v, n)) * (1 << 57 if c == "w" and r.random() < 0.3 else 1) for c, v in values.items()}
        columns = {c: [f"value {x}" for x in v] if c in "st" else v.tolist() for c, v in columns.items()}
        table = pa.table({**{c: [None if r.random() < 0.03 else x for x in v] for c, v in columns.items()}, "x": rng.integers(-50, 50, n)})
        table = table.cast(pa.schema([(c, pa.string() if c in "st" else r.choice([pa.int16(), pa.int32(), pa.int64()]) if c in "ij" else pa.int64()) for c in table.column_names]))
        bw.write_table(table, folder / f"{seed}{name}.brw", rg_rows=r.choice([1024, 131072]))
        files[name] = bw.open(folder / f"{seed}{name}.brw")
        con.register("rows_of", table)
        con.execute(f"CREATE TABLE {name} AS FROM rows_of")
        con.unregister("rows_of")
    for _ in range(count):
        names = r.sample("abcd", r.choice([2, 3, 3, 4]))
        equal = [f"{x}.{c} = {y}.{c}" for x, y in itertools.combinations(names, 2) for c in r.sample("ijstw", r.choice([0, 1, 1, 2, 3]))]
        equal += [f"{x}.{c} = {y}.{c}" for x, y in itertools.pairwise(names) for c in ["i" if r.random() < 0.7 else "s"]]
        more = [f"{r.choice(names)}.x {r.choice(['<', '>', '<>'])} {r.choice(names)}.{r.choice('xij')}"] * (r.random() < 0.3)
        where = r.sample(equal, len(equal)) + more
        begin = ", ".join(r.sample(names, len(names)))
        if r.random() < 0.3:            # a table that is not in the circle
            begin = f"(FROM {begin} WHERE {' AND '.join(where)}) {r.choice(['LEFT', 'SEMI', 'ANTI'])} JOIN (SELECT i AS other, j AS number FROM {r.choice('abcd')}) z ON {names[0]}_i = other"
            where = ["true"]
            begin = begin.replace("(FROM", "(SELECT " + ", ".join(f"{n}.{c} AS {n}_{c}" for n in names for c in "ijtx") + " FROM", 1)
            text = f"SELECT {names[1]}_t, count(*), sum({names[0]}_x), min({names[-1]}_i) FROM {begin} GROUP BY ALL"
        else:
            text = f"SELECT {r.choice(names)}.{r.choice('jt')}, count(*), sum({names[0]}.x), sum({names[-1]}.x + {names[0]}.i) FROM {begin} WHERE {' AND '.join(where)} GROUP BY ALL"
        got, want = bw.sql(text, files), con.sql(text).to_arrow_table()
        assert rows(got) == rows(want), f"seed {seed}: {text}\n{bw.explain(text, files)}\n{rows(got)[:3]}\n{rows(want)[:3]}"
        done += bw.explain(text, files).startswith("barrow")
    for f in files.values():
        f.close()
    return done


def test_circles(tmp_path):
    assert sum(check_circles(seed, tmp_path) for seed in range(25)) > 150


def joined_on(text: str, files) -> list[tuple]:
    """The pairs of columns on which barrow joins, from the first join on and into its own ones."""
    from barrow import translate
    with translate._Query(text, files, {}, 1) as q:
        q.translate()
        found, left = [], list(q.answer.arguments["join"])
        while left:
            j = left.pop(0)
            found.append(j.pairs)
            left += j.join or []
        return found


def test_the_best_columns_are_the_key(tmp_path, monkeypatch):
    """A year and a name are one key, in any order. Customers and shops are joined by their numbers, and not by their country."""
    n = 5000
    tables = {"sales": pa.table({"year": [i % 9 for i in range(3 * n)], "name": [f"name {i % n}" for i in range(3 * n)], "customer": [i % n for i in range(3 * n)], "shop": [i % 500 for i in range(3 * n)]}),
              "names": pa.table({"year": [i % 9 for i in range(n)], "name": [f"name {i}" for i in range(n)]}),
              "customers": pa.table({"id": range(n), "country": [i % 7 for i in range(n)]}), "shops": pa.table({"id": range(500), "country": [i % 7 for i in range(500)]}),
              "cities": pa.table({"country": [i % 7 for i in range(n)], "year": [i % 9 for i in range(n)]})}
    for name, t in tables.items():
        bw.write_table(t, tmp_path / f"{name}.brw")
    files = {name: bw.open(tmp_path / f"{name}.brw") for name in tables}
    for on in ("s.year = n.year AND s.name = n.name", "s.name = n.name AND s.year = n.year"):
        text = f"SELECT count(*) FROM sales s JOIN names n ON {on}"
        assert sorted(*joined_on(text, files)) == [("name", "name"), ("year", "year")]
        assert bw.sql(text, files).to_pylist() == [{"count_star()": sum(i % 9 == i % n % 9 for i in range(3 * n))}]
    conditions = ["s.customer = c.id", "s.shop = o.id", "c.country = o.country"]
    for where in itertools.permutations(conditions):
        for tables in itertools.permutations(["sales s", "customers c", "shops o"]):
            text = f"SELECT count(*) FROM {', '.join(tables)} WHERE {' AND '.join(where)}"
            assert sorted(joined_on(text, files)) == [[("customer", "id")], [("shop", "id")]]
            assert bw.sql(text, files).to_pylist() == [{"count_star()": sum(i % n % 7 == i % 500 % 7 for i in range(3 * n))}]
    # a few years and countries for 5,000 rows: each row would meet hundreds of them, and DuckDB gets it if that is very much work
    text = "SELECT count(*) FROM sales s, cities c, customers o WHERE s.year = c.year AND c.country = o.country AND o.id = s.customer"
    assert bw.explain(text, files).startswith("barrow")
    monkeypatch.setattr("barrow.translate._MOST_COMPARED", 100_000)
    assert "circle of tables, and have few different values" in bw.explain(text, files)
    for f in files.values():
        f.close()


def test_a_key_of_several_columns_in_any_order(tmp_path):
    """Text, or numbers that are far apart, are hashed together with the others. Rows that have only some of them in common do not match,
    though a few values are in many rows."""
    n, rng = 20_000, random.Random(4)
    far = [rng.randrange(-2**63, 2**63) for _ in range(40)]
    rows = lambda: pa.table({"name": [rng.choice(["", "", "", f"name {i % 300}", None]) for i in range(n)], "far": [rng.choice(far) for _ in range(n)], "near": [rng.randrange(20) for _ in range(n)], "u": pa.array([rng.choice([0, 2**64 - 1, 2**63, None]) for _ in range(n)], pa.uint64()), "x": range(n)})  # noqa: E731
    a, b = rows(), rows()
    for name, t in (("a", a), ("b", b)):
        bw.write_table(t, tmp_path / f"{name}.brw", rg_rows=4096)
    con = duckdb.connect()
    con.register("a", a)
    con.register("b", b)
    with bw.open(tmp_path / "a.brw") as f, bw.open(tmp_path / "b.brw") as g:
        for names in (["name", "far", "near"], ["far", "near", "u"], ["far", "x"], ["name", "far", "near", "u"]):
            want = con.sql(f"SELECT count(*), sum(a.x + b.x)::BIGINT FROM a JOIN b USING ({', '.join(names)})").fetchall()
            for on in (names, names[::-1]):
                for threads in (0, 1):
                    j = bw.Join(g, on)
                    got = f.query([bw.count(), bw.sum(col("x") + j["x"])], join=j, threads=threads)
                    assert [tuple(got.to_pylist()[0].values())] == want, on


def test_many_joins_on_several_columns(tmp_path):
    """Each of them reads two columns on both sides, and compares them."""
    n, most = 1000, 12
    bw.write_table(pa.table({f"{c}{j}": [f"n{(i + j) % 7}" for i in range(n)] if c == "name" else [(i + j) % 5 for i in range(n)] for c in ("name", "year") for j in range(most)} | {"v": range(n)}), tmp_path / "f.brw")
    bw.write_table(pa.table({"name": [f"n{i % 7}" for i in range(35)], "year": [i % 5 for i in range(35)], "w": range(35)}), tmp_path / "d.brw")
    with bw.open(tmp_path / "f.brw") as f, bw.open(tmp_path / "d.brw") as d:
        for joins in (2, 3, 6, most):
            js = [bw.Join(d, [(f"name{j}", "name"), (f"year{j}", "year")]) for j in range(joins)]
            got = f.query([bw.count(), bw.sum(js[0]["w"] + js[-1]["w"])], group_by=["name0", js[1]["year"]], join=js)
            assert got.num_rows == 35 and sum(got["count"].to_pylist()) == n
            assert sum(got.column(3).to_pylist()) == sum(i % 35 + (i + joins - 1) % 35 for i in range(n))


# ---- cases with a name ----

ORDERS = pa.table({"id": range(1, 9), "customer": [1, 1, 2, 3, 3, None, 9, 4], "product": [1, 2, 1, 2, 3, 1, 1, None], "price": [10, 20, 30, 40, 50, 60, 70, 80]})
CUSTOMERS = pa.table({"id": [1, 2, 3, 4, 5], "nation": [1, 1, 2, None, 2], "name": ["Ann", "Ben", "Cid", "Dot", "Eve"], "since": [2001, 2002, 2003, 2004, 2005]})
NATIONS = pa.table({"id": [1, 2, 3], "name": ["Peru", "Oman", "Mali"]})
PRODUCTS = pa.table({"id": [1, 2, 3], "name": ["pen", "ink", "cup"], "since": [2001, 2010, 2020]})


@pytest.fixture
def shop(tmp_path):
    files = {}
    for name, table in {"orders": ORDERS, "customers": CUSTOMERS, "nations": NATIONS, "products": PRODUCTS}.items():
        bw.write_table(table, tmp_path / f"{name}.brw")
        files[name] = bw.open(tmp_path / f"{name}.brw")
    yield files
    for f in files.values():
        f.close()


def values(result) -> list[tuple]:
    return list(zip(*(c.to_pylist() for c in result.columns)))


def test_a_tree_of_joins(shop):
    nation = bw.Join(shop["nations"], ("nation", "id"))
    customer = bw.Join(shop["customers"], ("customer", "id"), col("since") > 2001, join=nation)
    product = bw.Join(shop["products"], ("product", "id"), how="left")
    f = shop["orders"]
    assert values(f.query([bw.sum("price"), bw.min(customer["name"])], group_by=nation["name"], join=customer)) == [("Oman", 90, "Cid"), ("Peru", 30, "Ben")]
    assert values(f.query(bw.count(), group_by=[customer["name"], product["name"]], join=[customer, product])) == [("Ben", "pen", 1), ("Cid", "cup", 1), ("Cid", "ink", 1)]
    # a column by its name only, when one table has it, and in the result under two names when both are there
    assert values(f.query(bw.count(), group_by=bw.dim("nation"), join=[customer, product])) == [(1, 1), (2, 2)]
    assert f.query(group_by=[customer["name"], product["name"], "id"], join=[customer, product]).column_names == ["name", "name_2", "id"]
    # one table for two purposes
    first, second = (bw.Join(shop["products"], (c, "id")) for c in ("product", "customer"))
    assert values(f.query(bw.count(), group_by=[first["name"], second["name"]], join=[first, second])) == [("cup", "cup", 1), ("ink", "cup", 1), ("ink", "pen", 1), ("pen", "ink", 1), ("pen", "pen", 1)]
    # a calculation on columns of several tables
    assert f.query(bw.sum(col("price") * (product["since"] - customer["since"])), join=[customer, product]).column(0).to_pylist() == [30 * -1 + 40 * 7 + 50 * 17]


def test_kinds(shop):
    f, few = shop["orders"], col("id") < 3
    def orders(how, on=("customer", "id"), where=few, join=None, table="customers"):
        return [i for i, in values(f.query(group_by="id", join=bw.Join(shop[table], on, where, how, join)))]
    assert orders("inner") == orders("semi") == [1, 2, 3]
    assert orders("left") == [1, 2, 3, 4, 5, 6, 7, 8]
    assert orders("anti") == [4, 5, 6, 7, 8]                    # the null has no match
    assert orders("not in") == [4, 5, 7, 8]                     # the null may be one of them
    assert orders("not in", where=col("id") > 99) == [1, 2, 3, 4, 5, 6, 7, 8]       # of nothing, it is not
    assert orders("anti", ("customer", "nation"), None) == [4, 5, 6, 7, 8]
    assert orders("not in", ("customer", "nation"), None) == []                     # one of the nations is null, and may be any
    assert orders("not in", ("customer", "nation"), col("nation").not_null()) == [4, 5, 7, 8]
    # what is joined to the customers decides which of them there are
    assert orders("semi", where=None, join=bw.Join(shop["nations"], ("nation", "id"), col("name") == "Oman")) == [4, 5]
    assert orders("anti", where=None, join=bw.Join(shop["nations"], ("nation", "id"), col("name") == "Oman")) == [1, 2, 3, 6, 7, 8]
    assert orders("semi", where=None, join=bw.Join(shop["nations"], ("nation", "id"), how="anti")) == [8]
    # several matches: a semi join keeps one row
    twice = bw.Join(shop["customers"], ("product", "nation"), how="inner"), bw.Join(shop["customers"], ("product", "nation"), how="semi")
    assert [f.query(bw.count(), join=j)["count"][0].as_py() for j in twice] == [4 * 2 + 2 * 2, 6]
    left = bw.Join(shop["customers"], ("customer", "id"), few, "left")
    assert values(f.query([bw.count(), bw.count(left["name"]), bw.sum(left["since"])], group_by=left["name"], join=left)) == [("Ann", 2, 2, 4002), ("Ben", 1, 1, 2002), (None, 5, 0, None)]


def test_several_columns(shop, tmp_path):
    f, customers = shop["orders"], shop["customers"]
    def orders(on, how="inner", **more):
        return [i for i, in values(f.query(group_by="id", join=bw.Join(customers, on, how=how, **more)))]
    both = [("customer", "id"), ("product", "nation")]
    assert orders(both) == orders(both, "semi") == [1, 3, 4] and orders(both, "anti") == [2, 5, 6, 7, 8] and orders(both, "left") == list(range(1, 9))
    assert orders([("customer", "id")]) == orders(("customer", "id")) == [1, 2, 3, 4, 5, 8]
    assert orders(["id", ("product", "nation")]) == [i + 1 for i in range(5) if ORDERS["product"][i].as_py() == CUSTOMERS["nation"][i].as_py()]
    assert orders(both, where=col("id") > 1) == [3, 4] and orders(both, join=bw.Join(shop["nations"], ("nation", "id"), col("name") == "Oman")) == [4]
    # Text, and numbers that are too far apart to number the pairs: these are compared after the joins.
    far = 2**61
    left = pa.table({"k": [1, 1, 2, 2, None, 3], "t": ["a", "b", "a", None, "a", "c"], "far": [far, -far, far, 5, 5, None], "u": pa.array([2**64 - 1, 0, 2**63, 1, 1, 1], pa.uint64())})
    right = pa.table({"k": [1, 2, 1, None, 2, 3], "t": ["a", "a", "b", "a", None, "c"], "far": [far, far, far, 5, 5, 7], "u": pa.array([2**64 - 1, 1, 0, 1, 1, 1], pa.uint64()), "v": [1, 2, 4, 8, 16, 32]})
    files = {}
    for name, table in {"l": left, "r": right}.items():
        bw.write_table(table, tmp_path / f"{name}.brw")
        files[name] = bw.open(tmp_path / f"{name}.brw")
    for names in (names for n in (1, 2, 3, 4) for names in itertools.permutations(["k", "t", "far", "u"], n)):
        want = sum(b["v"] for a in left.to_pylist() for b in right.to_pylist() if all(a[x] is not None and a[x] == b[x] for x in names))
        join = bw.Join(files["r"], list(names))
        assert files["l"].query(bw.sum(join["v"]), join=join).column(0).to_pylist() == [want or None], names
        text = f"SELECT sum(v) FROM l {{}} JOIN r ON {' AND '.join(f'l.{x} = r.{x}' for x in names)}"
        assert bw.sql(text.format(""), files, engine="barrow").column(0).to_pylist() == [want or None], names
        assert bw.sql(text.format("LEFT"), files).column(0).to_pylist() == [want or None], names         # by DuckDB, where barrow cannot
    for x in files.values():
        x.close()


def test_conditions_on_several_tables(shop):
    f = shop["orders"]
    nation = bw.Join(shop["nations"], ("nation", "id"), how="left")
    customer, product = bw.Join(shop["customers"], ("customer", "id"), how="left", join=nation), bw.Join(shop["products"], ("product", "id"))
    def orders(where, *joins):
        return [i for i, in values(f.query(where=where, group_by="id", join=list(joins)))]
    name, since = customer["name"], customer["since"]
    assert orders(product["since"] > since, customer, product) == [2, 4, 5]
    assert orders(~(product["since"] > since), customer, product) == [1, 3]             # not where there is no customer
    assert orders((product["since"] > since) | name.is_null(), customer, product) == [2, 4, 5, 6, 7]
    assert orders(((name == "Ann") & (product["name"] == "ink")) | ((name == "Cid") & (product["name"] == "cup")), customer, product) == [2, 5]
    assert orders(~(((name == "Ann") & (product["name"] == "ink")) | ((name == "Cid") & (product["name"] == "cup"))), customer, product) == [1, 3, 4, 6, 7]     # false AND null is false
    assert orders(since - 2000 == col("customer"), customer) == [1, 2, 3, 4, 5, 8] and orders(since - 2000 < col("id"), customer) == [2, 3, 4, 5, 8]
    assert orders((col("price") > 20) & (nation["id"] == col("product")), customer) == [3, 4]
    assert orders(name.is_null(), customer) == [6, 7] and orders(nation["name"].is_null() & name.not_null(), customer) == [8]
    assert orders(name > nation["name"], customer) == [] and orders(name < nation["name"], customer) == [1, 2, 3, 4, 5]
    assert orders((name == "Ann") & (col("price") > 10), customer) == [2]               # each part on one table
    # a condition on one table that its Join could have: the same rows
    inner = bw.Join(shop["customers"], ("customer", "id"))
    assert orders(inner["name"] == "Cid", inner) == orders(None, bw.Join(shop["customers"], ("customer", "id"), col("name") == "Cid")) == [4, 5]
    big = f.query([bw.count(), bw.sum("price")], product["since"] > since, group_by=name, join=[customer, product], order_by=col("sum_price").desc(), limit=1)
    assert values(big) == [("Cid", 2, 90)]


def test_order(shop):
    f, customer = shop["orders"], bw.Join(shop["customers"], ("customer", "id"), how="left")
    def by(*order, **more):
        return [(a, b) for a, b, _ in values(f.query(bw.sum("price").alias("total"), group_by=[customer["nation"], "product"], join=customer, order_by=list(order), **more))]
    assert by("nation", col("total").desc()) == [(1, 1), (1, 2), (2, 3), (2, 2), (None, 1), (None, None)]
    assert by(col("nation").desc(nulls="first"), "product") == [(None, 1), (None, None), (2, 2), (2, 3), (1, 1), (1, 2)]
    assert by(col("product").asc(nulls="first"), col("nation").desc()) == [(None, None), (1, 1), (None, 1), (2, 2), (1, 2), (2, 3)]
    assert by(col("product").desc(nulls="first"), limit=2) == [(None, None), (2, 3)]
    assert by("nation", "product", descending=True, limit=3) == [(2, 3), (2, 2), (1, 2)]
    assert by(0, descending=True, limit=2) == by(col("total").desc(), limit=2) == [(None, 1), (None, None)]
    assert by() == by("nation", "product")
    # by a column of a joined table, whatever its name is in the result
    product = bw.Join(shop["products"], ("product", "id"))
    def names(*order, **more):
        return values(f.query(group_by=[customer["name"], product["name"].alias("what")], join=[customer, product], order_by=list(order), **more))
    assert names(product["name"], customer["name"].desc()) == [("Cid", "cup"), ("Cid", "ink"), ("Ann", "ink"), ("Ben", "pen"), ("Ann", "pen"), (None, "pen")]
    assert names(product["name"], limit=1, descending=True) == names(product["name"].desc(), limit=1) == [("Ann", "pen")]


def test_conditions_on_joined_columns(shop):
    """They are tested once for each row of the joined table, and a row without a match has only nulls."""
    f, nation = shop["orders"], bw.Join(shop["nations"], ("nation", "id"), how="left")
    customer = bw.Join(shop["customers"], ("customer", "id"), how="left", join=nation)
    def total(condition):
        return f.query(bw.sum(bw.when(condition, col("price")).otherwise(0)), join=customer).column(0).to_pylist()[0]
    assert total(customer["name"].isin(["Ann", "Dot"])) == 10 + 20 + 80
    assert total(nation["name"] == "Oman") == 40 + 50
    assert total(nation["name"].is_null()) == 60 + 70 + 80 and total(nation["name"].not_null()) == 150
    assert total(~(nation["name"] == "Oman")) == 10 + 20 + 30
    assert total((customer["since"] > 2002) | customer["nation"].is_null()) == 40 + 50 + 80 + 60 + 70
    assert values(f.query(bw.count(), group_by=(customer["since"] < 2003).alias("old"), join=customer)) == [(False, 3), (True, 3), (None, 2)]
    text = "SELECT sum(CASE WHEN n.name = 'Peru' THEN price ELSE 0 END), count(*) FILTER (WHERE c.since > 2002) FROM orders LEFT JOIN customers c ON customer = c.id LEFT JOIN nations n ON c.nation = n.id"
    assert values(bw.sql(text, shop, engine="barrow")) == [(60, 3)]


@pytest.mark.parametrize("text, want", [
    ("LEFT JOIN customers c ON o.customer = c.id LEFT JOIN nations n ON c.nation = n.id WHERE c.id IS NULL", 2),
    ("LEFT JOIN customers c ON o.customer = c.id LEFT JOIN nations n ON c.nation = n.id WHERE c.id IS NULL AND n.id IS NULL", 2),
    ("LEFT JOIN customers c ON o.customer = c.id LEFT JOIN nations n ON c.nation = n.id WHERE c.id IS NULL AND n.name > 'A'", 0),
    ("LEFT JOIN customers c ON o.customer = c.id LEFT JOIN nations n ON c.nation = n.id WHERE n.name > 'A' AND c.id IS NULL", 0),
    ("LEFT JOIN customers c ON o.customer = c.id WHERE c.id IS NULL AND c.nation IN (SELECT id FROM nations)", 0),
    ("LEFT JOIN customers c ON o.customer = c.id WHERE c.id IS NULL AND c.nation NOT IN (SELECT id FROM nations)", 0),
    ("LEFT JOIN (SELECT id, concat(name, '!') AS x FROM customers) c ON o.customer = c.id WHERE x IS NULL", 2),
    ("LEFT JOIN (SELECT id, greatest(since, 0) AS x FROM customers) c ON o.customer = c.id WHERE x IS NULL", 2),
    ("LEFT JOIN (SELECT id, least(since, 0) AS x FROM customers) c ON o.customer = c.id WHERE x IS NULL", 2)])
def test_what_is_null_without_a_match(shop, text, want):
    assert values(bw.sql(f"SELECT count(*) FROM orders o {text}", shop)) == [(want,)]


def test_files_are_not_kept(shop):
    """A query holds the files that it opened only as long as it runs, also without the garbage collector."""
    path = shop["customers"].path
    def opened():
        return sum(isinstance(x, bw.File) for x in gc.get_objects())
    def by_join():
        join = bw.Join(bw.open(path), ("customer", "id"))
        shop["orders"].query(bw.max(join["name"]), join=join)
    gc.collect()
    gc.disable()
    try:
        before = opened()
        by_join()
        for text in ("SELECT max(name) FROM c", "SELECT max(c.name) FROM orders JOIN c ON customer = c.id", "SELECT upper(name), count(*) FROM c GROUP BY 1", "SELECT median(id) FROM c"):
            bw.sql(text, shop, c=path)
        assert opened() == before
    finally:
        gc.enable()


def test_wrong_joins(shop):
    f = shop["orders"]
    customer, product = bw.Join(shop["customers"], ("customer", "id")), bw.Join(shop["products"], ("product", "id"))
    tested = bw.Join(shop["customers"], ("customer", "id"), how="semi")
    for error, text, wrong in [
            (ValueError, "how is 'outer'; it can be inner, left, semi, anti, not in", lambda: bw.Join(f, "id", how="outer")),
            (ValueError, "twice", lambda: f.query(bw.count(), join=[customer, customer])),
            (ValueError, "2 of the joined tables have a column 'name': take it from its Join", lambda: f.query(bw.count(), group_by=bw.dim("name"), join=[customer, product])),
            (ValueError, "none of the joined tables has a column 'color'", lambda: f.query(bw.count(), group_by=bw.dim("color"), join=[customer, product])),
            (ValueError, "a Join that the query does not have", lambda: f.query(bw.count(), group_by=product["name"], join=customer)),
            (ValueError, "there is no join", lambda: f.query(bw.count(), group_by=product["name"])),
            (TypeError, "In `where` of its Join it is col('name')", lambda: f.query(bw.count(), join=bw.Join(shop["customers"], ("customer", "id"), bw.dim("name") == "Ann"))),
            (TypeError, "is not the name of a column", lambda: f.top(1, customer["name"])), (TypeError, "on is ('customer',)", lambda: bw.Join(f, ("customer",))), (TypeError, "on is []", lambda: bw.Join(f, [])),
            (TypeError, "on is [('customer', 'id'), ('id',)]", lambda: bw.Join(f, [("customer", "id"), ("id",)])), (TypeError, "on is (('customer', 'id'),)", lambda: bw.Join(f, (("customer", "id"),))), (ValueError, "only tells which rows stay", lambda: f.query(bw.count(), col("price") > tested["since"], join=tested)),
            (bw.BarrowError, "a NOT_IN on several columns", lambda: f.query(bw.count(), join=bw.Join(shop["customers"], [("customer", "id"), ("product", "nation")], how="not in"))),
            (bw.BarrowError, "is not below a join of another kind", lambda: f.query(bw.count(), join=bw.Join(shop["customers"], ("customer", "id"), how="left", join=bw.Join(shop["customers"], [("name", "name"), ("id", "id")])))),
            (TypeError, "a column of a joined table, and only those of one file", lambda: f.scan(where=customer["name"] == "Ann")),
            (bw.BarrowError, "orders.brw: there is no column 'since'", lambda: f.query(bw.count(), join=bw.Join(shop["customers"], "since"))),
            (bw.BarrowError, "customers.brw: there is no column 'price'", lambda: f.query(bw.count(), join=bw.Join(shop["customers"], "price"))),
            (ValueError, "columns of several tables", lambda: f.query(bw.count(bw.when((customer["name"] == "Ann") & (col("price") > 1), 1)), join=customer)),
            (ValueError, "which is not in group_by", lambda: f.query(bw.count(), group_by="product", join=customer, order_by=customer["name"])),
            (TypeError, "order_by takes the name", lambda: f.query(bw.count(), group_by="product", order_by=bw.count())),
            (ValueError, "only tells which rows stay", lambda: f.query(bw.count(), group_by=tested["name"], join=tested)),
            (bw.BarrowError, "do not go together", lambda: f.query(bw.count(), join=bw.Join(shop["customers"], ("customer", "id"), join=bw.Join(shop["nations"], ("name", "id"))))),
            (TypeError, "barrow.Join", lambda: f.query(bw.count(), join=bw.Join(shop["customers"], ("customer", "id"), join=shop["nations"]))),
            (TypeError, "not iterable", lambda: list(customer))]:
        with pytest.raises(error, match=re.escape(text)):
            wrong()


def test_joined_tables_of_many_files(shop, tmp_path):
    for i in range(3):
        bw.write_table(CUSTOMERS[2 * i:2 * i + 2], tmp_path / f"part{i}.brw")
        bw.write_table(ORDERS[3 * i:3 * i + 3], tmp_path / f"orders{i}.brw")
    with bw.open(tmp_path / "part*.brw") as customers, bw.open(tmp_path / "orders?.brw") as orders:
        results = []
        for facts, others in ((shop["orders"], shop["customers"]), (orders, customers)):
            join = bw.Join(others, ("customer", "id"), how="left", join=bw.Join(shop["nations"], ("nation", "id"), how="left"))
            results.append(facts.query([bw.sum("price"), bw.count(join["name"])], group_by=join.join["name"], join=join))
        assert results[0].equals(results[1])
        text = "SELECT name, sum(price) FROM orders JOIN customers c ON customer = c.id GROUP BY 1 ORDER BY 2 DESC"
        assert bw.explain(text, {"orders": orders, "customers": customers}).startswith("barrow")
        assert values(bw.sql(text, {"orders": orders, "customers": customers})) == [("Cid", 90), ("Dot", 80), ("Ann", 30), ("Ben", 30)]


def test_keys_of_different_types(tmp_path):
    """The types of the two sides differ, as DuckDB allows it in a condition with casts."""
    day, texts = datetime.date(2024, 5, 1), []
    left = pa.table({"i32": pa.array([1, 2, None, 4], pa.int32()), "u8": pa.array([1, 200, 3, None], pa.uint8()), "dec": pa.array([Decimal("1.00"), Decimal("2.50"), None, Decimal("4.00")], pa.decimal128(9, 2)),
                     "day": [day, day + datetime.timedelta(1), None, day], "f": [1.0, 2.0, None, 4.0]})
    right = pa.table({"i64": [1, 4, 200, None], "i16": pa.array([1, 4, 200, None], pa.int16()), "dec3": pa.array([Decimal("1.000"), Decimal("2.500"), Decimal("2.501"), None], pa.decimal128(9, 3)),
                      "ts": [datetime.datetime(2024, 5, 1), datetime.datetime(2024, 5, 2, 1), None, None], "g": [1.0, 4.0, 4.0, None]})
    con, files = duckdb.connect(), {}
    for name, table in {"a": left, "b": right}.items():
        bw.write_table(table, tmp_path / f"{name}.brw")
        files[name] = bw.open(tmp_path / f"{name}.brw")
        con.register(name, table)
    for x in left.column_names:
        for y in right.column_names:
            if (x == "day") == (y == "ts"):
                texts += [f"SELECT {x}, count(*) FROM a {how} JOIN b ON {x} = {y} GROUP BY 1" for how in ("", "LEFT", "SEMI", "ANTI")] + [f"SELECT count(*) FROM a WHERE {x} NOT IN (SELECT {y} FROM b WHERE {y} IS NOT NULL)"]
    said = {}
    for text in texts:
        assert rows(bw.sql(text, files)) == rows(con.sql(text).to_arrow_table()), text
        said[text] = bw.explain(text, files).split(".")[0]
    assert sum(x.startswith("barrow") for x in said.values()) >= 10, said
    for f in files.values():
        f.close()


def test_a_sum_that_does_not_fit(tmp_path):
    """barrow adds integers of a file in 64 bits, and DuckDB in 128. A join may repeat a row so often that this matters."""
    for name, table in {"a": pa.table({"k": [1, 2], "x": [2**62, 5]}), "b": pa.table({"k": [1, 1, 1, 2]})}.items():
        bw.write_table(table, tmp_path / f"{name}.brw")
    with bw.open(tmp_path / "a.brw") as a, bw.open(tmp_path / "b.brw") as b:
        with pytest.raises(bw.BarrowError, match="the sum of column 'x' does not fit into int64"):
            b.query(bw.sum((j := bw.Join(a, "k"))["x"]), join=j)
        assert values(bw.sql("SELECT sum(x) FROM b JOIN a USING (k)", {"a": a, "b": b})) == [(3 * 2**62 + 5,)]


def test_too_many_matches(tmp_path):
    """Tables that are joined to a joined table are merged into it. This can make more rows than there is room for."""
    n = 70_000
    for name in "ab":
        bw.write_table(pa.table({"k": np.ones(n, "int64")}), tmp_path / f"{name}.brw")
    with bw.open(tmp_path / "a.brw") as a, bw.open(tmp_path / "b.brw") as b:
        with pytest.raises(bw.BarrowError, match="the table with the join key 'k' and the tables joined to it match each other so often"):
            a.query(bw.count(), join=bw.Join(b, "k", join=bw.Join(a, "k")))
        assert values(a.query(bw.count(), join=bw.Join(b, "k", join=bw.Join(a, "k", how="semi")))) == [(n * n,)]
