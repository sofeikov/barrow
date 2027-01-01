"""Column types, and conditions in the values that a column stores.

A constant need not be a value of the column's type: `x > 2.5` on integers, a `datetime` with
microseconds on a column of seconds, 300 on an int8. The comparison is then changed so that it
keeps its meaning. What has no exact meaning is an error, and so is a float that is not what its text
says: 19.99 is no float64, so a column of decimals is compared with Decimal("19.99").
"""

import ctypes as C
import datetime as dt
import math
from collections.abc import Callable
from dataclasses import dataclass, replace
from decimal import Decimal
from fractions import Fraction
from functools import lru_cache

import numpy as np
import pyarrow as pa

from . import _lib
from ._lib import Bytes, Pred

DAY = 86_400 * 10**9            # in nanoseconds
_NS = {"D": DAY, "h": 3600 * 10**9, "m": 60 * 10**9, "s": 10**9, "ms": 10**6, "us": 1000, "ns": 1}
_UNITS = {"s": "s", "m": "ms", "u": "us", "n": "ns"}       # as Arrow format strings write them
_INT64 = (-(1 << 63), (1 << 63) - 1)


@dataclass(frozen=True, slots=True)
class Type:
    arrow: pa.DataType
    kind: str                   # int, float, decimal, str, bytes, date, timestamp, time, duration or null
    low: int = _INT64[0]        # the range of what is stored as an integer
    high: int = _INT64[1]
    step: int = 1               # nanoseconds in 1, for date and time types
    aware: bool = False         # a timestamp with a time zone
    scale: int = 0              # of a decimal, which is stored as the integer value * 10**scale
    format: str = ""            # as Arrow writes the type


@lru_cache(maxsize=None)
def parse_type(format: str) -> Type:
    """The type that an Arrow format string stands for."""
    return replace(_parse(format), format=format)


@lru_cache(maxsize=None)
def type_of(arrow: pa.DataType) -> Type:
    if pa.types.is_dictionary(arrow):               # its format would be that of the codes
        raise TypeError(f"barrow has no values of type {arrow}")
    schema = _lib.ArrowSchema()
    arrow._export_to_c(C.addressof(schema))
    try:
        return parse_type(schema.format.decode())
    except KeyError:
        raise TypeError(f"barrow has no values of type {arrow}") from None
    finally:
        _lib.release(schema)


def _parse(format: str) -> Type:
    if format[:2] == "ts":
        unit, zone = _UNITS[format[2]], format[4:]
        return Type(pa.timestamp(unit, zone or None), "timestamp", step=_NS[unit], aware=bool(zone))
    if format[:2] == "tD":
        return Type(pa.duration(_UNITS[format[2]]), "duration", step=_NS[_UNITS[format[2]]])
    if format[:2] == "tt":
        unit = _UNITS[format[2]]
        return Type(pa.time32(unit) if unit in ("s", "ms") else pa.time64(unit), "time", step=_NS[unit])
    if format[:2] == "d:":
        digits, scale, bits = (*map(int, format[2:].split(",")), 128)[:3]
        return Type(_DECIMALS[bits](digits, scale), "decimal", scale=scale)
    return _TYPES[format]


def in_128_bits(t: pa.DataType) -> pa.DataType:
    """DuckDB and polars have no larger decimals, and DuckDB hands over no filter on smaller ones. Every value fits, as a
    file keeps 64 bits of it."""
    return pa.decimal128(min(t.precision, 38), t.scale) if pa.types.is_decimal(t) else t


_DECIMALS = {32: pa.decimal32, 64: pa.decimal64, 128: pa.decimal128, 256: pa.decimal256}


def _int(arrow: pa.DataType) -> Type:
    bits, signed = arrow.bit_width, pa.types.is_signed_integer(arrow)
    return Type(arrow, "int", -(1 << bits - 1) if signed else 0, (1 << bits - signed) - 1)


_TYPES = {
    "b": Type(pa.bool_(), "int", 0, 1), "f": Type(pa.float32(), "float"), "g": Type(pa.float64(), "float"),
    "u": Type(pa.string(), "str"), "z": Type(pa.binary(), "bytes"), "n": Type(pa.null(), "null"),
    "tdD": Type(pa.date32(), "date", step=_NS["D"]), "tdm": Type(pa.date64(), "date", step=_NS["ms"]),
    **{f: _int(t) for f, t in zip("cCsSiIlL", (pa.int8(), pa.uint8(), pa.int16(), pa.uint16(), pa.int32(), pa.uint32(), pa.int64(), pa.uint64()))},
}


