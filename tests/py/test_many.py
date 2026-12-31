"""Several files as one table, and rows that are added to a file.

The other tests check many files, too, when they run with `--split`. Here is a part of them, and what only many files have. A file
that grew must have the same bytes as one that was written at once."""

import copy
import fcntl
import multiprocessing
import os
import pickle
import random
import signal
import stat
import struct
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

import duckdb
import numpy as np
import polars as pl
import pyarrow as pa
import pytest
import test_random_queries
import test_shapes
import test_sql
import test_streams
import test_top
from hypothesis import given, settings
from hypothesis import strategies as st
from split import split
from tables import RG_ROWS, ROWS, columns, table_of

import barrow as bw
from barrow import BarrowError, col

DIR = tempfile.TemporaryDirectory(prefix="barrow-")
PATH = Path(DIR.name) / "t.brw"


# ---- the tests for one file, on several ----

@pytest.fixture
def cut():
    with split():
        yield


def in_parts(examples, *drawn):
    """A test that draws its table, with this table cut into files."""
    *arguments, check = drawn

    def test(drawn):
        with split():
            check(*drawn)
    return settings(max_examples=examples, deadline=None)(given(st.tuples(*arguments))(test))


test_queries = in_parts(200, test_random_queries.cases(), test_random_queries.check_case)
test_top_rows = in_parts(200, test_top.cases(), test_top.check)
test_scan = in_parts(100, test_streams.a_scan(), st.sampled_from([None, "view", "auto"]), st.sampled_from([1, 4]), test_streams.check_scan)


@pytest.mark.parametrize("seed", range(100, 125))
def test_shape(cut, seed): test_shapes.check(seed, False)


@pytest.mark.parametrize("seed", range(100, 103))
def test_large_shape(cut, seed): test_shapes.check(seed, True)


def test_random_sql(cut, tmp_path):
    data, r = test_sql.Both(tmp_path, test_sql.trips(5000, 7)), random.Random()
    assert len(data.files["trips"].paths) > 1
    for _ in range(250):
        test_sql.check(lambda _: data, r, 0, r.choice([1, 4]))


# ---- which files ----

@pytest.fixture
def logs(tmp_path, monkeypatch):
    """Files with one row, whose value is their name."""
    monkeypatch.chdir(tmp_path)
    for name in ("logs/b.brw", "logs/a.brw", "logs/10.brw", "logs/9.brw", "logs/old/c.brw", "logs/.hidden.brw", "logs/x[1].brw", "logs/*.brw"):
        os.makedirs(os.path.dirname(name), exist_ok=True)
        bw.write_table(pa.table({"name": [name[5:-4]]}), name)
    os.mkdir("logs/folder.brw")


@pytest.mark.parametrize("given, want", [
    ("logs/a.brw", "a"), ("logs/?.brw", "* 9 a b"), ("logs/[ab].brw", "a b"), ("logs/[!ab]*.brw", "* 10 9 x[1]"), ("logs/1*.brw", "10"), ("logs/**/*.brw", "* 10 9 a b old/c x[1]"),
    ("logs/x[1].brw", "x[1]"), ("logs/*.brw", "*"), ("./logs/?.brw", "* 9 a b"), (Path("logs/[ab].brw"), "a b"), (b"logs/[ab].brw", "a b"),
    (["logs/b.brw", "logs/a.brw"], "b a"), (["logs/b.brw", "logs/[ab].brw"], "b a b"), (("logs/a.brw",), "a"), (iter(["logs/a.brw", Path("logs/9.brw")]), "a 9"),
])
def test_paths(logs, given, want):
    with bw.open(given) as f:
        assert f.scan().to_arrow()["name"].to_pylist() == want.split() and len(f.paths) == len(want.split())
        assert f.take(range(f.num_rows))["name"].to_pylist() == want.split()


def test_links(logs):
    """With **, a file counts once, also when there are several ways to it."""
    os.symlink("old", "logs/new")
    os.symlink(".", "logs/old/self")
    assert bw.open("logs/**/c.brw").paths == ["logs/new/c.brw"] == bw.open("logs/**/**/c.brw").paths
    assert bw.open("logs/*/c.brw").paths == ["logs/new/c.brw", "logs/old/c.brw"]


