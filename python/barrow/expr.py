"""What queries are written in: columns, conditions, arithmetic and aggregates. None of it knows a file."""

import operator
from dataclasses import dataclass
from typing import Any, NamedTuple

import pyarrow as pa

from . import _lib
from .convert import constant, number, type_of


UNITS = ("year", "quarter", "month", "week", "day", "hour", "minute", "second")


class Expr:
    """A value for each row: a column, a constant, or what is calculated from them.

    Arithmetic on integers and decimals is exact. What a float takes part in, or a division with /, is computed in float64.
    A value is null when one that it needs is null."""

    __slots__ = ("name", "steps")

    def __init__(self, steps: tuple, name: str | None = None):
        # In postfix order: an operation, and the column, the constant or what else it needs. Those with a str for a name depend on
        # the type of the value, so File makes them steps of the library.
        self.steps = steps
        self.name = name

    def alias(self, name: str) -> "Expr":
        """The same with a name in the result."""
        return Expr(self.steps, name)

    def __add__(self, other): return _binary(_lib.X_ADD, self, other)
    def __radd__(self, other): return _binary(_lib.X_ADD, other, self)
    def __sub__(self, other): return _binary(_lib.X_SUB, self, other)
    def __rsub__(self, other): return _binary(_lib.X_SUB, other, self)
    def __mul__(self, other): return _binary(_lib.X_MUL, self, other)
    def __rmul__(self, other): return _binary(_lib.X_MUL, other, self)
    def __truediv__(self, other): return _binary(_lib.X_DIV, self, other)
    def __rtruediv__(self, other): return _binary(_lib.X_DIV, other, self)
    def __neg__(self): return _binary(_lib.X_MUL, -1, self)

    def __floordiv__(self, n):
        """Of integers, by a positive constant, and rounded down as in Python: -7 // 2 is -4."""
        return self._then(_lib.X_IDIV, (_divisor(n), 0))

    def __mod__(self, n):
        """What // leaves: -7 % 2 is 1."""
        return self._then(_lib.X_MOD, (_divisor(n), 0))

    def _then(self, op: int | str, x=None) -> "Expr": return Expr((*self.steps, (op, x)))

    def year(self) -> "Expr": return self._then("year")

    def quarter(self) -> "Expr":
        """1 to 4"""
        return self._then("quarter")

    def month(self) -> "Expr":
        """1 to 12"""
        return self._then("month")

    def day(self) -> "Expr":
        """The day of the month, from 1."""
        return self._then("day")

    def dayofyear(self) -> "Expr":
        """1 to 366"""
        return self._then("dayofyear")

    def isoweekday(self) -> "Expr":
        """1 for Monday to 7 for Sunday, as in Python."""
        return self._then("isoweekday")

    def week(self) -> "Expr":
        """The ISO week, 1 to 53. The first one has the first Thursday of the year, so it may begin in December."""
        return self._then("week")

    def isoyear(self) -> "Expr":
        """The year that the ISO week belongs to."""
        return self._then("isoyear")

    def hour(self) -> "Expr": return self._then("hour")
    def minute(self) -> "Expr": return self._then("minute")
    def second(self) -> "Expr": return self._then("second")

    def trunc(self, unit: str) -> "Expr":
        """The begin of the year, quarter, month, week, day, hour, minute or second. A week begins on Monday."""
        if unit not in UNITS:
            raise ValueError(f"the unit is {unit!r}; it can be {', '.join(UNITS)}")
        return self._then("trunc", unit)

    def length(self) -> "Expr":
        """The number of characters of a text, as len gives it: of code points. Binary data has bytes."""
        return self._then("chars")

    def byte_length(self) -> "Expr":
        """The number of bytes of a text."""
        return self._then("bytes")

    def cast(self, type) -> "Expr":
        """The value in another type, given as pyarrow has it, or by a name such as "int32" or "timestamp[ms]".

        An integer that does not fit is an error. A number can become a float64, and arithmetic is then computed in it. A date or a
        time can become the integer that a file stores for it, or one in another unit. It is rounded down for that."""
        to = pa.type_for_alias(type) if isinstance(type, str) else type
        if not isinstance(to, pa.DataType):
            raise TypeError(f"cast takes a type of pyarrow or its name, such as 'int32', not {type!r}")
        return self._then("cast", type_of(to))

    def __gt__(self, other): return compared(_lib.OP_GT, self, other)
    def __ge__(self, other): return compared(_lib.OP_GE, self, other)
    def __lt__(self, other): return compared(_lib.OP_LT, self, other)
    def __le__(self, other): return compared(_lib.OP_LE, self, other)
    def __eq__(self, other): return compared(_lib.OP_EQ, self, other)
    def __ne__(self, other): return compared(_lib.OP_NE, self, other)
    __hash__ = None

    def between(self, low, high) -> "Condition":
        """low <= x <= high"""
        return (self >= low) & (self <= high)

    def isin(self, values) -> "Condition":
        """Whether x is one of them."""
        values = _some(values)
        return any_of([self == x for x in values]) if values else ~self._itself()      # of no values it is none, and of null that is not known

    def is_null(self) -> "Condition":
        """Whether x has no value. When it has an error, such as a number beyond int64, the query has it too."""
        steps = self.steps
        if any(op in (_lib.X_IF, _lib.X_NULL) for op, _ in steps):
            nulls = _nulls(steps)
            found = [Expr(nulls) > 0] if nulls else []
        else:
            found = [Condition(((name, _lib.OP_IS_NULL, ()),)) for name in dict.fromkeys(x for op, x in steps if op == _lib.X_COL)]
        return any_of(found if found and not _may_fail(steps) else [*found, ~self._itself()])

    def not_null(self) -> "Condition":
        return ~self.is_null()

    def _itself(self) -> "Condition":
        """True for each value, also for NaN, and null for null."""
        return compared(_lib.OP_EQ, self, self, nan_is_largest=True)


