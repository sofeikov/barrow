"""Random tables and conditions for the oracle tests, drawn by Hypothesis.

Dates and times are compared as the integers that they are stored as. So the oracles need not know
them, and values beyond the calendar of Python can be tested too.
"""

import datetime as dt
import functools
import operator
from dataclasses import dataclass, field
from decimal import Decimal

import numpy as np
import pyarrow as pa
from hypothesis import strategies as st

import barrow as bw
from barrow import col

INTS = [pa.int8(), pa.int16(), pa.int32(), pa.int64(), pa.uint8(), pa.uint16(), pa.uint32(), pa.uint64()]
FLOATS = [pa.float64(), pa.float32()]
TEXTS = [pa.string(), pa.binary()]
TIMES = [
    pa.date32(), pa.date64(), pa.time32("s"), pa.time32("ms"), pa.time64("us"), pa.time64("ns"),
    *[pa.timestamp(u) for u in ("s", "ms", "us", "ns")], pa.timestamp("us", "Asia/Tokyo"), pa.timestamp("ms", "UTC"),
    *[pa.duration(u) for u in ("s", "ms", "us", "ns")],
]
DECIMALS = [pa.decimal128(15, 2), pa.decimal128(38, 6), pa.decimal64(18, 0), pa.decimal32(9, 4), pa.decimal256(40, 20)]
TYPES = st.sampled_from([*INTS, pa.int64(), pa.uint64(), pa.int64()]) | st.sampled_from(FLOATS) | st.sampled_from(TEXTS) | st.sampled_from([pa.bool_(), *TIMES]) \
    | st.sampled_from([*DECIMALS, *DECIMALS, pa.null()])
OPS = {"gt": ">", "ge": ">=", "lt": "<", "le": "<=", "eq": "=", "ne": "<>"}


def int_range(t: pa.DataType) -> tuple[int, int]:
    """Of the integers that a column of the type stores."""
    if pa.types.is_time(t):
        return 0, 86_400 * {"s": 1, "ms": 1000, "us": 10**6, "ns": 10**9}[t.unit] - 1
    if t in INTS:
        info = np.iinfo(t.to_pandas_dtype())
        return int(info.min), int(info.max)
    if t in DECIMALS:               # without the point
        most = min(10**t.precision - 1, (1 << 63) - 1)
        return -most, most
    return (-(1 << 31), (1 << 31) - 1) if t == pa.date32() else (-(1 << 62), 1 << 62)


def decimal(whole: int, t: pa.DataType) -> Decimal:
    return Decimal(whole).scaleb(-t.scale)


def values(t: pa.DataType):
    """Values as they are stored: bool, int, float, str, bytes or Decimal."""
    if t in DECIMALS:
        low, high = int_range(t)
        return (st.integers(-100, 100) | st.integers(low, high) | st.sampled_from([low, high])).map(lambda i: decimal(i, t))
    if t == pa.null():              # of what it is compared with
        return st.integers(-2, 2)
    if t == pa.bool_():
        return st.booleans()
    if t in FLOATS:
        width = t.bit_width
        cents = st.integers(-10**5, 10**5).map(lambda i: float(np.dtype(f"f{width // 8}").type(i / 100)))
        return cents | st.floats(width=width) | st.sampled_from([0.0, -0.0, np.nan, np.inf, -np.inf])
    if t == pa.string():
        return st.text(max_size=4) | st.text("ab/é", max_size=30).map(lambda s: "https://" + s)
    if t == pa.binary():
        return st.binary(max_size=20)
    low, high = int_range(t)
    return st.integers(max(low, -100), min(high, 100)) | st.integers(low, high) | st.sampled_from([low, high])


def stored(array) -> pa.Array | pa.ChunkedArray:
    """Dates and times as the integers that they are, and all decimals in the type that every library has."""
    t = array.type
    if pa.types.is_decimal(t):
        return array.cast(pa.decimal128(38, t.scale))
    if t in TIMES:
        array = array.cast(pa.int32() if t.bit_width == 32 else pa.int64())
    return array.cast(pa.string()) if t == pa.string_view() else array.cast(pa.binary()) if t == pa.binary_view() else array


def stored_table(table: pa.Table) -> pa.Table:
    return pa.table([stored(c) for c in table.columns], names=table.column_names)


@dataclass
class Column:
    type: pa.DataType
    pool: list                      # values that are in it often
    array: pa.Array = field(repr=False)


