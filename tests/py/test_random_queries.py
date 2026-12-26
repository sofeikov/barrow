"""Random queries give the same result as in DuckDB."""

import tempfile
from pathlib import Path

import pytest
from hypothesis import given, settings
from hypothesis import strategies as st
from oracle import cases, check

DIR = tempfile.TemporaryDirectory(prefix="barrow-")


def check_case(case):
    check(case, Path(DIR.name))


def queries(examples, **kw):
    return settings(max_examples=examples, deadline=None)(given(cases(**kw))(check_case))


LARGE = st.sampled_from([100_000, 200_000, 300_000])

test_query = queries(300)
test_large_query = queries(25, rows=LARGE)
test_query_long = pytest.mark.long(queries(10000))
test_large_query_long = pytest.mark.long(queries(700, rows=LARGE))
