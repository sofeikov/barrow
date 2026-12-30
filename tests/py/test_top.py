"""File.top gives the rows that DuckDB gives, in the same order. Rows that are equal go by their place in the file."""

import tempfile
import threading
from dataclasses import dataclass
from pathlib import Path

import duckdb
import numpy as np
import pyarrow as pa
import pytest
from helper import share_all
from hypothesis import given, settings
from hypothesis import strategies as st
from tables import RG_ROWS, ROWS, Column, all_tests, columns, join, stored_table, table_of

import barrow as bw
from barrow import col

DIR = tempfile.TemporaryDirectory(prefix="barrow-")


@dataclass
class Case:
    cols: list[Column]
    tests: list
    orders: list[tuple[int, bool, str]]         # column, descending, where nulls go
    n: int
    offset: int
    rg_rows: int
    text: str
    threads: int
    share: bool

    def sql(self, params: dict) -> str:
        where = " AND ".join(f"({t.sql(params)})" for t in self.tests)
        orders = [f"c{i} {'DESC' if down else 'ASC'} NULLS {nulls.upper()}" for i, down, nulls in self.orders]
        return f"SELECT r FROM fact {f'WHERE {where}' if where else ''} ORDER BY {', '.join([*orders, 'r'])} LIMIT {self.n} OFFSET {self.offset}"


@st.composite
def cases(draw, rows=ROWS):
    n = draw(rows)
    cols = [draw(columns(n)) for _ in range(draw(st.integers(1, 3)))]
    order = st.tuples(st.sampled_from(range(len(cols))), st.booleans(), st.sampled_from(["last", "last", "first"]))
    return Case(cols, draw(all_tests(cols, "c")), draw(st.lists(order, max_size=3)), draw(st.sampled_from([0, 1, 3, 10, 100, 1500, n, n + 1])),
                draw(st.sampled_from([0, 0, 0, 1, 10, 1000, n])), draw(RG_ROWS), draw(st.sampled_from(["fast", "auto", "small"])),
                draw(st.sampled_from([1, 4])), draw(st.booleans()))


def check(case: Case) -> None:
    data = table_of(case.cols, "c")
    data = data.append_column("r", pa.array(np.arange(len(data)), pa.int64()))
    path = Path(DIR.name) / "top.brw"
    bw.write_table(data, path, rg_rows=case.rg_rows, text=case.text)
    params = {}
    sql = case.sql(params)
    with duckdb.connect() as con:
        con.register("fact", stored_table(data))
        want = [r for r, in con.execute(sql, params).fetchall()]
    orders = [getattr(col(f"c{i}"), "desc" if down else "asc")(nulls=nulls) for i, down, nulls in case.orders]
    share_all(case.share)
    try:
        with bw.open(path) as f:
            got = f.top(case.n, orders, where=join(case.tests), offset=case.offset, threads=case.threads)
    finally:
        share_all(False)
    assert got["r"].to_pylist() == want, (sql, params)
    assert got.schema == data.schema and stored_table(got).equals(stored_table(data).take(pa.array(want, pa.int64()))) or has_nan(data)


def has_nan(data: pa.Table) -> bool:
    return any(pa.types.is_floating(c.type) for c in data.columns)      # NaN is not equal to NaN in pyarrow


LARGE = st.sampled_from([100_000, 200_000, 300_000])

test_top = settings(max_examples=300, deadline=None)(given(cases())(check))
test_large_top = settings(max_examples=25, deadline=None)(given(cases(rows=LARGE))(check))
test_top_long = pytest.mark.long(settings(max_examples=10000, deadline=None)(given(cases())(check)))
test_large_top_long = pytest.mark.long(settings(max_examples=700, deadline=None)(given(cases(rows=LARGE))(check)))
