"""barrow files as tables of DuckDB. `import duckdb` still gives the real one, here and elsewhere."""

import ctypes as C
import functools
import threading
from collections.abc import Callable, Iterator
from concurrent.futures import ThreadPoolExecutor
from fractions import Fraction
from typing import NamedTuple

import numpy as np
import pyarrow as pa
import pyarrow.acero as acero
import pyarrow.compute as pc
import pyarrow.dataset

from . import _lib
from .convert import _NS, Type, in_128_bits, make_pred, parse_type
from .expr import Condition
from .file import File, Scan, _type_at, open

_COMPARE = {
    "greater": _lib.OP_GT, "greater_equal": _lib.OP_GE, "less": _lib.OP_LT, "less_equal": _lib.OP_LE,
    "equal": _lib.OP_EQ, "not_equal": _lib.OP_NE,
}
MOST_NOT_IN = 100       # x NOT IN (...) needs a test for each constant. For 256 integers pyarrow is as fast

Test = tuple[str, int, list]    # column, operation, constants as they are stored


class ScanInfo(NamedTuple):
    """What DuckDB asked for in a scan, and who tests its filter."""
    columns: list[str]
    tests: int                      # conditions on one column that barrow tests
    rest: pc.Expression | None      # the filter, if pyarrow tests it on the rows that are left


class Scanner(NamedTuple):
    """The part of pyarrow's Scanner that DuckDB uses."""
    to_reader: Callable[[], pa.RecordBatchReader]


class Dataset(pyarrow.dataset.Dataset):
    """A barrow file for the FROM of DuckDB, which takes subclasses of this class and calls `schema` and `scanner`."""

    def __init__(self, source, where: Condition | None = None, *, threads: int = 0):
        self.file = source if isinstance(source, File) else open(source)
        self.last_scan: ScanInfo | None = None
        self._where = self.file._preds(where)
        self._threads = threads
        self._index = {name: i for i, name in enumerate(_names(self.file.column_names))}
        self._types = [_type_at(self.file._handle(), i) for i in self._index.values()]

    def __repr__(self):
        return f"<a table for DuckDB: {self.file!r}>"

    @functools.cached_property
    def schema(self) -> pa.Schema:
        # Batches have other types for text. If one column here were a view, DuckDB would hand over no filter at all.
        return pa.schema([(name, _shown(t.arrow)) for name, t in zip(self._index, self._types)])

    def scanner(self, columns: list[str] | None = None, filter: pc.Expression | None = None, **options) -> Scanner:
        """The rows that satisfy the filter. DuckDB does not test it again, so every row must be right."""
        columns = list(self._index) if columns is None else columns
        return self._scanner(columns, None) if filter is None else _on_deep_stack(lambda: self._scanner(columns, filter))

    def _scanner(self, columns: list[str], filter: pc.Expression | None) -> Scanner:
        tests, whole, used = [], True, []
        if filter is not None:
            self._filter = filter       # so that DuckDB does not drop the last reference: that takes a deep stack too
            try:
                tree, used = _parse(filter)
                tests, whole = self._tests(tree)
            except (LookupError, ValueError, RecursionError):       # an expression of a form that is not known here
                tests, whole, used = [], False, list(self._index)
        self.last_scan = ScanInfo(columns, len(tests), None if whole else filter)
        if whole:
            scan = self._scan(columns, tests)
            return Scanner(lambda: _reader(scan, columns, columns))
        read = list(dict.fromkeys(columns + used)) or list(self._index)[:1]
        scan = self._scan(read, tests)
        return Scanner(lambda: _reader(scan, read, columns, filter, used))

    def _type(self, column: str) -> Type:
        return self._types[self._index[column]]

    def _scan(self, columns: list[str], tests: list[Test]) -> Scan:
        """As File.scan, but names are those of `schema`, and constants need no conversion."""
        indexes = [self._index[x] for x in columns]
        preds = [*(self._where[0] or ()), *(make_pred(self._index[x], _stored(self._type(x)), x, op, tuple(values)) for x, op, values in tests)]
        return Scan(self.file, ((C.c_int32 * len(indexes))(*indexes), len(indexes)), ((_lib.Pred * len(preds))(*preds), len(preds)), "auto", self._threads)

    def _tests(self, e) -> tuple[list[Test], bool]:
        """What barrow can test of a parsed filter. All of it must hold. And whether that is the whole filter."""
        match e:
            case ["and_kleene", *parts]:
                parts = [self._tests(part) for part in parts]
                return [test for tests, _ in parts for test in tests], all(whole for _, whole in parts)
            case ["or_kleene", *parts]:
                column, values = None, []
                for part in parts:
                    match self._tests(part):
                        case [(x, _lib.OP_EQ | _lib.OP_IN, some)], True if column in (None, x):
                            column, values = x, values + some
                        case _:
                            return [], False
                return [(column, _lib.OP_IN, values)], True
            case ["is_valid", str(x)]:
                return [(x, _lib.OP_NOT_NULL, [])], True
            case ["is_null", str(x), options] if not options[0]["nan_is_null"].as_py():
                return [(x, _lib.OP_IS_NULL, [])], True
            case ["is_in", str(x), options]:
                values = _values(options.field("value_set").flatten(), self._type(x))
                if values is not None and all(v == v for v in values):      # pyarrow finds a NaN in a list, and barrow does not
                    return [(x, _lib.OP_IN, values)], True
            case ["if_else", ["is_valid", str(x)], inner, pa.Array() as other] if other.null_count:
                # x IN (...), written so that a null gives null. A zero is not in the list, but before it: x = 0 OR ...
                match self._tests(inner):
                    case [(y, _lib.OP_EQ | _lib.OP_IN, values)], True if x == y:
                        return [(x, _lib.OP_IN, values)], True
            case ["invert", ["if_else", *_] as inner]:
                match self._tests(inner):
                    case [(x, _lib.OP_IN, values)], True if 0 < len(values) <= MOST_NOT_IN:
                        return [(x, _lib.OP_NE, [v]) for v in values], True
            case [op, str(x), pa.Array() as constant] if op in _COMPARE:
                values = _values(constant, self._type(x))
                if values is not None:
                    return [(x, _COMPARE[op], values)], True
        return [], False

    def _refuse(self, *args, **options):
        raise NotImplementedError("only DuckDB can read this table; its `file` gives the barrow file, which has scan and query")

    # Without a dataset of pyarrow behind this one, most of these would end the process.
    count_rows = filter = get_fragments = head = join = join_asof = partition_expression = replace_schema = sort_by = _refuse
    take = to_batches = to_table = _refuse