def test_unfinished_files(logs):
    """A pattern may match the file that a writer is making. It is not a part of the table yet."""
    os.mkdir("new")
    for i in range(2):
        bw.write_table(pa.table({"x": range(5000)}), f"new/{i}.brw", rg_rows=1024)
    seen = []

    def rows():
        for k in range(3):
            yield pa.record_batch({"x": range(k * 1000, 2000)})
            assert len(os.listdir("new")) == 3 and not any(".tmp" in p for p in seen)
            seen.extend(bw.open("new/*").paths + bw.open(["new/**"]).paths)
    for write, path, n in ((bw.append_table, "new/1.brw", 13_000), (bw.write_table, "new/2.brw", 16_000)):
        seen.clear()
        write(pa.RecordBatchReader.from_batches(pa.schema({"x": pa.int64()}), rows()), path)
        assert seen == ["new/0.brw", "new/1.brw"] * 6 and bw.open("new/*").num_rows == n


def test_no_files(logs):
    for given, error in (("logs/z*.brw", FileNotFoundError), ([], ValueError), (["logs/a.brw", "none/*"], FileNotFoundError), (["logs/a.brw", "logs/none.brw"], BarrowError), (["logs/a.brw", 3], TypeError)):
        with pytest.raises(error):
            bw.open(given)
        with pytest.raises(error):
            bw.sql("SELECT count(*) FROM t", t=given)


def test_wrong_arguments(logs):
    with open("logs/a.brw", "rb") as file, bw.open("logs/a.brw") as f:
        for x, name in ((5, "int"), (None, "NoneType"), (file, "BufferedReader"), (f, "File"), ([f], "File")):
            with pytest.raises(TypeError, match=f"expected a path, a pattern or a list of these, and not {name}"):
                bw.open(x)
    assert bw.sql("SELECT count(*) AS n FROM t", t=b"logs/[ab].brw").to_pydict() == {"n": [2]}


def test_copies(logs):
    """A copy is a file of its own, and closing one does not close the other."""
    f = bw.open(["logs/a.brw", "logs/b.brw"], verify=False)
    for copied in (copy.copy(f), copy.deepcopy(f), pickle.loads(pickle.dumps(f))):
        assert copied.paths == [os.path.abspath(p) for p in f.paths] and copied.path == f.path and copied._verify is False
        copied.close()
        assert f.query([bw.count()])["count"].to_pylist() == [2]
    with multiprocessing.get_context("spawn").Pool(1) as pool:
        assert pool.apply_async(count_of, (f,)).get(timeout=60) == 2


def test_copies_of_names(logs):
    """A copy has the same files, wherever the program is now, and a name does not become a pattern."""
    os.mkdir("other")
    bw.write_table(pa.table({"x": [1]}), "x[1].brw")
    bw.write_table(pa.table({"x": [2, 2]}), "other/x[1].brw")
    f = bw.open("x[1].brw")
    os.chdir("other")
    assert copy.copy(f).scan().to_arrow()["x"].to_pylist() == [1]
    os.remove("../x[1].brw")
    bw.write_table(pa.table({"x": [3, 3, 3]}), "../x1.brw")
    with pytest.raises(BarrowError, match=r"x\[1\].brw: No such file"):
        copy.copy(f)


def count_of(f) -> int:
    return f.query([bw.count()])["count"][0].as_py()


def test_names_of_a_table(logs):
    f = bw.open("logs/[ab].brw")
    assert repr(f) == "<barrow.File 'logs/[ab].brw': 2 files, 2 rows, 1 columns, 2 row groups>" and f.paths == ["logs/a.brw", "logs/b.brw"]
    f = bw.open(["logs/9.brw", "logs/[ab].brw"])
    assert f.path == "logs/9.brw and 2 more" and f.paths == ["logs/9.brw", "logs/a.brw", "logs/b.brw"]
    f.close()
    with pytest.raises(ValueError, match="logs/9.brw and 2 more: the file is closed"):
        f.scan()


def test_sql_over_patterns(logs):
    os.remove("logs/*.brw")
    for engine in ("barrow", "duckdb"):
        assert bw.sql("SELECT name FROM 'logs/?.brw' ORDER BY name LIMIT 9", engine=engine).to_pydict() == {"name": ["9", "a", "b"]}
        assert bw.sql("SELECT a.name, count(*) AS n FROM 'logs/*.brw' a JOIN 'logs/[ab].brw' b ON a.name = b.name GROUP BY a.name ORDER BY a.name", engine=engine).to_pydict() == {"name": ["a", "b"], "n": [1, 1]}
        assert bw.sql("SELECT count(*) AS n FROM t", t=["logs/a.brw", "logs/1*.brw"], engine=engine).to_pydict() == {"n": [2]}
    data = bw.dataset("logs/[ab9].brw")
    assert duckdb.sql("SELECT name FROM data ORDER BY name").fetchall() == [("9",), ("a",), ("b",)] and data
    assert bw.scan_polars(["logs/b.brw", "logs/a.brw"]).filter(pl.col("name") > "a").collect().rows() == [("b",)]


