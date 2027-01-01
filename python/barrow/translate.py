"""SQL over barrow files. DuckDB reads the text, and barrow answers what it can.

DuckDB binds and simplifies the query over empty tables with the columns of the files, and gives its plan as JSON. If
File.query, File.scan or File.top can do that plan, barrow does it. DuckDB may still do what is above the groups, such
as HAVING. If not, DuckDB answers the query over bw.dataset.

A key may have a function that barrow does not know, such as upper(city). Then barrow groups by city, and DuckDB calculates
upper once for each group and makes larger groups of them: see Groups.larger. The aggregates are put together from those of
the smaller groups, so avg(fare) needs the sums and the counts of these.

What this module does not know raises Unknown, and the query goes to DuckDB. This holds for each function, type and
field of the plan. The plan leaves out fields that have their default value, so a new field of a later DuckDB is noticed.
"""

import ctypes
import json
import math
import os
import re
from bisect import bisect_right
from collections import Counter
from collections.abc import Iterator
from contextlib import contextmanager
from dataclasses import dataclass, field
from datetime import datetime, timedelta, timezone
from decimal import Decimal
from itertools import accumulate
from typing import Any, NamedTuple

import duckdb
import pyarrow as pa

from . import _lib, expr
from ._lib import BarrowError, lib
from .duckdb import Dataset
from .duckdb import _shown as _shown_type
from .expr import Column, Condition, Expr, Join, all_of, any_of, as_value, when
from .file import File, _distinct, open


# File.top sorts its result on one thread. With more rows, DuckDB is faster on several.
_MOST_SORTED = 100_000
# A joined table with columns that the result needs stays in memory. It may have ten times the rows of the queried table, or the second number
# when that is more. If a condition leaves at most a quarter of the queried rows, barrow needs only a part of the other table, and it may have
# as many as the first number. DuckDB is faster with more.
_MOST_JOINED, _MOST_LARGER = 4_000_000, 1_000_000
# When equal columns go round in a circle of tables, some of them are only compared for each match of the others. This many take about a second.
_MOST_COMPARED = 1_000_000_000
# Values that a calculated one is compared with, as in length(x) IN (3, 5, 9). DuckDB has a hash table for more of them. And conditions of one
# CASE on values that are calculated from text: barrow reads the text again for each.
_MOST_COMPARISONS, _MOST_CASES = 10, 2


class Unknown(Exception):
    """A part of a query that barrow does not do. The message names it."""


# ---- the interface ----

def sql(text: str, tables: dict | None = None, *, threads: int = 0, engine: str = "auto", **more) -> pa.Table:
    with _Query(text, tables, more, threads) as query:
        if engine == "duckdb":
            return query.run_duckdb()
        if engine not in ("auto", "barrow"):
            raise ValueError(f"engine is {engine!r}; it can be auto, barrow, duckdb")
        try:
            return query.run_barrow()
        except Unknown as why:
            if engine == "barrow":
                raise BarrowError(f"barrow does not answer this query: {why}") from None
        return query.run_duckdb()


def explain(text: str, tables: dict | None = None, **more) -> str:
    with _Query(text, tables, more, 0) as query:
        try:
            query.translate()
            query.rehearse()
        except Unknown as why:
            with query.duckdb({}):          # it raises what is wrong with the text
                pass
            tests = f" But barrow tests the WHERE of {', '.join(query.hints())}." if query.hints() else ""
            return f"DuckDB answers it. barrow does not do this: {why}.{tests}"
        rest = query.above() if isinstance(query.answer, Groups) else None
        return f"barrow makes the groups, and DuckDB does the rest: {rest}" if rest else "barrow answers it."


class _Connections:
    """Those of one query at a time: `plans` has empty tables and never sees a row, and `runs` answers what barrow does not."""

    def __init__(self):
        self.empty, self.threads, self._runs = {}, 0, None
        self.plans = duckdb.connect(config={"threads": 1, "async_threads": 1})
        self.plans.execute("SET python_enable_replacements = false")
        others = [x for x, in self.plans.execute("SELECT name FROM duckdb_optimizers()").fetchall() if x not in ("expression_rewriter", "cte_inlining")]
        self.plans.execute(f"SET disabled_optimizers = '{','.join(others)}'")      # these two make a plan simpler, and the others make it faster

    def runs(self, threads: int):
        if self._runs is None:
            self._runs = duckdb.connect(config={"async_threads": 4})         # not 40: those would wait in every connection of the pool
            self._runs.execute("SET python_enable_replacements = false")     # or DuckDB would look for tables in the variables of this module
        if threads != self.threads:
            self._runs.execute(f"SET threads = {int(threads)}" if threads else "RESET threads")
            self.threads = threads
        return self._runs


# A query takes the last one that another query gave back, or a new one. So threads that ask one after another share it, and a query
# inside of another one, such as in a generator that is a table, has its own.
_free: list[_Connections] = []
_KEEP = 8


def _forget() -> None:
    """In the child of a fork, the databases have lost their threads, and closing one waits for them forever. So they are never closed."""
    for x in _free:
        for connection in filter(None, (x.plans, x._runs)):
            ctypes.pythonapi.Py_IncRef(ctypes.py_object(connection))
    _free.clear()


if hasattr(os, "register_at_fork"):
    os.register_at_fork(after_in_child=_forget)


