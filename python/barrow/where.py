"""Conditions on several tables. A table tests what it can by itself, before its rows are joined, and the rest is tested after the joins.

Example: of (a.x = 1 and b.y = 2) or (a.x = 3 and b.y = 4), table a can test that x is 1 or 3, and b that y is 2 or 4. Then the joins
have fewer rows, and the whole condition is tested for the rows that they leave."""

from collections.abc import Callable
from typing import NamedTuple

from . import _lib
from ._lib import Expr as Step
from .calculate import make_preds, steps
from .expr import Condition, Expr, all_of, any_of, columns_of


class _Part(NamedTuple):
    op: int                                 # OP_AND or OP_OR of `parts`, or OP_TRUE for the test `step`, or OP_NOT for its opposite
    parts: list
    step: tuple | None
    tables: frozenset[int]


def split(where: Condition, table_of: Callable[..., int], alone: set[int]) -> tuple[dict[int, Condition], list[_Part]]:
    """What the tables in `alone` test by themselves, and what must hold after the joins as well."""
    tree = _tree(where, table_of)
    own: dict[int, list[Condition]] = {}
    rest = []
    for part in tree.parts if tree.op == _lib.OP_AND else [tree]:
        if len(part.tables) == 1 and part.tables <= alone:
            own.setdefault(*part.tables, []).append(_condition(part))
            continue
        rest.append(part)
        for t in part.tables & alone:
            if (implied := _implied(part, t)) is not None:
                own.setdefault(t, []).append(implied)
    return {t: all_of(some) for t, some in own.items()}, rest


def steps_of(rest: list[_Part], find) -> list[Step]:
    """These conditions as the steps of one value, which is 1 or 0."""
    return _join([_value(part, find) for part in rest], _lib.X_AND)


def _tree(where: Condition, table_of) -> _Part:
    """The same without NOT: it is moved to the tests."""
    stack: list[_Part] = []
    for step in where.steps:
        name, op, n = step
        if op == _lib.OP_NOT:
            stack.append(_opposite(stack.pop()))
        elif name is None:
            parts = []
            for p in stack[len(stack) - n:]:
                parts += p.parts if p.op == op else [p]
            del stack[len(stack) - n:]
            stack.append(_Part(op, parts, None, frozenset().union(*(p.tables for p in parts))))
        else:
            stack.append(_Part(_lib.OP_TRUE, [], step, frozenset(table_of(x) for x in columns_of([step]))))
    return stack[0]


_TURNED = {_lib.OP_AND: _lib.OP_OR, _lib.OP_OR: _lib.OP_AND, _lib.OP_TRUE: _lib.OP_NOT, _lib.OP_NOT: _lib.OP_TRUE}


def _opposite(p: _Part) -> _Part:
    return _Part(_TURNED[p.op], [_opposite(x) for x in p.parts], p.step, p.tables)


def _condition(p: _Part) -> Condition:
    if p.parts:
        return (all_of if p.op == _lib.OP_AND else any_of)([_condition(x) for x in p.parts])
    return ~Condition((p.step,)) if p.op == _lib.OP_NOT else Condition((p.step,))


def _implied(p: _Part, table: int) -> Condition | None:
    """What holds for the rows of one table wherever p holds, as far as that is easy to tell."""
    if p.tables == {table}:
        return _condition(p)
    if table not in p.tables:
        return None
    parts = [_implied(x, table) for x in p.parts]
    if p.op == _lib.OP_AND:
        parts = [x for x in parts if x is not None]
        return all_of(parts) if parts else None
    return any_of(parts) if parts and None not in parts else None


def _value(p: _Part, find) -> list[Step]:
    """1 where p holds, and otherwise 0."""
    if len(p.tables) == 1:
        preds, n = make_preds(_condition(p), find)
        return [Step(_lib.X_DEC, 0, 0, 1), Step(_lib.X_DEC), Step(_lib.X_IF, 0, preds=preds, npreds=n, table=next(iter(p.tables)))]
    if not p.parts:
        value = steps(Expr(p.step[0].steps), find)          # neither this nor its opposite holds when a side is null
        return [*value, Step(_lib.X_DEC), Step(_lib.X_CMP, _lib.OP_EQ)] if p.op == _lib.OP_NOT else value
    alone: dict[int, list[_Part]] = {}              # what reads one table is tested together
    values = []
    for x in p.parts:
        if len(x.tables) == 1:
            alone.setdefault(*x.tables, []).append(x)
        else:
            values.append(_value(x, find))
    values = [_value(_Part(p.op, some, None, frozenset([t])) if len(some) > 1 else some[0], find) for t, some in alone.items()] + values
    return _join(values, _lib.X_AND if p.op == _lib.OP_AND else _lib.X_OR)


def _join(values: list[list[Step]], op: int) -> list[Step]:
    out = list(values[0])
    for value in values[1:]:
        out += [*value, Step(op)]
    return out