def test_files_that_do_not_fit(tmp_path):
    a = pa.table({"x": [1], "s": ["a"], "t": pa.array([1], pa.timestamp("us", "UTC"))})
    bw.write_table(a, tmp_path / "a.brw")
    for other, why in ((a.select(["x", "s"]), "it has 2 columns, and .*a.brw has 3"), (a.select(["s", "x", "t"]), "column 0 is 's', and in .*a.brw it is 'x'"),
                       (a.set_column(0, "x", pa.array([1], pa.int32())), "column 'x' is int32, and in .*a.brw it is int64"), (a.set_column(1, "s", pa.nulls(1)), "column 's' is null, and in .*a.brw it is string"),
                       (a.set_column(2, "t", pa.array([1], pa.timestamp("ms"))), r"column 't' is timestamp\[ms\], and in .*a.brw it is timestamp\[us, tz=UTC\]"),
                       (a.set_column(0, "x", pa.array([1], pa.decimal128(12, 2))), r"column 'x' is decimal128\(12, 2\), and in ")):
        bw.write_table(other, tmp_path / "b.brw")
        with pytest.raises(BarrowError, match="b.brw: " + why):
            bw.open(tmp_path / "[ab].brw")
        before = (tmp_path / "a.brw").read_bytes()
        with pytest.raises(BarrowError, match=why.replace("it has ", "")):
            bw.append_table(other, tmp_path / "a.brw")
        assert (tmp_path / "a.brw").read_bytes() == before and sorted(os.listdir(tmp_path)) == ["a.brw", "b.brw"]


def test_long_names(tmp_path):
    """The message is cut between two characters, and says so when the difference comes later."""
    for i, end in enumerate("ab"):
        bw.write_table(pa.table({"x" + "ü" * 50 + end: [1]}), tmp_path / f"{i}.brw")
    name = "x" + "ü" * 39
    with pytest.raises(BarrowError, match=f"column 0 is '{name}', and in .* it is '{name}': the names differ behind that$"):
        bw.open(tmp_path / "?.brw")


def test_zone_maps_leave_out_files(tmp_path):
    for day in range(20):
        bw.write_table(pa.table({"day": [day] * 5000, "x": np.arange(5000) + day}), tmp_path / f"{day:02}.brw", rg_rows=1024)
    with bw.open(tmp_path / "*.brw") as f, bw.open(tmp_path / "07.brw") as one:
        got = f.query([bw.sum("x"), bw.count()], col("day") == 7)
        stats = f.last_stats
        assert got == one.query([bw.sum("x"), bw.count()]) and (stats.rows_scanned, stats.rgs_total, stats.rgs_pruned) == (5000, 100, 95)
        assert f.top(2, col("x").desc(), ["day", "x"]).to_pydict() == {"day": [19, 18], "x": [5018, 5017]}
        assert f.sizes()["x"] == sum(bw.open(p).sizes()["x"] for p in f.paths) and len(f.describe("day")) == 100
    assert bw.explain("SELECT upper(day::varchar), count(*) FROM t GROUP BY 1", t=tmp_path / "*.brw").startswith("barrow makes the groups")


def test_open_files_need_no_name(tmp_path):
    """Results and open tables live on when the files are gone."""
    for i in range(3):
        bw.write_table(pa.table({"s": [f"a rather long text {i} {k}" for k in range(3000)]}), tmp_path / f"{i}.brw")
    f = bw.open(tmp_path / "*.brw")
    reader = f.scan().reader()
    for path in f.paths:
        os.remove(path)
    rows = f.take([0, 3000, 8999], strings="view")
    f.drop_cache()
    f.close()
    assert rows["s"].to_pylist() == ["a rather long text 0 0", "a rather long text 1 0", "a rather long text 2 2999"]
    assert reader.read_all().num_rows == 9000


# ---- adding rows ----