def dataset(source, where: Condition | None = None, *, threads: int = 0) -> Dataset:
    """A barrow file for the FROM of DuckDB, given by its path or as an open File."""
    return Dataset(source, where, threads=threads)


def _names(given: list[str]) -> list[str]:
    """Names that DuckDB takes as they are. `x` and `X` are the same to it, but `é` and `É` are not, as in bytes.lower().
    It refuses empty ones."""
    out, seen = [], set()
    for i, name in enumerate(given):
        name = new = name or f"v{i}"
        k = 0
        while new.encode().lower() in seen:
            k += 1
            new = f"{name}_{k}"
        seen.add(new.encode().lower())
        out.append(new)
    return out


# ---- types and constants ----

_COARSE, _MICROS = (pa.timestamp("s"), pa.timestamp("ms")), pa.timestamp("us")


def _shown(t: pa.DataType) -> pa.DataType:
    """The type that DuckDB sees. It compares a TIMESTAMP with one of seconds or milliseconds itself, on the decoded
    column, and hands over nothing. Its reader for Parquet turns these into TIMESTAMP too."""
    return _MICROS if t in _COARSE else in_128_bits(t)


def _stored(t: Type) -> Type:
    """The type of the constants that `_values` gives for a column."""
    return t if t.kind in ("int", "float", "decimal", "str", "bytes") else parse_type("l")


def _values(constants: pa.Array, t: Type) -> list | None:
    """Constants as the column stores them: dates and times are integers, or lie between two of them when their unit is
    finer. None if one is null or of another type."""
    a, b = constants.type, t.arrow
    if constants.null_count:
        return None
    if pa.types.is_timestamp(a) and pa.types.is_timestamp(b) and (a.tz is None) == (b.tz is None):     # which zone does not matter
        return [v * Fraction(_NS[a.unit], t.step) for v in constants.cast(pa.int64()).to_pylist()]
    if a != b and not (pa.types.is_decimal(a) and pa.types.is_decimal(b)):
        return None
    if _stored(t) is not t:
        constants = constants.cast(pa.int32() if a.bit_width == 32 else pa.int64())
    return constants.to_pylist()


# ---- expressions of pyarrow ----

def _parse(filter: pc.Expression) -> tuple[list, list[str]]:
    """A filter as nested lists [function, argument, ...], and the columns in it. A column is a str. A constant and the
    options of a function are arrays with one value. a AND b AND c is one list, and so is OR: there may be thousands.

    pyarrow does not show what an expression consists of, but it can pickle one. The pickle holds a record batch: its
    columns are the constants, and the metadata of its schema is the tree, as a flat list. Example: x > 5 is
    call greater, field_ref x, literal 0, end greater."""
    _, (data,) = filter.__reduce__()
    batch = pa.ipc.open_file(data).get_batch(0)
    calls, columns = [[]], {}           # the calls that have not ended, and in front of them the place for the result
    for kind, value in _metadata(batch.schema):
        if kind == "call":
            calls.append([value])
            continue
        if kind == "field_ref":
            item = columns[value] = value
        elif kind in ("literal", "options"):
            item = batch.column(int(value))
        elif kind == "end":
            item = calls.pop()
            if item[0] in ("and_kleene", "or_kleene") and item[1][0] == item[0]:
                item[1].extend(item[2:])
                item = item[1]
        else:
            raise ValueError(f"{kind} in an expression")
        calls[-1].append(item)
        if len(calls) == 1:
            return item, list(columns)
    raise ValueError("an expression that does not end")