class _Query:
    """A text and its tables, from the plan to the result."""

    def __init__(self, text: str, tables: dict | None, more: dict, threads: int):
        self.text, self.threads, self.opened = text, threads, []
        self.answer: Rows | Groups | None = None
        self.where: dict[str, Condition] = {}       # what is known about the rows that the query needs from each table
        self.plan: dict = {}
        try:
            self.on = _free.pop()
        except IndexError:
            self.on = _Connections()
        try:
            self.tables = self._tables({**(tables or {}), **more})
        except BaseException as error:
            self.__exit__(type(error))
            raise

    def __enter__(self): return self

    def __exit__(self, error, *_):
        for file in self.opened:
            file.close()
        # Ctrl-C may have stopped it anywhere, and the empty tables of very many files would take memory for good
        if len(_free) < _KEEP and len(self.on.empty) <= 100 and (error is None or issubclass(error, Exception)):
            _free.append(self.on)

    def _tables(self, given: dict) -> dict[str, Any]:
        statements = self.on.plans.extract_statements(self.text)
        if [s.type for s in statements] != [duckdb.StatementType.SELECT]:
            raise ValueError("sql takes one SELECT; for other statements use a connection of DuckDB, with bw.dataset for the tables")
        if ".brw" in self.text:
            known = set(map(_folded, given))
            given = {**{name: name for name in self._names() if name.endswith(".brw") and _folded(name) not in known}, **given}
        out = {}
        for name, x in given.items():
            if _folded(name) in map(_folded, out):
                raise ValueError(f"two tables have the name {name}: DuckDB does not tell upper and lower case apart")
            if isinstance(x, (str, bytes, os.PathLike, list, tuple)):
                x = open(x)
                self.opened.append(x)
            out[name] = Dataset(x, threads=self.threads) if isinstance(x, File) else x
        return out

    def _names(self) -> set[str]:
        """The names of tables in the text, and maybe names of files that it does not read."""
        try:
            return self.on.plans.get_table_names(self.text)
        except duckdb.Error:        # this needs the columns for some queries, such as those with USING
            (text,), = self.on.plans.execute("SELECT json_serialize_sql(?::VARCHAR)", [self.text]).fetchall()
        tree = json.loads(text)
        defined = {_folded(x["key"]) for d in _dicts(tree) if "cte_map" in d for x in d["cte_map"]["map"]}      # WITH: these may not be files
        names = {x["table_name"] for x in _dicts(tree) if x.get("type") == "BASE_TABLE"}
        return {x for x in names if _folded(x) not in defined or os.path.exists(x)}

    # ---- barrow ----

    def translate(self) -> None:
        """Set `answer`, or raise Unknown."""
        if any(x in self.text.lower() for x in ("current_setting", "getvariable", "txid_current")):
            raise Unknown("a function that depends on the connection")
        for name, x in self.tables.items():
            if not isinstance(x, Dataset):
                raise Unknown(f"{name} is not a barrow file")
            if list(x._index) != x.file.column_names:
                raise Unknown(f"{name} has columns whose names DuckDB takes for the same")
        try:
            self._declare()
            self.plan = self._plan()
            self.answer = _Translation(self).node(self.plan)
            if isinstance(self.answer, Rows):
                self._check_rows(self.answer)
            else:
                self._check_groups(self.answer)
                self.answer.arguments = self._arguments(self.answer)
                self.above()
        except (LookupError, TypeError, ValueError, ArithmeticError, AttributeError, RecursionError, duckdb.Error) as why:      # a plan of a form that is not known here
            raise Unknown(f"{type(why).__name__}: {why}") from why

    def rehearse(self) -> None:
        """Raise Unknown when barrow's engine refuses what `translate` made, for its types or its size. No row is read for that."""
        rows = self.answer if isinstance(self.answer, Rows) else self.answer.rows
        if any(_levels(c) > _lib.MAX_NESTED for c in rows.where.values()):
            raise Unknown(f"conditions are nested more than {_lib.MAX_NESTED} deep")
        if isinstance(self.answer, Groups) and (why := _refused(**self.answer.arguments)):
            raise Unknown(why)

    def run_barrow(self) -> pa.Table:
        self.translate()
        try:
            shape = self._shape()
            columns = self._run_rows(self.answer) if isinstance(self.answer, Rows) else self._run_groups(self.answer)
            return pa.Table.from_arrays([c if c.type == t else _in_type(c, t) for c, t in zip(columns, shape.types, strict=True)], schema=shape)
        except (BarrowError, TypeError, ValueError, OverflowError, pa.ArrowException, duckdb.Error) as why:     # such as a sum beyond 64 bits
            raise Unknown(str(why)) from why

    def _shape(self) -> pa.Schema:
        """The names and types that DuckDB gives."""
        found = self.on.plans.sql(self.text)
        try:
            return pa.schema([pa.field(name, _arrow(str(t))) for name, t in zip(found.columns, found.types, strict=True)])
        except KeyError:                # a type that is rare: now it runs the query on the empty tables
            return found.to_arrow_table().schema

    def _declare(self) -> None:
        """Make an empty table for each file. They stay, so the next query on the same file finds them."""
        plans, empty = self.on.plans, self.on.empty
        for name, d in self.tables.items():
            if empty.get(_folded(name)) != (name, d.schema):
                plans.register("_columns", d.schema.empty_table())
                plans.execute(f"CREATE OR REPLACE TABLE {_quoted(name)} AS FROM _columns")
                plans.unregister("_columns")
                empty[_folded(name)] = name, d.schema

    def _plan(self) -> dict:
        (text,), = self.on.plans.execute("SELECT json_serialize_plan(?::VARCHAR, skip_default := true, optimize := true)", [self.text]).fetchall()
        try:
            answer = json.loads(text)
        except json.JSONDecodeError:
            raise Unknown("a constant that JSON does not have, such as NaN") from None
        if answer["error"]:
            raise Unknown(answer.get("error_message", "an error in the plan"))
        plan, = answer["plans"]
        return plan

    def _check_rows(self, r: "Rows") -> None:
        if r.rest:
            raise Unknown(r.rest)
        if len(r.tables) > 1 or r.outer:
            raise Unknown("the rows of a join")
        if not r.cols or not all(isinstance(c, Ref) for c in r.cols):
            raise Unknown("computed columns")
        if any(_column(e) is None for e, _, _ in r.orders):
            raise Unknown("rows that are sorted by a computed column")
        if r.limit is None and (r.orders or r.offset):
            raise Unknown("sorted rows without a limit" if r.orders else "an offset without a limit")
        name, = r.tables.values()
        if r.orders and min(r.limit + r.offset, self.tables[name].file.num_rows) > _MOST_SORTED:
            raise Unknown(f"more than {_MOST_SORTED:,} sorted rows")

    def _run_rows(self, r: "Rows") -> list[pa.ChunkedArray]:
        name, = r.tables.values()
        names = [c.name for c in r.cols]
        file, where = self.tables[name].file, r.where.get(0)
        if r.limit is None or not r.orders and not r.offset and r.limit >= file.num_rows:
            found = file.scan(dict.fromkeys(names), where, threads=self.threads).to_arrow()
        else:
            orders = [expr.Order(_column(e).name, down, nulls.lower()) for e, down, nulls in r.orders]
            found = file.top(r.limit, orders, dict.fromkeys(names), where, offset=r.offset, threads=self.threads)
        return [found[x] for x in names]

    def _check_groups(self, g: "Groups") -> None:
        above = [*g.cols, *g.having, *(e for e, _, _ in g.orders)]
        if any(not any(_has(e, k) for e in above) for k in g.computed):         # nobody would see that it is random(), or a cast that fails
            raise Unknown("a computed key that the result does not show")
        if any(_sign_matters(e) for e in above):
            raise Unknown("a calculation on a key of floats")
        if sum(map(_size, above)) > 5000:       # DuckDB would hand the condition to the scan of the groups, and that fails if it is very deep
            raise Unknown("very long expressions on the groups")

    def _arguments(self, g: "Groups") -> dict:
        """Those of File.query, and `file`."""
        r = g.rows
        if r.rest:
            raise Unknown(r.rest)
        if r.outer or any(e.kind == "mark" for e in r.edges):
            raise Unknown("IN (SELECT ...) or EXISTS inside of an expression")
        if r.linked(0) != set(r.tables):
            raise Unknown("a join without a column on each side that must be equal")
        keys, aggs = (g.keys, g.aggs) if g.distinct is None else ([g.distinct], [])
        if g.limit is not None and not (g.aggs or g.orders or g.having):
            raise Unknown("the first different values")         # DuckDB stops when it has them
        full = {x for e in r.edges if e.kind in ("inner", "semi") for a, b in e.pairs for x in ((a, b) if e.kind == "inner" else (a,)) if not r.may_miss(x.side)}      # never null
        aggs = [Call("count_star", a.type, []) if a.op == "count" and _column(a.args[0]) in full else a for a in aggs]
        files = {side: self.tables[name].file for side, name in r.tables.items()}
        fact = self._facts(r, files, [*keys, *aggs])
        joins, places = _joins_of(r, files, fact)
        keys, aggs, checks = ([_placed(x, places) for x in some] for some in (keys, aggs, r.checks))
        where = [*([r.where[fact]] if fact in r.where else []), *map(_condition, checks)]
        args = dict(file=files[fact], select=[_aggregate(a).alias(f"a{i}") for i, a in enumerate(aggs)], where=all_of(where) if where else None, threads=self.threads,
                    group_by=[_calculated(k).alias(f"k{i}") if isinstance(k, Call) else _calculated(k) for i, k in enumerate(keys)])
        if joins:
            args["join"] = joins
        if not g.distinct and _native_order(g):
            names = _distinct([f"k{i}" if isinstance(k, Call) else k.name for i, k in enumerate(keys)] + [f"a{i}" for i in range(len(aggs))])
            if g.orders:
                args["order_by"] = [expr.Order(names[e.name + len(keys) * (e.side == "a")], down, nulls.lower()) for e, down, nulls in g.orders]
            if g.limit is not None:
                args["limit"] = g.limit + g.offset
        return args

    def _facts(self, r: "Rows", files: dict[int, File], used: list) -> int:
        """The table whose rows are read one by one, while the others stay in memory: the largest one that can be it."""
        able = [side for side in files if not any(e.kind != "inner" and side in e.below for e in r.edges)]
        fact = max(able, key=lambda side: files[side].num_rows)
        _choose_keys(r, files, fact)
        rows = files[fact].num_rows
        largest = max((files[x.side].num_rows for e in [*used, *r.checks] for x in _refs(e) if x.side != fact), default=0)
        if largest > max(_MOST_LARGER, 10 * rows) and (largest > _MOST_JOINED or not self._leaves_few(files[fact], r.where.get(fact))):
            raise Unknown("columns of a table that is much larger than the one that must be read row by row")       # they would have to stay in memory
        return fact

    def _leaves_few(self, file: File, where: Condition | None) -> bool:
        if where is None:
            return False
        try:
            return 4 * file.query(expr.count(), where, threads=self.threads).column(0)[0].as_py() <= file.num_rows
        except (BarrowError, TypeError, ValueError, OverflowError) as why:
            raise Unknown(str(why)) from why

    def _run_groups(self, g: "Groups") -> list[pa.ChunkedArray]:
        args = dict(g.arguments)
        found = args.pop("file").query(**args)
        if g.distinct:
            found = pa.table({"a0": [found.num_rows - found.column(0).null_count]})
        rest = self.above()
        if rest is None:
            return [found.column(c.name + len(g.keys) * (c.side == "a")).slice(g.offset, g.limit) for c in g.cols]
        runs = self.on.runs(self.threads)
        names = [f"k{i}" for i in range(len(g.keys))] + [f"a{i}" for i in range(len(g.aggs))]
        runs.register("groups", pa.table([c.cast(_shown_type(c.type)) for c in found.columns], names))
        try:
            return runs.sql(rest).to_arrow_table().columns
        finally:
            runs.unregister("groups")

    def above(self) -> str | None:
        """SQL for what comes after the groups, or None if there is nothing for DuckDB to do."""
        g = self.answer
        native = _native_order(g)
        if native and all(isinstance(c, Ref) for c in g.cols):
            return None
        # barrow has its own types for sums, and those of DuckDB decide what an expression gives
        inner = [f"{x}::{t} AS {x}" for x, t in [*((f"k{i}", k.type) for i, k in enumerate(g.keys)), *((f"a{i}", a.type) for i, a in enumerate(g.aggs))]]
        groups = f"(SELECT {', '.join(inner)} FROM groups)"
        if g.larger:
            keys, aggs = g.larger
            some = [*(f"{_text(k)} AS k{i}" for i, k in enumerate(keys)), *(f"{a} AS a{i}" for i, a in enumerate(aggs))]
            groups = f"(SELECT {', '.join(some)} FROM {groups} GROUP BY {', '.join(str(i + 1) for i in range(len(keys)))})"
        text = f"SELECT {', '.join(f'{_text(c)} AS c{i}' for i, c in enumerate(g.cols))} FROM {groups}"
        if g.having:
            text += f" WHERE {' AND '.join(map(_text, g.having))}"
        if g.orders and not native:
            text += f" ORDER BY {', '.join(f'{_text(e)} {'DESC' if down else 'ASC'} NULLS {nulls}' for e, down, nulls in g.orders)}"
        if g.limit is not None:
            text += f" LIMIT {g.limit}"
        return text + (f" OFFSET {g.offset}" if g.offset else "")

    # ---- DuckDB ----

    def hints(self) -> dict[str, Condition]:
        """Conditions that DuckDB would not hand over, such as LIKE, for the tables that it reads once."""
        reads = Counter(x.get("function_data", {}).get("table") for x in _dicts(self.plan) if x.get("type") == "LOGICAL_GET") if self.where else {}
        safe = {name: [x for x in _parts(c) if _cannot_fail(x)] for name, c in self.where.items() if reads[name] == 1}
        found = {name: all_of(some) for name, some in safe.items() if some}
        return {name: c for name, c in found.items() if any(op in _KEPT for _, op, _ in c.steps) and _refused(self.tables[name].file, c) is None}

    @contextmanager
    def duckdb(self, hints: dict[str, Condition]):
        """The query as a relation of DuckDB. Nothing has run yet."""
        runs = self.on.runs(self.threads)
        try:
            for name, x in self.tables.items():
                if name in hints:               # of the condition that `x` has already, `hints` may have only a part
                    x = Dataset(x.file, hints[name] if x.where is None else x.where & hints[name], threads=self.threads)
                runs.register(name, x)
            yield runs.sql(self.text)
        finally:
            for name in self.tables:
                runs.unregister(name)

    def run_duckdb(self) -> pa.Table:
        with self.duckdb(self.hints()) as found:
            return found.to_arrow_table()


_KEPT = {_lib.OP_CONTAINS, _lib.OP_NOT_CONTAINS, _lib.OP_PREFIX, _lib.OP_TRUE, _lib.OP_NOT}       # the last one stands for > on floats, see _compare


# ---- expressions ----

class Ref(NamedTuple):
    """A column: of table number `side`, or later number `name` of the keys (side "k") or the aggregates (side "a"). In the arguments of
    File.query the side is a Join, or None for the file itself."""
    side: Any
    name: Any
    type: str


class Const(NamedTuple):
    value: Any          # as barrow takes it; None for NULL
    type: str


class Call(NamedTuple):
    op: str             # an operator, a function, "cast" or the name of the kind in the plan
    type: str
    args: list


class Mark(NamedTuple):
    """Whether a row has a match in the subquery of IN or EXISTS."""
    edge: tuple         # the Edge, and what it is when a row stays without a match
    type: str


class Outer(NamedTuple):
    """In a subquery, a column of the query around it."""
    column: Ref
    type: str


class Hidden(NamedTuple):
    """An expression that is not known here. That matters only if something uses it."""
    why: str


def _dicts(tree) -> Iterator[dict]:
    """All objects in a tree of JSON, however deep it is."""
    todo = [tree]
    while todo:
        x = todo.pop()
        if isinstance(x, dict):
            yield x
            todo += x.values()
        elif isinstance(x, list):
            todo += x


def _only(node: dict, *known: str, what: str | None = None) -> None:
    """Raise Unknown if a field says something that is not known here. `what` names a part of a node, which has no type."""
    known += () if what else ("type", "children", "expression_class", "alias", "query_location", "query_location_length")
    for name, value in node.items():
        if value and name not in known:
            raise Unknown(f"{what or node['type']} with {name}")


_ARROW = {"TINYINT": "int8", "SMALLINT": "int16", "INTEGER": "int32", "BIGINT": "int64", "UTINYINT": "uint8", "USMALLINT": "uint16", "UINTEGER": "uint32",
          "DATE": "date32", "TIMESTAMP": "timestamp[us]", "TIMESTAMP_S": "timestamp[s]", "TIMESTAMP_MS": "timestamp[ms]", "TIMESTAMP_NS": "timestamp[ns]"}