def _may_fail(steps) -> bool:
    """Whether the value may be a number that does not fit."""
    return any(op in (_lib.X_ADD, _lib.X_SUB, _lib.X_MUL) or op == "cast" and x.kind == "int" for op, x in steps)


def _nulls(steps) -> tuple:
    """The steps of a number that is 0 where the value is there, and larger where it is null. Empty when it is always there. Each condition
    of `when` is in it once, so it is no longer than the value."""
    stack: list[tuple] = []
    for op, x in steps:
        if op == _lib.X_COL:
            stack.append(when(Condition(((x, _lib.OP_IS_NULL, ()),)), 1).otherwise(0).steps)
        elif op in (_lib.X_CONST, _lib.X_NULL):
            stack.append(((_lib.X_CONST, 1),) if op == _lib.X_NULL else ())
        elif op in (_lib.X_ADD, _lib.X_SUB, _lib.X_MUL, _lib.X_DIV, _lib.X_IF):
            b, a = stack.pop(), stack.pop()
            if op != _lib.X_IF:
                stack.append((*a, *b, (_lib.X_ADD, None)) if a and b else a or b)
            else:
                none = ((_lib.X_CONST, 0),)
                stack.append((*(a or none), *(b or none), (op, x)) if a or b else ())
    return stack[0]


def _divisor(n) -> int:
    if isinstance(n, Expr):
        raise TypeError("// and % take a constant on the right side")
    n = operator.index(n)
    if n <= 0:
        raise ValueError(f"// and % take a positive constant, not {n}")
    if n >= 1 << 63:
        raise ValueError(f"// and % take a constant that fits into int64, not {n}")
    return n


def _binary(op: int, a, b) -> Expr:
    steps = []
    for x in (a, b):
        if isinstance(x, Expr):
            steps += x.steps
            continue
        steps.append((_lib.X_CONST, number(x)))
    return Expr((*steps, (op, None)))


class Compared(NamedTuple):
    """The comparison of two calculated values, which stands in a test where others have their column."""
    steps: tuple                            # of an expression that gives 1 or 0

    def __str__(self): return "a calculated value"


def compared(op: int, a: Expr, b, nan_is_largest: bool = False) -> "Condition":
    if b is None:
        raise TypeError("nothing equals None")
    return Condition(((Compared((*_steps(a), *_steps(_choice(b)), (_lib.X_CMP, (op, nan_is_largest)))), _lib.OP_TRUE, ()),))


def _some(values) -> list:
    if isinstance(values, (str, bytes)):
        raise TypeError(f"isin takes a list of values, not {values!r}")
    return list(values)


