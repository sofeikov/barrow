"""ctypes declarations of include/barrow.h.

`lib` gives every function under its C name, with its types set and its errors turned into
`BarrowError`. A function is looked up when it is first used, so this module also loads with a
library that does not have all of them.
"""

import ctypes as C
import os
import sys
from pathlib import Path


class BarrowError(Exception):
    """An error reported by the library."""


# ---- Arrow C data interface ----

class ArrowSchema(C.Structure):
    pass


class ArrowArray(C.Structure):
    pass


class ArrowArrayStream(C.Structure):
    pass


ArrowSchema._fields_ = [
    ("format", C.c_char_p),
    ("name", C.c_char_p),
    ("metadata", C.c_void_p),
    ("flags", C.c_int64),
    ("n_children", C.c_int64),
    ("children", C.POINTER(C.POINTER(ArrowSchema))),
    ("dictionary", C.POINTER(ArrowSchema)),
    ("release", C.CFUNCTYPE(None, C.POINTER(ArrowSchema))),
    ("private_data", C.c_void_p),
]
ArrowArray._fields_ = [
    ("length", C.c_int64),
    ("null_count", C.c_int64),
    ("offset", C.c_int64),
    ("n_buffers", C.c_int64),
    ("n_children", C.c_int64),
    ("buffers", C.POINTER(C.c_void_p)),
    ("children", C.POINTER(C.POINTER(ArrowArray))),
    ("dictionary", C.POINTER(ArrowArray)),
    ("release", C.CFUNCTYPE(None, C.POINTER(ArrowArray))),
    ("private_data", C.c_void_p),
]
ArrowArrayStream._fields_ = [
    ("get_schema", C.CFUNCTYPE(C.c_int, C.POINTER(ArrowArrayStream), C.POINTER(ArrowSchema))),
    ("get_next", C.CFUNCTYPE(C.c_int, C.POINTER(ArrowArrayStream), C.POINTER(ArrowArray))),
    ("get_last_error", C.CFUNCTYPE(C.c_char_p, C.POINTER(ArrowArrayStream))),
    ("release", C.CFUNCTYPE(None, C.POINTER(ArrowArrayStream))),
    ("private_data", C.c_void_p),
]


def release(struct) -> None:
    """Release an Arrow struct that this side owns, unless its content has moved elsewhere."""
    if struct.release:
        struct.release(C.byref(struct))


# ---- structs of barrow.h ----

class WriteOpts(C.Structure):       # brw_write_opts
    _fields_ = [
        ("rg_rows", C.c_uint32), ("max_depth", C.c_int32), ("disable", C.c_uint32), ("nthreads", C.c_int32),
        ("text", C.c_int32), ("col_text", C.POINTER(C.c_int32)),
    ]


class Bytes(C.Structure):           # brw_bytes
    _fields_ = [("p", C.c_char_p), ("len", C.c_uint64)]


class Expr(C.Structure):            # brw_expr
    pass


class Pred(C.Structure):            # brw_pred
    _fields_ = [
        ("col", C.c_int32), ("op", C.c_int32), ("nvals", C.c_int32), ("nexpr", C.c_int32),
        ("i64", C.POINTER(C.c_int64)), ("f64", C.POINTER(C.c_double)), ("str", C.POINTER(Bytes)), ("expr", C.POINTER(Expr)),
    ]


Expr._fields_ = [
    ("op", C.c_int32), ("col", C.c_int32), ("value", C.c_double), ("i64", C.c_int64), ("str", Bytes),
    ("type", C.c_char_p), ("preds", C.POINTER(Pred)), ("npreds", C.c_int32), ("table", C.c_int32),
]


class Agg(C.Structure):             # brw_agg
    _fields_ = [("kind", C.c_int32), ("col", C.c_int32), ("expr", C.POINTER(Expr)), ("nexpr", C.c_int32), ("table", C.c_int32)]


class Key(C.Structure):             # brw_key
    _fields_ = [("table", C.c_int32), ("col", C.c_int32), ("expr", C.POINTER(Expr)), ("nexpr", C.c_int32), ("pad", C.c_int32)]