_OTHER_ARROW = {"UBIGINT": pa.uint64(), "HUGEINT": pa.decimal128(38, 0), "BOOLEAN": pa.bool_(), "FLOAT": pa.float32(), "DOUBLE": pa.float64(), "VARCHAR": pa.string(),
                "BLOB": pa.binary(), "TIME": pa.time64("us")}


def _arrow(t: str) -> pa.DataType:
    """The type in Arrow of what DuckDB gives, or a KeyError."""
    if t.startswith("DECIMAL("):
        before, scale = _decimal(t)
        return pa.decimal128(before + scale, scale)
    return pa.type_for_alias(_ARROW[t]) if t in _ARROW else _OTHER_ARROW[t]


def _in_type(c: pa.ChunkedArray, t: pa.DataType) -> pa.ChunkedArray:
    if pa.types.is_decimal(t) and pa.types.is_integer(c.type):          # pyarrow wants room for every int64, and here each value counts
        c = c.cast(pa.decimal128(20, 0)).cast(pa.decimal128(38, t.scale))
    return c.cast(t)


def _type(t: dict) -> str:
    """The name of a type, as SQL has it."""
    _only(t, "id", "type_info", what="a type")
    info = t.get("type_info")
    if t["id"] == "DECIMAL":
        _only(info, "type", "width", "scale", what="a decimal")
        return f"DECIMAL({info['width']},{info.get('scale', 0)})"
    if info:                            # such as a collation, which changes what is equal
        raise Unknown(f"the type {t['id']} with {info.get('type', 'details')}")
    return '"NULL"' if t["id"] == "NULL" else t["id"]


_COMPARE = {"COMPARE_EQUAL": "=", "COMPARE_NOTEQUAL": "<>", "COMPARE_LESSTHAN": "<", "COMPARE_GREATERTHAN": ">",
            "COMPARE_LESSTHANOREQUALTO": "<=", "COMPARE_GREATERTHANOREQUALTO": ">="}
_OTHERS = {"COMPARE_DISTINCT_FROM", "COMPARE_NOT_DISTINCT_FROM", "COMPARE_IN", "OPERATOR_NOT", "OPERATOR_IS_NULL", "OPERATOR_IS_NOT_NULL", "OPERATOR_COALESCE"}
_FUNCTION = ("qname", "return_type", "arguments", "has_serialize", "positional_arguments", "is_operator")


def _bind(e: dict, env: list):
    """An expression of the plan. `env` is what its references stand for."""
    kind = e["type"]
    if kind == "BOUND_REF":
        _only(e, "return_type", "index")
        x = env[e.get("index", 0)]
        if isinstance(x, Hidden):
            raise Unknown(x.why)
        if _type(e["return_type"]) != x.type:
            raise Unknown("a column of another type")
        return x
    if kind == "VALUE_CONSTANT":
        _only(e, "value")
        _only(e["value"], "type", "is_null", "value", what="a constant")
        t = _type(e["value"]["type"])
        return Const(None if e["value"]["is_null"] else _value(e["value"]["value"], t), t)
    if kind == "OPERATOR_CAST":
        _only(e, *_FUNCTION, "function_data")
        if e["function_data"].get("try_cast"):
            raise Unknown("TRY_CAST")
        _only(e["function_data"], "is_default_cast", what="a cast")
        return Call("cast", _type(e["return_type"]), [_bind(x, env) for x in e["children"]])
    if kind == "BOUND_FUNCTION":
        *schema, name = e["qname"]["path"]
        if schema != ["system", "main"]:
            raise Unknown(f"the function {name}")
        if name in ("+", "-", "*") and set(e.get("function_data", ())) <= {"check_overflow", "return_type", "arguments"}:       # of decimals
            _only(e, *_FUNCTION, "function_data")
        else:
            _only(e, *_FUNCTION)
        return Call(name, _type(e["return_type"]), [_bind(x, env) for x in e["children"]])
    if kind == "COMPARE_BETWEEN":
        _only(e, *_FUNCTION, "function_data")
        ends, (x, low, high) = e["function_data"], [_bind(x, env) for x in e["children"]]
        _only(ends, "lower_inclusive", "upper_inclusive", what="BETWEEN")
        return Call("CONJUNCTION_AND", "BOOLEAN", [Call(">=" if ends["lower_inclusive"] else ">", "BOOLEAN", [x, low]),
                                                   Call("<=" if ends["upper_inclusive"] else "<", "BOOLEAN", [x, high])])
    if kind in ("CONJUNCTION_AND", "CONJUNCTION_OR"):       # a chain of thousands is as many levels deep
        parts, todo = [], [e]
        while todo:
            x = todo.pop()
            if x["type"] == kind:
                _only(x, *_FUNCTION)
                todo += reversed(x["children"])
            else:
                parts.append(_bind(x, env))
        return Call(kind, "BOOLEAN", parts)
    if kind in _COMPARE or kind in _OTHERS:
        _only(e, *_FUNCTION)
        return Call(_COMPARE.get(kind, kind), _type(e.get("return_type", {"id": "BOOLEAN"})), [_bind(x, env) for x in e["children"]])
    if kind == "CASE_EXPR":         # conditions and values in turn, and what holds for all other rows
        _only(e, "return_type", "case_checks", "else_expr")
        parts = [_bind(x[name], env) for x in e["case_checks"] for name in ("when_expr", "then_expr") if not _only(x, "when_expr", "then_expr", what="CASE")]
        return Call(kind, _type(e["return_type"]), [*parts, _bind(e["else_expr"], env)])
    raise Unknown(kind)


def _refs(e) -> list[Ref]:
    if isinstance(e, Ref):
        return [e]
    return [x for a in e.args for x in _refs(a)] if isinstance(e, Call) else []


def _placed(e, places: dict):
    """The expression with places[side] for each side."""
    return e._replace(side=places[e.side]) if isinstance(e, Ref) else e._replace(args=[_placed(a, places) for a in e.args]) if isinstance(e, Call) else e


# Operations that may have a value although an argument is null
_KEEP_NULLS = ("CASE_EXPR", "OPERATOR_COALESCE", "concat", "greatest", "least")


def _null_with(e) -> bool:
    """Whether an expression is null when all of its columns are."""
    if isinstance(e, Call):
        return e.type != "BOOLEAN" and e.op not in _KEEP_NULLS and any(map(_null_with, e.args))
    return isinstance(e, Ref)


def _size(e) -> int:
    return 1 + sum(map(_size, e.args)) if isinstance(e, Call) else 1


def _has(e, part) -> bool:
    return e == part or isinstance(e, Call) and any(_has(a, part) for a in e.args)


def _sign_matters(e) -> bool:
    """Whether an expression on groups may differ for 0.0 and -0.0. They are one group, and barrow's key is 0.0 then, but DuckDB's is the first."""
    if not isinstance(e, Call):
        return False
    compares = e.op in _TURNED or e.op.startswith(("COMPARE_", "OPERATOR_IS_"))
    keys = [x for x in (_column(a) if compares else a for a in e.args) if isinstance(x, Ref) and x.side == "k" and x.type in _FLOATS]
    return bool(keys) and not compares or any(_sign_matters(a) for a in e.args if not (compares and _column(a) is not None))


class _Interval(timedelta):
    """A constant of type INTERVAL. DuckDB keeps days and time apart: a day may have 23 hours where the clocks change."""

    def __new__(cls, days: int, micros: int):
        new = super().__new__(cls, days, microseconds=micros)
        new.parts = days, micros
        return new

    def __eq__(self, other): return self.parts == other.parts if isinstance(other, _Interval) else super().__eq__(other)
    __hash__ = timedelta.__hash__


_INTS = {f"{'U' * (not low)}{name}": (-low << bits - 1, (1 << bits - low) - 1)
         for name, bits in (("TINYINT", 8), ("SMALLINT", 16), ("INTEGER", 32), ("BIGINT", 64), ("HUGEINT", 128)) for low in (0, 1)}
_FLOATS = {"FLOAT": 24, "DOUBLE": 53}       # the bits of the integers that they hold exactly
_EPOCH = datetime(1970, 1, 1)


def _decimal(t: str) -> tuple[int, int] | None:
    """The digits before and after the point."""
    if t in _INTS:
        return len(str(_INTS[t][1])), 0
    if t.startswith("DECIMAL("):
        width, scale = map(int, t[8:-1].split(","))
        return width - scale, scale


def _value(v, t: str):
    """A constant of the plan."""
    if isinstance(v, dict) and set(v) == {"upper", "lower"} and _decimal(t):       # 128 bits
        v = (v["upper"] << 64) + v["lower"]
    if t in _INTS and type(v) is int or t == "BOOLEAN" and type(v) is bool or t == "VARCHAR" and type(v) is str:
        return v
    if t in _FLOATS and type(v) in (int, float):
        return float(v)
    if type(v) is int and t.startswith("DECIMAL("):
        return Decimal(f"{v}e-{_decimal(t)[1]}")
    if type(v) is int and t in ("DATE", "TIMESTAMP", "TIMESTAMP WITH TIME ZONE"):
        try:
            if t == "DATE":
                return _EPOCH.date() + timedelta(v)
            return _EPOCH.replace(tzinfo=None if t == "TIMESTAMP" else timezone.utc) + timedelta(microseconds=v)
        except OverflowError:
            raise Unknown("a time outside of the years 1 to 9999") from None
    if t == "INTERVAL" and isinstance(v, dict) and set(v) <= {"days", "micros"}:        # those with months are not all of one length
        return _Interval(v.get("days", 0), v.get("micros", 0))
    raise Unknown(f"a constant of type {t}")


def _keeps(a: str, b: str) -> bool:
    """Whether a cast from type `a` to `b` keeps every value, and so the order too."""
    if a in _INTS and b in _INTS:
        return _INTS[b][0] <= _INTS[a][0] and _INTS[a][1] <= _INTS[b][1]
    if b in _FLOATS:
        return a in _INTS and _INTS[a][1] < 1 << _FLOATS[b] or a == "FLOAT"
    if b.startswith("DECIMAL(") and _decimal(a):
        return all(x <= y for x, y in zip(_decimal(a), _decimal(b)))
    return a == b or (a, b) == ("DATE", "TIMESTAMP")


def _column(e, kind: type = Ref) -> Any:
    """The column that an expression is, apart from casts that keep its values, or None."""
    if isinstance(e, Call) and e.op == "cast":
        x = _column(e.args[0], kind)
        return x if x is not None and _keeps(x.type, e.type) else None
    return e if isinstance(e, kind) else None


# ---- conditions ----

_TURNED = {"<": ">", ">": "<", "<=": ">=", ">=": "<=", "=": "=", "<>": "<>"}


def _named(x: Ref) -> Any:
    """The column as a query has it."""
    return x.side[x.name] if isinstance(x.side, Join) else Column(x.name)


