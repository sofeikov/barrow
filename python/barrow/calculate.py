"""From expressions and conditions to the steps of the library, which depend on the types of the columns.

The library divides integers and knows months. All parts of a date come from that: the hour of a
timestamp in microseconds is its int64 // 3_600_000_000 % 24.
"""

from collections.abc import Callable
from decimal import Decimal
from fractions import Fraction

import pyarrow as pa

from . import _lib
from ._lib import Bytes, Pred
from ._lib import Expr as Step
from .convert import DAY, Nanoseconds, Type, around, as_decimal, as_double, make_pred, parse_type, type_of
from .expr import Compared, Expr, columns_of

_LEAVES = {_lib.X_COL, _lib.X_CONST, _lib.X_NULL}
_ARITHMETIC = {_lib.X_ADD, _lib.X_SUB, _lib.X_MUL, _lib.X_DIV}
_TAKE_TWO = {*_ARITHMETIC, _lib.X_IF, _lib.X_CMP}
_NUMBERS = ("int", "decimal", "float")          # each one can hold what stands before it
_TIMES = ("date", "timestamp", "time")
_CLOCKS = (*_TIMES, "duration")
_HOUR, _MINUTE, _SECOND = 3600 * 10**9, 60 * 10**9, 10**9
_CLOCK = {"hour": (_HOUR, 24), "minute": (_MINUTE, 60), "second": (_SECOND, 60)}
_MOST_STEPS = 100_000

_INT, _FLOAT, _NULL = map(parse_type, "lgn")


class _Node:
    """A step of an expression as it is written, and what is known about its value."""
    __slots__ = ("args", "first", "free", "inexact", "op", "type", "wanted", "x")

    def __init__(self, op, x, args, find):
        self.op, self.x, self.args = op, x, args
        self.inexact = False        # it is a part of something that is computed in float64
        self.wanted = None          # the type that a constant takes from its neighbour
        self.first = 0              # where its steps begin
        self.free = op == _lib.X_CONST or op == _lib.X_IF and all(a.free or a.type.kind == "null" for a in args)     # constants, whose type may change
        self.type = self._type(find)

    def _type(self, find) -> Type:
        op, types = self.op, [a.type for a in self.args]
        if op == _lib.X_COL:
            return find(self.x)[1]
        if op == _lib.X_CONST:
            return _type_of_constant(self.x)
        if op == _lib.X_NULL:
            return _NULL
        if op == _lib.X_DIV:
            return _FLOAT
        if op in _ARITHMETIC:
            return _larger(types)
        if op == _lib.X_IF:
            a, b = self.args
            if a.type.kind == "null" or b.type.kind == "null":
                return b.type if a.type.kind == "null" else a.type
            if a.type.kind in _NUMBERS and b.type.kind in _NUMBERS:
                return a.type if a.type == b.type else _larger(types)
            if a.free and b.free:           # a date and a datetime: the one that holds both
                return min(types, key=lambda t: t.step)
            return b.type if a.free else a.type
        return self.x if op == "cast" else types[0] if op == "trunc" else _INT


def make_preds(where, find: Callable[..., tuple[int, Type]]) -> tuple:
    """A condition on one table, or None, as the library takes it: an array and its length. `find` gives first the number and the type of
    a column."""
    if where is None:
        return None, 0

    def here(name): return *find(name)[:2], 0

    preds = []
    for name, op, x in where.steps:
        if name is None:
            preds.append(Pred(-1, op, x))
        elif isinstance(name, Compared):
            expr, n = as_array(steps(Expr(name.steps), here))
            preds.append(Pred(-1, op, 0, n, expr=expr))
        else:
            preds.append(make_pred(*here(name)[:2], name, op, x))
    return (Pred * len(preds))(*preds), len(preds)


def as_array(found: list[Step]) -> tuple:
    return (Step * len(found))(*found), len(found)


def _larger(types: list[Type]) -> Type:
    kinds = {t.kind for t in types}
    return _FLOAT if "float" in kinds else next(t for t in types if t.kind == "decimal") if "decimal" in kinds else _INT


def _type_of_constant(x) -> Type:
    if isinstance(x, (Decimal, Fraction)):
        return Type(pa.decimal128(38, 0), "decimal")
    return type_of(pa.bool_() if isinstance(x, bool) else pa.int64() if isinstance(x, int) else x.type if isinstance(x, Nanoseconds) else pa.scalar(x).type)


