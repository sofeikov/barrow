"""Writing Arrow data to a barrow file."""

import ctypes as C
import os
from collections.abc import Iterable, Iterator, Mapping

import pyarrow as pa

from ._lib import ENCODINGS, TEXT_AUTO, TEXT_FAST, TEXT_SMALL, ArrowArray, ArrowSchema, WriteOpts, c_text, lib, release

_TEXT = {"fast": TEXT_FAST, "auto": TEXT_AUTO, "small": TEXT_SMALL}


def write_table(data, path, *, rg_rows: int = 131072, max_depth: int = 2, disable: Iterable[str] = (), threads: int = 0,
                text: str | Mapping[str, str] = "fast") -> None:
    """Write `data` to `path`.

    `data` is a pyarrow Table, RecordBatch or RecordBatchReader, or any object with
    `__arrow_c_stream__` or `__arrow_c_array__`, such as a polars DataFrame or a DuckDB relation. A
    stream is written as it arrives, so it may be larger than memory.

    rg_rows    rows in a row group, a multiple of 1,024
    max_depth  how many levels of encodings may lie below the first one
    disable    encodings that the writer must not use, by name: see `barrow._lib.ENCODINGS`
    threads    threads that encode the columns of a row group; 0 takes all performance cores
    text       where long strings are compressed with zstd, which makes them smaller than the usual
               FSST and slower to read: "fast" nowhere, "auto" in dictionaries where that saves
               much, "small" wherever the strings take 10% less, and at a higher level that takes
               longer to write. A dict sets it for each column by name, and "*" stands for all that are
               not named: {"url": "fast", "*": "small"}. Without "*" these are "fast"

    The file appears at `path` when all of it is written. After an error nothing is left of it, and
    a file that was there before stays.
    """
    if rg_rows <= 0:
        raise ValueError(f"rg_rows is {rg_rows}; it must be positive")
    opts, named = WriteOpts(rg_rows, max_depth, _mask(disable), threads), None
    if isinstance(text, Mapping):
        named = {column: _profile(f"text[{column!r}]", name) for column, name in text.items()}
    else:
        opts.text = _profile("text", text, ", or a dict from names of columns to these")
    schema, groups = _row_groups(data, rg_rows)
    if named is not None:
        opts.col_text = (C.c_int32 * len(schema))(*_of_columns(named, schema))
    for name in schema.names:
        c_text(name)
    exported = ArrowSchema()
    schema._export_to_c(C.addressof(exported))
    try:
        writer = lib.brw_writer_open(c_text(os.fsencode(path)), C.byref(exported), C.byref(opts))
    finally:
        release(exported)
    try:
        for batch in groups:
            _write(writer, batch)
    except BaseException:
        lib.brw_writer_abort(writer)
        raise
    lib.brw_writer_close(writer)


def _write(writer, batch: pa.RecordBatch) -> None:
    exported = ArrowArray()
    batch._export_to_c(C.addressof(exported))
    try:
        lib.brw_writer_write(writer, C.byref(exported))
    finally:
        release(exported)


def _mask(names: Iterable[str]) -> int:
    mask = 0
    for name in [names] if isinstance(names, str) else names:
        if name not in ENCODINGS:
            raise ValueError(f"there is no encoding '{name}'; there are {', '.join(ENCODINGS)}")
        mask |= 1 << ENCODINGS[name]
    return mask


def _profile(what: str, name, more: str = "") -> int:
    if not isinstance(name, str) or name not in _TEXT:
        raise ValueError(f"{what} is {name!r}; it must be one of {', '.join(_TEXT)}{more}")
    return _TEXT[name]


def _of_columns(named: dict[str, int], schema: pa.Schema) -> list[int]:
    """The profile of each column. A name that can have no effect is taken for a mistake."""
    names, types = schema.names, {}
    for name, t in zip(names, schema.types):
        types.setdefault(name, []).append(t)
    for column in named:
        if column == "*":
            continue
        if column not in types:
            raise ValueError(f"text[{column!r}]: there is no column {column!r}")
        if not any(_is_text(t) for t in types[column]):
            raise ValueError(f"text[{column!r}]: the column has no text, its type is {types[column][0]}")
    others = named.get("*", TEXT_FAST)
    return [named.get(name, others) for name in names]


