"""What queries are written in: columns, conditions, arithmetic and aggregates. None of it knows a file."""

from dataclasses import dataclass
from typing import Any

from . import _lib
from .convert import number


class Expr:
    """A number for each row: a column, a constant, or arithmetic on them.

    With a column of decimals it is computed exactly, as long as there is no float in it and no division.
    Everything else is computed in float64."""

    __slots__ = ("steps",)

    def __init__(self, steps: tuple):
        self.steps = steps          # (operation, column or constant) in postfix order

    def __add__(self, other): return _binary(_lib.X_ADD, self, other)
    def __radd__(self, other): return _binary(_lib.X_ADD, other, self)
    def __sub__(self, other): return _binary(_lib.X_SUB, self, other)
    def __rsub__(self, other): return _binary(_lib.X_SUB, other, self)
    def __mul__(self, other): return _binary(_lib.X_MUL, self, other)
    def __rmul__(self, other): return _binary(_lib.X_MUL, other, self)
    def __truediv__(self, other): return _binary(_lib.X_DIV, self, other)
    def __rtruediv__(self, other): return _binary(_lib.X_DIV, other, self)
    def __neg__(self): return _binary(_lib.X_MUL, -1, self)

    def _refuse(self, other):
        raise TypeError("a condition compares a column with constants, not an expression")

    __lt__ = __le__ = __gt__ = __ge__ = __eq__ = __ne__ = _refuse
    __hash__ = None


def _binary(op: int, a, b) -> Expr:
    steps = []
    for x in (a, b):
        if isinstance(x, Expr):
            steps += x.steps
            continue
        steps.append((_lib.X_CONST, number(x)))
    return Expr((*steps, (op, None)))


class Condition:
    """What must hold for a row: a test of one column, or conditions joined with & (and), | (or) and ~ (not).

    As in SQL, a null satisfies neither a test nor its opposite. Only is_null() and not_null() say something about it."""

    __slots__ = ("steps",)

    def __init__(self, steps: tuple):
        # In postfix order. A test is (column, operation, constants), and what joins the `n` conditions before it (None, operation, n).
        self.steps = steps

    def __and__(self, other): return all_of([self, other]) if isinstance(other, Condition) else NotImplemented
    def __or__(self, other): return any_of([self, other]) if isinstance(other, Condition) else NotImplemented

    def __invert__(self):
        op = self.steps[-1][1]
        return Condition(self.steps[:-1] if op == _lib.OP_NOT else (*self.steps, (None, _lib.OP_NOT, 1)))

    def __bool__(self):
        raise TypeError("a condition is neither true nor false: join conditions with &, | and ~, and write a <= x <= b as x.between(a, b)")


def all_of(conditions: list[Condition]) -> Condition:
    """One or more conditions joined with &."""
    return _joined(_lib.OP_AND, conditions)


def any_of(conditions: list[Condition]) -> Condition:
    """One or more conditions joined with |. x == 1 | x == 2 becomes x.isin([1, 2]): there may be thousands of them.
    The lists are the last parts of the result, so that the next | finds them there."""
    lists, others = {}, []
    for c in conditions:
        *steps, (_, last, n) = c.steps
        if last != _lib.OP_OR:
            steps, n = [*c.steps], 1
        while n and steps[-1][1] in (_lib.OP_EQ, _lib.OP_IN):       # a test at the end of a part is all of it
            name, _, constants = steps.pop()
            lists.setdefault(name, []).extend(constants)
            n -= 1
        if n:
            others.append(Condition((*steps, (None, _lib.OP_OR, n))))
    return _joined(_lib.OP_OR, [*others, *(Condition(((name, _lib.OP_IN, tuple(some)),)) for name, some in lists.items())])


def _joined(op: int, conditions: list[Condition]) -> Condition:
    steps, n = [], 0
    for c in conditions:
        _, last, count = c.steps[-1]        # a & b & c is one AND of three
        steps += c.steps[:-1] if last == op else c.steps
        n += count if last == op else 1
    return Condition(tuple(steps) if n == 1 else (*steps, (None, op, n)))