def make_preds(where, find: Callable[..., tuple[int, Type]]) -> tuple:
    """A condition, or None, as the library takes it: an array and its length. `find` gives first the number and the type of a column."""
    if where is None:
        return None, 0
    preds = [Pred(-1, op, x) if name is None else _pred(*find(name)[:2], name, op, x) for name, op, x in where.steps]
    return (Pred * len(preds))(*preds), len(preds)


def _pred(column: int, t: Type, name: str, op: int, constants: tuple) -> Pred:
    """Raises TypeError or ValueError for constants that do not go with the column."""
    pred = Pred(column, op, len(constants))
    if op in (_lib.OP_IS_NULL, _lib.OP_NOT_NULL):
        return pred
    try:
        if t.kind in ("str", "bytes"):
            pred.str = (Bytes * len(constants))(*[_bytes(t, c) for c in constants])
            return pred
        if op in (_lib.OP_PREFIX, _lib.OP_CONTAINS, _lib.OP_NOT_CONTAINS, _lib.OP_LIKE, _lib.OP_NOT_LIKE):
            raise TypeError("only text can start with something, contain it or match a pattern")
        if t.kind == "decimal":
            for c in constants:
                _check_text(c)
        constants = [_plain(c) for c in constants]
        if t.kind == "null":
            pred.op, values = _NEVER
        elif t.kind == "float":
            pred.op, values = _on_doubles(op, constants)
            pred.f64 = (C.c_double * len(values))(*values)
        else:
            pred.op, values = _on_integers(t, op, constants)
            pred.i64 = (C.c_int64 * len(values))(*values)      # a uint64 becomes its bit pattern
        pred.nvals = len(values)
        return pred
    except (TypeError, ValueError) as e:
        kind = TypeError if isinstance(e, TypeError) else ValueError
        raise kind(f"column '{name}' of type {t.arrow}: {e}") from None


# A test that is false for every value. As all tests of values, it is neither true nor false for a null, also under a "not".
_NEVER = (_lib.OP_IN, ())


def _bytes(t: Type, value) -> Bytes:
    if t.kind == "str" and isinstance(value, str):
        value = value.encode()
    elif t.kind == "str" or not isinstance(value, (bytes, bytearray)):
        raise TypeError(f"{value!r} is not {'a str' if t.kind == 'str' else 'bytes'}")
    return Bytes(bytes(value), len(value))


def _plain(value):
    """Scalars of numpy and pyarrow as Python objects, except numpy's dates, which would lose digits."""
    if isinstance(value, pa.Scalar):
        value = _of_arrow(value)
    if isinstance(value, np.generic) and not isinstance(value, (np.datetime64, np.timedelta64)):
        value = value.item()
    if value is None:
        raise TypeError("a constant is null")
    return value


@dataclass(frozen=True)
class Nanoseconds:
    """A moment with a time zone, or a time of day. Python has no nanoseconds, and numpy has neither of the two."""
    value: int
    type: pa.DataType

    def __repr__(self) -> str:          # that of pyarrow raises an error for some of them
        return f"{self.value} ns as {self.type}"


def _of_arrow(value: pa.Scalar):
    t = value.type
    if not value.is_valid or getattr(t, "unit", None) != "ns":
        return value.as_py()
    if getattr(t, "tz", None) or pa.types.is_time(t):
        return Nanoseconds(value.value, t)
    return (np.timedelta64 if pa.types.is_duration(t) else np.datetime64)(value.value, "ns")


def _check_text(value) -> None:
    """Nobody sees that 19.99 is a slightly smaller number, so such a float is no constant for decimals."""
    if isinstance(value, pa.Scalar) and pa.types.is_floating(value.type) and value.is_valid:
        value = value.type.to_pandas_dtype()(value.as_py())        # a float32 has a shorter text
    if not isinstance(value, (float, np.floating)):
        return
    text, exact = str(value), float(value)
    if math.isfinite(exact) and abs(exact) < 1 << 64 and Fraction(text) != Fraction(exact):
        raise ValueError(f"the float {text} is not exactly {text}; write Decimal('{text}')")