class Join(C.Structure):            # brw_join
    _fields_ = [
        ("file", C.c_void_p), ("preds", C.POINTER(Pred)), ("npreds", C.c_int32), ("kind", C.c_int32),
        ("table", C.c_int32), ("col", C.c_int32), ("key", C.c_int32), ("nmore", C.c_int32), ("more", C.POINTER(C.c_int32)),
    ]


class Order(C.Structure):           # brw_order
    _fields_ = [("col", C.c_int32), ("flags", C.c_int32)]


class Query(C.Structure):           # brw_query
    _fields_ = [
        ("file", C.c_void_p), ("preds", C.POINTER(Pred)), ("npreds", C.c_int32), ("nkeys", C.c_int32),
        ("keys", C.POINTER(Key)), ("aggs", C.POINTER(Agg)), ("naggs", C.c_int32), ("norder", C.c_int32),
        ("order", C.POINTER(Order)), ("limit", C.c_int64), ("joins", C.POINTER(Join)), ("njoins", C.c_int32), ("nthreads", C.c_int32),
        ("flags", C.c_uint32), ("nwhere", C.c_int32), ("where", C.POINTER(Expr)),
    ]


class QueryStats(C.Structure):      # brw_query_stats
    _fields_ = [
        ("rows_scanned", C.c_uint64), ("rows_passed", C.c_uint64), ("rgs_total", C.c_uint64),
        ("rgs_pruned", C.c_uint64), ("bytes_touched", C.c_uint64),
    ]


# ---- constants of barrow.h ----

ENCODINGS = {
    "const": 0, "raw": 1, "bitpack": 2, "decimal": 3, "dict": 4, "rle": 5, "sparse": 6, "str_raw": 7, "fsst": 8,
    "scale": 9, "front": 10, "zstd": 11,
}
TEXT_FAST, TEXT_AUTO, TEXT_SMALL = range(3)
OPEN_NO_VERIFY = 2
OP_GT, OP_GE, OP_LT, OP_LE, OP_EQ, OP_NE, OP_BETWEEN, OP_IN, OP_PREFIX, OP_CONTAINS, OP_NOT_CONTAINS, OP_IS_NULL, OP_NOT_NULL = range(13)
OP_AND, OP_OR, OP_NOT, OP_TRUE = range(13, 17)
MAX_NESTED = 100
STR_VIEW, STR_UTF8, STR_DICT, STR_AUTO = range(4)
AGG_COUNT_STAR, AGG_COUNT, AGG_SUM, AGG_MIN, AGG_MAX, AGG_AVG, AGG_COUNT_DISTINCT = range(7)
JOIN_INNER, JOIN_LEFT, JOIN_SEMI, JOIN_ANTI, JOIN_NOT_IN = range(5)
X_COL, X_CONST, X_ADD, X_SUB, X_MUL, X_DIV, X_DEC, X_NULL, X_IDIV, X_MOD, X_MONTHS, X_MONTH_START, X_BYTES, X_CHARS, X_IF, X_STR, X_TYPE, \
    X_CMP, X_AND, X_OR = range(20)
ORDER_DESC, ORDER_NULLS_FIRST = 1, 2
Q_NO_ZONEMAP, Q_NO_PUSHDOWN, Q_NO_LATE, Q_NO_DICT_GROUP = 1, 2, 4, 8


# ---- functions ----

def _path() -> Path:
    given = os.environ.get("BARROW_LIB")
    if given:
        return Path(given)
    build = Path(__file__).resolve().parents[2] / "build"
    names = ["libbarrow.dylib", "libbarrow.so"]
    if sys.platform != "darwin":
        names.reverse()
    for name in names:
        if (build / name).exists():
            return build / name
    raise ImportError(f"there is no {names[0]} in {build}: run 'make', or set BARROW_LIB to the path of the library")


def _status(result, func, args):
    if result < 0:
        raise BarrowError(_last_error())
    return result


def _pointer(result, func, args):
    if not result:
        raise BarrowError(_last_error())
    return result


def _text(result, func, args):
    if result is None:              # b"" is an answer: a column may have the name ""
        raise BarrowError(_last_error())
    return result.decode()


def c_text(text: str | bytes) -> bytes:
    """`text` for a char * argument. C would drop what follows a zero byte without a word."""
    text = text.encode() if isinstance(text, str) else text
    if 0 in text:
        raise ValueError(f"{text.decode(errors='replace')!r} has a zero byte in it")
    return text


