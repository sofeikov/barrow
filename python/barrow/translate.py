"""SQL over barrow files. DuckDB reads the text, and barrow answers what it can.

DuckDB binds and simplifies the query over empty tables with the columns of the files, and gives its plan as JSON. If
File.query, File.scan or File.top can do that plan, barrow does it. DuckDB may still do what is above the groups, such
as HAVING. If not, DuckDB answers the query over bw.dataset.

What this module does not know raises Unknown, and the query goes to DuckDB. This holds for each function, type and
field of the plan. The plan leaves out fields that have their default value, so a new field of a later DuckDB is noticed.
"""

import ctypes
import json
import os
from collections import Counter
from collections.abc import Iterator
from contextlib import contextmanager
from dataclasses import dataclass, field
from datetime import datetime, timedelta, timezone
from decimal import Decimal
from typing import Any, NamedTuple

import duckdb
import pyarrow as pa

from . import _lib, expr
from ._lib import BarrowError
from .duckdb import Dataset
from .duckdb import _shown as _shown_type
from .expr import Column, Condition, Expr, Join, all_of, any_of
from .file import File, _distinct, open


# File.top sorts its result on one thread. With more rows, DuckDB is faster on several.
_MOST_SORTED = 100_000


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
        self.reads: Counter = Counter()             # how often it reads each table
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
            if isinstance(x, (str, os.PathLike)):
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
            plan = self._plan()
            self.reads.update(x.get("function_data", {}).get("table") for x in _dicts(plan) if x.get("type") == "LOGICAL_GET")
            self.answer = _Translation(self).node(plan)
            if isinstance(self.answer, Rows):
                self._check_rows(self.answer)
            else:
                self._check_groups(self.answer)
                self.answer.arguments = self._arguments(self.answer)
                self.above()
        except (LookupError, TypeError, ValueError, ArithmeticError, AttributeError, RecursionError, duckdb.Error) as why:      # a plan of a form that is not known here
            raise Unknown(f"{type(why).__name__}: {why}") from why

    def run_barrow(self) -> pa.Table:
        self.translate()
        try:
            shape = self.on.plans.sql(self.text).to_arrow_table().schema       # the names and types that DuckDB gives
            columns = self._run_rows(self.answer) if isinstance(self.answer, Rows) else self._run_groups(self.answer)
            return pa.Table.from_arrays([c if c.type == t else c.cast(t) for c, t in zip(columns, shape.types, strict=True)], schema=shape)
        except (BarrowError, TypeError, ValueError, OverflowError, pa.ArrowException, duckdb.Error) as why:     # such as a sum beyond 64 bits
            raise Unknown(str(why)) from why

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
        if len(r.tables) > 1:
            raise Unknown("the rows of a join")
        if not r.cols or not all(isinstance(c, Ref) for c in r.cols):
            raise Unknown("computed columns")
        if any(_column(e) is None for e, _, _ in r.orders):
            raise Unknown("rows that are sorted by a computed column")
        if r.limit is None and (r.orders or r.offset):
            raise Unknown("sorted rows without a limit" if r.orders else "an offset without a limit")
        if r.orders and min(r.limit + r.offset, self.tables[r.tables[0]].file.num_rows) > _MOST_SORTED:
            raise Unknown(f"more than {_MOST_SORTED:,} sorted rows")

    def _run_rows(self, r: "Rows") -> list[pa.ChunkedArray]:
        name, = r.tables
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
        if r.rest or len(r.tables) > 1 and not r.on:
            raise Unknown(r.rest or "a join without a column on each side that must be equal")
        keys, aggs = (g.keys, g.aggs) if g.distinct is None else ([g.distinct], [])
        if g.limit is not None and not (g.aggs or g.orders or g.having):
            raise Unknown("the first different values")         # DuckDB stops when it has them
        if r.on:            # the key is never null
            aggs = [Call("count_star", a.type, []) if a.op == "count" and _column(a.args[0]) in r.on else a for a in aggs]
        sides = {x.side for a in aggs for x in _refs(a)}
        if len(sides) > 1:
            raise Unknown("aggregates of columns of both tables")
        files = [self.tables[name].file for name in r.tables]
        # The rows of `fact` are read one by one. With nothing to add up, that is the larger table.
        fact = min(sides) if sides else max(range(len(files)), key=lambda side: files[side].num_rows)
        if len(files) > 1 and files[1 - fact].num_rows > max(1_000_000, 10 * files[fact].num_rows) and any(k.side != fact for k in keys):
            raise Unknown("aggregates of a small table by groups of a large one")       # the large one would have to stay in memory
        args = dict(file=files[fact], select=[_aggregate(a).alias(f"a{i}") for i, a in enumerate(aggs)], where=r.where.get(fact), threads=self.threads,
                    group_by=[k.name if k.side == fact else expr.dim(k.name) for k in keys])
        if r.on:
            a, b = r.on if r.on[0].side == fact else r.on[::-1]
            args["join"] = Join(files[b.side], (a.name, b.name), r.where.get(b.side))
        order = None if g.distinct else _native_order(g)
        if order:
            (by, down, _), = order
            args |= dict(order_by=by.name if by.side == "a" else _distinct([k.name for k in g.keys])[by.name], descending=down)
        if order is not None and g.limit is not None:
            args["limit"] = g.limit + g.offset
        return args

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
        native = _native_order(g) is not None
        if native and all(isinstance(c, Ref) for c in g.cols):
            return None
        # barrow has its own types for sums, and those of DuckDB decide what an expression gives
        inner = [f"{x}::{t} AS {x}" for x, t in [*((f"k{i}", k.type) for i, k in enumerate(g.keys)), *((f"a{i}", a.type) for i, a in enumerate(g.aggs))]]
        text = f"SELECT {', '.join(f'{_text(c)} AS c{i}' for i, c in enumerate(g.cols))} FROM (SELECT {', '.join(inner)} FROM groups)"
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
        return {name: c for name, c in self.where.items() if self.reads[name] == 1 and any(op in _KEPT for _, op, _ in c.steps) and _levels(c) < _lib.MAX_NESTED}

    @contextmanager
    def duckdb(self, hints: dict[str, Condition]):
        """The query as a relation of DuckDB. Nothing has run yet."""
        runs = self.on.runs(self.threads)
        try:
            for name, x in self.tables.items():
                runs.register(name, Dataset(x.file, hints[name], threads=self.threads) if name in hints else x)
            yield runs.sql(self.text)
        finally:
            for name in self.tables:
                runs.unregister(name)

    def run_duckdb(self) -> pa.Table:
        with self.duckdb(self.hints()) as found:
            return found.to_arrow_table()