def bytes_of(table: pa.Table, **options) -> bytes:
    bw.write_table(table, PATH.with_name("once.brw"), **options)
    return PATH.with_name("once.brw").read_bytes()


@settings(max_examples=250, deadline=None)
@given(ROWS.flatmap(lambda n: st.lists(columns(n), min_size=1, max_size=4)), RG_ROWS, st.lists(st.floats(0, 1), max_size=4), st.sampled_from(["fast", "auto", "small"]), st.integers(0, 2))
def test_steps(cols, rg_rows, at, text, form):
    """Rows that come in steps, of any type, in any number, as a table, a stream or a DataFrame."""
    table = table_of(cols, "c")
    at = [0, *sorted(int(x * table.num_rows) for x in at), table.num_rows]
    bw.write_table(table.slice(0, at[1]), PATH, rg_rows=rg_rows, text=text)
    for a, b in zip(at[1:], at[2:]):
        some = table.slice(a, b - a)
        if form == 1:
            some = pa.RecordBatchReader.from_batches(some.schema, some.to_batches(max_chunksize=700))
        elif form == 2 and not any(pa.types.is_decimal(t) or pa.types.is_time32(t) or pa.types.is_date64(t) for t in some.schema.types):
            frame = pl.DataFrame(some)
            some = frame if pa.schema(frame.to_arrow().schema).types == some.schema.types else some
        bw.append_table(some, PATH, text=text)
    want, got = bytes_of(table, rg_rows=rg_rows, text=text), PATH.read_bytes()
    if got[4] > want[4]:                # a chunk with zstd was there once, and the version stays
        got = got[:4] + want[4:5] + got[5:-8] + want[4:5] + got[-7:]
    assert got == want


def test_kinds_of_data(tmp_path):
    """Layouts of text differ between libraries, and the file has one."""
    path = tmp_path / "t.brw"
    bw.write_table(pa.table({"s": ["a", None], "n": [1, 2]}), path)
    bw.append_table(pa.table({"s": pa.array(["b", "a"]).dictionary_encode(), "n": [3, 4]}), path)
    bw.append_table(pa.table({"s": pa.array(["c"], pa.large_string()), "n": [5]}), path)
    bw.append_table(pa.record_batch({"s": pa.array(["a text of more than twelve bytes"], pa.string_view()), "n": [6]}), path)
    bw.append_table(pl.DataFrame({"s": ["d"], "n": [7]}), path)
    bw.append_table(duckdb.sql("SELECT 'e' AS s, 8::BIGINT AS n"), path)
    bw.append_table(bw.open(path).scan(where=col("n") == 1), path)
    bw.append_table(pa.table({"s": ["f"], "n": [9]}).slice(0, 0), path)
    want = pa.table({"s": ["a", None, "b", "a", "c", "a text of more than twelve bytes", "d", "e", "a"], "n": [1, 2, 3, 4, 5, 6, 7, 8, 1]})
    assert bw.open(path).scan().to_arrow() == want and path.read_bytes() == bytes_of(want)
    path = tmp_path / "none.brw"
    bw.write_table(pa.table({"x": range(3)}).select([]), path, rg_rows=1024)
    bw.append_table(pa.table({"x": range(2000)}).select([]), path)
    assert (bw.open(path).num_rows, bw.open(path).num_row_groups) == (2003, 2)


def test_full_groups_stay(tmp_path):
    """Damage in a full row group is not hidden, as its checksum stays the same, and its bytes are not looked at."""
    path, table = tmp_path / "t.brw", pa.table({"x": np.random.default_rng(1).integers(0, 1 << 60, 5000)})
    bw.write_table(table, path, rg_rows=1024)
    data = bytearray(path.read_bytes())
    data[500] ^= 1
    path.write_bytes(data)
    bw.append_table(table, path)
    with bw.open(path) as f, pytest.raises(BarrowError, match="row group 0: the bytes do not match"):
        f.query([bw.sum("x")])
    with bw.open(path) as f:
        assert f.take(range(5000, 10_000)) == table


def test_who_has_it_open(tmp_path):
    path = tmp_path / "t.brw"
    bw.write_table(pa.table({"x": range(5000)}), path, rg_rows=1024)
    old = bw.open(path)
    reader = old.scan().reader()
    bw.append_table(pa.table({"x": range(5000, 5010)}), path)
    assert old.num_rows == 5000 and old.query([bw.sum("x")]).column(0)[0].as_py() == sum(range(5000)) and reader.read_all().num_rows == 5000
    assert bw.open(path).query([bw.sum("x"), bw.count()]).to_pylist() == [{"sum_x": sum(range(5010)), "count": 5010}]
    old.verify()


