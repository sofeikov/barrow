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
from dataclasses import dataclass, field, replace
from datetime import datetime, timedelta, timezone
from decimal import Decimal
from itertools import accumulate
from typing import Any, NamedTuple

import duckdb
import numpy as np
import pyarrow as pa
import pyarrow.compute as pc

from . import _lib, expr
from ._lib import BarrowError, lib
from .duckdb import Dataset
from .duckdb import _shown as _shown_type
from .expr import Column, Condition, Expr, Join, all_of, any_of, as_value, columns_of, when
from .file import File, _distinct, open
from .writer import in_memory


# File.top sorts its result on one thread. With more rows, DuckDB is faster on several.
_MOST_SORTED = 100_000
# A joined table with columns that the result needs stays in memory. It may have ten times the rows of the queried table, or the second number
# when that is more. If a condition leaves at most a quarter of the queried rows, barrow needs only a part of the other table, and it may have
# as many as the first number. DuckDB is faster with more.
_MOST_JOINED, _MOST_LARGER = 4_000_000, 1_000_000
# When equal columns go round in a circle of tables, some of them are only compared for each match of the others. This many take about a second.
_MOST_COMPARED = 1_000_000_000
_ALWAYS_A_ROW = "a subquery that has a row also where there is no group, in something else than an expression"
# DuckDB gives the rows of a join faster when there are more than this. barrow makes groups of equal rows, and counts them.
_MOST_ROWS = 1_000_000
# The same when they have a text with more different values than the second number, beside another column: the hash table has to keep both.
_MOST_TEXTS, _MANY_TEXTS = 250_000, 500_000
# A step that leaves out rows of a table before the next one pays when it leaves a tenth of them, or less.
_FEWER = 10
_TWO_ZEROS = "the floats 0 and -0 in the rows of a join or of a subquery"
_MOST_TABLES = 200
_TOO_MANY_TABLES = f"a query that reads more than {_MOST_TABLES} tables"
# A WITH of rows from a join becomes a table in memory when it is read so often, and has at most so many rows for each time. Rows of one table
# may be read three times as often.
_OFTEN, _ROWS_FOR_USE = 3, 30_000
# A step with more rows than this is for DuckDB, if nearly each of them is a group of its own.
_MANY_GROUPS = 500_000
# The same for a join where each row has more matches than this, and a comparison of calculated values leaves only few of them.
_MANY_MATCHES = 20
# For the first rows of a join: how many rows of the sorted table are joined, on top of those that the conditions on the other tables ask for.
# With more than `_MOST_AT_FIRST`, a join of the whole table is faster.
_AT_FIRST, _MOST_AT_FIRST = 1000, 25_000
# Values that a calculated one is compared with, as in length(x) IN (3, 5, 9). DuckDB has a hash table for more of them. And conditions of one
# CASE on values that are calculated from text: barrow reads the text again for each.
_MOST_COMPARISONS, _MOST_CASES = 10, 2


class Unknown(Exception):
    """A part of a query that barrow does not do. The message names it."""


class TooMany(Unknown):
    """Rows that DuckDB gives faster."""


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
            _stopped(why)
            if engine == "barrow":
                raise BarrowError(f"barrow does not answer this query: {why}") from None
        return query.run_duckdb()


def explain(text: str, tables: dict | None = None, **more) -> str:
    with _Query(text, tables, more, 0) as query:
        try:
            query.translate()
            query.rehearse()
        except Unknown as why:
            _stopped(why)
            with query.duckdb({}):          # it raises what is wrong with the text
                pass
            tests = f" But barrow tests the WHERE of {', '.join(query.hints())}." if query.hints() else ""
            return f"DuckDB answers it. barrow does not do this: {why}.{tests}"
        rest = query.above(query.answer)
        steps = f" in {query.steps + 1} steps" if query.steps else ""
        return f"barrow makes the groups{steps}, and DuckDB does the rest: {rest}" if rest else f"barrow answers it{steps}."