_KEPT = {_lib.OP_CONTAINS, _lib.OP_NOT_CONTAINS, _lib.OP_PREFIX, _lib.OP_NOT}       # the last one stands for > on floats, see _compare


# ---- expressions ----

class Ref(NamedTuple):
    """A column: of table number `side`, or later number `name` of the keys (side "k") or the aggregates (side "a")."""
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
        _only(e["function_data"], what="a cast")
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
    raise Unknown({"CASE_EXPR": "CASE"}.get(kind, kind))


def _refs(e) -> list[Ref]:
    if isinstance(e, Ref):
        return [e]
    return [x for a in e.args for x in _refs(a)] if isinstance(e, Call) else []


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


def _column(e) -> Ref | None:
    """The column that an expression is, apart from casts that keep its values."""
    if isinstance(e, Call) and e.op == "cast":
        x = _column(e.args[0])
        return x if x is not None and _keeps(x.type, e.type) else None
    return e if isinstance(e, Ref) else None


# ---- conditions ----

_TURNED = {"<": ">", ">": "<", "<=": ">=", ">=": "<=", "=": "=", "<>": "<>"}


def _condition(e) -> tuple[int, Condition]:
    """The number of a table, and a condition on it that is true, false and null for the same rows."""
    if isinstance(e, Ref) and e.type == "BOOLEAN":
        return e.side, Column(e.name) == True       # noqa: E712
    if not isinstance(e, Call):
        raise Unknown("a constant condition")
    op, args = e.op, e.args
    if op in ("CONJUNCTION_AND", "CONJUNCTION_OR"):
        sides, parts = zip(*map(_condition, args))
        if len(set(sides)) > 1:
            raise Unknown("a condition on both tables")
        return sides[0], (all_of if op == "CONJUNCTION_AND" else any_of)(list(parts))
    if op == "OPERATOR_NOT":
        side, c = _condition(args[0])
        return side, ~c
    if op in _TURNED and isinstance(args[0], Const):        # 5 < x
        op, args = _TURNED[op], args[::-1]
    x = _column(args[0])
    if x is None or not all(isinstance(a, Const) for a in args[1:]):
        raise Unknown(f"{_shown(op)} of an expression" if x is None else f"{_shown(op)} of two columns")
    c, values = Column(x.name), [a.value for a in args[1:]]
    if op == "OPERATOR_IS_NULL":
        return x.side, c.is_null()
    if op == "OPERATOR_IS_NOT_NULL":
        return x.side, c.not_null()
    if None in values:
        raise Unknown("a comparison with NULL")
    if op == "COMPARE_IN":
        return x.side, c.isin(values)
    if len(values) != 1:
        raise Unknown(_shown(op))
    value, = values
    if op == "COMPARE_DISTINCT_FROM":
        return x.side, _compare(x, "<>", value) | c.is_null()
    if op == "COMPARE_NOT_DISTINCT_FROM":
        return x.side, _compare(x, "=", value) & c.not_null()
    if op in _TURNED:
        return x.side, _compare(x, op, value)
    if op in ("contains", "prefix", "starts_with") and x.type == "VARCHAR":
        return x.side, c.contains(value) if op == "contains" else c.startswith(value)
    raise Unknown(_shown(op))


