"""Queries over several tables: random ones against DuckDB, and the cases that are worth a name."""

import datetime
import random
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


CONDITIONS = [lambda r: ((c := r.randrange(-100, 100)), (col("x") > c, f"x > {c}"))[1], lambda r: (col("g") == "group 3", "g = 'group 3'"),
              lambda r: (col("g").isin(["group 1", "group 2", "group 5"]), "g IN ('group 1', 'group 2', 'group 5')"), lambda r: (col("x").is_null(), "x IS NULL"),
              lambda r: ((col("f") < 0) | (col("g") == "group 4"), "(f < 0 OR g = 'group 4')"), lambda r: (col("x") > 1000, "x > 1000"), lambda r: (col("x").between(-90, 95), "x BETWEEN -90 AND 95")]


class Case:
    """A random tree of joins, as a query of barrow and as SQL."""

    def __init__(self, seed: int, folder, large: bool = False):
        r, rng = random.Random(seed), np.random.default_rng(seed)
        self.r, self.con, self.large = r, duckdb.connect(), large
        self.tables = 1 + r.choice([1, 1, 2, 2, 3, 4])
        kinds, self.links = [{} for _ in range(self.tables)], []
        for t in range(1, self.tables):
            up = 0 if r.random() < 0.6 else r.randrange(t)
            values, kind, spread = r.choice([1, 3, 40, 400] + [30000] * large), r.choice(list(KEYS)), r.choice([1, 1, 1, 7, 10**9])
            how = r.choice(["inner"] * 4 + ["left"] * 3 + ["semi", "anti", "not in"])
            spread = min(spread, 10**4 if kind == "dec" else 10**6) if kind in ("int32", "dec", "day") else spread
            kinds[up][f"to{t}"] = (kind, values, None, spread)
            kinds[t]["id"] = (kind, values, r.choice(["one each", "one each", "one each", "random"]), spread)
            self.links.append((t, up, how))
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
        return self.r.choice(CONDITIONS)(self.r) if self.r.random() < often else (None, "true")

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
            joins.append(bw.Join(self.files[k], (f"to{k}", "id"), self.where[k], how, below))
            self.join[k] = joins[-1]
            a, b = f"t{t}_to{k}", f"t{k}_id"
            if how == "not in":
                text = f"(SELECT * FROM {text} WHERE {a} NOT IN (SELECT {b} FROM {sql}))"
            else:
                text = f"(SELECT * FROM {text} {how.upper()} JOIN {sql} ON {a} = {b})"
        return joins, text

    def seen(self) -> list[int]:
        """The tables whose columns can be used."""
        out = [0]
        for t, up, how in self.links:
            if up in out and how in ("inner", "left"):
                out.append(t)
        return out

    def column(self, t: int, name: str):
        return (col(name) if t == 0 else self.join[t][name]), f"t{t}_{name}"

    def query(self) -> tuple[dict, str]:
        r = self.r
        self.where, self.join = {}, {}
        self.fact_where = self.condition(0.5)
        joins, source = self.relation(0)
        tables = self.seen()
        keys, aggs = [], [(bw.count(), "count(*)")]
        for _ in range(r.choice([0, 1, 1, 2, 3])):
            c, name = self.column(r.choice(tables), r.choice(["x", "g", "d", "g"]))
            keys.append((c * 2 + 1, f"{name} * 2 + 1") if name.endswith("_x") and r.random() < 0.3 else (c, name))
        for _ in range(r.choice([0, 1, 2, 3])):
            c, name = self.column(r.choice(tables), r.choice(["x", "f", "d"]))
            d, other = self.column(r.choice(tables), "x")
            s, text = self.column(r.choice(tables), "g")
            aggs.append(r.choice([(bw.sum(c), f"sum({name})"), (bw.min(c), f"min({name})"), (bw.max(s), f"max({text})"), (bw.count(s), f"count({text})"), (bw.count(c), f"count({name})"),
                                  (bw.sum(c * d), f"sum({name} * {other})"), (bw.count_distinct(s), f"count(DISTINCT {text})"), (bw.count_distinct(d), f"count(DISTINCT {other})"),
                                  (bw.max(s.length()), f"max(length({text}))"), (bw.avg(c), f"avg({name})")]))
        aggs = [(a.alias(f"a{i}"), text) for i, (a, text) in enumerate(aggs)]
        sql = f"SELECT {', '.join([k for _, k in keys] + [a for _, a in aggs])} FROM {source}" + (f" GROUP BY {', '.join(str(i + 1) for i in range(len(keys)))}" if keys else "")
        flags = {f: False for f in ("zonemap", "pushdown", "late", "dict_group") if r.random() < 0.1}
        return dict(select=[a for a, _ in aggs], where=self.fact_where[0], group_by=[k for k, _ in keys], join=joins, threads=r.choice([0, 1, 3]), **flags), sql