def _stopped(why: Unknown) -> None:
    """Ctrl-C while DuckDB asks Python for a table becomes an error of DuckDB. Here it is Ctrl-C again."""
    if re.search(r" failed: KeyboardInterrupt\b", str(why)):
        raise KeyboardInterrupt from None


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
_types: dict[str, pa.DataType] = {}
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
        self.files: dict[str | int, File] = {}      # the tables by name, and by number the results of earlier steps
        self.steps = 0
        self.expected: dict[int, float] = {}        # in a trial, where the tables of steps are empty: about how many rows they will have, if known
        self.open = False                           # whether a trial did not find out everything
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
        self.files = {name: x.file for name, x in self.tables.items()}
        try:
            self._declare()
            self.plan = self._plan()
            first = _Translation(self, trial=True)
            self.answer = first.answer(self.plan)
            if kept := first.used_often(self.answer):
                first = _Translation(self, trial=True, kept=kept)
                self.answer = first.answer(self.plan)
            if first.steps or self.open:        # nothing runs for a query that DuckDB gets in the end
                self.rehearse()
                then = _Translation(self, trial=False, kept=first.kept, later=first.uses_of_steps(self.answer))
                self.answer, self.steps = then.answer(self.plan), then.steps
        except (LookupError, TypeError, ValueError, ArithmeticError, AttributeError, RecursionError, duckdb.Error) as why:      # a plan of a form that is not known here
            raise Unknown(f"{type(why).__name__}: {why}") from why

    def rehearse(self) -> None:
        """Raise Unknown when barrow's engine refuses what `translate` made, for its types or its size. No row is read for that."""
        rows = self.answer if isinstance(self.answer, Rows) else self.answer.rows
        if any(_levels(c) > _lib.MAX_NESTED for c in rows.where.values()):
            raise Unknown(f"conditions are nested more than {_lib.MAX_NESTED} deep")
        if isinstance(self.answer, Groups) and (why := _refused(**self.answer.arguments)):
            raise Unknown(why)
        if isinstance(self.answer, Rows) and self.answer.tables:
            self.run(self.answer, trial=True)

    def check(self, x: "Rows | Groups", trial: bool) -> None:
        """Raise Unknown for what `run` cannot do."""
        if isinstance(x, Rows):
            self._check_rows(x)
        else:
            self._check_groups(x)
            x.arguments = self._arguments(x, trial)
            if trial and x.repeated:
                self._check_zeros(x)
            self.above(x)

    def run(self, x: "Rows | Groups", trial: bool = False, step: bool = False) -> list[pa.ChunkedArray]:
        """The columns of `x`. In a trial, no row satisfies the condition. After a step come others that use its result."""
        try:
            return self._run_rows(x, trial) if isinstance(x, Rows) else self._run_groups(x, trial, step)
        except (BarrowError, TypeError, ValueError, OverflowError, pa.ArrowException, duckdb.Error) as why:     # such as a sum beyond 64 bits
            raise Unknown(str(why)) from why

    def run_barrow(self) -> pa.Table:
        self.translate()
        try:
            shape = self._shape()
            columns = self.run(self.answer)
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
        if not r.tables and r.cols and not r.orders and not any(map(_refs, r.cols)) and not any(isinstance(c, Hidden) for c in r.cols):
            self.above(r)                       # one row, and steps found all values
            return
        if not r.tables or not r.cols or not all(isinstance(c, Ref) for c in r.cols):
            raise Unknown("computed columns")
        if any(_column(e) is None for e, _, _ in r.orders):
            raise Unknown("rows that are sorted by a computed column")
        name, = r.tables.values()
        if r.limit is None and (r.orders or r.offset):
            if self.files[name].num_rows > _MOST_SORTED:
                raise Unknown("sorted rows without a limit" if r.orders else "an offset without a limit")
            r.limit = self.files[name].num_rows
        if r.orders and min(r.limit + r.offset, self.files[name].num_rows) > _MOST_SORTED:
            raise Unknown(f"more than {_MOST_SORTED:,} sorted rows")

    def _run_rows(self, r: "Rows", trial: bool) -> list[pa.ChunkedArray]:
        if not r.tables:
            return self.on.runs(self.threads).sql(self.above(r)).to_arrow_table().columns
        (side, name), = r.tables.items()
        names = [c.name for c in r.cols]
        file, where = self.files[name], r.where.get(side)
        if trial:
            where = _none_of(file, where)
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
        if not g.repeated and any(_sign_matters(e) for e in above):         # a row with 0.0 or -0.0 is found later
            raise Unknown("a calculation on a key of floats")
        if sum(map(_size, above)) > 5000:       # DuckDB would hand the condition to the scan of the groups, and that fails if it is very deep
            raise Unknown("very long expressions on the groups")

    def _arguments(self, g: "Groups", trial: bool) -> dict:
        """Those of File.query, and `file`."""
        r = g.rows
        if r.rest:
            raise Unknown(r.rest)
        if r.outer or any(e.kind == "mark" for e in r.edges):
            raise Unknown("IN (SELECT ...) or EXISTS inside of an expression")
        if not r.tables:
            raise Unknown("groups of constants")
        if r.linked(min(r.tables)) != set(r.tables):
            raise Unknown("a join without a column on each side that must be equal")
        keys, aggs = (g.keys, g.aggs) if g.distinct is None else ([g.distinct], [])
        if g.limit is not None and not (g.aggs or g.orders or g.having):
            raise Unknown("the first different values")         # DuckDB stops when it has them
        full = {x for e in r.edges if e.kind in ("inner", "semi") for a, b in e.pairs for x in ((a, b) if e.kind == "inner" else (a,)) if not r.may_miss(x.side)}      # never null
        aggs = [Call("count_star", a.type, []) if a.op == "count" and _column(a.args[0]) in full else a for a in aggs]
        files = {side: self.files[name] for side, name in r.tables.items()}
        fact = self._facts(r, files, [*keys, *aggs], trial)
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
        self.open |= trial and bool(g.repeated or g.unsure)
        if g.repeated and trial and _limit(g) > _MOST_ROWS and not r.where and not r.checks and max((self.expected.get(name, 0) for name in r.tables.values()), default=0) > _MOST_ROWS:
            raise TooMany(f"more than {_MOST_ROWS:,} rows of a join")          # mostly, as nothing leaves any out
        if g.repeated and not trial:
            texts = len(g.keys) > 1 and any(k.type == "VARCHAR" and _different(self.files[r.tables[k.side]], k.name) > _MANY_TEXTS for k in g.keys if isinstance(k, Ref))
            most, found = g.most or (_MOST_TEXTS if texts else _MOST_ROWS), self._count(args)
            if found > most:
                raise TooMany(f"more than {most:,} rows of a join{' with long texts' * (texts and not g.most)}")
            if g.orders and min(found, _limit(g)) > _MOST_SORTED:         # DuckDB does it with several threads
                g.sorted_later = True
                args = {name: x for name, x in args.items() if name not in ("order_by", "limit")}
        if g.unsure and self._many_for_duckdb(r, args, bool(joins), trial):
            raise Unknown(g.unsure)
        return args

    def _many_for_duckdb(self, r: "Rows", args: dict, joins: bool, trial: bool) -> bool:
        """Whether DuckDB would have to calculate something for very many groups, as barrow does not find fewer of them than rows. Then it may
        as well do everything. Only for the table of a step, this would make the step twice."""
        if all(isinstance(name, int) for name in r.tables.values()):
            return (max(self.expected.get(name, 0) for name in r.tables.values()) if trial else self._count(args)) > _MOST_SORTED
        return args["where"] is None and not joins or not trial and self._count(args) > min(_MOST_SORTED, args["file"].num_rows // 2)

    def _count(self, args: dict) -> int:
        """How many rows satisfy the conditions of a query."""
        try:
            return args["file"].query(expr.count(), **{name: args[name] for name in ("where", "join", "threads") if name in args}).column(0)[0].as_py()
        except (BarrowError, TypeError, ValueError, OverflowError) as why:
            raise Unknown(str(why)) from why

    def _facts(self, r: "Rows", files: dict[int, File], used: list, trial: bool) -> int:
        """The table whose rows are read one by one, while the others stay in memory: the largest one that can be it."""
        able = [side for side in files if not any(e.kind != "inner" and side in e.below for e in r.edges)]
        fact = max(able, key=lambda side: files[side].num_rows)
        _choose_keys(r, files, fact)
        _check_matches(r, files, fact)
        rows = files[fact].num_rows

        def size(side: int) -> float:
            return max(files[side].num_rows, self.expected.get(r.tables[side], 0) if trial else 0)
        largest = max((size(x.side) for e in [*used, *r.checks] for x in _refs(e) if x.side != fact), default=0)
        larger = largest > max(_MOST_LARGER, 10 * rows)
        self.open |= trial and larger
        known = not trial or not isinstance(r.tables[fact], int) and fact not in r.guessed
        if larger and (largest > _MOST_JOINED or known and not self._leaves_few(files[fact], r.where.get(fact))):
            raise Unknown("columns of a table that is much larger than the one that must be read row by row")       # they would have to stay in memory
        return fact

    def _leaves_few(self, file: File, where: Condition | None) -> bool:
        if where is None:
            return False
        try:
            return 4 * file.query(expr.count(), where, threads=self.threads).column(0)[0].as_py() <= file.num_rows
        except (BarrowError, TypeError, ValueError, OverflowError) as why:
            raise Unknown(str(why)) from why

    def _run_groups(self, g: "Groups", trial: bool, step: bool) -> list[pa.ChunkedArray]:
        args = dict(g.arguments)
        file = args.pop("file")
        if trial and step and not g.repeated:
            self._check_zeros(g)
        if trial and step and self.above(g) is not None:
            return [pa.chunked_array([], self._arrow_type(c.type)) for c in g.cols]
        if trial:
            args["where"] = _none_of(file, args["where"])
        found = file.query(**args)
        if (g.repeated or step) and any(k.type in _FLOATS and (found.column(i).to_numpy() == 0).any() and self._has_two_zeros(g.rows, k) for i, k in enumerate(g.keys)):
            raise Unknown(_TWO_ZEROS)           # as keys they are the same
        if g.repeated:
            times = found.column(len(g.keys)).to_numpy()
            if not trial and times.sum() < g.enough:            # then the join has to read the whole table
                side, name, where = g.whole
                g.rows.tables[side], g.enough = name, 0
                if where is not None:
                    g.rows.where[side] = where
                self.check(g, trial)
                return self._run_groups(g, trial, step)
            if (times > 1).any():
                found = found.take(np.repeat(np.arange(len(times)), times))
        if g.distinct:
            found = pa.table({"a0": [found.num_rows - found.column(0).null_count]})
        rest = self.above(g)
        if rest is None:
            return [found.column(c.name + len(g.keys) * (c.side == "a")).slice(g.offset, g.limit) for c in g.cols]
        runs = self.on.runs(self.threads)
        names = [f"k{i}" for i in range(len(g.keys))] + [f"a{i}" for i in range(len(g.aggs))]
        runs.register("groups", pa.table([c.cast(_shown_type(c.type)) for c in found.columns], names))
        try:
            return runs.sql(rest).to_arrow_table().columns
        finally:
            runs.unregister("groups")

    def _arrow_type(self, t: str) -> pa.DataType:
        """What DuckDB gives for a type of its plan."""
        if t not in _types:
            _types[t] = self.on.plans.sql(f"SELECT NULL::{t} AS x").to_arrow_table().schema.types[0]
        return _types[t]

    def _check_zeros(self, g: "Groups") -> None:
        """Raise Unknown in a trial when a key has both zeros in its file, and a row with one of them satisfies what is known about this table.
        The result would show the same, but after all work is done. So DuckDB also gets a query where a join would have left out these rows."""
        r = g.rows
        for k in g.keys:
            if not isinstance(k, Ref) or k.type not in _FLOATS or isinstance(r.tables[k.side], int) or not self._has_two_zeros(r, k):
                continue
            guesses = {p.steps for c in r.guessed.get(k.side, []) for p in _parts(c)}
            known = [p for p in _parts(r.where[k.side]) if p.steps not in guesses] if k.side in r.where else []
            if self._count({"file": self.files[r.tables[k.side]], "where": all_of([Column(k.name) == 0, *known]), "threads": self.threads}):
                raise Unknown(_TWO_ZEROS)

    def _has_two_zeros(self, r: "Rows", k) -> bool:
        """Whether a key may be -0.0. Few columns have it, and a File remembers which."""
        if not isinstance(k, Ref):
            return True
        file, x = self.files[r.tables[k.side]], Column(k.name)
        if k.name not in file._zeros:
            file._zeros[k.name] = file.query(expr.count(), (x == 0) & (1 / x < 0), threads=self.threads).column(0)[0].as_py() > 0
        return file._zeros[k.name]

    def above(self, g: "Rows | Groups") -> str | None:
        """SQL for what comes after the groups, or None if there is nothing for DuckDB to do."""
        if isinstance(g, Rows):
            return f"SELECT {', '.join(f'{_text(c)} AS c{i}' for i, c in enumerate(g.cols))}" + f" LIMIT {g.limit}" * (g.limit is not None) + f" OFFSET {g.offset}" * bool(g.offset) if not g.tables else None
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
        reads = Counter(x.get("function_data", {}).get("table") for x in _dicts(self.plan) if x.get("type") == "LOGICAL_GET")
        reads.update(x.get("function_data", {}).get("table") for cte in _dicts(self.plan) if _is_shared(cte) for x in _dicts(cte["children"][0]) if x.get("type") == "LOGICAL_GET")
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
    small: bool = False         # a DECIMAL that a step made, and all its values are below 2^53 without the point


class Const(NamedTuple):
    value: Any          # as barrow takes it; None for NULL
    type: str
    guess: bool = False         # in a trial, this stands for the result of a step that did not run


class Call(NamedTuple):
    op: str             # an operator, a function, "cast" or the name of the kind in the plan
    type: str
    args: list


class Mark(NamedTuple):
    """Whether a row has a match in the subquery of IN or EXISTS."""
    edge: tuple         # the Edge, and what it is when a row stays without a match
    type: str


class Either(NamedTuple):
    """A condition that is true or false and never null: `yes` is true for the same rows, and `no` is true for all others."""
    yes: Any
    no: Any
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
_NULL_TESTS = {"OPERATOR_IS_NULL": "OPERATOR_IS_NOT_NULL", "OPERATOR_IS_NOT_NULL": "OPERATOR_IS_NULL"}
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


def _mapped(e, change):
    """The expression with change(x) for each column x."""
    return change(e) if isinstance(e, Ref) else e._replace(args=[_mapped(a, change) for a in e.args]) if isinstance(e, Call) else e


def _outers(e) -> list[Outer]:
    return [e] if isinstance(e, Outer) else [x for a in e.args for x in _outers(a)] if isinstance(e, Call) else []


def _inner(e, equal: dict):
    """The expression with the columns that equal those of the query around it, where there are such of the same type."""
    if isinstance(e, Outer):
        x = equal.get(e.column)
        return x if x is not None and x.type == e.type else e
    return e._replace(args=[_inner(a, equal) for a in e.args]) if isinstance(e, Call) else e


def _opened(e):
    """A condition without CASE in its comparisons, if that asks for null. So the count of a subquery, which is 0 without a group, can be compared:

        CASE WHEN n IS NULL THEN 0 ELSE n END < 5    is    (n IS NULL AND 0 < 5) OR (n IS NOT NULL AND n < 5)"""
    if not isinstance(e, Call):
        return e
    if e.op in ("CONJUNCTION_AND", "CONJUNCTION_OR", "OPERATOR_NOT"):
        return e._replace(args=[_opened(a) for a in e.args])
    for i, a in enumerate(e.args if e.op in _TURNED else ()):
        casts = []
        while isinstance(a, Call) and a.op == "cast":
            casts.append(a)
            a = a.args[0]
        if isinstance(a, Call) and a.op == "CASE_EXPR" and len(a.args) == 3 and isinstance(a.args[0], Call) and a.args[0].op in _NULL_TESTS:
            when, one, other = a.args

            def compared(x):
                for c in reversed(casts):
                    x = c._replace(args=[x])
                return _opened(e._replace(args=[*e.args[:i], x, *e.args[i + 1:]]))
            return Call("CONJUNCTION_OR", "BOOLEAN", [Call("CONJUNCTION_AND", "BOOLEAN", [when, compared(one)]),
                                                      Call("CONJUNCTION_AND", "BOOLEAN", [when._replace(op=_NULL_TESTS[when.op]), compared(other)])])
    return e


def _around(e):
    """An expression of a subquery on columns of the query around it, as that query has it."""
    return e.column if isinstance(e, Outer) else e._replace(args=[_around(a) for a in e.args]) if isinstance(e, Call) else e


def _guessed(e) -> bool:
    return isinstance(e, Const) and e.guess or isinstance(e, Call) and any(map(_guessed, e.args))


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

_ARITHMETIC = ("+", "-", "*", "/", "//", "%")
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
        known = [a for a in args if not (isinstance(a, Const) and a.guess)]             # the trial goes on without a guess, if it can
        return (all_of if op == "CONJUNCTION_AND" else any_of)([_condition(a) for a in known or args])
    if op == "OPERATOR_NOT":
        return ~_condition(args[0])
    if op in _TURNED and isinstance(args[0], Const):        # 5 < x
        op, args = _TURNED[op], args[::-1]
    x = _column(args[0])
    if x is None or not all(isinstance(a, Const) for a in args[1:]):
        if op in ("=", "<>", "COMPARE_IN") and (begin := _begin(args[0])) and all(isinstance(a, Const) and a.value is not None and len(a.value) <= begin[1] for a in args[1:]):
            x, n = _named(begin[0]), begin[1]
            found = any_of([x.startswith(a.value) if len(a.value) == n else x == a.value for a in args[1:]])
            return ~found if op == "<>" else found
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


def _begin(e) -> tuple[Ref, int] | None:
    """The column x and the number n when an expression is the first n characters of x."""
    if isinstance(e, Call) and isinstance(e.args[0], Ref) and e.args[0].type == "VARCHAR" and all(isinstance(a, Const) and a.type in _INTS and a.value for a in e.args[1:]):
        if e.op in ("substring", "substr") and len(e.args) == 3 and e.args[1].value == 1 or e.op == "left":
            return (e.args[0], e.args[-1].value) if e.args[-1].value > 0 else None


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


def _conjuncts(e) -> list:
    return [x for a in e.args for x in _conjuncts(a)] if isinstance(e, Call) and e.op == "CONJUNCTION_AND" else [e]


def _names_in(c: Condition) -> list[str]:
    """The columns of a condition on one table."""
    return list(columns_of(c.steps))


def _renamed(c: Condition, names: dict[str, str]) -> Condition | None:
    """The same condition on other columns. None if it has a calculated value, or a column that is not in `names`."""
    if any(x is not None and not (isinstance(x, str) and x in names) for x, _, _ in c.steps):
        return None
    return Condition(tuple((x and names[x], op, n) for x, op, n in c.steps))


def _none_of(file: File, where: Condition | None) -> Condition:
    """A condition that no row satisfies, and the engine still looks at all of `where`."""
    never = Column(file.column_names[0]).isin([])
    return never if where is None or _levels(where) == _lib.MAX_NESTED else where & never


def _refused(file: File, where: Condition | None, select=expr.count(), **more) -> str | None:
    """Why the engine does not take a query, if so. No row is read."""
    try:
        file.query(select, where=_none_of(file, where), **more)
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
    if a.op in ("sum", "avg") and e.type not in _INTS and e.type not in _FLOATS and not e.type.startswith("DECIMAL("):
        raise Unknown(f"{a.op} of {e.type}")
    if not _refs(e):
        raise Unknown(f"{a.op} of a constant")
    make = {"count": expr.count, "count_distinct": expr.count_distinct, "sum": expr.sum, "avg": expr.avg, "min": expr.min, "max": expr.max}[a.op]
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
    if not _refs(e) and not _outers(e):         # DuckDB has an error for it, or it would be a constant by now
        raise Unknown("a calculation on constants")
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
    if op in _ARITHMETIC:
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
    if t == "DOUBLE" and (given == "FLOAT" or isinstance(e, Ref) and _decimal(given) and (e.small or sum(_decimal(given)) <= 15)):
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
        case "constant_or_null", [x, *some]: text = f"CASE WHEN {' OR '.join(f'{a} IS NULL' for a in some)} THEN NULL ELSE {x} END"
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
    other: list[tuple[str, Any, Any]] = field(default_factory=list)         # and other comparisons of a value here with one there, as in z.x <> t.x
    guessed: dict[int, list[Condition]] = field(default_factory=dict)       # the parts of `where` that have a guess in them
    filled: bool = False                        # see Groups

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
    unsure: str | None = None                   # why DuckDB is better, unless the conditions leave few rows
    at_most_one: bool = False                   # an error if the second aggregate, which counts the rows, is more than 1
    repeated: bool = False                      # the only aggregate tells how often each group is a row of the result
    enough: int = 0                             # and if there are fewer rows than this, others are missing: then the table of number
    whole: tuple[int, str | int, Condition | None] | None = None        # whole[0] must be this one, with this condition
    most: int | None = None                     # an error if there are more rows than this
    sorted_later: bool = False                  # DuckDB sorts them
    # In a subquery that uses columns of the query around it: for each of them, the column here that equals it, which is a key.
    outer: dict[Ref, Ref] = field(default_factory=dict)
    filled: bool = False                        # and `cols` have a value also where there is no group: then the aggregates are null
    origin: int | None = None                   # the id of the node in the plan that it comes from: see `Later`

    @property
    def single(self) -> bool:
        """Whether it always has one row."""
        return not self.keys and not self.having and not self.cut


@dataclass
class Later:
    """What the steps after one do with its table, as a trial has found out. So in

        WITH o AS (SELECT day, customer, sum(price) AS s, max(price) AS m FROM orders GROUP BY day, customer)
        SELECT customer, s FROM o WHERE day = DATE '2026-05-01'

    nobody needs m, and only the rows of one day have to be read."""
    form: list                                  # of the groups in the trial: if they look different now, nothing here is used
    used: set[str]                              # the names of the columns that something reads
    where: list[tuple[int, Condition]]          # conditions on the table that has the key of this number
    semi: list[tuple[int, str, str, Condition]]         # the key must be in this column of this table, in a row with this condition


class _Translation:
    """From the nodes of a plan to Rows or Groups. Each method is for the node of that name."""

    def __init__(self, query: _Query, trial: bool, kept: dict[int, int] | None = None, later: dict[int, Later] | None = None):
        self.query, self.trial, self.kept, self.later = query, trial, dict(kept or {}), later or {}
        self.made: list[tuple[int, Rows | Groups, dict[str, Any] | None]] = []          # in a trial: each step, and what its columns are
        self.plans: dict[int, int] = {}                     # for each WITH of rows in `shared`, the id of its plan
        self.sizes: dict[int, int] = {}                     # by this id, how many tables it has
        self.comes: dict[int, set[int]] = {}                # and for a table, all such WITHs that it is part of
        self.count, self.steps = 0, 0               # of the tables that the plan reads, and of the results that it needs before the last one
        self.around: dict[int, tuple[Rows, list]] = {}      # queries with a subquery that uses their columns
        self.shared: dict[int, dict | Rows] = {}            # WITH: the plan, or the table in memory
        self.needed: dict[Ref, Rows | None] = {}            # the different values of a column that subqueries use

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
        if side > _MOST_TABLES:                 # each WITH may use the one before it several times
            raise Unknown(_TOO_MANY_TABLES)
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
        kind = {"INNER": "inner", "LEFT": "left", "RIGHT": "left", "SINGLE": "left", "SEMI": "semi", "ANTI": "anti", "MARK": "mark"}.get(n["join_type"])
        if kind is None:
            raise Unknown(f"a join of type {n['join_type']}")
        given = n.get("conditions", [])
        for c in given:
            _only(c, "left", "right", "comparison", what="a join")
            if "left" not in c or "right" not in c:
                raise Unknown("a condition in ON for the table whose rows all stay")
        if not given and kind in ("inner", "left") and isinstance(b, Rows) and not b.tables and not b.outer:     # constants
            b = self._table(b)
            a.cols = a.cols + self._select(b, n.get("right_projection_map")).cols
            return a
        if isinstance(a, Rows) and not a.tables and a.outer and isinstance(b, Groups) and b.outer:
            return self._of_keys(n, kind, a, b)
        a = self._table(a)
        if n["join_type"] == "SINGLE":
            b = self._for_each(a, b)
        elif b.filled:
            raise Unknown(_ALWAYS_A_ROW)
        elif kind in ("semi", "anti", "mark"):
            b = self._different_rows(b, [self._bind(c["right"], b.cols) for c in given])
        else:
            b = self._table(b, constant=kind == "inner")
            if kind == "left" and b.checks:
                b = self._step(b)
        if kind == "mark" and isinstance(b, Rows) and b.other:
            return self._by_ends(n, a, b)
        filled, around = b.filled, b.outer
        if n["join_type"] == "SINGLE":
            b.outer, b.filled = {}, False
        r, conditions = self._joined(a, b), []
        for c in given:
            conditions.append((_COMPARE.get(c["comparison"], c["comparison"]), self._bind(c["left"], a.cols), self._bind(c["right"], b.cols)))
        r.cols = a.cols + self._select(b, n.get("right_projection_map")).cols
        if kind == "inner":
            for op, x, y in conditions:
                self._keep(r, Call(op, "BOOLEAN", [x, y]))
            return r
        exists = kind == "mark" and bool(around) or n["join_type"] == "SINGLE"
        if exists:                      # each column of the query around it, next to itself
            pairs = [(_column(x), around.get(_column(x))) for _, x, y in conditions if _column(y, Outer) and _column(y, Outer).column == _column(x)]
            exists = all(op == "COMPARE_NOT_DISTINCT_FROM" for op, _, _ in conditions) and {x for x, _ in pairs} == set(around)
            r.outer = a.outer
        else:
            pairs = [(_column(x), _column(y)) for op, x, y in conditions if op == "="]
        if len(pairs) < len(conditions) or any(x is None or y is None for x, y in pairs) or exists != bool(around):
            raise Unknown("a join that is not an inner one, on something other than equal columns")
        if turned:
            a, b, pairs = b, a, [(y, x) for x, y in pairs]
        if b.checks:
            raise Unknown("a condition on several tables below a join that is not an inner one")
        edge = self._link(r, kind, pairs, frozenset(b.tables))
        if filled:
            pass                        # `cols` say themselves what there is without a match
        elif kind == "left":            # a constant, for example, must be null without a match, but it would not be here
            r.cols = [c if all(z.side in a.tables for z in _refs(c)) and _refs(c) or _null_with(c) else Hidden("a calculation below a LEFT JOIN") for c in r.cols]
        else:
            r.cols = a.cols + [Mark((edge, "anti" if exists else "not in"), "BOOLEAN")] * (kind == "mark")
        return r

    def logical_any_join(self, n, left, right) -> Rows:
        """ON with something other than comparisons between a column of the one side and one of the other."""
        _only(n, "join_type", "condition", "mark_index", "right_projection_map")
        if n["join_type"] != "INNER":
            raise Unknown("a condition in ON that is not between two columns, for a join that is not an inner one")
        a, b = self._table(self.node(left), constant=True), self._table(self.node(right), constant=True)
        r = self._joined(a, b)
        self._keep(r, self._bind(n["condition"], r.cols))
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
        _only(n, "table_index", "ctename", "column_count", "materialize")
        if _is_shared(n):
            self.shared[n.get("table_index", 0)] = first
            return self.node(then)
        r = self._table(self.node(first))
        _unsorted(r, "a subquery that uses columns of")
        self.around[n["table_index"]] = r, r.cols
        return self.node(then)

    def logical_cte_ref(self, n) -> Rows | Groups:
        _only(n, "table_index", "cte_index", "chunk_types", "bound_columns")
        i = n.get("cte_index", 0)
        if i in self.shared:
            return self._again(i)
        r, cols = self.around[i]
        if r is None:
            raise Unknown("a query that is used twice")
        if not r.tables:                        # only columns of the query around it
            return replace(r, outer=dict(r.outer))
        self.around[i] = None, cols
        return r

    def _again(self, i: int) -> Rows | Groups:
        """A query of WITH that is used several times. Groups are made once. Rows are read for each use, as it may need only some of them."""
        r = self.shared[i]
        if isinstance(r, dict):
            plan, r = id(r), self.node(r)
            if isinstance(r, Groups) or r.cut:
                r = self._table(r, constant=True)
            elif r.outer or r.other or any(e.kind == "mark" for e in r.edges):
                return r                        # not yet decided what it is, so the next use starts again from the plan
            elif r.tables:
                if plan in self.kept:
                    try:
                        r = self._step(_copied(r), plan, _ROWS_FOR_USE * self.kept[plan])
                    except TooMany:             # to make the join for each use takes longer than DuckDB
                        raise
                    except Unknown:             # a kind that no table can have
                        del self.kept[plan]
                if plan not in self.kept:
                    self.plans[i], self.sizes[plan] = plan, len(r.tables)
            self.shared[i] = r
        return self._renamed(r, self.plans.get(i)) if r.tables else replace(r)

    def used_often(self, last: Rows | Groups) -> dict[int, int]:
        """The queries of WITH whose rows should be a table in memory, if there are not too many, and how often they are read: to join or to
        filter each time takes longer."""
        run = [last, *(x for _, x, _ in self.made)]
        found = Counter(plan for x in run for side in (x if isinstance(x, Rows) else x.rows).tables for plan in self.comes.get(side, ()))
        uses = {plan: n // self.sizes[plan] for plan, n in found.items()}
        return {plan: n for plan, n in uses.items() if n >= (_OFTEN if self.sizes[plan] > 1 else 3 * _OFTEN)}

    def _few(self, name: str | int, where: Condition | None = None) -> bool:
        return self.query._leaves_few(self.query.files[name], where)

    def _renamed(self, r: Rows, plan: int | None = None) -> Rows:
        """The same tables once more, for another use."""
        new = {side: self.count + i for i, side in enumerate(r.tables)}
        self.count += len(new)
        if len(new) > 1 and self.count > _MOST_TABLES:
            raise Unknown(_TOO_MANY_TABLES)
        for side, x in new.items():
            self.comes[x] = self.comes.get(side, set()) | ({plan} if plan else set())

        def moved(e):
            return _mapped(e, lambda x: x._replace(side=new[x.side]))
        return Rows({new[side]: name for side, name in r.tables.items()}, [*map(moved, r.cols)], [Edge(e.kind, [(moved(a), moved(b)) for a, b in e.pairs], frozenset(new[x] for x in e.below)) for e in r.edges],
                    {new[side]: c for side, c in r.where.items()}, [*map(moved, r.checks)], r.rest, guessed={new[side]: [*some] for side, some in r.guessed.items()}, orders=[(moved(e), *more) for e, *more in r.orders])

    def _outer(self, n, groups: list[dict]) -> Rows:
        """The different values of some columns of the query around this one."""
        _only(n, "table_index", "cte_index", "chunk_types", "bound_columns")
        x = [_column(self._bind(e, self.around[n["cte_index"]][1])) for e in groups]
        if None in x:
            raise Unknown("a subquery that uses a calculated value of the query around it")
        return Rows({}, [Outer(c, _type(e["return_type"])) for c, e in zip(x, groups)], outer=dict.fromkeys(x))

    # ---- queries of several steps ----

    def _bind(self, e: dict, env: list):
        """An expression of the plan. DuckDB has calculated what is constant in it, but not with the results of steps."""
        return self._folded(_bind(e, env))

    def _folded(self, e):
        if not isinstance(e, Call):
            return e
        e = e._replace(args=[self._folded(a) for a in e.args])
        if e.op in ("CONJUNCTION_AND", "CONJUNCTION_OR"):
            strong = e.op == "CONJUNCTION_OR"           # this value decides, and the other one does nothing
            if any(isinstance(a, Const) and a.value is strong and not a.guess for a in e.args):
                return Const(strong, "BOOLEAN")
            # a guess stays: without it, nobody would see that the real value may be another one
            left = [a for a in e.args if not (isinstance(a, Const) and not a.guess and a.value is not None and a.value is not strong)]
            e = left[0] if len(left) == 1 else e._replace(args=left) if left else Const(not strong, "BOOLEAN")
            if not isinstance(e, Call):
                return e
        if (e.op in _TURNED or e.op in _ARITHMETIC) and any(isinstance(a, Const) and a.value is None for a in e.args):
            return Const(None, e.type)
        if not e.args or not all(isinstance(a, Const) for a in e.args):
            return e
        if any(a.guess for a in e.args):
            return _guess(e.type)
        try:
            return _result(self.query.on.plans.sql(f"SELECT {_text(e)} AS x").to_arrow_table().column(0)[0], e.type)
        except (Unknown, duckdb.Error, ArithmeticError, ValueError):       # it is an error only if a row needs it
            return e

    def answer(self, plan: dict) -> Rows | Groups:
        """The last step. Those before it have run, or not in a trial."""
        x = self.node(plan)
        if isinstance(x, Rows) and len(x.tables) > 1:
            x = self._rows_of_join(x)
        if isinstance(x, Groups) and x.at_most_one:
            raise Unknown("the aggregate first")
        if isinstance(x, Rows) and not x.tables and not self.steps:
            raise Unknown("a query without a table")
        self.query.check(x, self.trial)
        return x

    def _table(self, x: Rows | Groups, constant: bool = False) -> Rows:
        """Something that other tables can be joined to. With `constant`, a query with one row becomes constants."""
        if isinstance(x, Groups):
            return self._one_row(x) if constant and x.single else self._step(x)
        if x.cut and not x.tables and not x.outer:
            if x.offset or x.limit == 0:
                raise Unknown("constants without a row")
            return replace(x, limit=None, orders=[])
        return self._step(x) if x.cut else x

    def _step(self, x: Rows | Groups, origin: int | None = None, most: int | None = None) -> Rows:
        """The rows of `x` as a table in memory, which the next steps read like a file. In a trial it is empty. For example

            FROM customers JOIN (SELECT customer, sum(price) AS total FROM orders GROUP BY customer) o ON id = customer WHERE total > 100

        is a step for the groups, and then a join of two tables. Raises Unknown if it has more than `most` rows."""
        side, self.count = self.count, self.count + 1
        if isinstance(x, Rows) and len(x.tables) > 1:
            x = self._rows_of_join(x)
            x.origin, x.most = origin, most
        elif most is not None and not self.trial:
            (at, name), = x.tables.items()
            if self.query._count({"file": self.query.files[name], "where": x.where.get(at), "threads": self.query.threads}) > most:
                raise Unknown(f"more than {most:,} rows")
        if isinstance(x, Groups) and x.at_most_one:
            raise Unknown("the aggregate first")
        cols = self._with_table(x, side) if isinstance(x, Rows) or _native_order(x) else None
        if cols is None:                        # DuckDB calculates something after the groups
            if x.filled:
                raise Unknown("a calculation in a subquery that uses columns of the query around it")
            shown = [c for c in x.cols if isinstance(c, (Ref, Call))]
            shown += [Ref("k", i, k.type) for i, k in enumerate(x.keys) if x.outer or not shown]
            shown = shown or [Ref("a", 0, x.aggs[0].type)]
            cols = [Ref(side, f"c{shown.index(c)}", c.type) if isinstance(c, (Ref, Call)) else c for c in x.cols]
            outer = {c: Ref(side, f"c{shown.index(Ref('k', x.keys.index(k), k.type))}", k.type) for c, k in x.outer.items()}
            x.cols, names = shown, [f"c{i}" for i in range(len(shown))]
        elif isinstance(x, Rows):
            names = list(dict.fromkeys(k.name for c in x.cols for k in _refs(c)))
            if not names:                       # a step has at least one column, as it has rows
                (at, name), = x.tables.items()
                names, x.cols = self.query.files[name].column_names[:1], [Ref(at, self.query.files[name].column_names[0], "")]
            else:
                x.cols = [next(k for c in x.cols for k in _refs(c) if k.name == name) for name in names]
            outer = {}
        else:
            x.cols = [Ref(a, i, e.type) for a, some in (("k", x.keys), ("a", x.aggs)) for i, e in enumerate(some)]
            names = [f"{c.side}{c.name}" for c in x.cols]
            outer = {c: Ref(side, f"k{x.keys.index(k)}", k.type) for c, k in x.outer.items()}
        if isinstance(x, Groups) and x.origin in self.later:
            x, names = self._narrowed(x, dict(zip(names, x.cols)), self.later[x.origin])
        table = self._run(x, names, True)
        try:
            file = in_memory(table.slice(0, 0) if self.trial else table, threads=self.query.threads)
        except (BarrowError, TypeError, ValueError, OverflowError) as why:      # such as a sum with more than 18 digits
            raise Unknown(str(why)) from why
        self.query.files[self.steps] = file
        self.query.opened.append(file)
        if self.trial:
            self.query.expected[self.steps] = self._expected(x)
        small = {name for name, c in zip(names, table.columns) if pa.types.is_decimal(c.type) and (self.trial or _is_small(file, name))}
        cols = [_mapped(c, lambda k: k._replace(small=k.name in small) if isinstance(k, Ref) else k) for c in cols]
        return Rows({side: self.steps}, cols, outer=outer, filled=isinstance(x, Groups) and x.filled)

    def _with_table(self, x: Rows | Groups, side: int) -> list | None:
        """The columns of `x` as expressions on a table that has the keys and the aggregates. None if barrow cannot calculate one of them."""
        cols = [_mapped(c, lambda k: Ref(side, k.name if isinstance(x, Rows) else f"{k.side}{k.name}", k.type, True)) for c in x.cols]
        try:
            for c in cols:
                if isinstance(c, Call):
                    _calculated(c)
        except Unknown:
            return None if isinstance(x, Groups) else cols
        return cols

    def _run(self, x: Rows | Groups, names: list[str], table: bool = False) -> pa.Table:
        self.query.check(x, self.trial)
        self.steps += 1
        if self.trial:
            self.made.append((self.steps, x, dict(zip(names, x.cols)) if table and isinstance(x, Groups) else None))
        columns = self.query.run(x, self.trial, step=True)
        try:
            return pa.table([c.cast(pa.int64()) if k.type == "HUGEINT" and c.type != pa.int64() else c for c, k in zip(columns, x.cols)], names)
        except pa.ArrowException as why:
            raise Unknown(str(why)) from why

    def uses_of_steps(self, last: Rows | Groups) -> dict[int, Later]:
        """After a trial: what comes after each step that makes groups, by its node in the plan. This goes from the last step to the first
        one, because a column that only an unused column needs is not used, too."""
        uses: dict[int, list] = {}              # by the number of the step
        times = Counter(x.origin for _, x, shown in self.made if shown is not None)
        out: dict[int, Later] = {}

        def read(x: Rows | Groups) -> None:
            r = x if isinstance(x, Rows) else x.rows
            own = [*r.cols, *(e for e, _, _ in r.orders)] if x is r else [*x.keys, *x.aggs, x.distinct]
            columns = {c for e in [*own, *r.checks, *(c for e in r.edges for pair in e.pairs for c in pair)] for c in _refs(e)}
            for side, name in r.tables.items():
                if isinstance(name, int):
                    where = r.where.get(side)
                    uses.setdefault(name, []).append(({c.name for c in columns if c.side == side} | (set(_names_in(where)) if where is not None else set()), *self._follows(r, side)))

        read(last)
        for number, x, shown in reversed(self.made):
            if shown is not None and x.origin is not None and not x.larger:
                later = self._all_uses(x, shown, _form(x, shown), uses.get(number, []))
                if times[x.origin] == 1:        # if not, each of them has its own uses, and makes everything
                    out[x.origin] = later
                    x = self._narrowed(x, shown, later)[0]
                self._check_few_groups(x, later)
            read(x)
        return out

    def _follows(self, r: Rows, side: int) -> tuple[list[Condition], list[tuple[str, str, str, Condition]]]:
        """Which rows of this table the query `r` needs: its conditions, those that hold for a column that equals one of its own, and the rows
        of another table that must have the same value."""
        def sure(at: int) -> list[Condition]:   # a guess of the trial is no condition
            guesses = [p.steps for c in r.guessed.get(at, []) for p in _parts(c)]
            return [p for p in _parts(r.where[at]) if p.steps not in guesses] if at in r.where else []

        where, semi = sure(side), []
        for e in r.edges:
            below = e.b == side or side in e.below
            for x, y in [pair[::-1] if pair[0].side == side else pair for pair in e.pairs]:
                if y.side != side or e.kind not in (("inner", "semi", "left", "anti") if below else ("inner", "semi")) or x.type != y.type and not (x.type in _INTS and y.type in _INTS):
                    continue
                known = sure(x.side)
                same = [c for p in known if (c := _renamed(p, {x.name: y.name})) is not None]
                where += same
                if len(same) < len(known) and isinstance(r.tables[x.side], str):
                    semi.append((y.name, r.tables[x.side], x.name, all_of(known)))
        return where, semi

    def _all_uses(self, g: Groups, shown: dict[str, Any], form: list, uses: list) -> Later:
        """One for all that read the same table. A row may go when none of them needs it."""
        def key_of(name: str) -> int | None:
            c = shown[name]
            k = g.keys[c.name] if isinstance(c, Ref) and c.side == "k" else None
            return c.name if isinstance(k, Ref) and k.type not in _FLOATS and not g.rows.may_miss(k.side) else None

        later = Later(form, set().union(*(names for names, _, _ in uses)), [], [])
        if g.cut or not later.used <= shown.keys():
            return later
        columns = {name: k for name in shown if (k := key_of(name)) is not None}
        wanted: list[dict[int, list[Condition]]] = []           # for each use, and by table, conditions on the columns of the file
        for _, where, _ in uses:
            wanted.append({})
            for c in where:
                sides = {g.keys[columns[name]].side if name in columns else None for name in _names_in(c)}
                if len(sides) == 1 and None not in sides and (x := _renamed(c, {name: g.keys[k].name for name, k in columns.items()})) is not None:
                    wanted[-1].setdefault(*sides, []).append(x)
        for side in set.intersection(*map(set, wanted)) if wanted else ():
            k = next(k for k in columns.values() if g.keys[k].side == side)
            later.where.append((k, all_of(wanted[0][side]) if len(wanted) == 1 else any_of([all_of(w[side]) for w in wanted])))
        if len(uses) == 1 and not g.outer:      # those have `_only_needed`
            later.semi = [(columns[name], *more) for name, *more in uses[0][2] if name in columns]
        return later

    def _narrowed(self, g: Groups, shown: dict[str, Any], later: Later) -> tuple[Groups, list[str]]:
        """Only the columns and the rows of `g` that are needed later, and the names of these columns."""
        if _form(g, shown) != later.form or not later.used <= shown.keys() or g.larger or g.distinct:
            return g, [*shown]
        names = [x for x in shown if x in later.used] or [min(shown, key=lambda x: (not isinstance(shown[x], Ref) or shown[x].side != "k", shown[x].type == "VARCHAR"))]
        r = _copied(g.rows)
        for k, c in later.where:
            side = g.keys[k].side
            r.where[side] = r.where[side] & c if side in r.where else c
        for k, name, column, c in later.semi:
            file, z = self.query.files[name], Ref(self.count, column, g.keys[k].type)
            if not self.trial and file.num_rows <= max(self.query.files[x].num_rows for x in r.tables.values()) and not _not_joined(g.keys[k], z) and self._few(name, c):
                self.count += 1
                r.tables[z.side], r.where[z.side] = name, c
                r.edges.append(Edge("semi", [(g.keys[k], z)], frozenset({z.side})))
        cols = [shown[x] for x in names]
        read = {x for e in [*cols, *g.having, *(e for e, _, _ in g.orders)] for x in _refs(e)}
        keys = [i for i, k in enumerate(g.keys) if not g.repeated or any(x.side == "k" and x.name == i for x in read)] or [0]        # equal rows come as often as before
        aggs = [i for i, a in enumerate(g.aggs) if g.repeated or g.cut or any(x.side == "a" and x.name == i for x in read)]

        def moved(e):
            return _mapped(e, lambda x: x._replace(name=(keys if x.side == "k" else aggs).index(x.name)))
        return replace(g, rows=r, keys=[g.keys[i] for i in keys] if g.keys else [], aggs=[g.aggs[i] for i in aggs], cols=[*map(moved, cols)], having=[*map(moved, g.having)], computed=[],
                       orders=[(moved(e), *more) for e, *more in g.orders]), names

    def _expected(self, x: Rows | Groups) -> float:
        """About how many rows a step will have, rather too few than too many. 0 if it may leave out rows."""
        r = x if isinstance(x, Rows) else x.rows
        if isinstance(x, Rows) or x.repeated or x.having or x.larger or x.cut or r.where or any(e.kind not in ("inner", "left") for e in r.edges) or any(isinstance(name, int) for name in r.tables.values()):
            return 0
        files = {side: self.query.files[name] for side, name in r.tables.items()}
        return min(_most_groups(x.keys, lambda k: _different(files[k.side], k.name, as_key=True)), max(f.num_rows for f in files.values()))

    def _share(self, r: Rows, side: int) -> float:
        """Which part of the rows of a file satisfies its condition. 1 if that is not known yet."""
        name = r.tables[side]
        if side not in r.where or side in r.guessed or isinstance(name, int):
            return 1
        file = self.query.files[name]
        return self.query._count({"file": file, "where": r.where[side], "threads": self.query.threads}) / max(1, file.num_rows)

    def _check_few_groups(self, g: Groups, later: Later) -> None:
        """A step that makes nearly each row a group of its own takes much memory, and DuckDB is faster. The encodings say how many different
        values there can be, and some rows that lie together say whether there are so many."""
        r = g.rows
        if g.repeated or not g.keys or not all(isinstance(k, Ref) for k in g.keys) or any(isinstance(name, int) for name in r.tables.values()):
            return
        fact = max(r.tables, key=lambda side: self.query.files[r.tables[side]].num_rows)
        file, equal = self.query.files[r.tables[fact]], {}
        if file.num_rows < _MANY_GROUPS:
            return
        for e in r.edges:
            equal.update(pair if pair[1].side == fact else pair[::-1] for pair in e.pairs if fact in (e.a, e.b))
        names = list(dict.fromkeys(k.name for k in (equal.get(k, k) for k in g.keys) if k.side == fact))
        if not names or self._check_repeated(r, g.keys, as_key=True):
            return
        some = file.take(np.concatenate([np.arange(512) + i * (file.num_rows - 512) // 3 for i in range(4)]), names)
        if some.group_by(names).aggregate([]).num_rows <= 0.9 * some.num_rows or any(self._few(name, c) for _, name, _, c in later.semi):
            return
        if file.num_rows * math.prod(self._share(r, side) for side in r.tables) > _MANY_GROUPS:
            raise Unknown("a step with nearly as many groups as rows")

    def _one_row(self, g: Groups) -> Rows:
        """The only row of `g` as constants. In WHERE x > (SELECT avg(x) FROM t), the average is known before the first x is tested."""
        shown = [c for c in g.cols if isinstance(c, (Ref, Call))]
        cols, g.cols = g.cols, [*shown, Ref("a", len(g.aggs) - 1, g.aggs[-1].type)]
        found = self._run(g, [f"c{i}" for i in range(len(g.cols))])
        if g.at_most_one and not self.trial and found.column(len(shown))[0].as_py() > 1:
            raise Unknown("a subquery in an expression that has several rows")
        values = [_guess(c.type) if self.trial else _result(x[0], c.type) for c, x in zip(shown, found.columns)]
        return Rows({}, [values[shown.index(c)] if isinstance(c, (Ref, Call)) else c for c in cols])

    def _of_keys(self, n, kind: str, a: Rows, b: Groups) -> Groups:
        """The groups of a subquery for all values that the query around it has, where `a` has these values."""
        pairs = [(self._bind(c["left"], a.cols), self._bind(c["right"], b.cols)) for c in n["conditions"] if c["comparison"] == "COMPARE_NOT_DISTINCT_FROM"]
        if kind not in ("inner", "left") or len(pairs) < len(n["conditions"]) or any(x != y for x, y in pairs) or {x for x, _ in pairs} != set(a.cols) or b.cut:
            raise Unknown("a join in a subquery that uses columns of the query around it")
        b.cols, b.filled = a.cols + self._select(b, n.get("right_projection_map")).cols, kind == "left"
        return b

    def _for_each(self, a: Rows, b: Rows | Groups) -> Rows:
        """A subquery that has one value for each row of `a`, as a table. For example, for

            FROM t WHERE x < (SELECT avg(x) FROM z WHERE z.k = t.k)

        this has the averages of z by k, for those k that `t` needs."""
        one = isinstance(b, Rows)
        if one:                                 # without an aggregate, there may be one row, or DuckDB has an error
            links, cols = b.outer, b.cols
            if not links or None in links.values():
                raise Unknown("a subquery that compares columns of the query around it in another way than with =")
            shown = [c for c in dict.fromkeys(x for c in cols for x in _refs(c))]
            b = self._groups(b, [Outer(x, x.type) for x in links], [*(Call("min", c.type, [c]) for c in shown), Call("count_star", "BIGINT", [])])
            b.cols = [_mapped(c, lambda x: Ref("a", shown.index(x), x.type)) for c in cols] + [Ref("a", len(shown), "BIGINT")]
        if not b.outer or len(b.outer) < len(b.keys) or b.cut:
            raise Unknown("a subquery in an expression that may have several rows")
        self._only_needed(a, b)
        r = self._step(b)
        if one:
            times = r.cols.pop()
            most = self.query.files[self.steps].query(expr.max(times.name)).column(0)[0].as_py()
            if most is not None and most > 1:
                raise Unknown("a subquery in an expression that has several rows")
        return r

    def _by_ends(self, n, a: Rows, b: Rows) -> Rows:
        """EXISTS with something else than =. The smallest and the largest value tell it. For example

            EXISTS (SELECT 1 FROM z WHERE z.k = t.k AND z.x <> t.x)     is      min(z.x) <> t.x OR max(z.x) <> t.x, with the ends of z by k.

        Both sides may be calculated, such as z.x + 1 > 2 * t.x."""
        (op, y, x), *more = b.other
        used = {o.column for o in _outers(x)}
        equal = {c: z for c, z in b.outer.items() if c not in used}
        if more or not equal or None in equal.values() or any(b.outer[c] is not None for c in used):
            raise Unknown("EXISTS that compares several columns in another way than with =")
        pairs = [(self._bind(c["left"], a.cols), self._bind(c["right"], b.cols)) for c in n["conditions"] if c["comparison"] == "COMPARE_NOT_DISTINCT_FROM"]
        if len(pairs) < len(n["conditions"]) or {p for p, _ in pairs} != set(b.outer) or any(not isinstance(q, Outer) or q.column != p for p, q in pairs):
            raise Unknown("a join in a subquery that uses columns of the query around it")
        x = _around(x)
        b.outer, b.other = equal, []
        g = self._groups(b, [Outer(c, c.type) for c in equal], [Call("min", y.type, [y]), Call("max", y.type, [y])])
        self._only_needed(a, g)
        s = self._step(g)
        keys, (low, high) = s.outer, s.cols[-2:]
        s.outer = {}
        r = self._joined(a, s)
        self._link(r, "left", list(keys.items()), frozenset(s.tables))
        ends = [low, high] if op == "<>" else [low] if op in ("<", "<=") else [high]
        against = {"<>": "=", "<": ">=", "<=": ">", ">": "<=", ">=": "<"}[op]
        yes = Call("CONJUNCTION_OR", "BOOLEAN", [Call(op, "BOOLEAN", [e, x]) for e in ends])
        no = Call("CONJUNCTION_OR", "BOOLEAN", [Call("OPERATOR_IS_NULL", "BOOLEAN", [e]) for e in (low, x)] + [Call("CONJUNCTION_AND", "BOOLEAN", [Call(against, "BOOLEAN", [e, x]) for e in ends])])
        r.cols = [*a.cols, Either(yes, no, "BOOLEAN")]
        return r

    def _only_needed(self, a: Rows, g: Groups) -> None:
        """Make only those groups of `g` whose keys `a` has. Two ways lead to them:

        1. A key is equal to a column of a small table in `a`, and a condition leaves only some rows of it. Then these tell which groups to make.
        2. If not, and `a` has few rows, its keys become a table first."""
        most = max(self.query.files[name].num_rows for name in g.rows.tables.values())
        found = False
        for x, y in g.outer.items():
            same, more = {x}, True
            while more:
                more = {q for e in a.edges if e.kind in ("inner", "semi") for pair in e.pairs for p, q in (pair, pair[::-1]) if p in same} - same
                same |= more
            for z in same:
                if z.side in a.where and not _not_joined(y, z) and _FEWER * self.query.files[a.tables[z.side]].num_rows < most:
                    side, self.count, found = self.count, self.count + 1, True
                    g.rows.tables[side], g.rows.where[side] = a.tables[z.side], a.where[z.side]
                    g.rows.edges.append(Edge("semi", [(y, z._replace(side=side))], frozenset({side})))
        if found or a.outer or not a.where and _FEWER * max((self.query.files[name].num_rows for name in a.tables.values()), default=0) >= most:
            return
        x, y = next(iter(g.outer.items()))
        if x not in self.needed:                # the next subquery can use them again: until then `a` can only lose rows
            rows = replace(a, tables=dict(a.tables), edges=[replace(e, pairs=[*e.pairs]) for e in a.edges], where=dict(a.where), checks=[*a.checks])
            try:
                self.needed[x] = self._step(self._grouped(rows, [x], [], set()))
            except Unknown:                     # then all groups are made
                self.needed[x] = None
        if (s := self.needed[x]) and _FEWER * self.query.files[next(iter(s.tables.values()))].num_rows < most:
            s = self._renamed(s)
            g.rows.tables |= s.tables
            g.rows.edges.append(Edge("semi", [(y, s.cols[0])], frozenset(s.tables)))

    def _rows_of_join(self, r: Rows) -> Groups:
        """The rows of a join as groups by all columns: each group comes as often as it has rows. What is calculated for a row comes after that."""
        if r.rest or r.outer:
            raise Unknown(r.rest or "a subquery that uses columns of the query around it in another way than with =")
        if r.cut and not r.orders:
            raise Unknown("the first rows of a join")           # DuckDB stops when it has them
        r = _copied(r)
        enough, whole = self._first_rows(r)
        keys = list(dict.fromkeys(x for e in [*r.cols, *(e for e, _, _ in r.orders)] for x in _refs(e)))
        if not keys:
            raise Unknown("the rows of a join without columns")
        for c in r.cols:
            if not isinstance(c, (Ref, Const, Call)):
                raise Unknown(c.why if isinstance(c, Hidden) else "IN (SELECT ...) or EXISTS inside of an expression")

        def key(x):
            return Ref("k", keys.index(x), x.type)
        return Groups(replace(r, orders=[], limit=None, offset=0), keys, [Call("count_star", "BIGINT", [])], [_mapped(c, key) for c in r.cols], repeated=True, enough=enough, whole=whole,
                      orders=[(_mapped(e, key), down, nulls) for e, down, nulls in r.orders], limit=r.limit, offset=r.offset)

    def _first_rows(self, r: Rows) -> tuple[int, tuple | None]:
        """When one large table has all columns of the order, the first rows of a join come from the first rows of that table. So take some of these
        before the join. For example, for

            FROM orders JOIN customers ON customer = id ORDER BY price DESC LIMIT 10

        the 1,040 orders with the highest prices are enough, unless fewer than 10 of them have a customer. Gives the number of rows that the
        join must have then, and the table for when it has not. The number is 0 if it reads the whole table."""
        columns = [_column(e) for e, _, _ in r.orders]
        sides = {x.side for x in columns if x is not None}
        if not r.cut or r.limit is None or None in columns or len(sides) != 1:
            return 0, None
        side, = sides
        enough = r.limit + r.offset
        share = math.prod(self._share(r, e.b if side not in e.below else e.a) for e in r.edges if e.kind in ("inner", "semi"))
        most = int(_AT_FIRST + 1.5 * enough / share) if share > 0 else math.inf
        if r.may_miss(side) or any(e.kind != "inner" and side in e.below for e in r.edges) or self.query.files[r.tables[side]].num_rows < _FEWER * most or most > _MOST_AT_FIRST:
            return 0, None
        used = [x for e in [*r.cols, *columns, *r.checks, *(x for e in r.edges for pair in e.pairs for x in pair)] for x in _refs(e) if x.side == side]
        first = Rows({side: r.tables[side]}, list(dict.fromkeys(used)), where={side: r.where[side]} if side in r.where else {}, orders=r.orders, limit=most)
        name, = self._step(first).tables.values()
        whole = side, r.tables[side], r.where.pop(side, None)
        r.tables[side] = name                   # the columns have the same names there
        return (enough, whole) if self.trial or self.query.files[name].num_rows == most else (0, None)

    def _different_rows(self, b: Rows | Groups, needed: list) -> Rows:
        """Rows with all values that the `needed` columns of `b` have, for a join that only asks whether there is a match."""
        if isinstance(b, Groups) and not (b.having or b.larger or b.cut) and b.keys and all(isinstance(c, Outer) or _column(c) and _column(c).side == "k" for c in needed):
            cols = [_mapped(c, lambda x: b.keys[x.name]) if all(x.side == "k" for x in _refs(c)) else Hidden("a join on an aggregate") for c in b.cols]
            return replace(b.rows, cols=cols, outer=b.outer)
        if isinstance(b, Rows) and b.checks and not b.outer and not b.cut:
            g = self._groups(b, needed, [])
            g.cols = [g.cols[needed.index(c)] if c in needed else Hidden("a column that a subquery does not show") for c in b.cols]
            return self._step(g)
        return self._table(b)

    def logical_dummy_scan(self, n) -> Rows:
        """SELECT without FROM: one row."""
        _only(n, "table_index")
        return Rows({}, [Hidden("a row without columns")])

    def logical_cross_product(self, n, left, right) -> Rows:
        """FROM a, b. A filter above it may say which columns are equal."""
        _only(n)
        a, b = self.node(left), self.node(right)
        if isinstance(a, Groups) and isinstance(b, Groups) and (a.single or b.single) and not (a.cut or a.orders or b.cut or b.orders):        # such as HAVING sum(x) > (SELECT ...)
            g, one = (a, self._one_row(b)) if b.single else (b, self._one_row(a))
            g.cols = g.cols + one.cols if g is a else one.cols + g.cols
            return g
        return self._joined(self._table(a, constant=True), self._table(b, constant=True))

    def _joined(self, a: Rows, b: Rows) -> Rows:
        _unsorted(a, "a join of")
        _unsorted(b, "a join of")
        if a.filled or b.filled:
            raise Unknown(_ALWAYS_A_ROW)
        if a.outer and b.outer:
            raise Unknown("a subquery that uses columns of several queries around it")
        return Rows(a.tables | b.tables, [*a.cols, *b.cols], [*a.edges, *b.edges], a.where | b.where, [*a.checks, *b.checks], a.rest or b.rest, a.outer or b.outer,
                    guessed=a.guessed | b.guessed)

    def logical_filter(self, n, child) -> Rows | Groups:
        _only(n, "expressions", "projection_map")
        r = self.node(child)
        r = self._table(r) if r.cut else r      # sorted rows stay so
        if r.filled:
            raise Unknown(_ALWAYS_A_ROW)
        if isinstance(r, Groups):
            for e in n["expressions"]:
                r.having += [x for x in _conjuncts(self._bind(e, r.cols)) if not self._keep_before(r, x)]
        else:
            later = []
            for turn in (n["expressions"], later):
                for e in turn:
                    try:
                        x = self._bind(e, r.cols) if turn is not later else e
                        if turn is not later and _outers(x) and not (x.op == "=" and any(_column(a, Outer) for a in x.args)):
                            later.append(x)     # when the equal columns are known
                        else:
                            self._keep(r, x)
                    except Unknown as why:
                        r.rest = r.rest or str(why)
            if not r.tables and r.rest:         # one row of constants, and nobody asks later whether it is still there
                raise Unknown(r.rest)
            for side, c in r.where.items():
                if side not in r.guessed:
                    self.query.where[r.tables[side]] = c
        return self._select(r, n.get("projection_map"))

    def _keep_before(self, g: Groups, e) -> bool:
        """A condition on the keys holds for a group when it holds for its rows. So test it there, and read fewer of them. False if that does not work."""
        if g.larger or g.distinct or not _refs(e) or _outers(e) or any(x.side != "k" or x.type in _FLOATS for x in _refs(e)):
            return False
        rows = _copied(g.rows)
        try:
            self._keep(rows, _mapped(e, lambda x: g.keys[x.name]))
        except Unknown:
            return False
        if [e.kind for e in rows.edges] != [e.kind for e in g.rows.edges]:          # `id IS NULL` made a LEFT JOIN an anti join, and then nobody can read the id
            return False
        new = {id(c): c for side, c in rows.where.items() if c is not g.rows.where.get(side)}.values()
        calculated = sum(isinstance(x, expr.Compared) for c in new for x, _, _ in c.steps) + len(rows.checks) - len(g.rows.checks)
        if calculated > 1 and _most_groups(g.keys, lambda x: _different(self.query.files[rows.tables[x.side]], x.name)) < _MOST_SORTED:
            return False                        # DuckDB is faster with a few groups than barrow with all rows
        g.rows, g.computed = rows, [k for k in g.computed if not _has(e, k)]
        return True

    def _keep(self, r: Rows, e) -> None:
        """Only the rows for which `e` is true."""
        if isinstance(e, Either):
            e = e.yes
        elif isinstance(e, Call) and e.op == "OPERATOR_NOT" and isinstance(e.args[0], Either):
            e = e.args[0].no
        e = self._folded(_opened(e) if self.steps else e)
        if isinstance(e, Const):
            if e.value is not True:             # no row at all
                side = next((side for side in r.tables if not r.may_miss(side) and not any(x.kind != "inner" and side in x.below for x in r.edges)), None)
                if side is None:
                    raise Unknown("a constant condition")
                never = _none_of(self.query.files[r.tables[side]], None)
                r.where[side] = r.where[side] & never if side in r.where else never
                r.guessed.setdefault(side, []).append(never)
            return
        e = _inner(e, r.outer)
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
                if why := "a column that is compared twice" if any(x.column == outer.column for _, _, e in r.other for x in _outers(e)) else _not_joined(a or b):
                    raise Unknown(why)
                r.must_have((a or b).side)
                r.outer[outer.column] = a or b
                return
        if isinstance(e, Call) and e.op in _WAYS:
            (y, x), op = (e.args, e.op) if _outers(e.args[1]) else (e.args[::-1], _TURNED[e.op])
            if _outers(x) and not _refs(x) and _refs(y) and not _outers(y) and not {x.type, y.type} & {*_FLOATS, "BOOLEAN"} and all(r.outer.get(o.column, o) is None for o in _outers(x)):
                for side in {c.side for c in _refs(y)}:
                    if r.may_miss(side) and True not in _without(e, side):
                        r.must_have(side)
                r.other.append((op, y, x))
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
            if _guessed(e):
                r.guessed.setdefault(side, []).append(c)
        elif not (e.op == "OPERATOR_IS_NULL" and (x := _column(e.args[0])) is not None and r.without_match(x)):
            r.checks.append(e)

    def logical_projection(self, n, child) -> Rows | Groups:
        _only(n, "table_index", "expressions")
        r = self.node(child)
        if isinstance(r, Groups) and r.cols and r.cols[0] == Hidden("first()") and _one_or_error(n["expressions"]):
            r.cols, r.at_most_one = [Ref("a", 0, r.aggs[0].type)], True
            return r
        if isinstance(r, Rows) and not r.tables and not r.outer and len(r.cols) == 2 and _one_or_error(n["expressions"]):
            return replace(r, cols=r.cols[:1])
        cols = []
        for e in n["expressions"]:
            try:
                x = self._bind(e, r.cols)
                if _size(x) > 1000:         # each step of a chain of subqueries may multiply it
                    raise Unknown("a very long expression")
                cols.append(x)
            except Unknown as why:
                cols.append(Hidden(str(why)))
        r.cols = cols
        return r

    def logical_distinct(self, n, child) -> Groups:
        _only(n, "distinct_type", "distinct_targets")
        r = self._input(child)
        if n["distinct_type"] != "DISTINCT" or [self._bind(e, r.cols) for e in n["distinct_targets"]] != r.cols:
            raise Unknown("DISTINCT ON")
        g = self._groups(r, r.cols, [])
        g.origin = id(n)
        return g

    def logical_aggregate_and_group_by(self, n, child) -> Groups:
        _only(n, "expressions", "group_index", "aggregate_index", "groupings_index", "groups", "grouping_sets")
        keys = n.get("groups", [])
        if child["type"] == "LOGICAL_CTE_REF" and child.get("cte_index", 0) not in self.shared and keys and not n.get("expressions") and not n.get("grouping_sets"):
            return self._outer(child, keys)
        if child["type"] == "LOGICAL_EMPTY_RESULT" and not keys:
            return Rows({}, [Const(0 if e["qname"]["path"][-1] in ("count", "count_star", "regr_count", "approx_count_distinct") else None, _type(e["return_type"])) for e in n["expressions"]])
        r = self._input(child)
        if not r.tables and not r.outer and not keys:           # one row of constants
            some = {"first": 0, "min": 0, "max": 0, "count_star": Const(1, "BIGINT")}
            found = [some.get(e["qname"]["path"][-1]) if not e.get("filter") else None for e in n["expressions"]]
            if None in found:
                raise Unknown("groups of constants")
            return Rows({}, [x if x != 0 else self._bind(e["children"][0], r.cols) for x, e in zip(found, n["expressions"])])
        if n.get("grouping_sets") and n["grouping_sets"] != [list(range(len(keys)))]:
            raise Unknown("GROUPING SETS")
        aggs, distinct = [], None
        for e in n.get("expressions", []):
            *schema, name = e["qname"]["path"]
            if schema != ["system", "main"] or name not in ("count_star", "count", "sum", "avg", "min", "max", "first"):
                raise Unknown(f"the aggregate {name}")
            if e["type"] != "BOUND_AGGREGATE" or e.get("aggregate_type") not in ("NON_DISTINCT", "DISTINCT"):
                raise Unknown(f"{e['type']} of type {e.get('aggregate_type')}")
            _only(e, *_FUNCTION, "aggregate_type", "filter")
            if e["aggregate_type"] == "DISTINCT" and name not in ("min", "max"):
                if name != "count":
                    raise Unknown(f"{name}(DISTINCT)")
                name = "count_distinct"
            args = [self._bind(x, r.cols) for x in e["children"]]
            if e.get("filter"):         # FILTER (WHERE c): the others are null
                x = args[0] if args else Const(1, "INTEGER")
                name, args = "count" if name == "count_star" else name, [Call("CASE_EXPR", x.type, [self._bind(e["filter"], r.cols), x, Const(None, x.type)])]
            aggs.append(Call(name, _type(e["return_type"]), args))
        if [a.op for a in aggs] == ["first", "count_star"] and not keys:
            aggs[0] = aggs[0]._replace(op="min")
            g = self._groups(r, [], aggs)
            g.cols[0] = Hidden("first()")       # `logical_projection` knows when it is the only one
            return g
        if any(a.op == "first" for a in aggs):
            raise Unknown("the aggregate first")
        if not keys and len(aggs) == 1 and aggs[0].op == "count_distinct":
            distinct = _column(aggs[0].args[0])
        g = self._groups(r, [self._bind(e, r.cols) for e in keys], aggs)
        g.distinct, g.origin = distinct, id(n)
        return g

    def _input(self, child: dict) -> Rows:
        """What groups are made of."""
        r = self.node(child)
        if r.filled:
            raise Unknown(_ALWAYS_A_ROW)
        r = self._table(r)
        r.orders = []                           # groups of sorted rows are the same as of others
        return r

    def _groups(self, r: Rows, given: list, aggs: list[Call]) -> Groups:
        links, asked = r.outer, given
        if links:
            if None in links.values():
                raise Unknown("a subquery that compares columns of the query around it in another way than with =")
            given, r.outer = [links[k.column] if isinstance(k, Outer) else k for k in given], {}
        g = self._grouped_best(r, given, aggs)
        if links:
            g.outer, g.cols = links, [k if isinstance(k, Outer) else c for k, c in zip([*asked, *aggs], g.cols)]
            if g.larger or any(x not in g.keys for x in links.values()):
                raise Unknown("groups by other columns than those of the query around a subquery")
        return g

    def _grouped_best(self, r: Rows, given: list, aggs: list[Call]) -> Groups:
        sizes = {side: self.query.files[name].num_rows for side, name in r.tables.items()}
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
            if not isinstance(e, (Const, Call)):
                raise Unknown("IN (SELECT ...) or EXISTS inside of an expression")
            return e if isinstance(e, Const) else Call(e.op, e.type, [later(a) for a in e.args])

        out = [later(k) for k in given]
        if reason:
            often = self._check_repeated(r, keys)
            if any(_sign_matters(k) for k in out):
                raise Unknown(reason)
            smaller: list[Call] = []
            larger = out, [_of_smaller(a, keys, smaller, later) for a in aggs]
            return Groups(r, keys, smaller, [Ref(x, i, e.type) for x, some in (("k", out), ("a", aggs)) for i, e in enumerate(some)], larger=larger, unsure=None if often else reason)
        return Groups(r, keys, aggs, [*out, *(Ref("a", i, a.type) for i, a in enumerate(aggs))], computed=[k for k in out if isinstance(k, Call)])

    def _check_repeated(self, r: Rows, keys: list, as_key: bool = False) -> bool:
        """Whether there are far fewer groups by these keys than rows: then it is faster to calculate something for each of them than
        for each row. The encodings in the file tell how many there can be in a row group."""
        files = {side: self.query.files[name] for side, name in r.tables.items()}
        main = max(files.values(), key=lambda f: f.num_rows)
        if self.trial and all(isinstance(name, int) for name in r.tables.values()):
            return False                        # nobody knows yet
        sample = _sample(main)
        whole = {x: _different(files[x.side], x.name, as_key) for k in keys for x in _refs(k)}

        def in_group(x: Ref, rg: int) -> float:
            return min(whole[x], _in_row_group(main, x.name, rg)[0]) if files[x.side] is main else whole[x]

        parts = sum(min(rows, _most_groups(keys, lambda x: in_group(x, rg))) for rg, rows in sample) / max(1, sum(rows for _, rows in sample)) * main.num_rows
        return min(parts, _most_groups(keys, whole.__getitem__)) <= 0.5 * main.num_rows

    def logical_order_by(self, n, child) -> Rows | Groups:
        _only(n, "orders", "projection_map")
        r = self.node(child)
        r = self._table(r) if r.cut else r
        _unsorted(r, "another order for")
        for o in n["orders"]:
            _only(o, "type", "null_order", "expression", what="an order")
            down, nulls = {"ASCENDING": False, "DESCENDING": True}[o["type"]], {"NULLS FIRST": "FIRST", "NULLS LAST": "LAST"}[o["null_order"]]
            e = self._bind(o["expression"], r.cols)
            if not isinstance(e, Const):        # and in SQL a number would be the place of a column
                r.orders.append((e, down, nulls))
        return self._select(r, n.get("projection_map"))

    def logical_limit(self, n, child) -> Rows | Groups:
        _only(n, "limit_val", "offset_val")
        r = self.node(child)
        r = self._table(r) if r.cut else r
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


def _is_shared(n: dict) -> bool:
    """Whether this is a WITH of the text. DuckDB has others of its own for subqueries that use columns of the query around them."""
    return n.get("type") == "LOGICAL_MATERIALIZED_CTE" and not n["ctename"].startswith("__duckdb_delim")


def _one_or_error(expressions: list[dict]) -> bool:
    """Whether this is CASE WHEN count(*) > 1 THEN error(...) ELSE first(x) END, above these two aggregates: a subquery that stands for one value."""
    if len(expressions) != 1 or expressions[0].get("type") != "CASE_EXPR":
        return False
    whole = expressions[0]
    checks = whole.get("case_checks", [])
    if len(checks) != 1:
        return False
    when, then, other = checks[0]["when_expr"], checks[0]["then_expr"], whole["else_expr"]
    return when.get("type") == "COMPARE_GREATERTHAN" and [x.get("index", 0) if x["type"] == "BOUND_REF" else x["value"].get("value") for x in when["children"]] == [1, 1] and \
        any(x.get("qname", {}).get("path") == ["system", "main", "error"] for x in _dicts(then)) and other.get("type") == "BOUND_REF" and not other.get("index", 0)


def _guess(t: str) -> Const:
    """In a trial, for a value that no step has made."""
    if t.startswith("DECIMAL("):
        return Const(Decimal(1).scaleb(-_decimal(t)[1]), t, True)
    some = {"DOUBLE": 1.0, "FLOAT": 1.0, "BOOLEAN": True, "VARCHAR": "x", "DATE": _EPOCH.date(), "TIMESTAMP": _EPOCH, "TIMESTAMP WITH TIME ZONE": _EPOCH.replace(tzinfo=timezone.utc)}
    if t not in _INTS and t not in some:
        raise Unknown(f"a subquery that gives one {t}")
    return Const(some.get(t, 1), t, True)


def _is_small(file: File, name: str) -> bool:
    """Whether a float has all digits of the decimals in this column."""
    scale = file.schema.field(name).type.scale
    return all(v is None or abs(v.scaleb(scale)) < 1 << 53 for v in file.query([expr.min(name).alias("low"), expr.max(name).alias("high")]).to_pylist()[0].values())


def _result(x: pa.Scalar, t: str) -> Const:
    """The result of a step as the plan would have it."""
    try:
        v = x.as_py()
    except (OverflowError, ValueError):
        raise Unknown("a time outside of the years 1 to 9999") from None
    if isinstance(v, float) and not math.isfinite(v):
        raise Unknown(f"a subquery that gives {v}")
    return Const(int(v) if isinstance(v, Decimal) and t in _INTS else v, t)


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


def _check_matches(r: Rows, files: dict[int, File], fact: int) -> None:
    """Raise Unknown when barrow would compare very many pairs of rows for a condition that DuckDB can make a part of its key, as in

        FROM sales a JOIN sales b ON a.shop = b.shop AND a.day = b.day + 1

    barrow joins on the shop alone, and each row meets all days of its shop."""
    sides = [[{x.side for x in _refs(a)} for a in c.args] for c in r.checks if isinstance(c, Call) and c.op == "=" and not _equal_columns(c)]
    if not any(x and y and not x & y for x, y in sides):
        return
    most, joined, edges = 1.0, {fact}, [e for e in r.edges if e.kind in ("inner", "left")]
    while e := next((e for e in edges if (e.a in joined) != (e.b in joined)), None):
        pairs = e.pairs if e.a in joined else [pair[::-1] for pair in e.pairs]
        most *= max(1.0, _matches(files[pairs[0][1].side], pairs)[0])
        joined.add(pairs[0][1].side)
    if most > _MANY_MATCHES and most * files[fact].num_rows > _MOST_COMPARED / 200:
        raise Unknown("a join on a calculated value, with many matches for the other columns")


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
    found = re.match(r"(?:scale\[(\d+)\]\()?(?:(const)|(?:dict|rle|sparse)\[(\d+)\]|raw(8|16)\b|bitpack<for:([\d.]+))?", file.describe(name, rg))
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


def _copied(r: Rows) -> Rows:
    """Another one that can change without `r`."""
    return replace(r, tables=dict(r.tables), edges=[replace(e, pairs=[*e.pairs]) for e in r.edges], where=dict(r.where), checks=[*r.checks], outer=dict(r.outer),
                   other=[*r.other], guessed={side: [*some] for side, some in r.guessed.items()})


def _form(g: Groups, shown: dict[str, Any]) -> list:
    """How groups and their columns look, without the numbers of the tables and without constants."""
    return [*((name, c if isinstance(c, Ref) else (c.op, c.type)) for name, c in shown.items()), *((k.name, k.type) if isinstance(k, Ref) else (k.op, k.type) for k in g.keys),
            *((a.op, a.type) for a in g.aggs)]


def _unsorted(r: Rows | Groups, what: str) -> None:
    if r.orders or r.cut:
        raise Unknown(f"{what} sorted or limited {'rows' if isinstance(r, Rows) else 'groups'}")


def _native_order(g: Groups) -> bool:
    """Whether File.query sorts and limits the groups. It can when nothing changes them before, and when the order has no expressions."""
    return not g.having and not g.larger and not g.sorted_later and all(isinstance(e, Ref) for e, *_ in g.orders)


def _limit(r: _Sorted) -> float:
    """How many of the sorted rows somebody needs."""
    return math.inf if r.limit is None else r.limit + r.offset


def _folded(name: str) -> bytes:
    """What DuckDB takes for the same name. É and é are two names to it."""
    return name.encode().lower()


def _quoted(name: str) -> str:
    return '"' + name.replace('"', '""') + '"'