def _compare(x: Ref, op: str, value) -> Condition:
    c = Column(x.name)
    if x.type == "BOOLEAN" and op not in ("=", "<>"):
        raise Unknown("the order of booleans")
    if x.type in _FLOATS and op in (">", ">="):     # in DuckDB NaN is the largest number, and here it satisfies no comparison
        return ~(c <= value) if op == ">" else ~(c < value)
    return {"=": c.__eq__, "<>": c.__ne__, "<": c.__lt__, "<=": c.__le__, ">": c.__gt__, ">=": c.__ge__}[op](value)


def _levels(c: Condition) -> int:
    """How deep AND, OR and NOT are nested in it."""
    levels = []
    for name, _, n in c.steps:
        inner = [levels.pop() for _ in range(n)] if name is None else [-1]
        levels.append(max(inner, default=0) + 1)
    return levels[0]


def _shown(op: str) -> str:
    """An operation for a message."""
    return {"~~": "LIKE with a pattern inside the text", "~~*": "ILIKE", "suffix": "LIKE that tests the end of the text"}.get(op, op.split("_", 1)[1].replace("_", " ") if op.isupper() else op)


# ---- aggregates ----

def _aggregate(a: Call) -> expr.Agg:
    """An aggregate of File.query that gives the same number."""
    if not a.args:
        return expr.count()
    e, = a.args
    if a.op == "count" and isinstance(e, Const) and e.value is not None:
        return expr.count()
    x, t = _column(e), e.type
    if a.op in ("sum", "avg") and t not in _INTS and t not in _FLOATS and not t.startswith("DECIMAL("):
        raise Unknown(f"{a.op} of {t}")
    make = {"count": expr.count, "count_distinct": expr.count_distinct, "sum": expr.sum, "avg": expr.avg, "min": expr.min, "max": expr.max}[a.op]
    if x is not None:
        return make(Column(x.name))
    if a.op not in ("sum", "avg"):
        raise Unknown(f"{'count(DISTINCT)' if a.op == 'count_distinct' else a.op} of an expression")
    if t.startswith("DECIMAL("):        # barrow is exact too, but only when one of the columns is a decimal
        if not any(r.type.startswith("DECIMAL(") for r in _refs(e)):
            raise Unknown(f"{a.op} of exact arithmetic without a decimal column")
        return make(_number(e, True))
    if t != "DOUBLE":                   # DuckDB stops when an integer does not fit its type, and a FLOAT has 24 bits
        what = "a constant" if isinstance(e, Const) else f"a cast to {t}" if e.op == "cast" else f"arithmetic on {t}" if e.op in ("+", "-", "*", "//", "%") else _shown(e.op)
        raise Unknown(f"{a.op} of {what}")
    return make(_number(e, False))


def _number(e, exact: bool) -> Expr | float | Decimal:
    x = _column(e)
    if x is not None:
        return Column(x.name)
    if isinstance(e, Const) and e.value is not None:
        return e.value
    if isinstance(e, Call):
        if e.op == "cast" and exact and _keeps(e.args[0].type, e.type):
            return _number(e.args[0], exact)
        if (e.type.startswith("DECIMAL(") and e.op in ("+", "-", "*") if exact else e.type == "DOUBLE" and e.op in ("+", "-", "*", "/")):
            a, *b = (_number(x, exact) for x in e.args)
            if not b:
                return -a if e.op == "-" else a
            return {"+": lambda: a + b[0], "-": lambda: a - b[0], "*": lambda: a * b[0], "/": lambda: a / b[0]}[e.op]()
    raise Unknown(f"an aggregate of {_shown(e.op) if isinstance(e, Call) else 'NULL'}")


# ---- SQL for what DuckDB does with the groups ----

_SAFE = {"round", "floor", "ceil", "ceiling", "abs", "trunc", "sqrt", "ln", "log10", "exp", "pow", "power", "greatest", "least", "upper", "lower", "length",
         "year", "month", "day", "hour", "minute", "quarter", "week", "dayofweek", "date_trunc", "strftime", "concat"}


