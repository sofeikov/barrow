"""An open barrow file: scan, top, take and query."""

import ctypes as C
import glob
import operator
import os
import re
from array import array
from collections.abc import Callable, Iterable
from functools import cached_property
from typing import NamedTuple

import numpy as np
import pyarrow as pa

from . import _lib
from ._lib import ArrowArray, ArrowArrayStream, ArrowSchema, BarrowError, lib, release
from .calculate import as_array, make_preds, steps
from .convert import Type, parse_type
from .expr import HOW, Agg, Column, Condition, Expr, Join, Joined, Order, _Named, as_value, columns_of
from .where import split, steps_of

_STRINGS = {"view": _lib.STR_VIEW, "utf8": _lib.STR_UTF8, "dict": _lib.STR_DICT, "auto": _lib.STR_AUTO}


class Stats(NamedTuple):
    """What a query touched."""
    rows_scanned: int       # rows of the row groups that were not pruned
    rows_passed: int        # rows that satisfied the condition, before the join
    rgs_total: int
    rgs_pruned: int         # by the zone maps in the footer
    bytes_touched: int      # size in the file of the column chunks that were used


class File:
    """A barrow file that is open for reading, or several files as one table. Several threads may use it, but not while one closes it.

    Chunks stay open once they were used, so later queries on the same columns are faster.

    A copy, also one that goes to another process, opens the files again, and sees what they have then.

    path       as it was given
    paths      of all files, in the order of their rows
    """

    _file = None

    def __init__(self, path, *, verify: bool = True):
        paths = _paths(path)
        self._open(os.fspath(path) if isinstance(path, (str, bytes, os.PathLike)) else paths[0] if len(paths) == 1 else f"{paths[0]} and {len(paths) - 1} more", paths, verify)

    def _open(self, path, paths: list[str], verify: bool) -> None:
        self.path, self.paths, self._verify = path, paths, verify
        self._folder = "" if all(p.startswith("/") for p in paths) else _folder()
        self._columns: dict[str, tuple[int, Type]] = {}
        self._stats, self._zeros = None, {}
        names = [_lib.c_text(os.fsencode(p)) for p in self.paths]
        self._file = lib.brw_open_many((C.c_char_p * len(names))(*names), len(names), 0 if verify else _lib.OPEN_NO_VERIFY)
        self._count()

    @classmethod
    def _of_table(cls, table) -> "File":
        """Takes the table in memory that `table` points to, and sets this to None: from then on the File has to free it."""
        self = cls.__new__(cls)
        self.path, self.paths, self._verify, self._folder, self._columns, self._stats, self._zeros = "a table in memory", [], True, "", {}, None, {}
        self._file, table.value = table.value, None
        self._count()
        return self

    def _count(self) -> None:
        self.num_rows: int = lib.brw_num_rows(self._file)
        self.num_columns: int = lib.brw_num_cols(self._file)
        self.num_row_groups: int = lib.brw_num_rgs(self._file)

    def close(self) -> None:
        """Close the file. Results and streams that were made from it stay valid."""
        file, self._file = self._file, None
        if file:
            lib.brw_close(file)

    def __del__(self): self.close()
    def __reduce__(self):
        if self.paths:
            return _again, (type(self), self.path, [os.path.join(self._folder, p) for p in self.paths], self._verify)
        from .writer import in_memory
        return in_memory, (self.scan().to_arrow(),)

    def __enter__(self): return self
    def __exit__(self, *error): self.close()

    def __repr__(self):
        files = f"{len(self.paths)} files, " if len(self.paths) > 1 else ""
        return f"<barrow.File {self.path!r}: {files}{self.num_rows:,} rows, {self.num_columns} columns, {self.num_row_groups} row groups>"

    # ---- what is in it ----

    @cached_property
    def column_names(self) -> list[str]:
        return [lib.brw_col_name(self._handle(), i) for i in range(self.num_columns)]

    @cached_property
    def schema(self) -> pa.Schema:
        file = self._handle()
        return pa.schema([(name, _type_at(file, i).arrow) for i, name in enumerate(self.column_names)])

    def describe(self, column: str, row_group: int | None = None) -> list[str] | str:
        """The encoding tree of a column, such as 'dict[23](bitpack, fsst)', in one row group or in each."""
        index, _ = self._column(column)
        if row_group is not None and not 0 <= operator.index(row_group) < self.num_row_groups:
            raise IndexError(f"row group {row_group}; the file has {self.num_row_groups}")
        found = [_lib.describe(self._handle(), rg, index) for rg in (range(self.num_row_groups) if row_group is None else [row_group])]
        return found if row_group is None else found[0]

    def sizes(self) -> dict[str, int]:
        """The bytes that each column takes in the file. Columns with the same name are added up."""
        file, sizes = self._handle(), dict.fromkeys(self.column_names, 0)
        for i, name in enumerate(self.column_names):
            sizes[name] += sum(lib.brw_chunk_bytes(file, rg, i) for rg in range(self.num_row_groups))
        return sizes

    def verify(self) -> None:
        """Check all of the file as it is now. Raises BarrowError when any byte is not the one that was written."""
        lib.brw_verify(self._handle())

    def drop_cache(self) -> None:
        """Close the chunks that were opened, as if the file was new. No other thread may use it meanwhile."""
        lib.brw_drop_cache(self._handle())

    # ---- reading ----

    def scan(self, columns: Iterable[str] | None = None, where: Condition | None = None, *, strings: str | None = None,
             threads: int = 0) -> "Scan":
        """The given columns, or all, of the rows that satisfy `where`.

        The result has `__arrow_c_stream__`, so polars, DuckDB and pyarrow read it. Each use reads
        the file again.

        strings    how text columns are handed over: 'view' (utf8_view), 'utf8', 'dict' (codes into a
                   dictionary), or 'auto' ('dict' for columns with few different strings, 'view' for
                   the others). By default other libraries get views, which are the fastest for most
                   text, and to_arrow() gives utf8, because pyarrow cannot sort or filter views.
        threads    that decode; 0 takes all performance cores
        """
        self._handle()
        if strings is not None:
            _mode(strings)
        return Scan(self, self._indexes(columns), self._preds(where), strings, threads)

    def top(self, n: int, order_by: Iterable[str | Column | Order] | str | Column | Order = (), columns: Iterable[str] | None = None,
            where: Condition | None = None, *, offset: int = 0, strings: str = "utf8", threads: int = 0) -> pa.Table:
        """The first `n` of the rows that satisfy `where`, sorted by `order_by`: the given columns of them, or all.

            f.top(10, col("fare").desc(), ["fare", "city"], col("city") != "Paris")

        order_by   columns to sort by, the first one first. "fare" and col("fare") put the smallest value first and nulls
                   last. For another order there are col("fare").desc() and .asc(), both with nulls="first" or "last".
                   Rows that are equal in all of them stay in the order of the file. Without any, these are the first
                   rows of the file
        offset     leaves out so many rows before the first one
        threads    0 takes all performance cores

        This reads only the parts of the file that may hold one of these rows, and the other columns only for them. Text
        sorts by its bytes, and a NaN is the largest number.
        """
        file, mode = self._handle(), _mode(strings)
        orders = [self._order(o) for o in ([order_by] if isinstance(order_by, (str, Expr, Order)) else order_by)]
        cols, preds = self._indexes(columns), self._preds(where)
        offset = _limit(offset, "offset")
        numbers = np.empty(min(_limit(n) + offset, self.num_rows), np.int64)
        found = lib.brw_top(file, *preds, (_lib.Order * len(orders))(*orders), len(orders), len(numbers), threads, _row_numbers(numbers)[0])
        rows, count = _row_numbers(numbers[offset:found])
        return pa.Table.from_batches([_result(lambda *out: lib.brw_take(file, *cols, rows, count, mode, threads, *out))])

    def take(self, rows, columns: Iterable[str] | None = None, *, strings: str = "utf8", threads: int = 0) -> pa.Table:
        """The rows with the given numbers, from 0, in that order. Numbers may repeat."""
        numbers, n = _row_numbers(rows)
        cols, ncols = self._indexes(columns)
        file, mode = self._handle(), _mode(strings)
        return pa.Table.from_batches([_result(lambda *out: lib.brw_take(file, cols, ncols, numbers, n, mode, threads, *out))])

    def query(self, select: Iterable[Agg] | Agg = (), where: Condition | None = None, group_by: Iterable[str | Expr] = (), *,
              order_by: int | str | Order | list[int | str | Order] | None = None, descending: bool = False, limit: int | None = None,
              join: Join | list[Join] | None = None, threads: int = 0, zonemap: bool = True, pushdown: bool = True, late: bool = True, dict_group: bool = True) -> pa.Table:
        """Aggregates of the rows that satisfy `where`, for each group: first the keys, then `select`.

        where      conditions on columns of this file, and of joined ones too: col("price") > part["limit"]
        group_by   names of columns, and values that are calculated, such as col("time").hour().alias("hour")
        order_by   the name of a column of the result, or the index of an aggregate in `select`. For several, a list, the first
                   one first: ["year", col("n").desc()]. Groups that are equal in all of them go by their keys. Nulls come last,
                   except by col("n").desc(nulls="first")
        descending the direction of the names and indexes in `order_by`, but not of col("n").asc()
        join       another table, or several: see Join. This file is best the largest one
        threads    0 takes all performance cores

        Without `order_by` and `limit`, up to 16,384 groups go by their keys, and the order of more
        is not defined. The switches from `zonemap` on turn off one idea each, to measure what it is
        worth. What the query touched is in `last_stats`.
        """
        select = [select] if isinstance(select, Agg) else list(select)
        group_by = [group_by] if isinstance(group_by, (str, Expr, Condition)) else list(group_by)
        q = _lib.Query(file=self._handle(), nthreads=threads, limit=-1 if limit is None else _limit(limit))
        q.flags = (not zonemap) * _lib.Q_NO_ZONEMAP | (not pushdown) * _lib.Q_NO_PUSHDOWN \
            | (not late) * _lib.Q_NO_LATE | (not dict_group) * _lib.Q_NO_DICT_GROUP
        joins = _all_joins(join)

        def find(name: str | Joined) -> tuple[int, Type, int]:
            if isinstance(name, str):
                return *self._column(name), 0
            table = _table_of(name, joins)
            return *joins[table - 1][0].file._column(name.name), table

        own, rest = {0: where}, []
        if isinstance(where, Condition) and any(isinstance(x, Joined) for x in columns_of(where.steps)):
            own, rest = split(where, lambda name: 0 if isinstance(name, str) else _table_of(name, joins), {0, *_always_there(joins)})
        q.preds, q.npreds = self._preds(own.get(0))
        q.njoins, q.joins = len(joins), (_lib.Join * len(joins))(*[self._join(j, up, joins, own.get(i)) for i, (j, up) in enumerate(joins, 1)])
        if rest:
            q.where, q.nwhere = as_array(steps_of(rest, find))
        q.nkeys, q.naggs = len(group_by), len(select)
        q.keys = (_lib.Key * len(group_by))(*[_key(k, find) for k in group_by])
        q.aggs = (_lib.Agg * len(select))(*[_agg(a, find) for a in select])
        names = _distinct([k if isinstance(k, str) else getattr(k, "name", None) or "expr" for k in group_by] + [a.name for a in select])
        orders = [] if order_by is None else order_by if isinstance(order_by, (list, tuple)) else [order_by]
        q.norder, q.order = len(orders), (_lib.Order * len(orders))(*[_order(o, descending, names, group_by, find) for o in orders])
        stats = _lib.QueryStats()
        found = _result(lambda *out: lib.brw_query_run(q, *out, stats))
        self._stats = stats
        return pa.Table.from_arrays(found.columns, names=names)

    @property
    def last_stats(self) -> Stats | None:
        """What the last query touched."""
        s = self._stats
        return s and Stats(*(getattr(s, f) for f in Stats._fields))

    # ---- from names to the structs of the library ----

    def _handle(self) -> int:
        if self._file is None:
            raise ValueError(f"{self.path}: the file is closed")
        return self._file

    def _column(self, name: str | Joined) -> tuple[int, Type]:
        if isinstance(name, Joined):
            raise TypeError(f"{name!r} is a column of a joined table, and only those of one file can be used here. In `where` of its Join it is col({name.name!r})")
        found = self._columns.get(name)
        if found is None:
            file, index = self._handle(), lib.brw_col_index(self._handle(), _lib.c_text(name))
            found = self._columns[name] = index, _type_at(file, index)
        return found

    def _indexes(self, columns):
        if columns is None:
            return None, -1
        indexes = [self._column(_name(c))[0] for c in ([columns] if isinstance(columns, (str, Column)) else columns)]
        return (C.c_int32 * len(indexes))(*indexes), len(indexes)

    def _order(self, order) -> _lib.Order:
        order = order if isinstance(order, Order) else Order(_name(order))
        return _lib.Order(self._column(order.name)[0], _order_flags(order))

    def _preds(self, where: Condition | None):
        if where is not None and not isinstance(where, Condition):
            raise TypeError(f"a condition is made with col, such as col('x') > 5, not {where!r}")
        return make_preds(where, self._column)

    def _join(self, join: Join, up: int, joins: list[tuple[Join, int]], more: Condition | None) -> _lib.Join:
        """`more`: what else the query asks of the rows of this table."""
        other, file = joins[up - 1][0].file if up else self, join.file
        columns = [x for a, b in join.pairs for x in (other._column(a)[0], file._column(b)[0])]
        preds = file._preds(join.where)
        if more is not None:
            preds = make_preds(more if join.where is None else join.where & more, lambda name: file._column(name.name if isinstance(name, Joined) else name))
        return _lib.Join(file._handle(), *preds, HOW[join.how], up, *columns[:2], len(columns) // 2 - 1, (C.c_int32 * (len(columns) - 2))(*columns[2:]))


# ---- from expressions and joins to the structs of the library ----

def _all_joins(join: Join | list[Join] | None, up: int = 0, out: list | None = None) -> list[tuple[Join, int]]:
    """Every join, also those that are joined to a joined table, and which table it is joined to: 0 for the queried one, or its place in
    this list, from 1."""
    out = [] if out is None else out
    for j in join if isinstance(join, (list, tuple)) else [] if join is None else [join]:
        if not isinstance(j, Join) or not isinstance(j.file, File):
            raise TypeError("join takes a barrow.Join of an open file, or a list of them")
        if any(j is other for other, _ in out):
            raise ValueError("a Join is there twice: make another one for the second use of the table")
        out.append((j, up))
        _all_joins(j.join, len(out), out)
    return out


def _always_there(joins: list[tuple[Join, int]]) -> set[int]:
    """The tables that have a row for every row of the result, for they and those above them are joined as "inner"."""
    found = {0}
    for i, (j, up) in enumerate(joins, 1):
        if j.how == "inner" and up in found:
            found.add(i)
    return found


def _table_of(column: Joined, joins: list[tuple[Join, int]]) -> int:
    """The place of the table that has it, from 1."""
    if not joins:
        raise ValueError(f"{column!r} is a column of a joined table, but there is no join")
    if column.join is not None:
        found = [i for i, (j, _) in enumerate(joins, 1) if j is column.join]
        if not found:
            raise ValueError(f"{column!r} is a column of a Join that the query does not have")
    else:
        found = [i for i, (j, _) in enumerate(joins, 1) if len(joins) == 1 or column.name in j.file.column_names]
        if len(found) != 1:
            raise ValueError(f"{len(found) or 'none'} of the joined tables {'have' if found else 'has'} a column '{column.name}'"
                             + (": take it from its Join, as in customer['name']" if found else ""))
    table, = found
    while table:
        j, table = joins[table - 1]
        if j.how in ("semi", "anti", "not in"):
            raise ValueError(f"{column!r} is a column of a table that is joined as {j.how!r}, or of one below it: such a join only tells which rows stay")
    return found[0]


def _key(key, find) -> _lib.Key:
    if not isinstance(key, (str, Expr, Condition)):
        raise TypeError(f"{key!r} is not a group key: that is the name of a column or an expression")
    return _lib.Key(*_value(key, find))


def _agg(agg: Agg, find) -> _lib.Agg:
    if not isinstance(agg, Agg):
        raise TypeError(f"select takes aggregates such as barrow.sum('x'), not {agg!r}; group keys are in the result by themselves")
    if agg.expr is None:
        return _lib.Agg(agg.kind, -1)
    table, *value = _value(agg.expr, find)
    return _lib.Agg(agg.kind, *value, table)


def _value(x: str | Expr | Condition, find) -> tuple:
    """The table and the column, or the steps of an expression."""
    x = as_value(x) if isinstance(x, Condition) else x
    if isinstance(x, str) or len(x.steps) == 1 and x.steps[0][0] == _lib.X_COL:
        column, _, table = find(x if isinstance(x, str) else x.steps[0][1])
        return table, column, None, 0
    return 0, -1, *as_array(steps(x, find))


class Scan:
    """Columns and rows of a file, read when another library asks for them: see File.scan."""

    def __init__(self, file: File, columns, preds, strings: str | None, threads: int):
        self._file, self._columns, self._preds, self._strings, self._threads = file, columns, preds, strings, threads

    def reader(self, strings: str = "view") -> pa.RecordBatchReader:
        """A new stream with a batch for each row group that has rows."""
        out = ArrowArrayStream()
        lib.brw_scan(self._file._handle(), *self._columns, *self._preds, _mode(self._strings or strings), self._threads, out)
        return pa.RecordBatchReader._import_from_c(C.addressof(out))

    def __arrow_c_stream__(self, requested_schema=None):
        return self.reader().__arrow_c_stream__(requested_schema)

    def to_arrow(self) -> pa.Table:
        reader = self.reader("utf8")
        try:
            return reader.read_all()
        except (pa.ArrowException, OSError) as e:
            raise BarrowError(str(e)) from None


_UNFINISHED = re.compile(r"\.\d+-\d+\.tmp(/new)?$")    # the end of the names that writers use until a file is complete


def _folder() -> str:
    try:
        return os.getcwd()
    except OSError:                 # somebody removed it
        return ""


def _again(cls: type[File], path, paths: list[str], verify: bool) -> File:
    """Open exactly these files. A name such as x[1].brw must not become a pattern when its file is gone."""
    file = cls.__new__(cls)
    file._open(path, paths, verify)
    return file


def _paths(given) -> list[str]:
    """All files that a path, a pattern or a list of these stands for."""
    if not isinstance(given, (str, bytes, os.PathLike)):
        if not isinstance(given, Iterable) or hasattr(given, "read"):
            raise TypeError(f"expected a path, a pattern or a list of these, and not {type(given).__name__}")
        paths = [p for one in given for p in _paths(one)]
        if not paths:
            raise ValueError("a table needs one file or more, and the list is empty")
        return paths
    path = os.fsdecode(given)
    if not glob.has_magic(path) or os.path.lexists(path):       # a file may have a * in its name
        return [path]
    found = sorted(p for p in glob.glob(path, recursive=True) if not _UNFINISHED.search(p) and not os.path.isdir(p))
    if "**" in path:            # it goes through links to folders as well, and may find a file in several ways
        found = sorted({os.path.realpath(p): p for p in reversed(found)}.values())
    if not found:
        raise FileNotFoundError(f"no file matches {path}")
    return found


def open(path, *, verify: bool = True) -> File:
    """Open a barrow file, or several files as one table.

    path       of one file, or a pattern such as "logs/*.brw", or a list of these. A pattern stands for all files that match,
               sorted by their paths: * is any part of a name, ? one character, [ab] one of these, and ** any folders. It leaves
               out names that begin with a dot, and files that write_table or append_table has not finished yet.
               The rows of the table are those of the first file, then those of the second one, and so on. All files must have
               the same columns, in the same order and of the same types
    verify     compare a column chunk with its checksum before its first use. Without it, damage to
               the file may give a wrong result and no error.
    """
    return File(path, verify=verify)


def _type_at(file: int, index: int) -> Type:
    format = lib.brw_col_format(file, index)
    if not format:
        raise BarrowError(f"column {index}: the footer describes the column wrongly")
    return parse_type(format)


def _import(array: ArrowArray, schema: ArrowSchema) -> pa.RecordBatch:
    return pa.RecordBatch._import_from_c(C.addressof(array), C.addressof(schema))


def _result(call: Callable[[ArrowArray, ArrowSchema], object]) -> pa.RecordBatch:
    """What a call of the library puts into these two. Ctrl-C is raised right after the call, and then nobody else would free them."""
    out, schema = ArrowArray(), ArrowSchema()
    try:
        call(out, schema)
        return _import(out, schema)
    finally:                    # after the import they are empty
        release(out)
        release(schema)


def _row_numbers(rows):
    """The numbers as int64 in memory that stays while the result is alive, and how many there are."""
    if isinstance(rows, (list, tuple, range)):
        rows = array("q", rows)
    else:
        rows = np.asarray(rows)
        if rows.dtype.kind not in "iu" or rows.ndim != 1:
            raise TypeError(f"rows are given by their numbers, not as {rows.ndim}-dimensional {rows.dtype}")
        if rows.dtype == np.uint64 and rows.size and rows.max() >> 63:
            raise BarrowError(f"row {rows.max()} is not in the file")
        rows = np.require(rows, np.int64, ["C", "W"])
    return (C.c_int64 * len(rows)).from_buffer(rows), len(rows)


def _name(column) -> str:
    if isinstance(column, Column):
        return column.name
    if isinstance(column, str):
        return column
    raise TypeError(f"{column!r} is not the name of a column")


def _distinct(names: list[str]) -> list[str]:
    """Number the names that are there more than once: sum_expr, sum_expr_2."""
    out = []
    for name in names:
        new, k = name, 1
        while new in out:
            new, k = f"{name}_{k + 1}", k + 1
        out.append(new)
    return out


def _mode(strings: str) -> int:
    if strings not in _STRINGS:
        raise ValueError(f"strings is {strings!r}; it can be {', '.join(_STRINGS)}")
    return _STRINGS[strings]


def _limit(limit: int, name: str = "limit") -> int:
    limit = operator.index(limit)       # an integer of numpy may be too small for a sum
    if limit < 0:
        raise ValueError(f"the {name} is {limit}")
    return min(limit, (1 << 63) - 1)


def _order_flags(order: Order) -> int:
    return order.descending * _lib.ORDER_DESC | (order.nulls == "first") * _lib.ORDER_NULLS_FIRST


def _order(order_by: int | str | Expr | Order, descending: bool, names: list[str], keys: list, find) -> _lib.Order:
    """An output column to sort by."""
    if isinstance(order_by, _Named):
        order_by = order_by.desc() if descending else order_by.asc()
    if not isinstance(order_by, (str, Order)):              # the number of an aggregate
        try:
            i = operator.index(order_by)
        except TypeError:
            raise TypeError(f"order_by takes the name of a column of the result, the index of an aggregate in `select`, or col('n').desc(), not {order_by!r}") from None
        if not 0 <= i < len(names) - len(keys):
            raise ValueError(f"order_by is {i}, and there are {len(names) - len(keys)} aggregates")
        return _lib.Order(len(keys) + i, descending * _lib.ORDER_DESC)
    order = order_by if isinstance(order_by, Order) else Order(order_by, descending)
    if isinstance(order.name, Joined):          # its name in the result may be another one
        column, _, table = find(order.name)
        for i, k in enumerate(keys):
            if isinstance(k, Expr) and len(k.steps) == 1 and isinstance(k.steps[0][1], Joined) and find(k.steps[0][1])[::2] == (column, table):
                return _lib.Order(i, _order_flags(order))
        raise ValueError(f"order_by is {order.name!r}, which is not in group_by")
    if order.name not in names:
        raise ValueError(f"order_by is {order.name!r}; the result has {', '.join(names)}")
    return _lib.Order(names.index(order.name), _order_flags(order))