def columns_of(steps) -> set:
    """The names of all columns that the steps of an expression or of a condition read."""
    found = set()
    for step in steps:
        if len(step) == 2:                  # of an expression
            op, x = step
            if op == _lib.X_COL:
                found.add(x)
            elif op == _lib.X_IF:
                found |= columns_of(x[0].steps)
        elif isinstance(step[0], Compared):
            found |= columns_of(step[0].steps)
        elif step[0] is not None:
            found.add(step[0])
    return found


class Condition:
    """What must hold for a row: a test of a column, a comparison of two values, or conditions joined with & (and), | (or) and ~ (not).

    As in SQL, a null satisfies neither a test nor its opposite. Only is_null() and not_null() say something about it."""

    __slots__ = ("steps",)

    def __init__(self, steps: tuple):
        # In postfix order. A test is (column, operation, constants), a comparison of calculated values (Compared, OP_TRUE, ()),
        # and what joins the `n` conditions before it (None, operation, n).
        self.steps = steps

    def __and__(self, other): return all_of([self, other]) if isinstance(other, Condition) else NotImplemented
    def __or__(self, other): return any_of([self, other]) if isinstance(other, Condition) else NotImplemented

    def __invert__(self):
        op = self.steps[-1][1]
        return Condition(self.steps[:-1] if op == _lib.OP_NOT else (*self.steps, (None, _lib.OP_NOT, 1)))

    def alias(self, name: str) -> Expr:
        """True, false or null for each row, with a name in the result."""
        return as_value(self).alias(name)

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


class When(Expr):
    """A value that conditions choose, as CASE does in SQL: see `when`."""

    __slots__ = ("cases", "last")

    def __init__(self, cases: tuple, last=None):
        self.cases, self.last, self.name = cases, last, None

    @property
    def steps(self) -> tuple:               # made when they are needed: there may be thousands of cases, and each one makes another When
        steps = _steps(self.last)
        kept = _kept(steps)
        for condition, x in reversed(self.cases):
            value = _steps(x)
            most = _kept(value)
            first = most > kept             # what keeps more values at once goes first, so a long chain never needs more than two
            if first:
                steps, kept = value + steps, most
            else:
                steps += value
                kept += kept == most
            steps.append((_lib.X_IF, (condition, first)))
        return tuple(steps)

    def __reduce__(self):
        return When, (self.cases, self.last)

    def when(self, condition: Condition, value) -> "When":
        """The value for the other rows that satisfy this condition."""
        return When((*self.cases, *when(condition, value).cases))

    def otherwise(self, value) -> Expr:
        """The value for all other rows. Without this it is null."""
        return Expr(When(self.cases, _choice(value)).steps)


def _steps(x) -> list:
    return [*x.steps] if isinstance(x, Expr) else [(_lib.X_NULL, None) if x is None else (_lib.X_CONST, x)]


def _kept(steps: list) -> int:
    """How many values these steps keep at once. For a part of a date it may be one more."""
    stack = []
    for op, _ in steps:
        if op in (_lib.X_COL, _lib.X_CONST, _lib.X_NULL):
            stack.append(1)
        elif op == _lib.X_IF or op in (_lib.X_ADD, _lib.X_SUB, _lib.X_MUL, _lib.X_DIV):
            b = stack.pop()
            if b >= stack[-1]:
                stack[-1] = b + 1
        elif isinstance(op, str):
            stack[-1] += 1
    return stack[0]


def _choice(value):
    if isinstance(value, Condition):
        value = as_value(value)
    return Expr(value.steps, value.name) if isinstance(value, When) else value if value is None or isinstance(value, Expr) else constant(value)


def when(condition: Condition, value) -> When:
    """`value` for the rows that satisfy the condition, and null for the others.

        bw.when(col("x") > 100, "large").when(col("x") > 10, "medium").otherwise("small")

    A value is an expression or a constant. The first condition that holds decides."""
    if not isinstance(condition, Condition):
        raise TypeError(f"when takes a condition such as col('x') > 5, not {condition!r}")
    return When(((condition, _choice(value)),))


def as_value(condition: Condition) -> Expr:
    """True, False or null for each row."""
    return when(condition, True).when(~condition, False)