def _text(e) -> str:
    """An expression on groups as SQL. Each step gets the type that it has in the plan."""
    if isinstance(e, Hidden):
        raise Unknown(e.why)
    if isinstance(e, Ref):
        return f"{e.side}{e.name}"
    if isinstance(e, Const):
        if e.value is None:
            return f"NULL::{e.type}"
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
        case "OPERATOR_COALESCE", _: text = f"coalesce({', '.join(args)})"
        case ("CONJUNCTION_AND" | "CONJUNCTION_OR"), _: text = f" {op[12:]} ".join(args)
        case ("+" | "-"), [x]: text = op + x
        case ("+" | "-" | "*" | "/" | "//" | "%" | "||" | "=" | "<>" | "<" | ">" | "<=" | ">="), [x, y]: text = f"{x} {op} {y}"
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


@dataclass
class Rows(_Sorted):
    """Rows of a table, or of two that are joined."""
    tables: list[str]
    cols: list                                  # expressions on the columns of the files
    on: tuple[Ref, Ref] | None = None           # the key of the join
    where: dict[int, Condition] = field(default_factory=dict)       # for each table
    rest: str | None = None                     # what a part of the WHERE is, if `where` does not have it


@dataclass
class Groups(_Sorted):
    """What File.query gives, and what happens to it."""
    rows: Rows
    keys: list[Ref]
    aggs: list[Call]
    cols: list                                  # expressions on the keys and the aggregates, like those that follow
    having: list = field(default_factory=list)
    computed: list[Call] = field(default_factory=list)      # the keys that are made of others
    distinct: Ref | None = None                 # the one aggregate is count(DISTINCT this), and there are no keys: then this is a key
    arguments: dict | None = None