def steps(expr, find: Callable[..., tuple[int, Type, int]]) -> list[Step]:
    """An expression as the library takes it. `find` gives the number and the type of a column, and the number of its table."""
    nodes, stack = [], []
    for op, x in expr.steps:
        n = 0 if op in _LEAVES else 2 if op in _TAKE_TWO else 1
        args = stack[len(stack) - n:]
        del stack[len(stack) - n:]
        nodes.append(_Node(op, x, args, find))
        stack.append(nodes[-1])
    for node in reversed(nodes):                # what uses a value comes before it
        if node.op == _lib.X_IF or node.op in _ARITHMETIC:
            for a in node.args:
                a.inexact = node.inexact or node.type.kind == "float"
                a.wanted = node.wanted or node.type
        elif node.op == _lib.X_CMP:
            a, b = node.args
            a.inexact = b.inexact = "float" in (a.type.kind, b.type.kind)
            a.wanted, b.wanted = b.type, a.type
    out: list[Step] = []
    for node in nodes:
        node.first = node.args[0].first if node.args else len(out)
        _add(out, node, find)
        if len(out) > _MOST_STEPS:
            raise ValueError("an expression that is too long")
    return out


def _add(out: list[Step], node: _Node, find) -> None:
    """The steps of one node, after those of its arguments."""
    op, x = node.op, node.x
    if op == _lib.X_COL:
        column, _, table = find(x)
        out.append(Step(op, column, table=table))
    elif op == _lib.X_CONST:
        out += _constant(node)
    elif op == _lib.X_IF:
        condition, first = x
        tables = {find(name)[2] for name in columns_of(condition.steps)}
        if len(tables) > 1:
            raise ValueError("a condition of `when` on columns of several tables. Use one `when` in another, with a table for each. A comparison of two tables is possible only in `where` of the query")
        preds, n = make_preds(condition, find)
        out.append(Step(op, not first, preds=preds, npreds=n, table=max(tables)))
    elif op == _lib.X_CMP:
        a, b = node.args
        t, u = a.type, b.type
        if t.kind in _CLOCKS and u.kind in _CLOCKS and t.step != u.step and not a.free and not b.free:       # compared in the smaller unit
            to = min(t, u, key=lambda t: t.step)
            out[b.first:] = _cast(out[b.first:], b, to)
            out[a.first:b.first] = _cast(out[a.first:b.first], a, to)
        out.append(Step(op, x[0], 0, x[1]))
    elif op in (_lib.X_IDIV, _lib.X_MOD):
        divisor, to_zero = x
        out.append(Step(op, to_zero, 0, divisor))
    elif not isinstance(op, str):
        out.append(Step(op))
    else:
        a, = node.args
        given = out[a.first:]
        if a.type.kind != "null":
            out[a.first:] = _cast(given, a, x) if op == "cast" else _trunc(given, a.type, x) if op == "trunc" else _part(given, a.type, op)
        elif op == "cast":
            out.append(_as(x))


def _constant(node: _Node) -> list[Step]:
    x, t = node.x, node.type
    if t.kind in ("str", "bytes"):
        if t.kind == "bytes":
            raise TypeError(f"{x!r}: a calculated value is a str, not bytes")
        return [Step(_lib.X_STR, str=Bytes(x.encode(), len(x.encode())))]
    if t.kind == "float":
        return [Step(_lib.X_CONST, 0, float(x))]
    if t.kind == "decimal" or t.kind == "int" and not isinstance(x, bool):
        if node.inexact:
            return [Step(_lib.X_CONST, 0, as_double(x))]
        digits, scale = as_decimal(x)
        return [Step(_lib.X_DEC, scale, 0, digits)]
    if node.wanted and node.wanted.kind in ("date", "timestamp", "time", "duration"):
        t = node.wanted
    low, high = around(t, x)
    if low != high or not t.low <= low <= t.high:
        raise ValueError(f"{x!r} is not a value of type {t.arrow}")
    return [_number(low), _as(t)]


# ---- short names for steps ----