# ---- columns stored as integers ----

def _on_integers(t: Type, op: int, constants: list) -> tuple[int, tuple]:
    """Every constant lies between two integers, which are the same when it is one."""
    ends = [around(t, c) for c in constants]
    if op == _lib.OP_IN:
        return op, tuple(a[0] for a in ends if a and a[0] == a[1] and t.low <= a[0] <= t.high)
    always = (_lib.OP_BETWEEN, (t.low, t.high))
    if None in ends:                      # a NaN is unequal to every number
        return always if op == _lib.OP_NE else _NEVER
    below, above = ends[0]
    if op == _lib.OP_NE:
        return (op, (below,)) if below == above and t.low <= below <= t.high else always
    low, high = t.low, t.high
    if op == _lib.OP_GT:
        low = below + 1
    elif op == _lib.OP_LT:
        high = above - 1
    elif op == _lib.OP_LE:
        high = below
    else:                                   # GE, EQ, BETWEEN
        low = above
        high = high if op == _lib.OP_GE else ends[-1][0]
    low, high = max(low, t.low), min(high, t.high)
    return (_lib.OP_BETWEEN, (low, high)) if low <= high else _NEVER


def around(t: Type, value) -> tuple[int, int] | None:
    """The integers next to a constant, in steps of the column. None for a NaN."""
    if t.kind not in ("int", "decimal"):
        ns = _nanoseconds(t, value)
        return ns // t.step, -(-ns // t.step)
    if isinstance(value, int):
        return (int(value) * 10**t.scale,) * 2
    if not isinstance(value, (float, Decimal, Fraction)):
        raise TypeError(f"{value!r} is not a number")
    if value.is_nan() if isinstance(value, Decimal) else value != value:
        return None
    if not isinstance(value, Fraction) and math.isinf(value):
        value = 1 << 80 if value > 0 else -(1 << 80)       # beyond every type
    elif t.scale:
        value = Fraction(value) * 10**t.scale
    return math.floor(value), math.ceil(value)


_EPOCH = dt.datetime(1970, 1, 1)
_EPOCH_UTC = _EPOCH.replace(tzinfo=dt.timezone.utc)


def _nanoseconds(t: Type, value) -> int:
    """A date or time since 1970, a time of day since midnight, or a duration."""
    if t.kind == "duration":
        if isinstance(value, dt.timedelta):
            return _of_delta(value)
        if isinstance(value, np.timedelta64):
            return _of_numpy(value)
        raise TypeError(f"{value!r} is not a timedelta")
    if t.kind == "time":
        if isinstance(value, Nanoseconds) and pa.types.is_time(value.type):
            return value.value
        if not isinstance(value, dt.time):
            raise TypeError(f"{value!r} is not a time")
        if value.tzinfo is not None:
            raise ValueError(f"{value!r} has a time zone, and the column has none")
        return ((value.hour * 60 + value.minute) * 60 + value.second) * 10**9 + value.microsecond * 1000
    aware = False
    if isinstance(value, dt.datetime):
        aware = value.utcoffset() is not None
        ns = _of_delta(value - (_EPOCH_UTC if aware else _EPOCH)) if aware or value.tzinfo is None else None
    elif isinstance(value, dt.date):
        ns = (value - _EPOCH.date()).days * _NS["D"]
    elif isinstance(value, np.datetime64):
        ns = _of_numpy(value)
    elif isinstance(value, Nanoseconds) and not pa.types.is_time(value.type):
        aware, ns = True, value.value
    else:
        raise TypeError(f"{value!r} is not a date or datetime")
    if ns is None or aware != t.aware:
        raise ValueError(f"{value!r} has {'a' if aware else 'no'} time zone, and the column has {'one' if t.aware else 'none'}")
    return ns


def _of_delta(d: dt.timedelta) -> int:
    # The subclass of pandas has nanoseconds too.
    return ((d.days * 86_400 + d.seconds) * 10**6 + d.microseconds) * 1000 + getattr(d, "nanoseconds", 0)


def _of_numpy(value) -> int:
    if np.isnat(value):
        raise ValueError("a constant is NaT")
    unit, count = np.datetime_data(value.dtype)
    if unit in ("Y", "M", "W") and isinstance(value, np.datetime64):
        value, unit, count = value.astype("M8[D]"), "D", 1
    if unit not in _NS:
        raise ValueError(f"{value!r} is not a whole number of nanoseconds")
    return int(value.astype(np.int64)) * count * _NS[unit]