# ---- row groups ----

def _row_groups(data, rows: int) -> tuple[pa.Schema, Iterator[pa.RecordBatch]]:
    """The schema without dictionaries, and batches of exactly `rows` rows, the last one excepted."""
    if isinstance(data, pa.RecordBatch):
        data = pa.Table.from_batches([data])
    if isinstance(data, pa.Table):
        schema = _plain(data.schema)
        return schema, _of_table(data, schema, rows)
    if not isinstance(data, pa.RecordBatchReader):
        if hasattr(data, "__arrow_c_stream__"):
            data = pa.RecordBatchReader.from_stream(data)
        elif hasattr(data, "__arrow_c_array__"):
            return _row_groups(pa.record_batch(data), rows)
        else:
            raise TypeError(f"cannot write a {type(data).__name__}: it is not Arrow data and has no __arrow_c_stream__")
    schema = _plain(data.schema)
    return schema, _of_stream(data, schema, rows)


def _plain(schema: pa.Schema) -> pa.Schema:
    return pa.schema([pa.field(f.name, _decoded(f.type), f.nullable) for f in schema])


# All forms of a string type are stored alike. The offsets of a plain string array end at 2 GB, and
# the strings of a row group may take more. pyarrow cannot look up views in a dictionary.
_WIDE = {pa.string(): pa.large_string(), pa.binary(): pa.large_binary()}
_NOT_VIEWS = {pa.string_view(): pa.large_string(), pa.binary_view(): pa.large_binary()}


def _decoded(t: pa.DataType) -> pa.DataType:
    """The type in which a column of this type goes to the library."""
    if pa.types.is_dictionary(t):
        t = _NOT_VIEWS.get(t.value_type, t.value_type)
    return _WIDE.get(t, t)


def _is_text(t: pa.DataType) -> bool:
    """Of a type from `_plain`. An extension type, such as JSON, is stored as the type below it."""
    t = getattr(t, "storage_type", t)
    return t in _WIDE or t in _WIDE.values() or t in _NOT_VIEWS


def _of_table(table: pa.Table, schema: pa.Schema, rows: int) -> Iterator[pa.RecordBatch]:
    for at in range(0, table.num_rows, rows):
        part = table.slice(at, rows)
        # Column by column, because chunks may end at other rows in each: only those that are cut
        # inside this row group are copied.
        yield _batch([c.chunks for c in part.columns], schema, min(rows, table.num_rows - at))


def _of_stream(reader: pa.RecordBatchReader, schema: pa.Schema, rows: int) -> Iterator[pa.RecordBatch]:
    parts, have = [], 0
    for batch in reader:
        while have + batch.num_rows >= rows:
            head = batch.slice(0, rows - have)
            yield _stack(parts + [head], schema)
            batch = batch.slice(rows - have)
            parts, have = [], 0
        if batch.num_rows:
            parts.append(batch)
            have += batch.num_rows
    if parts:
        yield _stack(parts, schema)


def _stack(parts: list[pa.RecordBatch], schema: pa.Schema) -> pa.RecordBatch:
    return _batch([[p.column(i) for p in parts] for i in range(len(schema))], schema, sum(p.num_rows for p in parts))


def _batch(columns: list[list[pa.Array]], schema: pa.Schema, rows: int) -> pa.RecordBatch:
    if not columns:                       # from_arrays would take this for a batch without rows
        return pa.record_batch({"none": pa.nulls(rows)}).select([])
    return pa.RecordBatch.from_arrays([_join(chunks, t) for chunks, t in zip(columns, schema.types)], schema=schema)


def _join(chunks: list[pa.Array], t: pa.DataType) -> pa.Array:
    chunks = [_as(c, t) for c in chunks if len(c)]
    return chunks[0] if len(chunks) == 1 else pa.concat_arrays(chunks)


def _as(array: pa.Array, t: pa.DataType) -> pa.Array:
    if pa.types.is_dictionary(array.type):
        return array.dictionary.cast(t).take(array.indices)
    return array if array.type == t else array.cast(t)