def test_an_error_on_the_way(tmp_path):
    path = tmp_path / "t.brw"
    bw.write_table(pa.table({"x": range(5000)}), path, rg_rows=1024)
    before, schema = path.read_bytes(), pa.schema({"x": pa.int64()})

    def rows():
        for _ in range(3):
            yield pa.record_batch({"x": range(3000)})
        assert len(os.listdir(tmp_path)) == 2
        raise OSError("the source is gone")
    for error in (OSError, pa.ArrowException, BarrowError):
        with pytest.raises(error):
            if error is BarrowError:
                bw.append_table(pa.table({"x": pa.array([10**30], pa.decimal128(38, 0))}), path)
            else:
                bw.append_table(pa.RecordBatchReader.from_batches(schema, rows()), path)
        assert path.read_bytes() == before and os.listdir(tmp_path) == ["t.brw"]
        if error is OSError:
            schema = pa.schema({"x": pa.int64()})
            rows = lambda: iter([pa.record_batch({"x": ["text"]})])     # noqa: E731
    with pytest.raises(BarrowError, match="No such file"):
        bw.append_table(pa.table({"x": [1]}), tmp_path / "new.brw")
    with pytest.raises(ValueError, match="there is no column 'y'"):
        bw.append_table(pa.table({"x": [1]}), path, text={"y": "small"})
    (tmp_path / "text").write_text("not a barrow file, but long enough to have a head and a tail " * 5)
    with pytest.raises(BarrowError, match="not a barrow file"):
        bw.append_table(pa.table({"x": [1]}), tmp_path / "text")
    assert sorted(os.listdir(tmp_path)) == ["t.brw", "text"]


class Meters(pa.ExtensionType):
    def __init__(self): super().__init__(pa.int64(), "test.meters")
    def __arrow_ext_serialize__(self): return b""
    @classmethod
    def __arrow_ext_deserialize__(cls, storage, data): return cls()


def test_extension_types(tmp_path):
    """Those of a user have no hash."""
    table = pa.table({"x": pa.ExtensionArray.from_storage(Meters(), pa.array([1, None]))})
    bw.write_table(table, tmp_path / "t.brw")
    bw.append_table(table, tmp_path / "t.brw")
    assert bw.open(tmp_path / "t.brw").scan().to_arrow()["x"].to_pylist() == [1, None, 1, None]


def test_the_file_is_gone(tmp_path):
    path = tmp_path / "t.brw"
    for change, why in ((os.remove, "it was removed or renamed"), (lambda p: bw.write_table(pa.table({"x": [7]}), p), "another file took its place")):
        bw.write_table(pa.table({"x": [1]}), path)

        def rows():
            yield pa.record_batch({"x": [2]})
            change(path)
        with pytest.raises(BarrowError, match=f"t.brw: {why} while rows were added to it"):
            bw.append_table(pa.RecordBatchReader.from_batches(pa.schema({"x": pa.int64()}), rows()), path)
        assert os.listdir(tmp_path) == ([] if change is os.remove else ["t.brw"])
    assert bw.open(path).scan().to_arrow()["x"].to_pylist() == [7]


def test_owner(tmp_path):
    """The group stays, as others may have the right to read the file by it."""
    path = tmp_path / "t.brw"
    bw.write_table(pa.table({"x": [1]}), path)
    groups = [g for g in os.getgroups() if g != path.stat().st_gid]
    if not groups:
        pytest.skip("this user has one group only")
    os.chown(path, -1, groups[0])
    os.chmod(path, 0o640)
    before = path.stat()
    bw.append_table(pa.table({"x": [2]}), path)
    after = path.stat()
    assert (after.st_uid, after.st_gid, after.st_mode, bw.open(path).num_rows) == (before.st_uid, groups[0], before.st_mode, 2) and after.st_ino != before.st_ino


def add_and_look(path, meanwhile=lambda: None) -> list[tuple[int, int]]:
    """The mode of the folder and of the file that are there while rows are added."""
    seen = []

    def rows():
        yield pa.record_batch({"x": range(3000)})
        for p in path.parent.glob("*.tmp"):
            seen.append((stat.S_IMODE(p.stat().st_mode), stat.S_IMODE((p / "new").stat().st_mode)))
        meanwhile()
    bw.append_table(pa.RecordBatchReader.from_batches(pa.schema({"x": pa.int64()}), rows()), path)
    assert [p.name for p in path.parent.iterdir()] == ["t.brw"]
    return seen