def _number(value: int) -> Step: return Step(_lib.X_DEC, 0, 0, value)
def _as(t: Type) -> Step: return Step(_lib.X_TYPE, type=t.format.encode())
def _divided(n: int) -> list[Step]: return [Step(_lib.X_IDIV, 0, 0, n)] if n > 1 else []        # rounded down
def _rest(n: int) -> list[Step]: return [Step(_lib.X_MOD, 0, 0, n)]
def _times(n: int) -> list[Step]: return [_number(n), Step(_lib.X_MUL)] if n != 1 else []
def _plus(n: int) -> list[Step]: return [_number(n), Step(_lib.X_ADD)]
def _first_of(months: int) -> list[Step]: return [*_divided(months), *_times(months), Step(_lib.X_MONTH_START)]


# ---- dates and times ----

def _days(x: list[Step], t: Type) -> list[Step]:
    """Days since 1970-01-01."""
    return [*x, _as(_INT), *_divided(DAY // t.step)]


def _thursday(x: list[Step], t: Type) -> list[Step]:
    """The one of the same week. A week belongs to the year of its Thursday, and 1970-01-01 was one."""
    return [*_days(x, t), *_plus(3), *_divided(7), *_times(7)]


def _check_time(t: Type, what: str, clock: bool) -> None:
    if t.kind not in _TIMES or t.kind == "time" and not clock:
        raise TypeError(f"the {what} of a value of type {t.arrow}")
    if t.aware and t.arrow.tz not in ("UTC", "Etc/UTC", "+00:00"):
        raise TypeError(f"the {what} of a value of type {t.arrow}: it depends on the time zone, and barrow knows only UTC")


def _part(x: list[Step], t: Type, part: str) -> list[Step]:
    if part in ("bytes", "chars"):
        if t.kind not in ("str", "bytes"):
            raise TypeError(f"the length of a value of type {t.arrow}")
        return [*x, Step(_lib.X_CHARS if part == "chars" and t.kind == "str" else _lib.X_BYTES)]
    _check_time(t, part, part in _CLOCK)
    if part in _CLOCK:
        unit, most = _CLOCK[part]
        return [*x, _as(_INT), *_divided(unit // t.step), *_rest(most)] if t.step <= unit else [*x, _as(_INT), *_rest(1)]     # a date begins at 0:00
    if part == "isoweekday":
        return [*_days(x, t), *_plus(3), *_rest(7), *_plus(1)]
    days = _thursday(x, t) if part in ("isoyear", "week") else _days(x, t)
    months = [*days, Step(_lib.X_MONTHS)]
    if part in ("year", "isoyear"):
        return [*months, *_divided(12), *_plus(1970)]
    if part in ("quarter", "month"):
        return [*months, *_rest(12), *_divided(3 if part == "quarter" else 1), *_plus(1)]
    since = [*days, *months, *_first_of(1 if part == "day" else 12), Step(_lib.X_SUB)]
    return [*since, *_divided(7 if part == "week" else 1), *_plus(1)]


def _trunc(x: list[Step], t: Type, unit: str) -> list[Step]:
    """The begin of the hour, day, week and so on, in the same type."""
    _check_time(t, unit, unit in _CLOCK)
    if unit in _CLOCK:
        n = _CLOCK[unit][0] // t.step
        return [*x, _as(_INT), *_divided(n), *_times(n), _as(t)] if n > 1 else x
    if unit == "week":
        days = [*_thursday(x, t), *_plus(-3)]
    elif unit == "day":
        days = _days(x, t)
    else:
        days = [*_days(x, t), Step(_lib.X_MONTHS), *_first_of({"month": 1, "quarter": 3, "year": 12}[unit])]
    return [*days, *_times(DAY // t.step), _as(t)]


def _cast(x: list[Step], node: _Node, to: Type) -> list[Step]:
    t = node.type
    if t == to and node.op == _lib.X_COL:
        return x
    if to == _FLOAT and t.kind in _NUMBERS or to.kind == "int" and t.kind in ("int", "duration", *_TIMES) or t.kind == "int" and to.kind in ("duration", *_TIMES):
        return [*x, _as(to)]
    if (t.kind == to.kind and t.kind in ("time", "duration") or {t.kind, to.kind} <= {"date", "timestamp"}) and t.aware == to.aware:
        return [*x, _as(_INT), *_divided(to.step // t.step), *_times(max(t.step // to.step, 1)), _as(to)]
    raise TypeError(f"a value of type {t.arrow} cannot become one of type {to.arrow} here")