class _Named(Expr):
    """A column by its name. Only a column has all of the tests below. They compare it with constants in the form in which it is stored."""

    __slots__ = ()

    @property
    def _place(self):
        """What a test and an order have for the column."""
        return self.steps[0][1]

    def _test(self, op: int, *constants) -> Condition:
        for c in constants:
            if isinstance(c, Expr):
                raise TypeError(f"column '{self.name}': this test takes constants, not {c!r}")
            if c is None:
                raise TypeError(f"column '{self.name}': nothing equals None; use .is_null() or .not_null()")
        return Condition(((self._place, op, constants),))

    def _compare(self, op: int, value) -> Condition:
        return compared(op, self, value) if isinstance(value, (Expr, Condition)) else self._test(op, value)

    def __gt__(self, value): return self._compare(_lib.OP_GT, value)
    def __ge__(self, value): return self._compare(_lib.OP_GE, value)
    def __lt__(self, value): return self._compare(_lib.OP_LT, value)
    def __le__(self, value): return self._compare(_lib.OP_LE, value)
    def __eq__(self, value): return self._compare(_lib.OP_EQ, value)
    def __ne__(self, value): return self._compare(_lib.OP_NE, value)
    __hash__ = None

    def between(self, low, high) -> Condition:
        """low <= x <= high"""
        if isinstance(low, (Expr, Condition)) or isinstance(high, (Expr, Condition)):
            return super().between(low, high)
        return self._test(_lib.OP_BETWEEN, low, high)

    def isin(self, values) -> Condition:
        values = _some(values)
        return super().isin(values) if any(isinstance(x, (Expr, Condition)) for x in values) else self._test(_lib.OP_IN, *values)

    def startswith(self, prefix) -> Condition: return self._test(_lib.OP_PREFIX, prefix)
    def contains(self, part) -> Condition: return self._test(_lib.OP_CONTAINS, part)
    def not_contains(self, part) -> Condition: return self._test(_lib.OP_NOT_CONTAINS, part)
    def is_null(self) -> Condition: return self._test(_lib.OP_IS_NULL)
    def not_null(self) -> Condition: return self._test(_lib.OP_NOT_NULL)

    def asc(self, *, nulls: str = "last") -> "Order":
        """For File.top and File.query: the smallest value first, and nulls 'last' or 'first'."""
        return Order(self._place, False, nulls)

    def desc(self, *, nulls: str = "last") -> "Order":
        """For File.top and File.query: the largest value first, and nulls 'last' or 'first'."""
        return Order(self._place, True, nulls)


class Column(_Named):
    __slots__ = ("name",)

    def __init__(self, name: str):
        if not isinstance(name, str):
            raise TypeError(f"a column is named by a str, not by {name!r}")
        super().__init__(((_lib.X_COL, name),), name)

    def __repr__(self):
        return f"col({self.name!r})"


@dataclass(frozen=True)
class Order:
    """A column to sort by."""
    name: "str | Joined"
    descending: bool = False
    nulls: str = "last"

    def __post_init__(self):
        if self.nulls not in ("first", "last"):
            raise ValueError(f"nulls is {self.nulls!r}; it can be first, last")

    def __repr__(self):
        first = "nulls='first'" if self.nulls == "first" else ""
        return f"{self.name if isinstance(self.name, Joined) else col(self.name)!r}.{'desc' if self.descending else 'asc'}({first})"


class Joined(NamedTuple):
    """The name of a column of a joined table, in the steps of expressions and conditions."""
    join: "Join | None"                     # None: the only joined table that has a column of this name
    name: str

    def __str__(self): return self.name
    def __repr__(self): return f"dim({self.name!r})"


class Dim(_Named):
    """A column of a joined table, for everything in a query. In `where` of the Join itself it is a col."""

    __slots__ = ("join",)

    def __init__(self, name: str, join: "Join | None" = None):
        if not isinstance(name, str):
            raise TypeError(f"a column is named by a str, not by {name!r}")
        super().__init__(((_lib.X_COL, Joined(join, name)),), name)
        self.join = join

    def __reduce__(self):
        return Dim, (self.name, self.join)

    def __repr__(self):
        return f"dim({self.name!r})"


@dataclass(frozen=True)
class Agg:
    """An aggregate of a column or an expression."""
    kind: int
    expr: Expr | None
    name: str

    def alias(self, name: str) -> "Agg":
        """The same with another name in the result."""
        return Agg(self.kind, self.expr, name)