# ---- columns of floats ----

def _on_doubles(op: int, constants: list) -> tuple[int, tuple]:
    """The library compares as doubles. An integer that is none lies between two of them."""
    around = [_doubles(c) for c in constants]
    exact = [a == b or a != a for a, b in around]
    if op == _lib.OP_IN:
        return op, tuple(a[0] for a, e in zip(around, exact) if e)
    if op == _lib.OP_BETWEEN:
        return op, (around[0][1], around[1][0])
    if exact[0]:
        return op, (around[0][0],)
    if op in (_lib.OP_GT, _lib.OP_GE):
        return _lib.OP_GE, (around[0][1],)
    if op in (_lib.OP_LT, _lib.OP_LE):
        return _lib.OP_LE, (around[0][0],)
    return op, (math.nan,)              # equal to no number


def _doubles(value) -> tuple[float, float]:
    if isinstance(value, float):
        return value, value
    if not isinstance(value, (int, Decimal, Fraction)):
        raise TypeError(f"{value!r} is not a number")
    try:
        near = float(value)
    except OverflowError:
        near = math.inf if value > 0 else -math.inf
    if near == value or value != value:
        return near, near
    if not isinstance(value, int):
        raise ValueError(f"{value!r} is not a float64; float() rounds it to {near!r}")
    return (near, math.nextafter(near, math.inf)) if near < value else (math.nextafter(near, -math.inf), near)


# ---- constants of expressions ----

def number(value):
    """A constant as an expression keeps it, until the types of the columns are known."""
    if isinstance(value, np.ndarray) and value.ndim == 0:
        value = value[()]
    value = _plain(value)
    if isinstance(value, np.longdouble) and (float(value) == value or value != value):
        value = float(value)
    if not isinstance(value, (int, float, Decimal, Fraction)):
        raise TypeError(f"an expression has columns and numbers, not {value!r}")
    return int(value) if isinstance(value, bool) else value


def constant(value):
    """A constant that a value can be chosen from. It takes the type of its neighbour when that is known."""
    if isinstance(value, pa.Scalar):
        value = _of_arrow(value)
    if isinstance(value, (bool, np.bool_, str, dt.date, dt.time, dt.timedelta, np.datetime64, np.timedelta64, Nanoseconds)):
        if isinstance(value, (np.datetime64, np.timedelta64)):
            return _time_constant(value)
        return bool(value) if isinstance(value, np.bool_) else value
    return number(value)


def _time_constant(value):
    """A time of numpy in a unit that Arrow has too."""
    if np.isnat(value):
        raise ValueError("a constant is NaT")
    unit, kind = np.datetime_data(value.dtype)[0], value.dtype.kind
    if unit in ("s", "ms", "us", "ns"):
        return value.astype(f"{kind}8[{unit}]")
    if kind == "M" and unit in ("Y", "M", "W", "D") and isinstance(day := value.astype("M8[D]").item(), dt.date):
        return day
    if unit in ("W", "D", "h", "m") or kind == "M" and unit in ("Y", "M"):
        return value.astype(f"{kind}8[s]")
    raise TypeError(f"{value!r} has a unit that barrow does not know")


def as_double(value) -> float:
    try:
        near = float(value)
    except OverflowError:
        near = math.inf
    if near != value and value == value:
        hint = "" if math.isinf(near) else f"; write {near!r}"
        raise ValueError(f"{value!r} is not a float64, which this expression is computed in{hint}")
    return near


def as_decimal(value) -> tuple[int, int]:
    """An int64 and how many of its digits are behind the point: (125, 2) for 1.25."""
    if isinstance(value, Decimal) and not value.is_finite():
        raise ValueError(f"{value!r} is no decimal number")
    exact = Fraction(value)
    scale = next((s for s in range(39) if 10**s % exact.denominator == 0), None)
    if scale is None:
        raise ValueError(f"{value!r} has more than 38 digits behind the point")
    digits = int(exact * 10**scale)
    if not _INT64[0] <= digits <= _INT64[1]:
        raise ValueError(f"{value!r} has more than 18 digits")
    return digits, scale