class Column(Expr):
    __slots__ = ("name",)

    def __init__(self, name: str):
        if not isinstance(name, str):
            raise TypeError(f"a column is named by a str, not by {name!r}")
        super().__init__(((_lib.X_COL, name),))
        self.name = name

    def _test(self, op: int, *constants) -> Condition:
        for c in constants:
            if isinstance(c, (Expr, Dim)):
                raise TypeError(f"column '{self.name}' can be compared with constants only")
            if c is None:
                raise TypeError(f"column '{self.name}': nothing equals None; use .is_null() or .not_null()")
        return Condition(((self.name, op, constants),))

    def __gt__(self, value): return self._test(_lib.OP_GT, value)
    def __ge__(self, value): return self._test(_lib.OP_GE, value)
    def __lt__(self, value): return self._test(_lib.OP_LT, value)
    def __le__(self, value): return self._test(_lib.OP_LE, value)
    def __eq__(self, value): return self._test(_lib.OP_EQ, value)
    def __ne__(self, value): return self._test(_lib.OP_NE, value)
    __hash__ = None

    def between(self, low, high) -> Condition:
        """low <= x <= high"""
        return self._test(_lib.OP_BETWEEN, low, high)

    def isin(self, values) -> Condition:
        if isinstance(values, (str, bytes)):
            raise TypeError(f"column '{self.name}': isin takes a list of values, not {values!r}")
        return self._test(_lib.OP_IN, *values)

    def startswith(self, prefix) -> Condition: return self._test(_lib.OP_PREFIX, prefix)
    def contains(self, part) -> Condition: return self._test(_lib.OP_CONTAINS, part)
    def not_contains(self, part) -> Condition: return self._test(_lib.OP_NOT_CONTAINS, part)
    def is_null(self) -> Condition: return self._test(_lib.OP_IS_NULL)
    def not_null(self) -> Condition: return self._test(_lib.OP_NOT_NULL)

    def asc(self, *, nulls: str = "last") -> "Order":
        """For File.top: the smallest value first, and nulls 'last' or 'first'."""
        return Order(self.name, False, nulls)

    def desc(self, *, nulls: str = "last") -> "Order":
        """For File.top: the largest value first, and nulls 'last' or 'first'."""
        return Order(self.name, True, nulls)

    def __repr__(self):
        return f"col({self.name!r})"


@dataclass(frozen=True)
class Order:
    """A column to sort by."""
    name: str
    descending: bool = False
    nulls: str = "last"

    def __post_init__(self):
        if self.nulls not in ("first", "last"):
            raise ValueError(f"nulls is {self.nulls!r}; it can be first, last")

    def __repr__(self):
        first = "nulls='first'" if self.nulls == "first" else ""
        return f"col({self.name!r}).{'desc' if self.descending else 'asc'}({first})"


@dataclass(frozen=True)
class Dim:
    """A column of the joined table, as a group key."""
    name: str


@dataclass(frozen=True)
class Agg:
    """An aggregate of a column or an expression."""
    kind: int
    expr: Expr | None
    name: str

    def alias(self, name: str) -> "Agg":
        """The same with another name in the result."""
        return Agg(self.kind, self.expr, name)


@dataclass(frozen=True)
class Join:
    """An inner join with a small table: rows where the column on[0] of the queried file equals
    on[1] of `file`. `on` may be one name that both have. `where` is a condition on `file`."""
    file: Any
    on: str | tuple[str, str]
    where: Condition | None = None


def col(name: str) -> Column:
    """A column, for conditions and expressions."""
    return Column(name)


def dim(name: str) -> Dim:
    """A column of the joined table, for `group_by`."""
    return Dim(name)


def _agg(kind: int, name: str, x) -> Agg:
    x = col(x) if isinstance(x, str) else x
    if not isinstance(x, Expr):
        raise TypeError(f"{name} takes the name of a column or an expression, not {x!r}")
    return Agg(kind, x, f"{name}_{x.name if isinstance(x, Column) else 'expr'}")


def count(x=None) -> Agg:
    """The number of rows, or of those where `x` is not null."""
    return Agg(_lib.AGG_COUNT_STAR, None, "count") if x is None else _agg(_lib.AGG_COUNT, "count", x)


def count_distinct(x) -> Agg:
    """The number of different values of the column `x`, without null. 0.0 and -0.0 are one value, and all NaNs are one."""
    x = col(x) if isinstance(x, str) else x
    if not isinstance(x, Column):
        raise TypeError(f"count_distinct takes a column or its name, not {'an expression' if isinstance(x, Expr) else repr(x)}")
    return _agg(_lib.AGG_COUNT_DISTINCT, "count_distinct", x)


def sum(x) -> Agg: return _agg(_lib.AGG_SUM, "sum", x)
def min(x) -> Agg: return _agg(_lib.AGG_MIN, "min", x)
def max(x) -> Agg: return _agg(_lib.AGG_MAX, "max", x)
def avg(x) -> Agg: return _agg(_lib.AGG_AVG, "avg", x)
