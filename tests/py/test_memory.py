"""in_memory: a table without a file gives the same as one with a file, and its memory lives as long as something needs it."""

import gc
import pickle

import duckdb
import numpy as np
import pyarrow as pa
import pytest
from barrow import col
from test_writer import mixed

import barrow as bw
import barrow.file


@pytest.mark.parametrize("n", [1, 1023, 1024, 5000, 140_000])
def test_same_as_a_file(tmp_path, n):
    """Every type, with nulls, also over the end of a row group."""
    data = mixed(n)
    table = bw.in_memory(data, threads=n % 3)
    bw.write_table(data, tmp_path / "t.brw")
    with bw.open(tmp_path / "t.brw") as file:
        assert (table.num_rows, table.column_names, table.num_row_groups) == (file.num_rows, file.column_names, file.num_row_groups)
        assert table.schema == file.schema
        table.verify()
        assert repr(table.scan().to_arrow().to_pylist()) == repr(file.scan().to_arrow().to_pylist())
        some = [col("int32") > 50, col("string").contains("a"), col("double").is_null() | (col("bool") == True)]      # noqa: E712
        for where in some:
            assert table.query([bw.count(), bw.sum("int16"), bw.max("date")], where, ["bool"]).equals(file.query([bw.count(), bw.sum("int16"), bw.max("date")], where, ["bool"]))


def test_empty():
    table = bw.in_memory(pa.table({"a": pa.array([], pa.int32()), "s": pa.array([], pa.string())}))
    assert (table.num_rows, table.num_row_groups, table.column_names) == (0, 0, ["a", "s"])
    table.verify()
    assert table.scan().to_arrow().num_rows == 0 and table.query(bw.count())["count"].to_pylist() == [0]


def test_result_of_a_query_is_a_table(tmp_path):
    """The example of the docstring: how many trips of each city had its highest fare?"""
    bw.write_table(pa.table({"city": ["a", "a", "a", "b", "b", "c"], "fare": [3, 9, 9, 4, 2, 7]}), tmp_path / "t.brw")
    with bw.open(tmp_path / "t.brw") as f:
        best = bw.Join(bw.in_memory(f.query(bw.max("fare"), group_by="city")), "city")
        assert f.query(bw.count(), col("fare") == best["max_fare"], group_by="city", join=best).to_pydict() == {"city": ["a", "b", "c"], "count": [2, 1, 1]}


def test_lives_as_long_as_it_is_needed():
    words = [f"word {i} that is longer than a view can hold" for i in range(3000)]
    table = bw.in_memory(pa.table({"s": words, "k": range(3000)}))
    found, scan = table.scan().to_arrow(), iter(table.scan(["s"]).reader("utf8"))
    first = next(scan)
    del table
    gc.collect()
    junk = [np.full(1 << 16, 7, np.uint8) for _ in range(50)]           # what would take the memory if it were free
    assert found["s"].to_pylist() == words
    assert first["s"].to_pylist() + [x for batch in scan for x in batch["s"].to_pylist()] == words
    del junk


def test_duckdb_reads_it():
    table = bw.in_memory(pa.table({"k": [1, 2, 3], "s": ["x", "y", None]}))
    con = duckdb.connect()
    con.register("t", bw.dataset(table))
    assert con.sql("SELECT s FROM t WHERE k < 3 ORDER BY k").fetchall() == [("x",), ("y",)]
    assert bw.sql("SELECT max(s), sum(k) FROM t", {"t": table}, engine="barrow").to_pylist() == [{"max(s)": "y", "sum(k)": 6}]


def test_copies_and_errors():
    table = bw.in_memory(pa.table({"k": pa.array([1, None], pa.int8()), "s": ["a", "b"]}))
    again = pickle.loads(pickle.dumps(table))
    table.close()
    assert again.scan().to_arrow().to_pydict() == {"k": [1, None], "s": ["a", "b"]} and again.schema.field("k").type == pa.int8()
    with pytest.raises(ValueError, match="closed"):
        table.query(bw.count())
    for wrong in (5, "a path", None):
        with pytest.raises(TypeError):
            bw.in_memory(wrong)
    with pytest.raises((bw.BarrowError, TypeError)):
        bw.in_memory(pa.table({"k": [[1, 2]]}))


def test_no_path(tmp_path):
    """In the library, a table without a path is one in memory. But these two are about files, and they say so before they read any data."""
    def never():
        raise AssertionError("somebody read the data")
        yield
    bw.write_table(pa.table({"k": [1]}), tmp_path / "t.brw")
    for function in (bw.write_table, bw.append_table):
        with pytest.raises(TypeError):
            function(pa.RecordBatchReader.from_batches(pa.schema({"k": pa.int64()}), never()), None)


def test_ctrl_c_after_a_call(tmp_path, monkeypatch):
    """Python raises KeyboardInterrupt when the library is done. What it gave must be free again."""
    lib, freed, closed = barrow.file.lib, [], []

    def stopped(name):
        call = getattr(lib, name)

        def run(*args):
            call(*args)
            raise KeyboardInterrupt
        monkeypatch.setattr(lib, name, run)
    bw.write_table(pa.table({"k": [3, 1, 2]}), tmp_path / "t.brw")
    table, release, close = bw.open(tmp_path / "t.brw"), barrow.file.release, lib.brw_close
    monkeypatch.setattr(barrow.file, "release", lambda x: freed.append(bool(x.release)) or release(x))
    monkeypatch.setattr(lib, "brw_close", lambda x: closed.append(x) or close(x))
    for name, run in {"brw_query_run": lambda: table.query(bw.count()), "brw_take": lambda: table.take([1])}.items():
        freed.clear()
        run()
        assert freed == [False, False]          # pyarrow has them
        stopped(name)
        freed.clear()
        with pytest.raises(KeyboardInterrupt):
            run()
        assert freed == [True, True], name
    stopped("brw_writer_table")
    with pytest.raises(KeyboardInterrupt):
        bw.in_memory(pa.table({"k": [1]}))
    assert len(closed) == 1


def test_memory_is_free_again():
    import resource
    data = pa.table({"k": range(1000), "s": ["a word"] * 1000})
    for _ in range(200):
        bw.in_memory(data)
    before = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss
    for _ in range(3000):
        bw.in_memory(data).query(bw.count())
    grown = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss - before
    assert grown < 3000 * 1000 * 8 / (1 if before > 1 << 25 else 1024) / 3, grown       # bytes on macOS, KB on Linux