@pytest.mark.parametrize("mode", [0o600, 0o640, 0o644, 0o664])
def test_nobody_reads_it_before(tmp_path, mode):
    """The file is in a folder that only its owner may enter, until all of it is written."""
    path = tmp_path / "t.brw"
    bw.write_table(pa.table({"x": range(200_000)}), path)
    path.chmod(mode)
    assert add_and_look(path) == [(0o700, 0o600)] and stat.S_IMODE(path.stat().st_mode) == mode
    before = os.umask(0o177)                    # it may take rights from the owner, too
    try:
        assert add_and_look(path) == [(0o700, 0o600)] and stat.S_IMODE(path.stat().st_mode) == mode
    finally:
        os.umask(before)
    assert add_and_look(path, lambda: path.chmod(0o600)) == [(0o700, 0o600)] and stat.S_IMODE(path.stat().st_mode) == 0o600


@pytest.mark.skipif(sys.platform != "darwin", reason="these commands are from macOS")
def test_access_lists(tmp_path):
    def change(p, what): subprocess.run(["chmod", *what.split(" ", 1), p], check=True)
    def entries(p): return [line.split(": ", 1)[1] for line in subprocess.run(["ls", "-led", p], capture_output=True, text=True, check=True).stdout.splitlines()[1:]]
    path, own = tmp_path / "in" / "t.brw", tmp_path / "t.brw"
    path.parent.mkdir()
    change(path.parent, "+a guest allow read,file_inherit,directory_inherit")
    for entry in (None, "guest deny read"):
        bw.write_table(pa.table({"x": [1]}), own)
        own.chmod(0o600)
        if entry:
            change(own, f"+a {entry}")
        os.rename(own, path)
        before = entries(path)
        assert len(before) == bool(entry) and add_and_look(path) == [(0o700, 0o600)]
        assert entries(path) == before and bw.open(path).num_rows == 3001
    change(path, "-N")
    change(path, "+a everyone deny delete")         # so the new file cannot take its place
    with pytest.raises(BarrowError, match="t.brw: "):
        bw.append_table(pa.table({"x": [1]}), path)
    assert os.listdir(path.parent) == ["t.brw"]
    change(path.parent, "-N")
    change(path.parent, "+a everyone deny delete,file_inherit")
    with pytest.raises(BarrowError, match="new.brw: "):
        bw.write_table(pa.table({"x": [1]}), path.parent / "new.brw")
    assert os.listdir(path.parent) == ["t.brw"]
    change(path.parent, "-N")
    change(path, "-N")
    change(path, "+a everyone deny readsecurity")   # whether it is still the same file cannot be found out
    with pytest.raises(BarrowError, match="t.brw: Permission denied"):
        bw.append_table(pa.table({"x": [1]}), path)
    change(path, "-N")


@pytest.mark.skipif(sys.platform != "linux", reason="these attributes are from Linux")
def test_access_lists_of_linux(tmp_path):
    def acl(user, group, mask, other):
        entries = (1, user, -1), (2, 4, 1), (4, group, -1), (16, mask, -1), (32, other, -1)        # user 1 may read
        return struct.pack("<I", 2) + b"".join(struct.pack("<HHi", *e) for e in entries)
    path, name = tmp_path / "t.brw", "system.posix_acl_access"
    bw.write_table(pa.table({"x": [1]}), path)
    path.chmod(0o600)
    try:
        os.setxattr(tmp_path, "system.posix_acl_default", acl(7, 5, 5, 0))
    except OSError:
        pytest.skip("this file system has no access lists")
    assert add_and_look(path) == [(0o700, 0o600)] and name not in os.listxattr(path)
    os.setxattr(path, name, acl(6, 0, 4, 0))
    before = path.stat().st_mode, os.getxattr(path, name)
    assert add_and_look(path) == [(0o700, 0o600)] and (path.stat().st_mode, os.getxattr(path, name)) == before