def _numbers(rng, n: int, size: int, shape: str) -> np.ndarray:
    """Which value of the pool each row has."""
    if shape == "runs":
        return np.repeat(rng.integers(0, size, n // 20 + 1), 20)[:n]
    if shape == "rare":
        return np.where(rng.random(n) < 0.01, rng.integers(0, size, n), 0)
    at = rng.integers(0, size, n)
    return np.sort(at) if shape == "sorted" else at


def _wide(rng, t: pa.DataType, n: int) -> pa.Array:
    """Nearly every value is another one."""
    if t in FLOATS:
        return pa.array(np.round(rng.normal(0, 1000, n), 2).astype(t.to_pandas_dtype()))
    if t in TEXTS:
        return pa.array([f"/a/path/{i}" for i in rng.integers(0, 10 * n + 1, n)], pa.string()).cast(t)
    low, high = int_range(t)
    if rng.random() < 0.7:
        low, high = max(low, -5 * n), min(high, 5 * n)
    v = rng.integers(low, high, n, endpoint=True, dtype=np.uint64 if t == pa.uint64() else np.int64)
    return pa.array([decimal(i, t) for i in v.tolist()] if t in DECIMALS else v.tolist(), t)


@st.composite
def columns(draw, n: int, types=TYPES, pool=None, shapes=("random", "runs", "sorted", "rare", "wide")):
    """A column of n rows. Its seed and shape are drawn, not its rows, so that large ones are quick."""
    t = draw(types)
    pool = pool or draw(st.lists(values(t), min_size=1, max_size=6))
    shape, nulls, seed = draw(st.sampled_from(shapes)), draw(st.sampled_from([0, 0, 0.1, 0.9, 1])), draw(st.integers(0, 1 << 16))
    rng = np.random.default_rng(seed)
    mask = rng.random(n) < nulls
    if t == pa.null():
        return Column(t, pool, pa.nulls(n))
    if shape == "wide" and t != pa.bool_():
        array = _wide(rng, t, n).take(pa.array(np.arange(n), mask=mask))
    else:
        array = pa.array(pool, t, from_pandas=False).take(pa.array(_numbers(rng, n, len(pool), shape), mask=mask))
    return Column(t, pool, array)


ROWS = st.sampled_from([0, 1, 100, 1023, 1024, 1025, 3000, 6000]) | st.integers(100, 6000)
RG_ROWS = st.sampled_from([1024, 2048, 4096, 131072])


def table_of(cols: list[Column], prefix: str) -> pa.Table:
    return pa.table([c.array for c in cols], names=[f"{prefix}{i}" for i in range(len(cols))])


# ---- conditions ----

@dataclass
class Test:
    """A condition in three forms: for barrow, for DuckDB, and what it compares."""
    __test__ = False                # it is no test for pytest
    column: str
    op: str
    constants: list                 # as they are stored
    condition: bw.Condition
    floats: bool = False

    def sql(self, params: dict) -> str:
        """For a table whose dates and times are integers. DuckDB says that NaN = NaN, and that NaN is
        above all other numbers. barrow compares as IEEE 754 does, so NaNs need care here."""
        x, floats = self.column, self.floats
        if self.op in ("is_null", "not_null"):
            return f"{x} IS {'NOT ' if self.op == 'not_null' else ''}NULL"
        if self.op == "isin":
            names = [_param(params, c) for c in self.constants if c == c]
            return f"{x} IN ({', '.join(names)})" if names else f"CASE WHEN {x} IS NOT NULL THEN false END"
        if floats and any(c != c for c in self.constants):
            return f"CASE WHEN {x} IS NOT NULL THEN {str(self.op == 'ne').lower()} END"
        names = [_param(params, c) for c in self.constants]
        if self.op in ("startswith", "contains", "not_contains"):
            return {"startswith": "starts_with({}, {})", "contains": "contains({}, {})", "not_contains": "NOT contains({}, {})"}[self.op].format(x, names[0])
        if self.op == "between":
            return f"{x} BETWEEN {names[0]} AND {names[1]}"
        return f"{x} {OPS[self.op]} {names[0]}" + (f" AND NOT isnan({x})" if floats and self.op in ("gt", "ge") else "")

    def truth(self, value) -> bool | None:
        """The same for one row, as Python sees it. `value` gives the value of a column. None is what SQL calls unknown."""
        c, v = self.constants, value(self.column)
        if self.op in ("is_null", "not_null"):
            return (v is None) == (self.op == "is_null")
        if v is None:
            return None
        return {
            "gt": lambda: v > c[0], "ge": lambda: v >= c[0], "lt": lambda: v < c[0], "le": lambda: v <= c[0], "eq": lambda: v == c[0],
            "ne": lambda: v != c[0], "between": lambda: c[0] <= v <= c[1], "isin": lambda: any(v == x for x in c),
            "startswith": lambda: v.startswith(c[0]), "contains": lambda: c[0] in v, "not_contains": lambda: c[0] not in v,
        }[self.op]()


@dataclass
class Pair:
    """A comparison of two columns in the same three forms."""
    a: str
    op: str
    b: str
    floats: bool = False

    @property
    def condition(self) -> bw.Condition:
        return getattr(col(self.a), f"__{self.op}__")(col(self.b))

    def sql(self, params: dict) -> str:
        a, b, op = self.a, self.b, self.op
        text = f"{a} {OPS[op]} {b}"
        if self.floats:                 # see Test.sql
            text = f"{text} OR isnan({a})" if op == "ne" else f"{text} AND NOT isnan({a if op in ('gt', 'ge', 'eq') else b})"
        return f"CASE WHEN {a} IS NOT NULL AND {b} IS NOT NULL THEN {text} END"

    def truth(self, value) -> bool | None:
        a, b = value(self.a), value(self.b)
        return None if a is None or b is None else getattr(operator, self.op)(a, b)


def comparable(a: pa.DataType, b: pa.DataType) -> bool:
    """Whether both barrow and DuckDB compare two such columns, and do it exactly."""
    if abs(getattr(a, "scale", 0) - getattr(b, "scale", 0)) > 18:
        return False
    return a == b or any(a in some and b in some for some in ([*INTS, pa.null()], DECIMALS, FLOATS, [*INTS, *DECIMALS[:3]]))


@dataclass
class Joined:
    """Conditions joined by AND or OR, or the opposite of one, in the same three forms."""
    op: str
    parts: list

    @property
    def condition(self) -> bw.Condition:
        parts = [p.condition for p in self.parts]
        return ~parts[0] if self.op == "not" else functools.reduce(operator.and_ if self.op == "and" else operator.or_, parts)

    def sql(self, params: dict) -> str:
        parts = [f"({p.sql(params)})" for p in self.parts]
        return f"NOT {parts[0]}" if self.op == "not" else f" {self.op} ".join(parts)

    def truth(self, value) -> bool | None:
        parts = [p.truth(value) for p in self.parts]
        if self.op == "not":
            return None if parts[0] is None else not parts[0]
        settled = self.op == "or"
        return settled if settled in parts else None if None in parts else not settled


def join_some(tests: list, choose) -> list:
    """The same tests, some of them joined. `choose` picks one of a list."""
    tests = list(tests)
    while tests and choose([False, True]):
        op, n = choose(["or", "and", "not"]), choose(range(1, len(tests) + 1))
        tests[-n:] = [Joined(op, tests[-n:])] if op != "not" else [*tests[-n:-1], Joined(op, tests[-1:])]
    return tests


def _param(params: dict, value) -> str:
    params[f"p{len(params)}"] = value
    return f"$p{len(params) - 1}"


def condition(column: str, op: str, constants: list) -> bw.Condition:
    x = col(column)
    if op in OPS:
        return getattr(x, f"__{op}__")(constants[0])
    return x.isin(constants) if op == "isin" else getattr(x, op)(*constants)


def as_python(t: pa.DataType, v):
    """A stored value as a user writes it, and the value stored for that: they differ for times below a microsecond."""
    if t not in TIMES:
        return v, v
    if pa.types.is_date32(t):
        return np.datetime64(v, "D"), v
    if pa.types.is_date64(t):
        return np.datetime64(v, "ms"), v
    if pa.types.is_duration(t):
        return np.timedelta64(v, t.unit), v
    per_second = {"s": 1, "ms": 1000, "us": 10**6, "ns": 10**9}[t.unit]
    if pa.types.is_time(t):
        micros = v * 10**6 // per_second
        moment = (dt.datetime(2000, 1, 1) + dt.timedelta(microseconds=micros)).time()
        return moment, micros * per_second // 10**6
    if t.tz is None:
        return np.datetime64(v, t.unit), v
    v = max(min(v, 10**11 * per_second // 10), -10**10 * per_second)            # the years 1653 to 2286
    zone = dt.timezone(dt.timedelta(hours=v % 24 - 12))
    return (dt.datetime(1970, 1, 1, tzinfo=dt.timezone.utc) + dt.timedelta(microseconds=v * 10**6 // per_second)).astimezone(zone), v


@st.composite
def tests(draw, name: str, c: Column):
    """A condition with constants of the column's type, mostly from its values."""
    ops = [*OPS, "between", "isin", "is_null", "not_null"] + (["startswith", "contains", "not_contains"] if c.type == pa.string() else [])
    op = draw(st.sampled_from(ops))
    count = {"is_null": 0, "not_null": 0, "between": 2}.get(op, 1)
    constant = st.sampled_from(c.pool) | values(c.type)
    given = draw(st.lists(constant, max_size=5) if op == "isin" else st.lists(constant, min_size=count, max_size=count))
    if op in ("startswith", "contains", "not_contains") and draw(st.booleans()):
        given = [given[0][:draw(st.integers(0, 9))]]
    pairs = [as_python(c.type, v) for v in given]
    return Test(name, op, [p[1] for p in pairs], condition(name, op, [p[0] for p in pairs]), c.type in FLOATS)


@st.composite
def all_tests(draw, cols: list[Column], prefix: str, most: int = 4):
    pairs = [(i, k) for i, a in enumerate(cols) for k, b in enumerate(cols) if comparable(a.type, b.type)]
    picked = draw(st.lists(st.sampled_from(range(len(cols))) | st.sampled_from(pairs), max_size=most))
    found = [draw(tests(f"{prefix}{x}", cols[x])) if isinstance(x, int) else Pair(f"{prefix}{x[0]}", draw(st.sampled_from([*OPS])), f"{prefix}{x[1]}", cols[x[0]].type in FLOATS) for x in picked]
    return join_some(found, lambda some: draw(st.sampled_from(some)))


def join(tests: list[Test | Pair | Joined]) -> bw.Condition | None:
    return Joined("and", tests).condition if tests else None