def _condition(e) -> Condition:
    """A condition that is true, false and null for the same rows."""
    if isinstance(e, Ref) and e.type == "BOOLEAN":
        return _named(e) == True            # noqa: E712
    if isinstance(e, Mark):
        raise Unknown("IN (SELECT ...) or EXISTS inside of an expression")
    if not isinstance(e, Call):
        raise Unknown("a constant condition" if isinstance(e, Const) else "a subquery that uses columns of the query around it in a calculation")
    op, args = e.op, e.args
    if op in ("CONJUNCTION_AND", "CONJUNCTION_OR"):
        return (all_of if op == "CONJUNCTION_AND" else any_of)([_condition(a) for a in args])
    if op == "OPERATOR_NOT":
        return ~_condition(args[0])
    if op in _TURNED and isinstance(args[0], Const):        # 5 < x
        op, args = _TURNED[op], args[::-1]
    x = _column(args[0])
    if x is None or not all(isinstance(a, Const) for a in args[1:]):
        return _comparison(op, args)
    c, values = _named(x), [a.value for a in args[1:]]
    if op == "OPERATOR_IS_NULL":
        return c.is_null()
    if op == "OPERATOR_IS_NOT_NULL":
        return c.not_null()
    if None in values:
        raise Unknown("a comparison with NULL")
    if op == "COMPARE_IN":
        return c.isin(values)
    if len(values) != 1:
        raise Unknown(_shown(op))
    value, = values
    if op == "COMPARE_DISTINCT_FROM":
        return _compare(x, "<>", value) | c.is_null()
    if op == "COMPARE_NOT_DISTINCT_FROM":
        return _compare(x, "=", value) & c.not_null()
    if op in _TURNED:
        return _compare(x, op, value)
    if op in ("contains", "prefix", "starts_with") and x.type == "VARCHAR":
        return c.contains(value) if op == "contains" else c.startswith(value)
    raise Unknown(_shown(op))


_WAYS = {"<": _lib.OP_LT, ">": _lib.OP_GT, "<=": _lib.OP_LE, ">=": _lib.OP_GE, "=": _lib.OP_EQ, "<>": _lib.OP_NE}


def _comparison(op: str, args: list) -> Condition:
    """The same for a test of two columns, or of a value that is calculated."""
    if op in ("OPERATOR_IS_NULL", "OPERATOR_IS_NOT_NULL"):
        x = _calculated(args[0])
        if not isinstance(x, Expr):
            raise Unknown("a constant condition")
        if any(step == _lib.X_IF for step, _ in x.steps) and expr._may_fail(x.steps):       # it would have the value several times
            raise Unknown("IS NULL of a CASE with arithmetic")
        return x.is_null() if op == "OPERATOR_IS_NULL" else x.not_null()
    if op == "COMPARE_IN":
        if len(args) - 1 > _MOST_COMPARISONS and _column(args[0]) is None:
            raise Unknown(f"a calculated value that is compared with more than {_MOST_COMPARISONS} others")
        return any_of([_condition(Call("=", "BOOLEAN", [args[0], a])) for a in args[1:]])
    if op not in _WAYS:
        raise Unknown(f"{_shown(op)} of an expression")
    if any(isinstance(a, Const) and a.value is None for a in args):
        raise Unknown("a comparison with NULL")
    a, b = map(_calculated, args)
    if not isinstance(a, Expr):
        if not isinstance(b, Expr):
            raise Unknown("a constant condition")
        op, a, b = _TURNED[op], b, a
    return expr.compared(_WAYS[op], a, b, nan_is_largest=any(x.type in _FLOATS for x in args))


def _compare(x: Ref, op: str, value) -> Condition:
    c = _named(x)
    if x.type == "BOOLEAN" and op not in ("=", "<>"):
        raise Unknown("the order of booleans")
    if x.type in _FLOATS and op in (">", ">="):     # in DuckDB NaN is the largest number, and here it satisfies no comparison
        return ~(c <= value) if op == ">" else ~(c < value)
    return {"=": c.__eq__, "<>": c.__ne__, "<": c.__lt__, "<=": c.__le__, ">": c.__gt__, ">=": c.__ge__}[op](value)


def _without(e, side: int) -> set:
    """What a condition can be, of True, False and None for null, when all columns of this table are null."""
    def null(e) -> bool:
        if isinstance(e, Call):
            return e.type != "BOOLEAN" and e.op not in _KEEP_NULLS and any(map(null, e.args))
        return isinstance(e, Ref) and e.side == side

    if not isinstance(e, Call):
        return {None} if null(e) else {True, False, None}
    op, args = e.op, e.args
    if op == "OPERATOR_NOT":
        return {None if x is None else not x for x in _without(args[0], side)}
    if op in ("CONJUNCTION_AND", "CONJUNCTION_OR"):
        strong, found = op == "CONJUNCTION_OR", {op == "CONJUNCTION_AND"}
        for a in args:
            found = {strong if strong in (x, y) else None if None in (x, y) else not strong for x in found for y in _without(a, side)}
        return found
    if op in ("OPERATOR_IS_NULL", "OPERATOR_IS_NOT_NULL"):
        return {op == "OPERATOR_IS_NULL"} if null(args[0]) else {True, False}
    if op in _WAYS or op in ("contains", "prefix", "starts_with"):
        return {None} if any(map(null, args)) else {True, False, None}
    if op == "COMPARE_IN" and null(args[0]):
        return {None}
    return {True, False, None}


def _parts(c: Condition) -> list[Condition]:
    """The conditions that all have to hold for this one."""
    *steps, (name, op, n) = c.steps
    if name is not None or op != _lib.OP_AND:
        return [c]
    begins: list[int] = []                      # of the conditions so far
    for i, (name, _, count) in enumerate(steps):
        first = i
        if name is None:
            first = begins[-count]
            del begins[-count:]
        begins.append(first)
    return [Condition(tuple(steps[i:k])) for i, k in zip(begins, [*begins[1:], len(steps)])]


def _refused(file: File, where: Condition | None, select=expr.count(), **more) -> str | None:
    """Why the engine does not take a query, if so. No row is read."""
    never = Column(file.column_names[0]).isin([])
    try:
        file.query(select, where=never if where is None or _levels(where) == _lib.MAX_NESTED else where & never, **more)
    except (BarrowError, TypeError, ValueError, OverflowError, RecursionError) as why:
        return str(why)
    return None


def _cannot_fail(c: Condition) -> bool:
    """Whether it has no calculation, which might be an error for some row."""
    return all(step in (_lib.X_COL, _lib.X_CMP) for name, _, _ in c.steps if isinstance(name, expr.Compared) for step, _ in name.steps)


def _levels(c: Condition) -> int:
    """How deep AND and OR are nested in it, as the engine counts it: a NOT is no level."""
    levels = []
    for name, op, n in c.steps:
        inner = [levels.pop() for _ in range(n)] if name is None else []
        levels.append(max(inner, default=0) + (name is None and op != _lib.OP_NOT))
    return levels[0]


def _shown(op: str) -> str:
    """An operation for a message."""
    return {"CASE_EXPR": "CASE", "~~": "LIKE with a pattern inside the text", "~~*": "ILIKE", "suffix": "LIKE that tests the end of the text"}.get(op, op.split("_", 1)[1].replace("_", " ") if op.isupper() else op)


# ---- aggregates ----

def _aggregate(a: Call) -> expr.Agg:
    """An aggregate of File.query that gives the same number."""
    if not a.args:
        return expr.count()
    e, = a.args
    if a.op == "count" and isinstance(e, Const) and e.value is not None:
        return expr.count()
    if a.op in ("sum", "avg", "median") and e.type not in _INTS and e.type not in _FLOATS and not e.type.startswith("DECIMAL("):
        raise Unknown(f"{a.op} of {e.type}")
    if a.op == "median" and e.type.startswith("DECIMAL("):
        raise Unknown("median of DECIMAL")
    if not _refs(e):
        raise Unknown(f"{a.op} of a constant")
    make = {"count": expr.count, "count_distinct": expr.count_distinct, "sum": expr.sum, "avg": expr.avg, "median": expr.median, "min": expr.min, "max": expr.max}[a.op]
    return make(_calculated(e))


# ---- values that are calculated for each row ----

_DAYS = {x for x in _ARROW if x not in _INTS}           # what a date part can be taken of
_PARTS = {"dayofmonth": "day", "weekofyear": "week", "isodow": "isoweekday",
          **{x: x for x in ("year", "quarter", "month", "week", "day", "dayofyear", "isoyear", "hour", "minute", "second")}}
_LENGTHS = {"strlen": "byte_length", **dict.fromkeys(("length", "len", "char_length", "character_length"), "length")}
_OTHER_UNITS = {"TIME": pa.time64("us"), "TIMESTAMP WITH TIME ZONE": pa.timestamp("us", "UTC"), "TIMESTAMPTZ_NS": pa.timestamp("ns", "UTC")}
_SECOND = {"TIMESTAMP_S": 1, "TIMESTAMP_MS": 10**3, "TIMESTAMP": 10**6, "TIMESTAMP_NS": 10**9}
_BUCKETS = datetime(2000, 1, 3) - _EPOCH                # time_bucket counts from this Monday