@pytest.mark.skipif(sys.platform != "darwin" or 0 in os.getgroups(), reason="this needs a file of a group that this user is not in")
def test_another_group(tmp_path):
    """When the file cannot keep its group, nobody gets a right by that."""
    path = tmp_path / "t.brw"
    for mode in range(64):
        with tempfile.TemporaryDirectory(dir="/private/tmp") as folder:
            bw.write_table(pa.table({"x": [1]}), f"{folder}/t.brw")
            os.rename(f"{folder}/t.brw", path)
        path.chmod(0o600 | mode)
        before = path.stat()
        bw.append_table(pa.table({"x": [2]}), path)
        after = path.stat()
        assert before.st_gid == 0 != after.st_gid and after.st_mode & 0o700 == 0o600
        both = mode & mode >> 3
        assert after.st_mode & 0o77 == both << 3 | both, oct(mode)


def test_long_paths(tmp_path):
    """The end of a message is there, also when the path is long and has letters of several bytes."""
    folder = tmp_path / ("ü" * 100) / ("é" * 100)
    folder.mkdir(parents=True)
    bw.write_table(pa.table({"x": pa.array([1], pa.int64())}), folder / "a.brw")
    bw.write_table(pa.table({"x": pa.array([1], pa.int32())}), folder / "b.brw")
    with pytest.raises(BarrowError, match=r"^\.\.\.é+/b.brw: column 'x' is int32, and in \.\.\.é+/a.brw it is int64$"):
        bw.open(folder / "*.brw")
    with pytest.raises(BarrowError, match=f"^column '{'a' * 79}': the Arrow type '\\+l' is not supported$"):
        bw.write_table(pa.table({"a" * 79 + "€": [[1]]}), folder / "c.brw")
    with pytest.raises(BarrowError, match=r"column 'x' is int32, and in \.\.\.é+/a.brw it is int64$"):
        bw.append_table(pa.table({"x": pa.array([1], pa.int32())}), folder / "a.brw")


def test_links_and_modes(tmp_path):
    path, link = tmp_path / "t.brw", tmp_path / "link.brw"
    bw.write_table(pa.table({"x": [1]}), path)
    os.chmod(path, 0o640)
    link.symlink_to("t.brw")
    bw.append_table(pa.table({"x": [2]}), link)
    assert link.is_symlink() and bw.open(path).num_rows == 2 and path.stat().st_mode & 0o7777 == 0o640
    os.chmod(path, 0o440)
    if os.geteuid():
        with pytest.raises(BarrowError, match="Permission denied"):
            bw.append_table(pa.table({"x": [2]}), path)
    assert bw.open(path).num_rows == 2


def add(path, k, times):
    for i in range(times):
        bw.append_table(pa.table({"k": [k] * 100, "i": [i] * 100}), path)


def test_processes(tmp_path):
    """Processes and threads that add rows to one file wait for each other, and somebody reads it all the time."""
    path = tmp_path / "t.brw"
    bw.write_table(pa.table({"k": [0], "i": [0]}).slice(0, 0), path, rg_rows=2048)
    context = multiprocessing.get_context("spawn")
    workers = [context.Process(target=add, args=(path, k, 25)) for k in range(4)] + [threading.Thread(target=add, args=(path, k, 25)) for k in range(4, 8)]
    for w in workers:
        w.start()
    seen = [0]
    while any(w.is_alive() for w in workers):
        with bw.open(path) as f:
            seen.append(f.query([bw.count()])["count"][0].as_py())
        time.sleep(0.002)
    for w in workers:
        w.join()
    assert seen == sorted(seen) and not any(n % 100 for n in seen)
    with bw.open(path) as f:
        f.verify()
        assert f.query([bw.count()], group_by=["k", "i"])["count"].to_pylist() == [100] * 200
    assert os.listdir(tmp_path) == ["t.brw"]


def test_a_writer_that_is_killed(tmp_path):
    """The old file stays, and the next one can add rows: the lock ends with the process."""
    path = tmp_path / "t.brw"
    bw.write_table(pa.table({"x": range(3000)}), path, rg_rows=1024)
    child = subprocess.Popen([sys.executable, "-c", """if True:
        import sys, time, pyarrow as pa, barrow as bw
        def rows():
            yield pa.record_batch({"x": range(5000)})
            print("ready", flush=True)
            time.sleep(60)
        bw.append_table(pa.RecordBatchReader.from_batches(pa.schema({"x": pa.int64()}), rows()), sys.argv[1])
    """, path], stdout=subprocess.PIPE, env={**os.environ, "PYTHONPATH": str(Path(bw.__file__).parents[1])})
    assert child.stdout.readline() == b"ready\n"
    waits = threading.Thread(target=bw.append_table, args=(pa.table({"x": range(7)}), path))
    waits.start()
    waits.join(0.2)
    assert waits.is_alive() and bw.open(path).num_rows == 3000
    child.send_signal(signal.SIGKILL)
    child.wait()
    child.stdout.close()
    waits.join(10)
    assert not waits.is_alive() and bw.open(path).scan().to_arrow()["x"].to_pylist() == [*range(3000), *range(7)]
    assert len([p for p in os.listdir(tmp_path) if p.endswith(".tmp")]) == 1        # of the one that was killed