def rows(result) -> list[tuple]:
    def plain(v):
        return (0, 0) if v is None else (1, round(float(v), 9)) if isinstance(v, (int, float, Decimal)) else (2, v)
    return sorted(tuple(plain(v) for v in row.values()) for row in result.rename_columns([f"c{i}" for i in range(result.num_columns)]).to_pylist())


def check(seed: int, folder, large: bool = False) -> None:
    case = Case(seed, folder, large)
    for _ in range(4):
        asked, sql = case.query()
        got = rows(case.files[0].query(**asked))
        want = rows(case.con.execute(sql).to_arrow_table())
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
                         f"({a}.f > 0 OR {a}.g IS NULL)", f"{a}.k < 50", f"{a}.g LIKE '%2%'", f"{a}.k IS NULL", f"{a}.l IS NOT NULL"])

    def table(self) -> tuple[str, str]:
        self.count += 1
        name, alias = f"t{self.r.choice([0, 1, 1, 2, 2, 3, 3]) if self.count > 1 else 0}", f"a{self.count}"
        return alias, f"{name} {alias}" if self.r.random() < 0.8 else f"(SELECT * FROM {name} b WHERE {self.condition('b')}) {alias}"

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
            if r.random() < 0.25:
                text += f" AND {self.condition(r.choice(more if r.random() < 0.8 else seen))}"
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
            return f"{a}.{r.choice('klm')} {no}IN (SELECT {r.choice(['', '', 'DISTINCT '])}{s}.{k} FROM {source}{' WHERE ' + where[0] if where else ''})"
        return f"{no}EXISTS (SELECT 1 FROM {source} WHERE {' AND '.join([f'{s}.{k} = {a}.{r.choice("klm")}', *where])})"

    def text(self) -> str:
        r, self.count = self.r, 0
        seen, source, where = self.source(r.choice([0, 1, 1, 2, 2, 3]))
        if source.count("JOIN") == source.count("CROSS JOIN") and "(" not in source:
            source = source.replace(" CROSS JOIN", ",")
        where += [self.condition(r.choice(seen)) for _ in range(r.choice([0, 0, 1, 2]))]
        where += [self.subquery(r.choice(seen)) for _ in range(r.choice([0, 0, 1, 1, 2]))]
        r.shuffle(where)
        keys = [f"{r.choice(seen)}.{r.choice('gggxkl')}" for _ in range(r.choice([0, 1, 1, 2]))]
        keys += [f"{r.choice(['length', 'upper'])}({r.choice(seen)}.g)"] if r.random() < 0.1 else []
        a, b, c = (r.choice(seen) for _ in range(3))
        aggs = r.sample(["count(*)", f"sum({a}.x)", f"count({b}.k)", f"count(DISTINCT {b}.g)", f"max({c}.g)", f"sum({a}.x * {b}.x)", f"avg({c}.f)", f"min({b}.k + {c}.l)", f"sum(CASE WHEN {a}.x > 0 THEN {a}.f END)",
                         f"count(*) FILTER (WHERE {b}.g = 'g1')", f"sum(coalesce({a}.x, 5))"], r.choice([1, 2, 3]))
        return f"SELECT {', '.join(keys + aggs)} FROM {source}{' WHERE ' + ' AND '.join(where) if where else ''}{' GROUP BY ALL' if keys else ''}{' HAVING count(*) > 1' if keys and r.random() < 0.1 else ''}"


def check_texts(seed: int, folder, count: int = 12) -> list[str]:
    """What answered each of them."""
    t, said = Texts(seed, folder), []
    for _ in range(count):
        text = t.text()
        want = t.con.sql(text).to_arrow_table()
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