def _metadata(schema: pa.Schema) -> list[tuple[str, str]]:
    """All pairs in their order. `schema.metadata` is a dict and drops keys that are there twice."""
    exported = _lib.ArrowSchema()
    schema._export_to_c(C.addressof(exported))
    at = exported.metadata

    def number() -> int:
        nonlocal at
        at += 4
        return C.c_int32.from_address(at - 4).value

    def text() -> str:
        nonlocal at
        size = number()
        at += size
        return C.string_at(at - size, size).decode()

    try:
        return [(text(), text()) for _ in range(number())]
    finally:
        _lib.release(exported)


# ---- batches ----

def _reader(scan: Scan, read: list[str], columns: list[str], filter: pc.Expression | None = None, used: list[str] = ()) -> pa.RecordBatchReader:
    """A stream of the scan, which reads the columns `read`. `columns` are the first of them, and only these go out. When
    there is a filter, pyarrow tests it on the columns `used`."""
    reader = scan.reader()
    schema = pa.schema([(name, _shown(t)) for name, t in zip(columns, reader.schema.types)])
    if filter is None and schema == reader.schema:
        return reader
    return pa.RecordBatchReader.from_batches(schema, _batches(reader, read, filter, used, len(columns)))


def _batches(reader: pa.RecordBatchReader, read: list[str], filter: pc.Expression | None, used: list[str], out: int) -> Iterator[pa.RecordBatch]:
    for batch in reader:
        arrays = [a if (t := _shown(a.type)) == a.type else a.cast(t) for a in batch.columns]
        if filter is not None:
            rows = _rows(filter, {name: a for name, a in zip(read, arrays) if name in used} or {"": arrays[0]})
            arrays = [_take(a, rows) for a in arrays]
        batch = pa.RecordBatch.from_arrays(arrays, read).select(range(out))
        if batch.num_rows:
            yield batch


def _rows(filter: pc.Expression, columns: dict[str, pa.Array]) -> np.ndarray:
    """The numbers of the rows that satisfy a filter."""
    table = pa.table({name: _long_text(a) for name, a in columns.items()})
    plan = acero.Declaration.from_sequence([
        acero.Declaration("table_source", acero.TableSourceNodeOptions(table)), acero.Declaration("project", acero.ProjectNodeOptions([filter], ["keep"]))])
    keep = _on_deep_stack(lambda: plan.to_table(use_threads=False))["keep"]
    return np.flatnonzero(keep.fill_null(False))


_starting = threading.Lock()


def _on_deep_stack(work: Callable):
    """What work() gives, in a thread with a stack of 16 MB. pyarrow goes into an expression by recursion. The threads of
    DuckDB have 512 KB on macOS, and 700 conditions joined by OR were enough to end the process. The main thread mostly has
    8 MB, and a new thread would cost a small query 0.4 ms."""
    if threading.get_ident() == threading.main_thread().ident:
        return work()
    with _starting:
        before = threading.stack_size(16 << 20)     # for all threads that start now
        try:
            pool = ThreadPoolExecutor(1)
            result = pool.submit(work)
        finally:
            threading.stack_size(before)
    pool.shutdown()
    return result.result()


_LONG = {pa.string(): pa.large_string(), pa.binary(): pa.large_binary(), pa.string_view(): pa.large_string(), pa.binary_view(): pa.large_binary()}


def _long_text(a: pa.Array) -> pa.Array:
    """Text for the functions of pyarrow. Most do not take views, and a string array has at most 2 GB."""
    t = a.type.value_type if pa.types.is_dictionary(a.type) else a.type
    return a.cast(_LONG[t]) if t in _LONG else a


def _take(a: pa.Array, rows: np.ndarray) -> pa.Array:
    """a.take(rows), and pyarrow 27 cannot do this with string views. The new views point into the same text."""
    if a.type not in (pa.string_view(), pa.binary_view()):
        return a.take(pa.array(rows))
    _, views, *text = a.buffers()
    views = np.frombuffer(views, "V16")[a.offset + rows]
    valid = a.is_valid().take(pa.array(rows)).buffers()[1] if a.null_count else None
    return pa.Array.from_buffers(a.type, len(rows), [valid, pa.py_buffer(views), *text])