def test_signals(tmp_path):
    """While a writer waits for another one, Python handles signals. Ctrl-C ends the waiting, and others do not."""
    path, seen = tmp_path / ("a" * 200) / ("b" * 200) / "t.brw", []
    path.parent.mkdir(parents=True)
    bw.write_table(pa.table({"x": [1]}), path)
    before = {s: signal.signal(s, handler) for s, handler in ((signal.SIGALRM, lambda *_: seen.append(1)), (signal.SIGINT, signal.default_int_handler))}
    try:
        with open(path, "rb+") as other:
            fcntl.flock(other, fcntl.LOCK_EX)
            end = threading.Timer(0.5, fcntl.flock, (other, fcntl.LOCK_UN))
            end.start()
            signal.setitimer(signal.ITIMER_REAL, 0.1, 0.1)
            bw.append_table(pa.table({"x": [2]}), path)
            signal.setitimer(signal.ITIMER_REAL, 0)
            end.join()
        assert len(seen) >= 3 and bw.open(path).num_rows == 2
        with open(path, "rb+") as other:
            fcntl.flock(other, fcntl.LOCK_EX)
            threading.Timer(0.1, signal.pthread_kill, (threading.main_thread().ident, signal.SIGINT)).start()
            with pytest.raises(KeyboardInterrupt):
                bw.append_table(pa.table({"x": [2]}), path)
    finally:
        for s, handler in before.items():
            signal.signal(s, handler)
    assert bw.open(path).num_rows == 2 and os.listdir(path.parent) == ["t.brw"]


@pytest.mark.parametrize("append", [True, False])
def test_interrupts(tmp_path, append):
    """Ctrl-C at any moment leaves no lock and no file behind."""
    path, r, done = tmp_path / "t.brw", random.Random(1), 0
    table = pa.table({f"c{i}": np.random.default_rng(i).integers(0, 1 << 40, 60_000) for i in range(20)})
    bw.write_table(table, path)
    before = signal.signal(signal.SIGINT, signal.default_int_handler)
    try:
        for _ in range(150):
            timer = threading.Timer(r.random() * 0.004, signal.pthread_kill, (threading.main_thread().ident, signal.SIGINT))
            try:
                timer.start()
                if append:
                    bw.append_table(table.slice(0, 1), path)
                else:
                    bw.write_table(table.slice(0, 1), tmp_path / "t.brw")
                timer.join()
                time.sleep(0.01)            # it may come after the end
            except KeyboardInterrupt:
                done += 1
            assert os.listdir(tmp_path) == ["t.brw"]
            with open(path, "rb+") as file:
                fcntl.flock(file, fcntl.LOCK_EX | fcntl.LOCK_NB)
    finally:
        signal.signal(signal.SIGINT, before)
    assert done == 150 and bw.open(path).num_rows < 60_150 and (append or bw.open(path).num_rows == 1)
    bw.open(path).verify()


@pytest.mark.filterwarnings("ignore:.*fork:DeprecationWarning")
def test_a_forked_child(tmp_path):
    """A child that was forked in the middle has the lock, too. It must not hold up the others when the parent is done."""
    path = tmp_path / "t.brw"
    bw.write_table(pa.table({"x": [1]}), path)
    children = []

    def rows():
        yield pa.record_batch({"x": [2]})
        pid = os.fork()
        if pid == 0:
            time.sleep(30)
            os._exit(0)
        children.append(pid)
    bw.append_table(pa.RecordBatchReader.from_batches(pa.schema({"x": pa.int64()}), rows()), path)
    start = time.monotonic()
    bw.append_table(pa.table({"x": [3]}), path)
    took = time.monotonic() - start
    os.kill(children[0], signal.SIGKILL)
    os.waitpid(children[0], 0)
    assert took < 10 and bw.open(path).scan().to_arrow()["x"].to_pylist() == [1, 2, 3]