def _calculated(e) -> Any:
    """The Expr with the same value for each row, or a constant. Where DuckDB has an error, such as 200 + 100 in a TINYINT, barrow has one too."""
    if isinstance(e, Hidden):
        raise Unknown(e.why)
    if isinstance(e, Const):
        return e.value
    if isinstance(e, Ref):
        return _named(e)
    if not isinstance(e, Call):
        raise Unknown("a subquery that uses columns of the query around it in a calculation")
    op, t, args, types = e.op, e.type, e.args, [a.type for a in e.args]
    if op == "cast":
        return _cast(args[0], t)
    if op in ("CASE_EXPR", "OPERATOR_COALESCE"):
        def value(e):               # the columns may have several units
            x = _cast(e, t)
            return x.cast(_OTHER_UNITS[t]) if t in _OTHER_UNITS and isinstance(x, Expr) else x

        if op == "CASE_EXPR":
            given = [(_condition(c), x) for c, x in zip(args[:-1:2], args[1:-1:2])]
            texts = sum(any(x.type == "VARCHAR" for x in _refs(c)) and any(isinstance(name, expr.Compared) for name, _, _ in done.steps) for c, (done, _) in zip(args[:-1:2], given))
            if texts > _MOST_CASES:
                raise Unknown(f"CASE with more than {_MOST_CASES} conditions on values that are calculated from text")
        else:
            given = [(_present(x), x) for x in args[:-1]]
        return expr.When(tuple(case for c, x in given for case in when(c, value(x)).cases)).otherwise(value(args[-1]))
    if t == "BOOLEAN":
        return as_value(_condition(e))
    if op in ("+", "-", "*", "/", "//", "%"):
        return _arithmetic(op, t, args, types)
    if op in _LENGTHS and types == ["VARCHAR"]:
        return getattr(_calculated(args[0]), _LENGTHS[op])()
    if op == "epoch_ms" and types[0] in ("TIMESTAMP", "DATE"):          # this one rounds, and the others round down
        return _cast(args[0], "TIMESTAMP_MS").cast("int64")
    if op in ("epoch_us", "epoch_ns", "epoch") and types[0] in ("TIMESTAMP", "TIMESTAMP_NS", "DATE"):
        x = _calculated(args[0]).cast("timestamp[ns]" if op == "epoch_ns" else "timestamp[us]").cast("int64")
        return x.cast("float64") / 1e6 if op == "epoch" else x
    if op == "epoch_ms" and types == ["BIGINT"]:
        return (_calculated(args[0]) * 1000).cast("timestamp[us]")
    if op == "time_bucket" and len(args) == 2 and isinstance(args[0], Const) and types[1] in ("DATE", "TIMESTAMP") and args[0].value > timedelta():
        size, begin = (x // timedelta(microseconds=1) for x in (args[0].value, _BUCKETS))
        return ((_cast(args[1], "TIMESTAMP").cast("int64") - begin) // size * size + begin).cast("timestamp[us]").cast(_ARROW[t])
    x = args[-1] if args else None
    if isinstance(x, Call) and x.op == "cast" and x.args[0].type == "DATE":         # a date has the parts of its midnight
        x = x.args[0]
    if op == "date_trunc" and isinstance(args[0], Const) and args[0].value in expr.UNITS and x.type in _DAYS and t in _DAYS:
        return _calculated(x).trunc(args[0].value).cast(_ARROW[t])
    if len(args) == 1 and (x.type in _DAYS or x.type == "TIME" and op in ("hour", "minute", "second")):
        if op in _PARTS:
            return getattr(_calculated(x), _PARTS[op])()
        if op in ("dayofweek", "weekday"):                  # 0 is Sunday
            return _calculated(x).isoweekday() % 7
    raise Unknown(f"the function {op}" if op.islower() else _shown(op))


def _cast(e, t: str) -> Any:
    """The value in another type. That of a column may change even if DuckDB gives it the same name: TIMESTAMP stands for seconds in a file too."""
    x, given = _calculated(e), e.type
    if isinstance(e, Const) and given == t or x is None:
        return x
    if given in _DAYS and t in _DAYS:
        coarser = _SECOND[given] // _SECOND[t] if "DATE" not in (given, t) else 1000 if given == "TIMESTAMP_NS" else 1
        if coarser == 10**9:                # DuckDB does not have this cast
            raise Unknown(f"a cast of {given} to {t}")
        if coarser > 1:                     # DuckDB rounds to the nearest, and a half away from 0
            x = x.cast(_ARROW[given]).cast("int64")
            x = x._then(_lib.X_IDIV, (coarser, 1)) + x._then(_lib.X_MOD, (coarser, 1))._then(_lib.X_IDIV, (coarser // 2, 1))
            x = x.cast("timestamp[us]" if t == "DATE" else _ARROW[t])
        return x.cast(_ARROW[t])
    if given == t:
        return x
    if t == "DOUBLE" and given in _INTS:                    # what is below the cast stays exact
        return x.cast("float64") if isinstance(e, Ref) else x.cast("int64").cast("float64")
    if t == "DOUBLE" and (given == "FLOAT" or isinstance(e, Ref) and _decimal(given) and sum(_decimal(given)) <= 15):
        return x.cast("float64")
    if t in _INTS and given in _INTS or t.startswith("DECIMAL(") and _decimal(given):
        if _keeps(given, t):
            return x
        if t in _ARROW:
            return x.cast(_ARROW[t])
    if given == "BOOLEAN" and t in _INTS and t in _ARROW:
        return x.cast(_ARROW[t])
    raise Unknown(f"a cast of {given} to {t}")


def _arithmetic(op: str, t: str, args: list, types: list[str]) -> Any:
    if t in _INTS and set(types) <= set(_INTS):
        if op in ("//", "%"):               # DuckDB rounds toward 0, and gives NULL for a division by 0
            x, n = args
            if not isinstance(n, Const) or n.value is None or not 0 < n.value < 1 << 63:
                raise Unknown("a division by something other than a positive constant")
            return _calculated(x)._then(_lib.X_IDIV if op == "//" else _lib.X_MOD, (n.value, 1))
        if t in ("UBIGINT", "UHUGEINT"):
            raise Unknown(f"arithmetic on {t}")
        x = _joined(op, [_calculated(a) for a in args])
        return x if t in ("BIGINT", "HUGEINT") else x.cast(_ARROW[t])         # both need no more than int64, or it is an error here
    if t.startswith("DECIMAL(") and op in ("+", "-", "*"):
        return _joined(op, [_calculated(a) for a in args])
    if t == "DOUBLE" and op != "//" and op != "%":
        return _joined(op, [_calculated(a) if isinstance(a, Const) else _cast(a, t).cast("float64") for a in args])
    if len(args) == 2:                      # DATE + INTEGER, DATE - DATE, TIMESTAMP - INTERVAL
        (a, b), (left, right) = args, types
        if left == "DATE" and op in ("+", "-") and (right in ("INTEGER", "BIGINT") and t == "DATE" or right == "DATE" and op == "-" and t == "BIGINT"):
            a, b = (_as_integer(x) for x in args)
            x = _joined(op, [a, b])
            return x.cast("date32") if t == "DATE" else x
        if left == t == "TIMESTAMP" and right == "INTERVAL" and op in ("+", "-") and isinstance(b, Const):
            return _joined(op, [_as_integer(a), b.value // timedelta(microseconds=1)]).cast("timestamp[us]")
    raise Unknown(f"{op} on {' and '.join(types)}")


def _as_integer(e) -> Any:
    """What is stored for a date or a time."""
    x = _calculated(e)
    if isinstance(e, Const):
        return x if type(x) is int else (x - _EPOCH.date()).days
    return x.cast("timestamp[us]").cast("int64") if e.type == "TIMESTAMP" else x.cast("int64")


def _joined(op: str, args: list) -> Expr:
    a, *b = args
    if not b:
        return -a if op == "-" else a
    b, = b
    return a + b if op == "+" else a - b if op == "-" else a * b if op == "*" else a / b


def _present(e) -> Condition:
    """That an expression is not null."""
    if isinstance(e, Call) and e.op in ("CASE_EXPR", "OPERATOR_COALESCE") or isinstance(e, Call) and e.type == "BOOLEAN":
        raise Unknown(f"coalesce of {_shown(e.op)}")
    if isinstance(e, Call):         # all other operations are null when one of their arguments is
        some = [_present(a) for a in e.args if not isinstance(a, Const)]
        return all_of(some)
    if isinstance(e, Ref):
        return _named(e).not_null()
    raise Unknown("coalesce of a constant")


# ---- SQL for what DuckDB does with the groups ----

# Functions that always give the same for the same arguments
_SAFE = set("""round floor ceil ceiling abs trunc sqrt cbrt ln log log2 log10 exp pow power sign greatest least
               upper lower length len strlen char_length character_length concat substring substr left right trim ltrim rtrim replace reverse lpad rpad instr strpos md5
               contains prefix suffix starts_with regexp_extract regexp_replace regexp_matches regexp_full_match
               year month day hour minute second quarter week dayofweek weekday isodow dayofyear dayofmonth weekofyear isoyear yearweek decade century
               millisecond microsecond epoch epoch_ms epoch_us epoch_ns dayname monthname date_trunc time_bucket strftime""".split())


def _text(e) -> str:
    """An expression on groups as SQL. Each step gets the type that it has in the plan."""
    if isinstance(e, Hidden):
        raise Unknown(e.why)
    if isinstance(e, Ref):
        return f"{e.side}{e.name}"
    if isinstance(e, Const):
        if e.value is None:
            return f"NULL::{e.type}"
        if e.type == "INTERVAL":
            return f"INTERVAL '{e.value.parts[0]} days {e.value.parts[1]} microseconds'"
        return f"({e.value})" if e.type == "INTEGER" else f"'{str(e.value).replace("'", "''")}'::{e.type}"
    op, args = e.op, [_text(a) for a in e.args]
    match op, args:
        case "cast", [x]: text = x
        case "OPERATOR_NOT", [x]: text = f"NOT {x}"
        case "OPERATOR_IS_NULL", [x]: text = f"{x} IS NULL"
        case "OPERATOR_IS_NOT_NULL", [x]: text = f"{x} IS NOT NULL"
        case "COMPARE_DISTINCT_FROM", [x, y]: text = f"{x} IS DISTINCT FROM {y}"
        case "COMPARE_NOT_DISTINCT_FROM", [x, y]: text = f"{x} IS NOT DISTINCT FROM {y}"
        case "COMPARE_IN", [x, *some]: text = f"{x} IN ({', '.join(some)})"
        case "CASE_EXPR", _: text = f"CASE {' '.join(f'WHEN {a} THEN {b}' for a, b in zip(args[:-1:2], args[1:-1:2]))} ELSE {args[-1]} END"
        case "OPERATOR_COALESCE", _: text = f"coalesce({', '.join(args)})"
        case ("CONJUNCTION_AND" | "CONJUNCTION_OR"), _: text = f" {op[12:]} ".join(args)
        case ("+" | "-"), [x]: text = op + x
        case ("~~" | "~~*"), [x, y]: text = f"{x} {'LIKE' if op == '~~' else 'ILIKE'} {y}"
        case ("+" | "-" | "*" | "/" | "//" | "%" | "||" | "&" | "|" | "<<" | ">>" | "=" | "<>" | "<" | ">" | "<=" | ">="), [x, y]: text = f"{x} {op} {y}"
        case _ if op in _SAFE: text = f"{op}({', '.join(args)})"
        case _: raise Unknown(f"the function {op}")
    return f"CAST(({text}) AS {e.type})"


# ---- the plan ----

@dataclass
class _Sorted:
    """An order, and how many rows are left in it."""
    orders: list[tuple[Any, bool, str]] = field(default_factory=list, kw_only=True)     # expression, descending, "FIRST" or "LAST" for nulls
    limit: int | None = field(default=None, kw_only=True)
    offset: int = field(default=0, kw_only=True)

    @property
    def cut(self) -> bool:
        return self.limit is not None or self.offset > 0


@dataclass(eq=False)
class Edge:
    """Two tables that are joined on a.x = b.y, or on several such pairs. All edges together are a tree.

    `kind` is as in Join, and "mark" for IN and EXISTS as long as nothing says what the answer does to the row. Only an inner one
    means the same in both directions. The others have on their right side the tables `below`: b and what was joined to it."""
    kind: str
    pairs: list[tuple[Ref, Ref]]                # the first of each is of table a, and the second of table b
    below: frozenset[int] = frozenset()

    @property
    def a(self) -> int: return self.pairs[0][0].side
    @property
    def b(self) -> int: return self.pairs[0][1].side


@dataclass
class Rows(_Sorted):
    """Rows of a table, or of several that are joined.

    `where` has a condition for each table, and it holds before this table is joined to another. In SQL a WHERE comes after LEFT JOIN. That
    is the same if the condition is not true for nulls: then rows without a match go, and the join is an inner one. For example

        FROM t LEFT JOIN z ON t.k = z.k WHERE z.name = 'x'        is        FROM t JOIN (FROM z WHERE name = 'x') z ON t.k = z.k"""
    tables: dict[int, str]
    cols: list                                  # expressions on the columns of the files
    edges: list[Edge] = field(default_factory=list)
    where: dict[int, Condition] = field(default_factory=dict)
    checks: list = field(default_factory=list)  # expressions that must be true after the joins: on several tables, or for rows without a match
    rest: str | None = None                     # what a part of the WHERE is, if neither `where` nor `checks` has it
    # In a subquery that uses columns of the query around it: for each of them, the one of a table here that equals it
    outer: dict[Ref, Ref | None] = field(default_factory=dict)

    def linked(self, side: int) -> set[int]:
        """The tables that edges connect with this one."""
        found, todo = {side}, [side]
        while todo:
            x = todo.pop()
            more = {s for e in self.edges for s in (e.a, e.b) if x in (e.a, e.b)} - found
            found |= more
            todo += more
        return found

    def may_miss(self, side: int) -> list[Edge]:
        """The joins that give rows where all columns of this table are null, because there was no match."""
        return [e for e in self.edges if e.kind == "left" and side in e.below]

    def must_have(self, side: int) -> None:
        """Something drops the rows where the columns of this table are null, so the joins that make such rows are inner ones."""
        for e in self.may_miss(side):
            e.kind = "inner"
            self.must_have(e.a)

    def decide(self, kind: str, a: int, b: int) -> None:
        """What a join of these two tables does to the joins before it."""
        if kind in ("anti", "not in") and self.may_miss(a) or kind == "not in" and self.may_miss(b):
            raise Unknown(f"{'NOT IN (SELECT ...)' if kind == 'not in' else 'an anti join'} on a column that a LEFT JOIN may leave null")
        if kind in ("inner", "semi"):
            self.must_have(a)
        if kind != "not in":
            self.must_have(b)

    def without_match(self, column: Ref) -> bool:
        """WHERE column IS NULL after a LEFT JOIN on this column: only the rows without a match stay. False if it is another column."""
        edge, *more = self.may_miss(column.side)
        if more or column not in [b for _, b in edge.pairs] or self.may_miss(edge.a):
            return False
        self.edges.remove(edge)                 # what was joined to these tables later has no match either
        below = frozenset(self.linked(column.side))
        self.edges.append(edge)
        if any(e.kind == "mark" and e.a in below for e in self.edges) or any(x.side in below for e in self.checks for x in _refs(e)):
            return False
        edge.kind, edge.below = "anti", below
        self.cols = [Hidden("a column that is always null") if any(x.side in below for x in _refs(c)) else c for c in self.cols]
        return True


@dataclass
class Groups(_Sorted):
    """What File.query gives, and what happens to it."""
    rows: Rows
    keys: list                                  # expressions on the columns of the files
    aggs: list[Call]
    cols: list                                  # expressions on the keys and the aggregates, like those that follow
    having: list = field(default_factory=list)
    computed: list[Call] = field(default_factory=list)      # the keys that are made of others
    distinct: Ref | None = None                 # the one aggregate is count(DISTINCT this), and there are no keys: then this is a key
    arguments: dict | None = None
    # DuckDB makes larger groups of these, by a key that barrow cannot calculate: the keys on `keys`, and the aggregates as SQL.
    # Then `cols` and the others are expressions on them.
    larger: tuple[list, list[str]] | None = None


class _Translation:
    """From the nodes of a plan to Rows or Groups. Each method is for the node of that name."""

    def __init__(self, query: _Query):
        self.query, self.count = query, 0           # of the tables that the plan reads
        self.around: dict[int, tuple[Rows, list]] = {}      # queries with a subquery that uses their columns

    def node(self, n: dict) -> Rows | Groups:
        method = getattr(self, n["type"].lower(), None)
        if method is None:
            raise Unknown(n["type"].removeprefix("LOGICAL_").replace("_", " "))
        return method(n, *n.get("children", []))

    def logical_get(self, n) -> Rows:
        _only(n, "table_index", "returned_types", "names", "projection_ids", "qname", "has_serialize", "function_data", "column_indexes", "table_filters_by_projection")
        _only(n["function_data"], "catalog", "schema", "table", "qualified_name", what="a table")
        name = n["function_data"].get("table")
        if n["qname"]["path"] not in (["seq_scan"], ["system", "main", "seq_scan"]) or name not in self.query.tables:
            raise Unknown("a table that is not one of the files")
        side, data = self.count, self.query.tables[name]
        self.count += 1
        cols, types = [], data.schema.types
        for c in n["column_indexes"]:
            _only(c, "index", what="a column")
            i = c.get("index", 0)
            if i >= len(n["names"]):
                cols.append(Hidden("the number of a row"))
            elif (t := types[i]) == pa.date64() or pa.types.is_duration(t):
                # A date64 may have a time of the day, which DuckDB drops. Its durations have months, days and the rest apart.
                cols.append(Hidden(f"a column of type {t}"))
            else:
                cols.append(Ref(side, n["names"][i], _type(n["returned_types"][i])))
        if n.get("projection_ids"):
            cols = [cols[i] for i in n["projection_ids"]]
        return Rows({side: name}, cols, where={} if data.where is None else {side: data.where})

    def logical_comparison_join(self, n, left, right) -> Rows:
        _only(n, "join_type", "conditions", "mark_index", "mark_types", "right_projection_map")
        a, b, turned = self.node(left), self.node(right), n["join_type"] == "RIGHT"
        kind = {"INNER": "inner", "LEFT": "left", "RIGHT": "left", "SEMI": "semi", "ANTI": "anti", "MARK": "mark"}.get(n["join_type"])
        if kind is None:
            raise Unknown(f"a join of type {n['join_type']}")
        if kind in ("semi", "anti", "mark") and isinstance(b, Groups):
            b = self._different_rows(b)
        r, conditions = self._joined(a, b), []
        for c in n["conditions"]:
            _only(c, "left", "right", "comparison", what="a join")
            if "left" not in c or "right" not in c:
                raise Unknown("a condition in ON for the table whose rows all stay")
            conditions.append((_COMPARE.get(c["comparison"], c["comparison"]), _bind(c["left"], a.cols), _bind(c["right"], b.cols)))
        r.cols = a.cols + self._select(b, n.get("right_projection_map")).cols
        if kind == "inner":
            for op, x, y in conditions:
                self._keep(r, Call(op, "BOOLEAN", [x, y]))
            return r
        exists = kind == "mark" and bool(b.outer)
        if exists:                      # each column of the query around it, next to itself
            pairs = [(_column(x), b.outer.get(_column(x))) for _, x, y in conditions if _column(y, Outer) and _column(y, Outer).column == _column(x)]
            exists = all(op == "COMPARE_NOT_DISTINCT_FROM" for op, _, _ in conditions) and {x for x, _ in pairs} == set(b.outer)
            r.outer = a.outer
        else:
            pairs = [(_column(x), _column(y)) for op, x, y in conditions if op == "="]
        if len(pairs) < len(conditions) or any(x is None or y is None for x, y in pairs) or exists != bool(b.outer):
            raise Unknown("a join that is not an inner one, on something other than equal columns")
        if turned:
            a, b, pairs = b, a, [(y, x) for x, y in pairs]
        if b.checks:
            raise Unknown("a condition on several tables below a join that is not an inner one")
        edge = self._link(r, kind, pairs, frozenset(b.tables))
        if kind == "left":              # a constant, for example, must be null without a match, but it would not be here
            r.cols = [c if all(z.side in a.tables for z in _refs(c)) and _refs(c) or _null_with(c) else Hidden("a calculation below a LEFT JOIN") for c in r.cols]
        else:
            r.cols = a.cols + [Mark((edge, "anti" if exists else "not in"), "BOOLEAN")] * (kind == "mark")
        return r

    def logical_any_join(self, n, left, right) -> Rows:
        """ON with something other than comparisons between a column of the one side and one of the other."""
        _only(n, "join_type", "condition", "mark_index", "right_projection_map")
        if n["join_type"] != "INNER":
            raise Unknown("a condition in ON that is not between two columns, for a join that is not an inner one")
        a, b = self.node(left), self.node(right)
        r = self._joined(a, b)
        self._keep(r, _bind(n["condition"], r.cols))
        r.cols = a.cols + self._select(b, n.get("right_projection_map")).cols
        return r

    def _link(self, r: Rows, kind: str, pairs: list[tuple[Ref, Ref]], below: frozenset[int] = frozenset()) -> Edge:
        for a, b in pairs:
            if why := _not_joined(a, b):
                raise Unknown(why)
        edge = Edge(kind, pairs, below)
        if any((a.side, b.side) != (edge.a, edge.b) for a, b in pairs):
            raise Unknown("a join on columns of several tables")
        if kind != "mark":
            r.decide(kind, edge.a, edge.b)
        r.edges.append(edge)
        return edge

    def logical_materialized_cte(self, n, first, then) -> Rows | Groups:
        """EXISTS (SELECT ... FROM z WHERE z.k = t.k). The plan first makes the rows of `t`, and gives them a number. Then `then` has

            t MARK JOIN (z CROSS JOIN (SELECT DISTINCT k FROM t) o WHERE z.k = o.k) ON t.k IS NOT DISTINCT FROM o.k

        Here o.k is Outer, and `_keep` finds which column equals it. For rows with a null in t.k there is no match, as o.k is null too."""
        _only(n, "table_index", "ctename", "column_count")
        if not n["ctename"].startswith("__duckdb_delim"):
            raise Unknown("WITH ... for a query that is used twice, or that is MATERIALIZED")
        r = self.node(first)
        if not isinstance(r, Rows):
            raise Unknown("a subquery that uses columns of groups")
        _unsorted(r, "a subquery that uses columns of")
        self.around[n["table_index"]] = r, r.cols
        return self.node(then)

    def logical_cte_ref(self, n) -> Rows:
        _only(n, "table_index", "cte_index", "chunk_types", "bound_columns")
        r, cols = self.around[n["cte_index"]]
        if r is None:
            raise Unknown("a query that is used twice")
        self.around[n["cte_index"]] = None, cols
        return r

    def _outer(self, n, groups: list[dict]) -> Rows:
        """The different values of some columns of the query around this one."""
        _only(n, "table_index", "cte_index", "chunk_types", "bound_columns")
        x = [_column(_bind(e, self.around[n["cte_index"]][1])) for e in groups]
        if None in x:
            raise Unknown("a subquery that uses a calculated value of the query around it")
        return Rows({}, [Outer(c, _type(e["return_type"])) for c, e in zip(x, groups)], outer=dict.fromkeys(x))

    def _different_rows(self, g: Groups) -> Rows:
        """The rows of groups, for a join that only asks whether there is a match."""
        if g.having or g.larger or not g.keys:
            raise Unknown("a join of groups")
        _unsorted(g, "a join of")
        g.rows.cols = [g.keys[c.name] if isinstance(c, Ref) and c.side == "k" else Hidden("a join on an aggregate") for c in g.cols]
        return g.rows

    def logical_cross_product(self, n, left, right) -> Rows:
        """FROM a, b. A filter above it may say which columns are equal."""
        _only(n)
        return self._joined(self.node(left), self.node(right))

    def _joined(self, a: Rows | Groups, b: Rows | Groups) -> Rows:
        if not (isinstance(a, Rows) and isinstance(b, Rows)):
            raise Unknown("a join of groups")
        _unsorted(a, "a join of")
        _unsorted(b, "a join of")
        if a.outer and b.outer:
            raise Unknown("a subquery that uses columns of several queries around it")
        return Rows(a.tables | b.tables, [*a.cols, *b.cols], [*a.edges, *b.edges], a.where | b.where, [*a.checks, *b.checks], a.rest or b.rest, a.outer or b.outer)

    def logical_filter(self, n, child) -> Rows | Groups:
        _only(n, "expressions", "projection_map")
        r = self.node(child)
        _unsorted(r, "a condition on")
        if isinstance(r, Groups):
            r.having += [_bind(e, r.cols) for e in n["expressions"]]
        else:
            for e in n["expressions"]:
                try:
                    self._keep(r, _bind(e, r.cols))
                except Unknown as why:
                    r.rest = r.rest or str(why)
            for side, c in r.where.items():
                self.query.where[r.tables[side]] = c
        return self._select(r, n.get("projection_map"))

    def _keep(self, r: Rows, e) -> None:
        """Only the rows for which `e` is true."""
        gone = {side for x in r.edges if x.kind == "anti" for side in x.below}
        if any(x.side in gone for x in _refs(e)):
            raise Unknown("a column that is always null")
        no = isinstance(e, Call) and e.op == "OPERATOR_NOT" and isinstance(e.args[0], Mark)
        if no or isinstance(e, Mark):
            edge, otherwise = (e.args[0] if no else e).edge
            if edge.kind != "mark":
                raise Unknown("two conditions on the same subquery")
            kind = otherwise if no else "semi"
            r.decide(kind, edge.a, edge.b)
            edge.kind = kind
            return
        if isinstance(e, Call) and e.op == "CONJUNCTION_AND":
            for a in e.args:
                self._keep(r, a)
            return
        if isinstance(e, Call) and e.op == "=":
            a, b = map(_column, e.args)
            if a is not None and b is not None and a.side != b.side:
                if b.side not in r.linked(a.side):
                    self._link(r, "inner", [(a, b)])
                    return
                r.decide("inner", a.side, b.side)
                edge = next((x for x in r.edges if x.kind == "inner" and {x.a, x.b} == {a.side, b.side}), None)
                if edge and a.type not in _FLOATS and b.type not in _FLOATS:
                    edge.pairs.append((a, b) if a.side == edge.a else (b, a))
                    return
            outer = _column(e.args[0], Outer) or _column(e.args[1], Outer)
            if outer and (a or b) and r.outer.get(outer.column, outer) is None:
                if why := _not_joined(a or b):
                    raise Unknown(why)
                r.must_have((a or b).side)
                r.outer[outer.column] = a or b
                return
        c, sides = _condition(e), {x.side for x in _refs(e)}
        if not sides:
            raise Unknown("a constant condition")
        for side in sides:
            if r.may_miss(side) and True not in _without(e, side):
                r.must_have(side)
        side = min(sides)
        if len(sides) == 1 and not r.may_miss(side):
            r.where[side] = r.where[side] & c if side in r.where else c
        elif not (e.op == "OPERATOR_IS_NULL" and (x := _column(e.args[0])) is not None and r.without_match(x)):
            r.checks.append(e)

    def logical_projection(self, n, child) -> Rows | Groups:
        _only(n, "table_index", "expressions")
        r = self.node(child)
        cols = []
        for e in n["expressions"]:
            try:
                x = _bind(e, r.cols)
                if _size(x) > 1000:         # each step of a chain of subqueries may multiply it
                    raise Unknown("a very long expression")
                cols.append(x)
            except Unknown as why:
                cols.append(Hidden(str(why)))
        r.cols = cols
        return r

    def logical_distinct(self, n, child) -> Groups:
        _only(n, "distinct_type", "distinct_targets")
        r = self.node(child)
        if n["distinct_type"] != "DISTINCT" or [_bind(e, r.cols) for e in n["distinct_targets"]] != r.cols:
            raise Unknown("DISTINCT ON")
        return self._groups(r, r.cols, [])

    def logical_aggregate_and_group_by(self, n, child) -> Groups:
        _only(n, "expressions", "group_index", "aggregate_index", "groupings_index", "groups", "grouping_sets")
        keys = n.get("groups", [])
        if child["type"] == "LOGICAL_CTE_REF" and keys and not n.get("expressions") and not n.get("grouping_sets"):
            return self._outer(child, keys)
        r = self.node(child)
        if n.get("grouping_sets") and n["grouping_sets"] != [list(range(len(keys)))]:
            raise Unknown("GROUPING SETS")
        aggs, distinct = [], None
        for e in n.get("expressions", []):
            *schema, name = e["qname"]["path"]
            if schema != ["system", "main"] or name not in ("count_star", "count", "sum", "avg", "median", "min", "max"):
                raise Unknown(f"the aggregate {name}")
            if name == "median" and (keys or e.get("aggregate_type") != "NON_DISTINCT"):
                raise Unknown("median with GROUP BY" if keys else "median(DISTINCT)")
            if e["type"] != "BOUND_AGGREGATE" or e.get("aggregate_type") not in ("NON_DISTINCT", "DISTINCT"):
                raise Unknown(f"{e['type']} of type {e.get('aggregate_type')}")
            if name == "median":
                _only(e, *_FUNCTION, "aggregate_type", "filter", "function_data")
                fd = e.get("function_data", {})
                qs = fd.get("quantiles", ())
                if (set(fd) > {"quantiles", "order", "desc"} or fd.get("desc")
                        or fd.get("order") not in (None, [0]) or len(qs) != 1 or qs[0].get("is_null")):
                    raise Unknown("median with options")
            else:
                _only(e, *_FUNCTION, "aggregate_type", "filter")
            if e["aggregate_type"] == "DISTINCT" and name not in ("min", "max"):
                if name != "count":
                    raise Unknown(f"{name}(DISTINCT)")
                name = "count_distinct"
            args = [_bind(x, r.cols) for x in e["children"]]
            if e.get("filter"):         # FILTER (WHERE c): the others are null
                x = args[0] if args else Const(1, "INTEGER")
                name, args = "count" if name == "count_star" else name, [Call("CASE_EXPR", x.type, [_bind(e["filter"], r.cols), x, Const(None, x.type)])]
            aggs.append(Call(name, _type(e["return_type"]), args))
        if not keys and len(aggs) == 1 and aggs[0].op == "count_distinct":
            distinct = _column(aggs[0].args[0])
        g = self._groups(r, [_bind(e, r.cols) for e in keys], aggs)
        g.distinct = distinct
        return g

    def _groups(self, r: Rows | Groups, given: list, aggs: list[Call]) -> Groups:
        if isinstance(r, Groups):
            raise Unknown("groups of groups")
        _unsorted(r, "groups of")
        sizes = {side: self.query.tables[name].file.num_rows for side, name in r.tables.items()}
        small = {side for side, n in sizes.items() if n * 10 < max(sizes.values())}
        if any(x.side in small for k in given if isinstance(k, Call) for x in _refs(k)):
            try:
                return self._grouped(r, given, aggs, small)
            except Unknown:
                pass
        return self._grouped(r, given, aggs, set())

    def _grouped(self, r: Rows, given: list, aggs: list[Call], small: set[int]) -> Groups:
        """Groups by columns and by values that barrow calculates for each row. A key that is made of other keys, such as x - 1 next to x,
        is computed later. So is a key that uses a column of a table in `small`: most likely it has fewer rows than the join gives."""
        keys, columns, parts, reason = [], [k for k in given if isinstance(k, Ref)], [], None
        for k in given:
            if isinstance(k, Hidden):
                raise Unknown(k.why)
            if k in keys or isinstance(k, Const) or isinstance(k, Call) and _refs(k) and all(x in columns for x in _refs(k)):
                continue
            if isinstance(k, Call):
                try:
                    if any(x.side in small for x in _refs(k)):
                        raise Unknown("a calculation on columns of the smaller table")
                    _calculated(k)
                except Unknown as why:
                    if not _refs(k):
                        raise
                    parts += _refs(k)
                    reason = reason or str(why)                 # and not `why`: that holds this frame, which has the files
                    continue
            keys.append(k)
        if given and not keys and not parts:
            raise Unknown("groups by a constant")
        keys += [k for k in dict.fromkeys(parts) if k not in keys]

        def later(e):
            if e in keys:
                return Ref("k", keys.index(e), e.type)
            return e if isinstance(e, Const) else Call(e.op, e.type, [later(a) for a in e.args])

        out = [later(k) for k in given]
        if reason:
            self._check_repeated(r, keys, reason)
            if any(_sign_matters(k) for k in out):
                raise Unknown(reason)
            smaller: list[Call] = []
            larger = out, [_of_smaller(a, keys, smaller, later) for a in aggs]
            return Groups(r, keys, smaller, [Ref(x, i, e.type) for x, some in (("k", out), ("a", aggs)) for i, e in enumerate(some)], larger=larger)
        return Groups(r, keys, aggs, [*out, *(Ref("a", i, a.type) for i, a in enumerate(aggs))], computed=[k for k in out if isinstance(k, Call)])

    def _check_repeated(self, r: Rows, keys: list, why: str) -> None:
        """Raise Unknown unless there are far fewer groups by these keys than rows: then it is faster to calculate something for each of them than
        for each row. The encodings in the file tell how many there can be in a row group."""
        files = {side: self.query.tables[name].file for side, name in r.tables.items()}
        main = max(files.values(), key=lambda f: f.num_rows)
        sample = _sample(main)
        whole = {x: _different(files[x.side], x.name) for k in keys for x in _refs(k)}

        def in_group(x: Ref, rg: int) -> float:
            return min(whole[x], _in_row_group(main, x.name, rg)[0]) if files[x.side] is main else whole[x]

        parts = sum(min(rows, _most_groups(keys, lambda x: in_group(x, rg))) for rg, rows in sample) / max(1, sum(rows for _, rows in sample)) * main.num_rows
        if min(parts, _most_groups(keys, whole.__getitem__)) > 0.5 * main.num_rows:
            raise Unknown(why)

    def logical_order_by(self, n, child) -> Rows | Groups:
        _only(n, "orders", "projection_map")
        r = self.node(child)
        _unsorted(r, "another order for")
        for o in n["orders"]:
            _only(o, "type", "null_order", "expression", what="an order")
            down, nulls = {"ASCENDING": False, "DESCENDING": True}[o["type"]], {"NULLS FIRST": "FIRST", "NULLS LAST": "LAST"}[o["null_order"]]
            e = _bind(o["expression"], r.cols)
            if not isinstance(e, Const):        # and in SQL a number would be the place of a column
                r.orders.append((e, down, nulls))
        return self._select(r, n.get("projection_map"))

    def logical_limit(self, n, child) -> Rows | Groups:
        _only(n, "limit_val", "offset_val")
        r = self.node(child)
        if r.cut:
            raise Unknown("a limit of a limit")
        limit, offset = (self._constant(n.get(x)) for x in ("limit_val", "offset_val"))
        r.limit, r.offset = limit, offset or 0
        return r

    def _constant(self, x: dict | None) -> int | None:
        if not x:
            return None
        _only(x, "type", "constant_integer", "constant_percentage", what="a limit")
        if x["type"] == "UNSET":
            return None
        if x["type"] != "CONSTANT_VALUE":
            raise Unknown("a computed limit")
        return x.get("constant_integer", 0)

    def _select(self, r: Rows | Groups, columns: list[int] | None) -> Rows | Groups:
        if columns:
            r.cols = [r.cols[i] for i in columns]
        return r


def _not_joined(*columns: Ref) -> str | None:
    """Why barrow cannot join on these columns, if so."""
    if any(x.type in _FLOATS for x in columns):
        return "a join on floats"
    digits = [_decimal(x.type) for x in columns]
    return f"a join of {' and '.join(x.type for x in columns)}" if None not in digits and len({scale for _, scale in digits}) > 1 else None


def _choose_keys(r: Rows, files: dict[int, File], fact: int) -> None:
    """Which of the equal columns join the tables, and which are only compared for each match. In this query each pair of tables has one:

        FROM orders o, customers c, shops s WHERE o.customer = c.id AND o.shop = s.id AND c.country = s.country

    Two of the three are enough to join. With the countries, each customer would meet all shops of a country. So from the tables that are
    joined, the next step always goes to the table that has the fewest rows for each value."""
    equal = [c for c in r.checks if (p := _equal_columns(c)) and p[0].side != p[1].side]
    if not equal:
        return                                  # there is nothing to choose
    pairs: dict[tuple[int, int], list[tuple[Ref, Ref]]] = {}
    for a, b in [*(p for e in r.edges if e.kind == "inner" for p in e.pairs), *map(_equal_columns, equal)]:
        pairs.setdefault((a.side, b.side), []).append((a, b))
        pairs.setdefault((b.side, a.side), []).append((b, a))
    others, joined, edges, most = [e for e in r.edges if e.kind != "inner"], {fact}, [], 1.0
    while len(joined) < len(files):
        if e := next((e for e in others if e.a in joined and e.b not in joined), None):
            edges.append(e)
            joined.add(e.b)
            continue
        matches, edge = min((_matches(files[b], p) for (a, b), p in pairs.items() if a in joined and b not in joined), key=lambda x: x[0])
        edges.append(edge)
        joined.add(edge.b)
        most *= matches
    if most * files[fact].num_rows > _MOST_COMPARED:
        raise Unknown("equal columns that go round in a circle of tables, and have few different values")
    used = {frozenset((e.a, e.b)) for e in edges}
    r.checks = [c for c in r.checks if c not in equal] + [Call("=", "BOOLEAN", [a, b]) for (x, y), p in pairs.items() if x < y and {x, y} not in used for a, b in p]
    r.edges = edges


def _equal_columns(e) -> tuple[Ref, Ref] | None:
    """The columns x and y when the condition is x = y, and a join can be on them."""
    a, b = map(_column, e.args) if isinstance(e, Call) and e.op == "=" else (None, None)
    return None if a is None or b is None or _not_joined(a, b) else (a, b)


def _matches(file: File, pairs: list[tuple[Ref, Ref]]) -> tuple[float, Edge]:
    """About how many rows of `file` there are for one key, and the edge with these pairs."""
    keys = math.prod(_different(file, b.name, as_key=True) for _, b in pairs)
    return file.num_rows / max(1, min(file.num_rows, keys)), Edge("inner", pairs)


def _joins_of(r: Rows, files: dict[int, File], fact: int) -> tuple[list[Join], dict[int, Join | None]]:
    """The tree of the tables from `fact` on, and where in it each of them is."""
    places: dict[int, Join | None] = {fact: None}

    def below(side: int) -> list[Join]:
        out = []
        for e in r.edges:
            for x, y, turned in ((e.a, e.b, False), (e.b, e.a, True)):
                if x == side and y not in places:
                    places[y] = None                        # not a second time
                    more = below(y)
                    places[y] = Join(files[y], [(b.name, a.name) if turned else (a.name, b.name) for a, b in e.pairs], r.where.get(y), e.kind, more)
                    out.append(places[y])
        return out

    joins = below(fact)
    del below                       # it holds itself, and so the files
    return joins, places


def _sample(file: File) -> list[tuple[int, int]]:
    """Some row groups, and how many rows they have. With many files, small groups may be next to large ones, so these are the groups
    of rows at equal distances."""
    sizes = [lib.brw_rg_rows(file._handle(), rg) for rg in range(file.num_row_groups)]
    ends = list(accumulate(sizes))
    return [(rg, sizes[rg]) for rg in sorted({bisect_right(ends, i * file.num_rows // 32) for i in range(32)})] if sizes else []


def _in_row_group(file: File, name: str, rg: int) -> tuple[float, int]:
    """About how many different values a column can have in a row group, by its encoding, and a divisor of their distances."""
    found = re.match(r"(?:scale\[(\d+)\]\()?(?:(const)|(?:dict|rle|sparse)\[(\d+)\]|raw(8|16)\b|(?:bitpack<for:|bitplane<)([\d.]+))?", file.describe(name, rg))
    scale, const, count, bits, width = found.groups()
    blocks = math.ceil(lib.brw_rg_rows(file._handle(), rg) / 1024)          # each one has a smallest value of its own
    return 1 if const else int(count) + 1 if count else 2 ** int(bits) if bits else blocks * 2 ** float(width) if width else math.inf, int(scale or 1)


def _different(file: File, name: str, as_key: bool = False) -> float:
    """The same for the whole file. There can be no more values than numbers between the smallest and the largest, which the zone maps tell.
    `as_key`: it should rather be too small than too large."""
    sample = _sample(file)
    found = [_in_row_group(file, name, rg) for rg, _ in sample]
    if not found:
        return 0
    several = sum(n for n, _ in found) / sum(rows for _, rows in sample) * file.num_rows            # values that several row groups have count for each of them
    if as_key and all(4 * n < rows for (n, _), (_, rows) in zip(found, sample)):         # values that come often in one row group are mostly in the others as well
        several = max(n for n, _ in found)
    t = file.schema.field(name).type
    if several > (2 if as_key else 256) and (pa.types.is_integer(t) or pa.types.is_temporal(t)):
        low, high = (c[0] for c in file.query([expr.min(name), expr.max(name)]).columns)
        if low.is_valid:
            low, high = (x.as_py() if pa.types.is_integer(t) else x.value for x in (low, high))
            several = min(several, (high - low) // min(d for _, d in found) + 1)
    return float(min(file.num_rows, several))


# Calculated keys that have few values, whatever they are made of
_FEW = {"year": 50, "isoyear": 50, "quarter": 4, "month": 12, "week": 53, "day": 31, "dayofmonth": 31, "weekofyear": 53, "dayofyear": 366, "dayofweek": 7, "weekday": 7, "isodow": 7,
        "hour": 24, "minute": 60, "second": 60, **dict.fromkeys(_LENGTHS, 256)}


def _most_groups(keys: list, of) -> float:
    """About how many groups there can be by these keys. A calculated key adds none to the columns that it is made of: there are as many pairs of
    a city and its length as cities. `of` tells how many different values a column has."""
    made: dict[frozenset, list] = {}
    for k in keys:
        if isinstance(k, Ref) or not all(x in keys for x in _refs(k)):
            made.setdefault(frozenset(_refs(k)), []).append(k)
    return math.prod(min(math.prod(_most_values(k, of) for k in some), math.prod(map(of, columns))) for columns, some in made.items())


def _most_values(e, of) -> float:
    """About how many different values a key can have. `of` tells it for a column."""
    if not isinstance(e, Call):
        return of(e) if isinstance(e, Ref) else 1
    if e.type == "BOOLEAN":
        return 3
    if e.op == "CASE_EXPR":
        return sum(_most_values(x, of) for x in {str(x): x for x in (*e.args[1:-1:2], e.args[-1])}.values())
    most = math.prod(of(x) for x in set(_refs(e)))
    if e.op == "%" and isinstance(e.args[1], Const) and e.args[1].value:
        return min(most, 2 * abs(e.args[1].value))
    if e.op == "date_trunc" and isinstance(e.args[0], Const) and e.args[0].value in ("year", "quarter", "month", "week", "day"):
        return min(most, 3660)
    return min(most, _FEW.get(e.op, math.inf))


def _of_smaller(a: Call, keys: list, smaller: list[Call], later) -> str:
    """SQL for an aggregate of a larger group. It uses the keys and the aggregates of the smaller ones, and adds to these."""
    def of(op: str, t: str, *args) -> str:
        x = Call(op, t, [*args])
        if x not in smaller:
            smaller.append(x)
        return f"a{smaller.index(x)}"

    e = a.args[0] if a.args else None
    if e is None or isinstance(e, Const) and e.value is not None and a.op == "count":
        text = f"sum({of('count_star', 'BIGINT')})"
    elif _refs(e) and all(x in keys for x in _refs(e)) and (a.op not in ("sum", "avg") or e.type in _INTS) and not _sign_matters(later(e)):
        # it is the same for all rows of a smaller one
        x = _text(later(e))
        if a.op in ("min", "max"):
            text = f"{a.op}({x})"
        elif a.op == "count_distinct":
            text = f"count(DISTINCT {x})"
        else:
            n = of("count_star", "BIGINT")
            count, total = f"sum({n}) FILTER (WHERE {x} IS NOT NULL)", f"sum({x}::HUGEINT * {n})"
            text = f"coalesce({count}, 0)" if a.op == "count" else total if a.op == "sum" else f"{total}::DOUBLE / {count}"
    elif a.op == "count_distinct" or a.op == "avg" and _decimal(e.type) and e.type not in _INTS:
        raise Unknown(f"{'count(DISTINCT)' if a.op == 'count_distinct' else a.op} by a key that DuckDB calculates")
    elif a.op == "avg":
        text = f"sum({of('sum', 'HUGEINT' if e.type in _INTS else 'DOUBLE', e)})::DOUBLE / sum({of('count', 'BIGINT', e)})"
    else:
        text = f"{'sum' if a.op == 'count' else a.op}({of(a.op, a.type, e)})"
    return f"({text})::{a.type}"


def _unsorted(r: Rows | Groups, what: str) -> None:
    if r.orders or r.cut:
        raise Unknown(f"{what} sorted or limited {'rows' if isinstance(r, Rows) else 'groups'}")


def _native_order(g: Groups) -> bool:
    """Whether File.query sorts and limits the groups. It can when nothing changes them before, and when the order has no expressions."""
    return not g.having and not g.larger and all(isinstance(e, Ref) for e, *_ in g.orders)


def _folded(name: str) -> bytes:
    """What DuckDB takes for the same name. É and é are two names to it."""
    return name.encode().lower()


def _quoted(name: str) -> str:
    return '"' + name.replace('"', '""') + '"'
