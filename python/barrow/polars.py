"""barrow files as polars LazyFrames."""

import functools
import operator
from collections.abc import Callable, Iterator

import polars as pl
import pyarrow as pa
from polars.io.plugins import register_io_source

from . import _lib
from .convert import in_128_bits
from .expr import Agg, Column, Condition, all_of, any_of
from .file import File, open


def scan_polars(source, *, threads: int = 0) -> pl.LazyFrame:
    """A LazyFrame over a barrow file, given as an open File or by what bw.open takes.

    The file reads only the columns that the query needs, and only the rows that satisfy those parts
    of its filters that compare columns with constants. polars does the rest.
    """
    file = source if isinstance(source, File) else open(source)
    types = pa.schema([(f.name, in_128_bits(f.type)) for f in file.schema])
    schema = pl.from_arrow(types.empty_table()).schema

    def read(columns: list[str] | None, predicate: pl.Expr | None, n_rows: int | None, batch_size: int | None) -> Iterator[pl.DataFrame]:
        # n_rows counts rows before the filter, so then polars has to do both.
        where, rest = _split(file, schema, predicate) if n_rows is None else (None, predicate)
        for batch in file.scan(columns, where, threads=threads).reader():
            frame = pl.from_arrow(_narrow(batch))
            if n_rows is not None:
                frame = frame.head(n_rows)
                n_rows -= len(frame)
            yield frame if rest is None else frame.filter(rest)
            if n_rows == 0:
                return

    return register_io_source(read, schema=schema, is_pure=True, explain_name="barrow", explain_detail=str(file.path))


def _narrow(batch: pa.RecordBatch) -> pa.RecordBatch:
    if not any(pa.types.is_decimal256(t) for t in batch.schema.types):
        return batch                            # it has a number of rows also without columns
    return pa.RecordBatch.from_arrays([a.cast(in_128_bits(a.type)) for a in batch.columns], batch.schema.names)


def _split(file: File, schema: pl.Schema, predicate: pl.Expr | None) -> tuple[Condition | None, pl.Expr | None]:
    """What barrow can test of a filter, and what is left."""
    has_nan = functools.cache(lambda name: _has_nan(file, schema, name))
    known, rest = [], []
    for e in [] if predicate is None else _parts(predicate, operator.and_):
        c = _condition(e, schema, has_nan)
        if c is None:
            rest.append(e)
        else:
            known.append(c)
    return all_of(known) if known else None, functools.reduce(operator.and_, rest) if rest else None


def _parts(e: pl.Expr, join: Callable) -> list[pl.Expr]:
    """a, b and c of a | b | c. There may be thousands, too many for recursion."""
    out, todo = [], [e]
    while todo:
        e = todo.pop()
        inputs = e.meta.pop()
        if len(inputs) == 2 and e.meta.eq(join(inputs[1], inputs[0])):
            todo += inputs
        else:
            out.append(e)
    return out


def _condition(e: pl.Expr, schema: pl.Schema, has_nan: Callable[[str], bool], depth: int = 0) -> Condition | None:
    """What means the same as `e` in barrow, also for nulls, if there is such a thing."""
    if depth == _lib.MAX_NESTED:
        return None
    for joined, join in ((all_of, operator.and_), (any_of, operator.or_)):
        parts = _parts(e, join)
        if len(parts) > 1:
            parts = [_condition(part, schema, has_nan, depth + 1) for part in parts]
            return None if None in parts else joined(parts)
    inputs = e.meta.pop()
    if len(inputs) == 1 and e.meta.eq(~inputs[0]):
        inner = _condition(inputs[0], schema, has_nan, depth + 1)
        return None if inner is None else ~inner
    return _test(e, inputs, schema, has_nan)


# Each with the same test in polars. polars writes the constants on either side.
_TESTS = [
    (_lib.OP_GT, lambda x, c: x > c), (_lib.OP_GE, lambda x, c: x >= c), (_lib.OP_LT, lambda x, c: x < c), (_lib.OP_LE, lambda x, c: x <= c),
    (_lib.OP_LT, lambda x, c: c > x), (_lib.OP_LE, lambda x, c: c >= x), (_lib.OP_GT, lambda x, c: c < x), (_lib.OP_GE, lambda x, c: c <= x),
    (_lib.OP_EQ, lambda x, c: x == c), (_lib.OP_NE, lambda x, c: x != c), (_lib.OP_EQ, lambda x, c: c == x), (_lib.OP_NE, lambda x, c: c != x),
    (_lib.OP_IN, lambda x, c: x.is_in(c)), (_lib.OP_PREFIX, lambda x, c: x.str.starts_with(c)),
    (_lib.OP_CONTAINS, lambda x, c: x.str.contains(c, literal=True)),
]


def _test(e: pl.Expr, inputs: list[pl.Expr], schema: pl.Schema, has_nan: Callable[[str], bool]) -> Condition | None:
    """The same if `e` is a test of one column."""
    columns = [i for i in inputs if i.meta.is_column()]
    literals = [i for i in inputs if i.meta.is_literal()][::-1]
    if len(columns) != 1 or len(columns) + len(literals) != len(inputs):
        return None
    x, name = columns[0], columns[0].meta.output_name()
    if not literals:
        return Column(name).is_null() if e.meta.eq(x.is_null()) else Column(name).not_null() if e.meta.eq(x.is_not_null()) else None
    values = _values(schema[name], literals)
    if values is None:
        return None
    if len(literals) == 2:
        op = _lib.OP_BETWEEN if e.meta.eq(x.is_between(*literals)) else None
    else:
        op = next((op for op, test in _TESTS if e.meta.eq(test(x, literals[0]))), None)
    if op is None or (op in (_lib.OP_GT, _lib.OP_GE) and has_nan(name)):
        return None
    return Condition(((name, op, tuple(values)),))


def _values(dtype: pl.DataType, literals: list[pl.Expr]) -> list | None:
    """Constants as Python objects, if they are of the type of the column and stay as they are."""
    out = []
    for literal in literals:
        series = pl.select(literal).to_series()
        if isinstance(series.dtype, pl.List):       # of is_in
            series = series.explode()
        if not (series.dtype == dtype or _exact(series.dtype, dtype)) or series.null_count() or (dtype.is_float() and series.is_nan().any()):
            return None
        # numpy keeps nanoseconds, but knows no time zones.
        naive = dtype.is_temporal() and dtype != pl.Time and getattr(dtype, "time_zone", None) is None
        values = list(series.to_numpy()) if naive else series.to_list()
        if not pl.Series(values, dtype=series.dtype).equals(series):        # a time lost its nanoseconds
            return None
        out += values
    return out


def _exact(a: pl.DataType, b: pl.DataType) -> bool:
    """Whether polars compares two types without rounding a value."""
    return all(t.is_integer() or t.is_decimal() for t in (a, b))


def _has_nan(file: File, schema: pl.Schema, name: str) -> bool:
    """NaN is the largest value in polars, so x > 5 is true for it. barrow's zone maps tell whether there are any."""
    if not schema[name].is_float():
        return False
    top = file.query([Agg(_lib.AGG_MAX, Column(name), "max")], threads=1)["max"][0].as_py()
    return top is not None and top != top
