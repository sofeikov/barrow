"""Queries of several steps: subqueries, WITH, groups of groups, and the rows of a join. DuckDB is the judge."""

import math
import os
import random
from decimal import Decimal

import duckdb
import numpy as np
import pyarrow as pa
import pytest

import barrow as bw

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


# ---- random queries ----

class Writer:
    """Writes one query. A source is the text for FROM and its columns: {name: kind}."""

    def __init__(self, seed):
        self.r, self.names, self.withs = random.Random(seed), 0, {}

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

    def query(self) -> str:
        begin = []
        for _ in range(self.one(0, 0, 0, 1, 2)):
            text, columns = self.subquery(1)
            name = f"w{len(self.withs)}"
            begin.append(f"{name} AS ({text})")
            self.withs[name] = columns
        depth = self.one(1, 2, 2)
        text, scope = self.tables(depth)
        where, p = self.where(scope, depth), self.r.random()
        if p < 0.35:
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
