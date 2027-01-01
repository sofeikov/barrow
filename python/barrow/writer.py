"""Writing Arrow data to a barrow file."""

import ctypes as C
import errno
import itertools
import os
from collections.abc import Callable, Iterable, Iterator, Mapping

import pyarrow as pa

from .file import File
from ._lib import ENCODINGS, TEXT_AUTO, TEXT_FAST, TEXT_SMALL, ArrowArray, ArrowSchema, BarrowError, WriteOpts, c_text, lib, release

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
    opts, named, name = *_options(rg_rows, max_depth, disable, threads, text), c_text(os.fsencode(path))
    schema, groups = _row_groups(data, rg_rows)

    def start(writer):
        _with_schema(lib.brw_writer_open, schema, opts, named, writer, name)
        return groups
    _write_all(start)


def in_memory(data, *, threads: int = 0) -> File:
    """A table in memory with the rows of `data`, which can be what write_table takes. It is a File without a file: it can be scanned, queried
    and joined. So the result of one query can be a table of the next one. How many trips of each city had its highest fare?

        best = bw.Join(bw.in_memory(f.query(bw.max("fare"), group_by="city")), "city")
        f.query(bw.count(), col("fare") == best["max_fare"], group_by="city", join=best)

    The values are stored as they are, without compression. `threads` copy the columns; 0 takes all performance cores.
    """
    schema, groups = _row_groups(data, 131072)
    table = C.c_void_p()

    def start(writer):
        _with_schema(lib.brw_writer_open, schema, WriteOpts(0, 0, ~0, threads), None, writer, None)
        return groups
    try:
        _write_all(start, lambda writer: lib.brw_writer_table(writer, C.byref(table)))
        return File._of_table(table)
    finally:
        if table.value:             # Ctrl-C came before the File had it
            lib.brw_close(table)


def append_table(data, path, *, max_depth: int = 2, disable: Iterable[str] = (), threads: int = 0, text: str | Mapping[str, str] = "fast") -> None:
    """Add the rows of `data` to the file at `path`, behind its own.

    `data` can be what write_table takes. It must have the columns of the file, in the same order and of the same types:
    `table.cast(bw.open(path).schema)` may help. The file keeps its rg_rows. It does not keep the other options, so give
    the same as in write_table. Then the result is the file that write_table makes of all rows at once. (With zstd, the number of its
    version may be higher, when only the old last rows needed it.)

    The new file takes the place of the old one when all of it is written. Until then, and after an error, the old one stays as it
    was. Who has it open keeps the rows that it had, and has to open it again to see the new ones. When several threads or processes
    add rows to one file, they do it one after the other. So `data` must not come from a generator that adds rows to the same file: that
    would wait for itself.

    All full row groups stay as they are, and only the last one is written again. So for few rows this costs as much as writing
    131,072. For rows that come in many small portions, collect some first, or write each portion into a file of its own
    and open them as one table: bw.open("logs/*.brw").
    """
    opts, named, name = *_options(0, max_depth, disable, threads, text), c_text(os.fsencode(path))
    schema, batches = _batches(data)
    tail, tail_schema = ArrowArray(), ArrowSchema()

    def start(writer):
        while True:
            try:
                _with_schema(lib.brw_writer_append, schema, opts, named, writer, name, C.byref(tail), C.byref(tail_schema))
                break
            except BarrowError as error:        # a signal came while it waited for another writer: Python handles it here, and it waits again
                if not str(error).endswith(f"it cannot be locked: {os.strerror(errno.EINTR)}"):
                    raise
        last = pa.RecordBatch._import_from_c(C.addressof(tail), C.addressof(tail_schema))
        rows = batches.to_batches() if isinstance(batches, pa.Table) else batches
        return _of_stream(itertools.chain([last], rows), schema, lib.brw_writer_rg_size(writer))
    try:
        _write_all(start)
    finally:
        release(tail)
        release(tail_schema)


def _options(rg_rows: int, max_depth: int, disable: Iterable[str], threads: int, text: str | Mapping[str, str]) -> tuple[WriteOpts, dict[str, int] | None]:
    """The options, and `text` by column. This comes before the data is touched, which may be there for one time only."""
    opts = WriteOpts(rg_rows, max_depth, _mask(disable), threads)
    if isinstance(text, Mapping):
        return opts, {column: _profile(f"text[{column!r}]", name) for column, name in text.items()}
    opts.text = _profile("text", text, ", or a dict from names of columns to these")
    return opts, None


def _with_schema(function, schema: pa.Schema, opts: WriteOpts, named: dict[str, int] | None, writer: C.c_void_p, path: bytes | None, *more) -> None:
    if named is not None:
        opts.col_text = (C.c_int32 * len(schema))(*_of_columns(named, schema))
    for name in schema.names:
        c_text(name)
    exported = ArrowSchema()
    schema._export_to_c(C.addressof(exported))
    try:
        function(C.byref(writer), path, C.byref(exported), C.byref(opts), *more)
    finally:
        release(exported)


def _write_all(start: Callable[[C.c_void_p], Iterable[pa.RecordBatch]], close=lib.brw_writer_close) -> None:
    """`start` puts a writer into its argument and gives the row groups to write.

    Ctrl-C may come at any moment, also in a call of the library, and is raised right after it. What the call returns is lost then.
    A writer that is lost would keep its lock on the file, and everybody who adds rows to it would wait for ever. To look up a function
    for the first time runs Python code, where a second Ctrl-C could come before the call."""
    writer, abort = C.c_void_p(), lib.brw_writer_abort
    try:
        for batch in start(writer):
            _write(writer, batch)
    except BaseException:
        abort(writer)
        raise
    close(writer)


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
    schema, batches = _batches(data)
    if isinstance(batches, pa.Table):
        return schema, _of_table(batches, schema, rows)
    return schema, _of_stream(batches, schema, rows)


def _batches(data) -> tuple[pa.Schema, pa.Table | pa.RecordBatchReader]:
    """The schema without dictionaries, and the data as pyarrow has it."""
    if not isinstance(data, (pa.Table, pa.RecordBatch, pa.RecordBatchReader)):
        if hasattr(data, "__arrow_c_stream__"):
            data = pa.RecordBatchReader.from_stream(data)
        elif hasattr(data, "__arrow_c_array__"):
            data = pa.record_batch(data)
        else:
            raise TypeError(f"cannot write a {type(data).__name__}: it is not Arrow data and has no __arrow_c_stream__")
    if isinstance(data, pa.RecordBatch):
        data = pa.Table.from_batches([data])
    return _plain(data.schema), data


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
    return t if isinstance(t, pa.BaseExtensionType) else _WIDE.get(t, t)      # some of these types have no hash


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


def _of_stream(reader: Iterable[pa.RecordBatch], schema: pa.Schema, rows: int) -> Iterator[pa.RecordBatch]:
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