HOW = {"inner": _lib.JOIN_INNER, "left": _lib.JOIN_LEFT, "semi": _lib.JOIN_SEMI, "anti": _lib.JOIN_ANTI, "not in": _lib.JOIN_NOT_IN}


@dataclass(frozen=True, eq=False)
class Join:
    """A table that is joined to the queried one, or to another joined one.

        nation = bw.Join(nations, ("nation", "id"))
        customer = bw.Join(customers, ("customer", "id"), col("active") == True, join=nation)
        orders.query(bw.sum("price"), group_by=[nation["name"], customer["city"]], join=customer)

    file     an open file, best a small one. Its rows that are needed stay in memory
    on       rows match where the column on[0] of the other table equals on[1] of `file`. It may be one name that both have.
             For several columns that must all be equal, a list of such names and pairs: ["day", ("part", "id")]. So a tuple is one
             pair, and a list is several
    where    a condition on `file`
    how      "inner": rows without a match go. "left": they stay, and the columns of this table are null for them.
             "semi": rows with a match stay, each of them once, and "anti": those without one. "not in" is "anti" as SQL
             has it for NOT IN (SELECT ...): nothing stays when `file` has a null there, and a null goes. If `where` leaves no row
             of `file`, all rows stay
    join     one Join, or a list of them, that are joined to this table. This comes first: what they leave of `file` is joined then.
             When several matches for each row make `file` longer, its rows may need 256 MB. If they need more, query `file` and join the
             others to it

    The two columns of `on` are integers, decimals with the same digits behind the point, dates, times, booleans or text. Several pairs
    make one key, in any order. With several pairs, text and numbers that are very far apart are possible only for "inner", and not below
    a join of another kind. "not in" takes one pair.

    join["name"] is a column of `file` for everything in the query: `where`, `group_by`, aggregates and calculated values."""
    file: Any
    on: str | tuple[str, str] | list[str | tuple[str, str]]
    where: Condition | None = None
    how: str = "inner"
    join: Any = None

    def __post_init__(self):
        if self.how not in HOW:
            raise ValueError(f"how is {self.how!r}; it can be {', '.join(HOW)}")
        if not self.pairs or not all(isinstance(p, (tuple, list)) and len(p) == 2 and all(isinstance(name, str) for name in p) for p in self.pairs):
            raise TypeError(f"on is {self.on!r}; it takes the name of a column that both tables have, or a tuple of two names: of the other table and of `file`, or a list of these")

    @property
    def pairs(self) -> list[tuple[str, str]]:
        """The columns that must be equal: of the other table, and of this one."""
        return [(x, x) if isinstance(x, str) else x for x in (self.on if isinstance(self.on, list) else [self.on])]

    def __getitem__(self, name: str) -> Dim:
        return Dim(name, self)

    __iter__ = None                         # or Python would ask for the columns 0, 1, 2 and so on


def col(name: str) -> Column:
    """A column, for conditions and expressions."""
    return Column(name)


def dim(name: str) -> Dim:
    """A column of the joined table. With several of them, only one may have a column of this name. See also Join."""
    return Dim(name)


def _agg(kind: int, name: str, x) -> Agg:
    x = col(x) if isinstance(x, str) else x
    if not isinstance(x, Expr):
        raise TypeError(f"{name} takes the name of a column or an expression, not {x!r}")
    return Agg(kind, x, f"{name}_{x.name or 'expr'}")


def count(x=None) -> Agg:
    """The number of rows, or of those where `x` is not null."""
    return Agg(_lib.AGG_COUNT_STAR, None, "count") if x is None else _agg(_lib.AGG_COUNT, "count", x)


def count_distinct(x) -> Agg:
    """The number of different values of `x`, without null. 0.0 and -0.0 are one value, and all NaNs are one."""
    return _agg(_lib.AGG_COUNT_DISTINCT, "count_distinct", x)


def sum(x) -> Agg: return _agg(_lib.AGG_SUM, "sum", x)
def min(x) -> Agg: return _agg(_lib.AGG_MIN, "min", x)
def max(x) -> Agg: return _agg(_lib.AGG_MAX, "max", x)
def avg(x) -> Agg: return _agg(_lib.AGG_AVG, "avg", x)


def median(x) -> Agg:
    """The exact median of numeric `x`, without null, as float64 (scalar queries only)."""
    return _agg(_lib.AGG_MEDIAN, "median", x)