class _Translation:
    """From the nodes of a plan to Rows or Groups. Each method is for the node of that name."""

    def __init__(self, query: _Query):
        self.query, self.tables = query, []

    def node(self, n: dict) -> Rows | Groups:
        method = getattr(self, n["type"].lower(), None)
        if method is None:
            raise Unknown(n["type"].removeprefix("LOGICAL_").replace("_", " "))
        return method(n, *n.get("children", []))

    def logical_get(self, n) -> Rows:
        _only(n, "table_index", "returned_types", "names", "projection_ids", "qname", "has_serialize", "function_data", "column_indexes", "table_filters_by_projection")
        _only(n["function_data"], "catalog", "schema", "table", "qualified_name", what="a table")
        name = n["function_data"].get("table")
        if n["qname"]["path"] != ["seq_scan"] or name not in self.query.tables:
            raise Unknown("a table that is not one of the files")
        side, data = len(self.tables), self.query.tables[name]
        self.tables.append(name)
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
        return Rows([name], cols, where={} if data.where is None else {side: data.where})

    def logical_comparison_join(self, n, left, right) -> Rows:
        _only(n, "join_type", "conditions", "mark_index")
        a, b = self.node(left), self.node(right)
        if n["join_type"] != "INNER" or len(n["conditions"]) != 1:
            raise Unknown(f"a join of type {n['join_type']}" if n["join_type"] != "INNER" else "a join on several columns")
        r, (c,) = self._joined(a, b), n["conditions"]
        _only(c, "left", "right", "comparison", what="a join")
        on = _column(_bind(c["left"], a.cols)), _column(_bind(c["right"], b.cols))
        if c["comparison"] != "COMPARE_EQUAL" or None in on:
            raise Unknown("a join on something other than equal columns")
        r.on = self._keys(on)
        return r

    def _keys(self, on):
        if any(x.type in _FLOATS for x in on):
            raise Unknown("a join on floats")
        return on

    def logical_cross_product(self, n, left, right) -> Rows:
        """FROM a, b. A filter above it may say which columns are equal."""
        _only(n)
        return self._joined(self.node(left), self.node(right))

    def _joined(self, a: Rows | Groups, b: Rows | Groups) -> Rows:
        if not (isinstance(a, Rows) and isinstance(b, Rows)) or len(a.tables) + len(b.tables) > 2:
            raise Unknown("a join of more than two files, or of groups")
        _unsorted(a, "a join of")
        _unsorted(b, "a join of")
        return Rows([*a.tables, *b.tables], [*a.cols, *b.cols], None, {**a.where, **b.where}, a.rest or b.rest)

    def logical_filter(self, n, child) -> Rows | Groups:
        _only(n, "expressions", "projection_map")
        r = self.node(child)
        _unsorted(r, "a condition on")
        if isinstance(r, Groups):
            r.having += [_bind(e, r.cols) for e in n["expressions"]]
        else:
            for e in n["expressions"]:
                try:
                    e = _bind(e, r.cols)
                    if len(r.tables) > 1 and not r.on and isinstance(e, Call) and e.op == "=":
                        on = _column(e.args[0]), _column(e.args[1])
                        if None not in on and on[0].side != on[1].side:
                            r.on = self._keys(on)
                            continue
                    side, c = _condition(e)
                    r.where[side] = r.where[side] & c if side in r.where else c
                except Unknown as why:
                    r.rest = r.rest or str(why)
            for side, c in r.where.items():
                self.query.where[self.tables[side]] = c
        return self._select(r, n.get("projection_map"))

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
        r = self.node(child)
        keys = n.get("groups", [])
        if n.get("grouping_sets") and n["grouping_sets"] != [list(range(len(keys)))]:
            raise Unknown("GROUPING SETS")
        aggs, distinct = [], None
        for e in n.get("expressions", []):
            *schema, name = e["qname"]["path"]
            if schema != ["system", "main"] or name not in ("count_star", "count", "sum", "avg", "min", "max"):
                raise Unknown(f"the aggregate {name}")
            if e["type"] != "BOUND_AGGREGATE" or e.get("aggregate_type") not in ("NON_DISTINCT", "DISTINCT"):
                raise Unknown(f"{e['type']} of type {e.get('aggregate_type')}")
            _only(e, *_FUNCTION, "aggregate_type")
            if e["aggregate_type"] == "DISTINCT" and name not in ("min", "max"):
                if name != "count":
                    raise Unknown(f"{name}(DISTINCT)")
                name = "count_distinct"
            aggs.append(Call(name, _type(e["return_type"]), [_bind(x, r.cols) for x in e["children"]]))
        if not keys and len(aggs) == 1 and aggs[0].op == "count_distinct":
            distinct = _column(aggs[0].args[0])
        g = self._groups(r, [_bind(e, r.cols) for e in keys], aggs)
        g.distinct = distinct
        return g

    def _groups(self, r: Rows | Groups, given: list, aggs: list[Call]) -> Groups:
        """Groups by the keys that are columns. A key that is made of others, such as x - 1 next to x, is computed later."""
        if isinstance(r, Groups):
            raise Unknown("groups of groups")
        _unsorted(r, "groups of")
        keys = list(dict.fromkeys(k for k in given if isinstance(k, Ref)))
        if given and not keys or any(x not in keys for k in given for x in _refs(k)):
            raise Unknown("a computed key")

        def later(e):
            if isinstance(e, Ref):
                return Ref("k", keys.index(e), e.type)
            if isinstance(e, Hidden):
                raise Unknown(e.why)
            return e if isinstance(e, Const) else Call(e.op, e.type, [later(a) for a in e.args])

        out = [later(k) for k in given]
        return Groups(r, keys, aggs, [*out, *(Ref("a", i, a.type) for i, a in enumerate(aggs))], computed=[k for k in out if isinstance(k, Call)])

    def logical_order_by(self, n, child) -> Rows | Groups:
        _only(n, "orders", "projection_map")
        r = self.node(child)
        _unsorted(r, "another order for")
        for o in n["orders"]:
            _only(o, "type", "null_order", "expression", what="an order")
            down, nulls = {"ASCENDING": False, "DESCENDING": True}[o["type"]], {"NULLS FIRST": "FIRST", "NULLS LAST": "LAST"}[o["null_order"]]
            r.orders.append((_bind(o["expression"], r.cols), down, nulls))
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


def _unsorted(r: Rows | Groups, what: str) -> None:
    if r.orders or r.cut:
        raise Unknown(f"{what} sorted or limited {'rows' if isinstance(r, Rows) else 'groups'}")


def _native_order(g: Groups) -> list | None:
    """The one order that File.query needs for the same result, [] if it needs none, or None if it cannot give that.
    It puts nulls last, and equal ones in the order of the keys."""
    if g.having:
        return None
    if not g.orders:
        return []
    (first, _, _), *rest = g.orders
    keys = [Ref("k", i, k.type) for i, k in enumerate(g.keys)]
    then = [k for k in keys if k != first]
    if isinstance(first, Ref) and all(nulls == "LAST" for *_, nulls in g.orders) and not any(down for _, down, _ in rest) and [e for e, *_ in rest] == then[:len(rest)]:
        return g.orders[:1]
    return None


def _folded(name: str) -> bytes:
    """What DuckDB takes for the same name. É and é are two names to it."""
    return name.encode().lower()


def _quoted(name: str) -> str:
    return '"' + name.replace('"', '""') + '"'