_file, _writer = C.c_void_p, C.c_void_p
_i32s, _i64s = C.POINTER(C.c_int32), C.POINTER(C.c_int64)

# name: (result, error check, arguments)
_FUNCTIONS = {
    "brw_last_error": (C.c_char_p, None, []),
    "brw_writer_open": (C.c_int, _status, [C.POINTER(_writer), C.c_char_p, C.POINTER(ArrowSchema), C.POINTER(WriteOpts)]),
    "brw_writer_table": (C.c_int, _status, [_writer, C.POINTER(_file)]),
    "brw_writer_append": (C.c_int, _status, [C.POINTER(_writer), C.c_char_p, C.POINTER(ArrowSchema), C.POINTER(WriteOpts), C.POINTER(ArrowArray), C.POINTER(ArrowSchema)]),
    "brw_writer_rg_size": (C.c_uint32, None, [_writer]),
    "brw_writer_write": (C.c_int, _status, [_writer, C.POINTER(ArrowArray)]),
    "brw_writer_close": (C.c_int, _status, [_writer]),
    "brw_writer_abort": (None, None, [_writer]),
    "brw_open_many": (_file, _pointer, [C.POINTER(C.c_char_p), C.c_uint32, C.c_int]),
    "brw_close": (None, None, [_file]),
    "brw_drop_cache": (None, None, [_file]),
    "brw_num_rows": (C.c_uint64, None, [_file]),
    "brw_num_cols": (C.c_uint32, None, [_file]),
    "brw_num_rgs": (C.c_uint32, None, [_file]),
    "brw_rg_rows": (C.c_uint32, None, [_file, C.c_uint32]),
    "brw_col_name": (C.c_char_p, _text, [_file, C.c_uint32]),
    "brw_col_format": (C.c_char_p, _text, [_file, C.c_uint32]),
    "brw_col_index": (C.c_int, _status, [_file, C.c_char_p]),
    "brw_chunk_bytes": (C.c_uint64, None, [_file, C.c_uint32, C.c_uint32]),
    "brw_describe": (C.c_int, _status, [_file, C.c_uint32, C.c_uint32, C.c_char_p, C.c_size_t]),
    "brw_verify": (C.c_int, _status, [_file]),
    "brw_scan": (C.c_int, _status, [_file, _i32s, C.c_int32, C.POINTER(Pred), C.c_int32, C.c_int, C.c_int, C.POINTER(ArrowArrayStream)]),
    "brw_take": (C.c_int, _status, [_file, _i32s, C.c_int32, _i64s, C.c_size_t, C.c_int, C.c_int, C.POINTER(ArrowArray), C.POINTER(ArrowSchema)]),
    "brw_top": (C.c_int64, _status, [_file, C.POINTER(Pred), C.c_int32, C.POINTER(Order), C.c_int32, C.c_int64, C.c_int, _i64s]),
    "brw_query_run": (C.c_int, _status, [C.POINTER(Query), C.POINTER(ArrowArray), C.POINTER(ArrowSchema), C.POINTER(QueryStats)]),
}


class _Library:
    def __init__(self):
        self._dll = C.CDLL(str(_path()))

    def __getattr__(self, name):
        if name not in _FUNCTIONS:
            raise AttributeError(name)
        try:
            fn = self._dll[name]       # a new object, which nobody else configures
        except AttributeError:
            raise NotImplementedError(f"{self._dll._name} has no function {name}") from None
        fn.restype, check, fn.argtypes = _FUNCTIONS[name]
        if check:
            fn.errcheck = check
        setattr(self, name, fn)        # the next use finds it without this method
        return fn


lib = _Library()


def _last_error() -> str:
    return (lib.brw_last_error() or b"").decode(errors="replace")


def describe(file, rg: int, col: int) -> str:
    """The encoding tree of a chunk as text."""
    text = C.create_string_buffer(256)
    need = lib.brw_describe(file, rg, col, text, len(text))
    if need >= len(text):
        text = C.create_string_buffer(need + 1)
        lib.brw_describe(file, rg, col, text, len(text))
    return text.value.decode()
