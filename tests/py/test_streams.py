"""scan and take hand over the rows that they should, bit for bit, to pyarrow, polars and DuckDB."""

import tempfile
from pathlib import Path

import duckdb
import numpy as np
import polars as pl
import pyarrow as pa
import pytest
from hypothesis import given, settings
from hypothesis import strategies as st
from tables import ROWS, RG_ROWS, all_tests, columns, join, stored_table, table_of

import barrow as bw

DIR = tempfile.TemporaryDirectory(prefix="barrow-")
PATH = Path(DIR.name) / "t.brw"


def bits(table: pa.Table) -> pa.Table:
    """Floats as integers, so that equal means the same bits. Dictionaries and views as plain strings."""
    def of(c):
        c = c.combine_chunks() if isinstance(c, pa.ChunkedArray) else c
        if pa.types.is_dictionary(c.type):
            c = c.cast(c.type.value_type)
        return c.view(pa.int64()) if c.type == pa.float64() else c.view(pa.int32()) if c.type == pa.float32() else c
    plain = stored_table(pa.table([of(c) for c in table.columns], names=table.column_names))
    return plain.cast(pa.schema([(f.name, {pa.large_string(): pa.string(), pa.large_binary(): pa.binary()}.get(f.type, f.type)) for f in plain.schema]))


def same(got: pa.Table, want: pa.Table) -> None:
    got, want = bits(got), bits(want)
    assert got.schema.names == want.schema.names and got.num_rows == want.num_rows
    for name in want.column_names if want.num_rows else []:
        assert got[name].type == want[name].type and got[name].combine_chunks().equals(want[name].combine_chunks()), name


@st.composite
def a_table(draw):
    n = draw(ROWS)
    return [draw(columns(n)) for _ in range(draw(st.integers(1, 5)))]


@st.composite
def a_scan(draw):
    cols = draw(a_table())
    names = [f"c{i}" for i in range(len(cols))]
    picked = draw(st.none() | st.lists(st.sampled_from(names), min_size=1, unique=True))
    return cols, picked, draw(all_tests(cols, "c")), draw(RG_ROWS)


def check_scan(case, strings, threads):
    cols, picked, tests, rg_rows = case
    table = table_of(cols, "c")
    bw.write_table(table, PATH, rg_rows=rg_rows)
    values = {t.column: stored_table(table.select([t.column]))[0].to_pylist() for t in tests}
    keep = np.ones(table.num_rows, bool)
    for t in tests:
        keep &= np.array([t.holds(v) for v in values[t.column]], bool)
    want = table.take(np.flatnonzero(keep)).select(picked or table.column_names)
    with bw.open(PATH) as f:
        assert f.schema.equals(table.schema)
        scan = f.scan(picked, join(tests), strings=strings, threads=threads)
        same(scan.to_arrow(), want)
        same(pa.table(scan), want)
        # polars turns dictionaries into categories, and has no decimals of 256 bits.
        if strings not in ("dict", "auto") and not any(pa.types.is_decimal256(t) for t in want.schema.types):
            frame = pl.DataFrame(scan)
            assert frame.shape == (want.num_rows, want.num_columns)
            as_views = frame.to_arrow()
            texts = [n for n in want.column_names if pa.types.is_string(want.schema.field(n).type) or pa.types.is_binary(want.schema.field(n).type)]
            same(as_views.select(texts), want.select(texts))


def check_take(cols, rg_rows, picks, threads, strings):
    table = table_of(cols, "c")
    bw.write_table(table, PATH, rg_rows=rg_rows)
    rows = [int(p * table.num_rows) for p in picks] if table.num_rows else []
    with bw.open(PATH) as f:
        same(f.take(rows, strings=strings, threads=threads), table.take(pa.array(rows, pa.int64())))
        same(f.take(np.array(rows, np.uint32), ["c0"], threads=threads), table.select(["c0"]).take(pa.array(rows, pa.int64())))


def scans(examples):
    return settings(max_examples=examples, deadline=None)(
        given(a_scan(), st.sampled_from([None, "view", "utf8", "dict", "auto"]), st.sampled_from([1, 4]))(check_scan))


def takes(examples):
    picks = st.lists(st.floats(0, 1, exclude_max=True), max_size=40) | st.integers(0, 99).map(lambda s: np.random.default_rng(s).random(3000).tolist())
    return settings(max_examples=examples, deadline=None)(
        given(a_table(), RG_ROWS, picks, st.sampled_from([1, 4]), st.sampled_from(["view", "utf8", "dict", "auto"]))(check_take))


test_scan = scans(150)
test_take = takes(100)
test_scan_long = pytest.mark.long(scans(5000))
test_take_long = pytest.mark.long(takes(3000))


def test_frames():
    """Text in zstd frames, of which a filter needs some: every reader gets the same strings, also
    when the file is closed."""
    rng, n = np.random.default_rng(5), 100_000
    phrases = [rng.bytes(int(k)).hex() for k in rng.integers(5, 60, 500)]
    lines = [None if i % 50 == 7 else f"{i} {phrases[a]} {phrases[b]}" for i, (a, b) in enumerate(rng.integers(0, 500, (n, 2)))]
    table = pa.table({"i": np.arange(n), "line": lines})
    path = Path(DIR.name) / "frames.brw"
    bw.write_table(table, path, rg_rows=65536, text="small")
    with bw.open(path) as f:
        assert all("zstd" in d for d in f.describe("line"))
    for low, high in ((0, n), (20_000, 45_000), (70_000, 70_040), (n, n)):
        want = table.slice(low, high - low)
        for strings in ("view", "utf8", "dict"):
            for threads in (1, 8):
                with bw.open(path) as f:
                    got = f.scan(None, (bw.col("i") >= low) & (bw.col("i") < high), strings=strings, threads=threads).to_arrow()
                got.validate(full=True)
                same(got, want)
                if strings != "dict":
                    same(pl.from_arrow(got).to_arrow(), want)
                    lengths = "SELECT count(line), sum(length(line)), max(line) FROM"
                    assert duckdb.sql(f"{lengths} got").fetchall() == duckdb.sql(f"{lengths} want").fetchall()
