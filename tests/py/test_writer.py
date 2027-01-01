"""write_table: what goes in comes out bit for bit, in exact row groups, from every kind of input."""

import ctypes as C
import datetime as dt
import re
import time
from pathlib import Path

import duckdb
import numpy as np
import polars as pl
import pyarrow as pa
import pyarrow.parquet as pq
import pytest
from helper import assert_same, layout
from test_damage import layout as layout_of_file

import barrow
from barrow import _lib
from barrow._lib import lib

DATA = Path(__file__).resolve().parents[2] / "data"

STRUCTS = {
    "ArrowSchema": _lib.ArrowSchema, "ArrowArray": _lib.ArrowArray, "ArrowArrayStream": _lib.ArrowArrayStream,
    "brw_write_opts": _lib.WriteOpts, "brw_bytes": _lib.Bytes, "brw_pred": _lib.Pred, "brw_expr": _lib.Expr,
    "brw_agg": _lib.Agg, "brw_key": _lib.Key, "brw_query": _lib.Query, "brw_query_stats": _lib.QueryStats,
}


@pytest.mark.parametrize("name", STRUCTS)
def test_layout(name):
    struct = STRUCTS[name]
    assert [C.sizeof(struct)] + [getattr(struct, f).offset for f, _ in struct._fields_] == layout(name)


def test_constants():
    """The numbers of _lib are those of barrow.h."""
    header = (DATA.parent / "include" / "barrow.h").read_text()
    for name, value in _lib.ENCODINGS.items():
        assert f"BRW_ENC_{name.upper()} = {value}," in header
    for name in dir(_lib):
        if name.startswith(("OP_", "STR_", "AGG_", "X_", "TEXT_")):
            assert f"BRW_{name} = {getattr(_lib, name)}" in header, name
        if name.startswith(("Q_", "MAX_")):
            assert re.search(rf"#define BRW_{name} {getattr(_lib, name)}\s", header), name


def mixed(n: int, seed: int = 0) -> pa.Table:
    """One column of each type, with nulls and extreme values."""
    rng = np.random.default_rng(seed)
    columns = {}
    for t in (pa.int8(), pa.int16(), pa.int32(), pa.int64(), pa.uint8(), pa.uint16(), pa.uint32(), pa.uint64()):
        info = np.iinfo(t.to_pandas_dtype())
        v = rng.integers(info.min, info.max, n, dtype=info.dtype, endpoint=True)
        v[: n // 2] = v[: n // 2] % 100
        columns[str(t)] = pa.array(v, mask=rng.random(n) < 0.1)
    with np.errstate(all="ignore"):
        floats = np.frombuffer(rng.bytes(8 * n), np.float64).copy()
    floats[: n // 2] = np.round(rng.normal(0, 50, n // 2), 2)
    columns["double"] = pa.array(floats, mask=rng.random(n) < 0.1, from_pandas=False)
    columns["float"] = pa.array(np.frombuffer(rng.bytes(4 * n), np.float32))
    columns["bool"] = pa.array(rng.random(n) < 0.3, mask=rng.random(n) < 0.5)
    words = np.array(["", "a", "naïve", "a longer string than a view holds", "x" * 300])[rng.integers(0, 5, n)]
    columns["string"] = pa.array(words, pa.string(), mask=rng.random(n) < 0.2)
    columns["large"] = columns["string"].cast(pa.large_string())
    columns["binary"] = pa.array([bytes(rng.integers(0, 256, k, dtype=np.uint8)) for k in rng.integers(0, 40, n)], pa.binary())
    columns["ts"] = pa.array(np.cumsum(rng.integers(0, 5000, n)), pa.timestamp("us", "Europe/London"))
    columns["date"] = pa.array(rng.integers(0, 20000, n, dtype=np.int32), pa.date32())
    columns["nothing"] = pa.nulls(n, pa.int32())
    return pa.table(columns)


@pytest.mark.parametrize("n", [1, 1023, 1024, 2048, 5000, 9217])
def test_types(tmp_path, n):
    table = mixed(n)
    barrow.write_table(table, tmp_path / "t.brw", rg_rows=2048)
    assert_same(tmp_path / "t.brw", table, 2048)


@pytest.mark.parametrize("depth", [0, 1, 6])
def test_depth(tmp_path, depth):
    table = mixed(5000)
    barrow.write_table(table, tmp_path / "t.brw", max_depth=depth, threads=1)
    assert_same(tmp_path / "t.brw", table)


def test_differences_are_seen(tmp_path):
    """The comparison that the other tests rest on finds one changed value, null or bit."""
    n, row = 3000, 2500
    table = mixed(n).drop_columns("nothing")
    barrow.write_table(table, tmp_path / "t.brw", rg_rows=2048)
    for i, field in enumerate(table.schema):
        values = table.column(i).chunk(0)
        others = [k for k in range(n) if values[k].is_valid and not values[k].equals(values[row])]
        for new in (values.slice(others[0], 1), pa.nulls(1, field.type) if values[row].is_valid else None):
            if new is None:
                continue
            changed = pa.concat_arrays([values.slice(0, row), new, values.slice(row + 1)])
            with pytest.raises(AssertionError, match=f"row group 1: .*'{field.name}': {row - 2048}}}"):
                assert_same(tmp_path / "t.brw", table.set_column(i, field, changed), 2048)
    barrow.write_table(pa.table({"z": [1.5, 0.0]}), tmp_path / "z.brw")
    with pytest.raises(AssertionError, match="'z': 1"):
        assert_same(tmp_path / "z.brw", pa.table({"z": [1.5, -0.0]}))


def every_encoding(n: int = 20000) -> pa.Table:
    """Columns that make the encoder use each encoding at least once."""
    rng = np.random.default_rng(3)
    rare = np.zeros(n, np.int64)
    rare[rng.integers(0, n, n // 200)] = rng.integers(1, 1 << 40, n // 200)
    phrases = [rng.bytes(int(k)).hex() for k in rng.integers(10, 40, 400)]
    return pa.table({
        "const": np.full(n, 7), "raw": rng.integers(-1 << 62, 1 << 62, n), "bitpack": rng.integers(0, 1 << 20, n),
        "bitplane": rng.integers(0, 1000, n),
        "decimal": np.round(rng.uniform(0, 1e6, n), 2), "dict": (rng.integers(0, 50, n) ** 9).astype(np.float64),
        "rle": np.repeat(rng.integers(0, 1 << 40, n // 100), 100), "sparse": rare,
        "scale": 1_500_000_000_000 + 1000 * rng.integers(0, 1 << 20, n),
        "text": [f"https://example.com/{'shop' if k % 3 else 'news'}/item?id={k}" for k in rng.integers(0, n, n)],
        "paths": [f"/usr/share/documentation/section-{k % 40}/page-{k}.html" for k in rng.integers(0, 2000, n)],
        "log": [f"{i}: {phrases[a]} {phrases[b]}" for i, (a, b) in enumerate(rng.integers(0, 400, (n, 2)))],
        "pairs": [f"{phrases[k % 400]} {phrases[k * k % 397]}" for k in rng.integers(0, 2000, n)],
    })


def encodings(path) -> str:
    file = lib.brw_open_many((C.c_char_p * 1)(bytes(path)), 1, 0)
    out = " ".join(_lib.describe(file, 0, c) for c in range(lib.brw_num_cols(file)))
    lib.brw_close(file)
    return out


@pytest.mark.parametrize("name", _lib.ENCODINGS)
def test_disable(tmp_path, name):
    table = every_encoding()
    shown = {"str_raw": "str"}.get(name, name)
    barrow.write_table(table, tmp_path / "all.brw", text="auto")            # the default never uses zstd
    assert_same(tmp_path / "all.brw", table)
    if name != "str_raw":                   # nothing here is that hard to compress
        assert shown in encodings(tmp_path / "all.brw")
    barrow.write_table(table, tmp_path / "t.brw", text="auto", disable=[name])
    assert_same(tmp_path / "t.brw", table)
    if name not in ("raw", "str_raw"):      # these two are always there as the last resort
        assert shown not in encodings(tmp_path / "t.brw")


def test_text(tmp_path):
    """The three profiles. zstd halves the lines of "log", which are all different, and the entries of
    "pairs". "auto" uses it for the second only, because a query may need single rows of the first."""
    table, size = every_encoding(), {}
    for text in ("fast", "auto", "small"):
        path = tmp_path / f"{text}.brw"
        barrow.write_table(table, path, text=text)
        assert_same(path, table)
        size[text] = path.stat().st_size
        with barrow.open(path) as f:
            has = {c for c in table.column_names if any("zstd" in d for d in f.describe(c))}
            assert has == {"fast": set(), "auto": {"pairs"}}.get(text, has | {"log", "pairs"})
            assert text != "auto" or all(d.startswith("dict") for d in f.describe("pairs"))
    assert size["small"] <= size["auto"] < size["fast"]
    barrow.write_table(table, tmp_path / "t.brw")                  # "fast" is the default
    assert (tmp_path / "t.brw").read_bytes() == (tmp_path / "fast.brw").read_bytes()
    barrow.write_table(table, tmp_path / "t.brw", text="small", disable=["zstd"])
    assert (tmp_path / "t.brw").read_bytes() == (tmp_path / "fast.brw").read_bytes()


def column_bytes(path) -> dict[str, list[bytes]]:
    """The chunks of each column, as they are in the file."""
    data = path.read_bytes()
    with barrow.open(path) as f:
        names = f.column_names
    chunks = [data[at:at + size] for at, size in layout_of_file(data)[2]]
    return {name: chunks[i::len(names)] for i, name in enumerate(names)}


def test_text_of_columns(tmp_path):
    """With a dict, each column has the same bytes as in a file where all columns have its profile."""
    table, path = every_encoding().drop_columns(["bitplane"]), tmp_path / "t.brw"
    whole = {}
    for text in ("fast", "auto", "small"):
        barrow.write_table(table, path, text=text, rg_rows=8192)
        whole[text] = column_bytes(path)
    assert whole["fast"]["log"] == whole["auto"]["log"] != whole["small"]["log"]
    assert len({whole[text]["pairs"][0] for text in whole}) == 3
    names = ["log", "paths", "text", "pairs"]
    for given in ({}, {"*": "auto"}, {"*": "small"}, {"log": "small"}, {"pairs": "auto"}, {"pairs": "small", "log": "fast"},
                  {"pairs": "fast", "*": "small"}, {"*": "auto", "log": "small"}, dict(zip(names, ["small", "auto", "fast", "small"]))):
        for data in (table, table.to_reader(3000)):
            barrow.write_table(data, path, text=given, rg_rows=8192)
            assert_same(path, table, 8192)
            want = {name: whole[given.get(name, given.get("*", "fast"))][name] for name in table.column_names}
            assert column_bytes(path) == want, given
        zstd = any("zstd" in d for name in names for d in barrow.open(path).describe(name))
        assert path.read_bytes()[4] == (2 if zstd else 1), given               # the version: old readers take files without zstd


def test_text_of_other_types(tmp_path):
    """All types of strings may be named, also dictionaries, extension types, and names that are there twice."""
    log, path = every_encoding()["log"].combine_chunks(), tmp_path / "t.brw"
    types = [pa.string(), pa.large_string(), pa.string_view(), pa.binary(), pa.large_binary(), pa.binary_view()]
    columns = [log.cast(t) for t in types] + [log.dictionary_encode(), pa.ExtensionArray.from_storage(pa.json_(), log)]
    columns += [pa.ExtensionArray.from_storage(pa.opaque(t, "text", "test"), log.cast(t)) for t in types]

    def small(table, text) -> list[bool]:
        barrow.write_table(table, path, text=text)
        file = lib.brw_open_many((C.c_char_p * 1)(bytes(path)), 1, 0)
        shown = ["zstd" in _lib.describe(file, 0, c) for c in range(lib.brw_num_cols(file))]
        lib.brw_close(file)
        return shown

    for i, column in enumerate(columns):
        assert small(pa.table({"a": log, "b": column, "c": log}), {"b": "small"}) == [False, True, False], i
        assert small(pa.table({"a": log, "b": column, "c": log}), {"b": "fast", "*": "small"}) == [True, False, True], i
    number = pa.array(np.arange(len(log)))
    assert small(pa.table([log, number, log, log], names=["x", "x", "", "x"]), {"x": "small"}) == [True, False, False, True]
    assert small(pa.table([number, log, number], names=["x", "x", "x"]), {"x": "small"}) == [False, True, False]
    assert small(pa.table([log, log], names=["", "x"]), {"": "small"}) == [True, False]
    assert small(pa.table([log, log], names=["*", "x"]), {"*": "small", "x": "fast"}) == [True, False]     # one of all that are not named
    assert small(pa.table({"n": number}), {"*": "small"}) == [False]
    assert small(pl.DataFrame({"x": log, "y": log}), {"y": "small"}) == [False, True]


def test_chunks(tmp_path):
    """Chunks that end anywhere, and at other rows in each column."""
    whole = mixed(7000)
    rng = np.random.default_rng(1)
    def cut(array):
        at = np.sort(rng.integers(0, 7000, 9)).tolist()
        return pa.chunked_array([array.chunk(0).slice(a, b - a) for a, b in zip([0] + at, at + [7000])])
    table = pa.table([cut(c) for c in whole.columns], names=whole.column_names)
    barrow.write_table(table, tmp_path / "t.brw", rg_rows=1024)
    assert_same(tmp_path / "t.brw", whole, 1024)
    barrow.write_table(table.to_reader(max_chunksize=300), tmp_path / "s.brw", rg_rows=1024)
    assert (tmp_path / "s.brw").read_bytes() == (tmp_path / "t.brw").read_bytes()
    barrow.write_table(whole.slice(100, 3000), tmp_path / "part.brw", rg_rows=1024)
    assert_same(tmp_path / "part.brw", whole.slice(100, 3000), 1024)


def test_dictionaries(tmp_path):
    plain = pa.table({"s": pa.array(["x", None, "yy", "x"] * 1000), "i": pa.array([5, 6, None, 5] * 1000)})
    coded = pa.table({n: c.dictionary_encode() for n, c in zip(plain.column_names, plain.columns)})
    barrow.write_table(coded, tmp_path / "t.brw", rg_rows=1024)
    assert_same(tmp_path / "t.brw", plain, 1024)
    frame = pl.DataFrame({"c": pl.Series(["u", "v", None] * 700, dtype=pl.Categorical)})
    barrow.write_table(frame, tmp_path / "c.brw", rg_rows=1024)
    assert_same(tmp_path / "c.brw", frame.with_columns(pl.col("c").cast(pl.String)).to_arrow(), 1024)


def test_other_libraries(tmp_path):
    relation = duckdb.sql("select i, 'row ' || i s, i % 7 = 0 b, date '2020-01-01' + (i % 900)::int d from range(300000) r(i)")
    barrow.write_table(relation, tmp_path / "d.brw")
    assert_same(tmp_path / "d.brw", relation.to_arrow_table())
    frame = pl.DataFrame({"x": [1.5, None, 3.0], "s": ["a", "a string that is longer than twelve bytes", None],
                          "t": [dt.datetime(2020, 1, 1), None, dt.datetime(1960, 5, 5)]})
    barrow.write_table(frame, tmp_path / "p.brw")
    assert_same(tmp_path / "p.brw", frame.to_arrow())
    batch = mixed(100).to_batches()[0]
    barrow.write_table(batch, tmp_path / "b.brw")
    assert_same(tmp_path / "b.brw", pa.Table.from_batches([batch]))


@pytest.mark.long
def test_more_than_2_gb(tmp_path):
    """A row group whose strings do not fit behind 32-bit offsets."""
    part = pa.array(["x" * (1 << 30)])
    for t in (pa.string(), pa.dictionary(pa.int8(), pa.string())):
        table = pa.table({"s": pa.chunked_array([part.cast(t)] * 3)})
        for data in (table, table.to_reader()):
            barrow.write_table(data, tmp_path / "t.brw")
            f = barrow.open(tmp_path / "t.brw")
            views = f.scan().reader().read_all()["s"].chunk(0)
            assert [len(v.as_buffer()) for v in views] == [1 << 30] * 3
            assert f.query(barrow.count(), barrow.col("s").contains("xy"))[0].to_pylist() == [0]


def test_no_rows(tmp_path):
    table = mixed(10).slice(0, 0)
    barrow.write_table(table, tmp_path / "t.brw")
    assert_same(tmp_path / "t.brw", table)


class Once:
    """Arrow data that can be taken one time."""
    def __init__(self, table): self.table, self.taken = table, False

    def __arrow_c_stream__(self, requested_schema=None):
        self.taken = True
        return self.table.__arrow_c_stream__(requested_schema)


def test_text_of_many_columns(tmp_path):
    """The time to look up the names does not grow with their square. Once, 10,000 took 24 s."""
    names = [f"c{i}" for i in range(8000)]
    table = pa.table([pa.array(["x"])] * len(names), names=names)
    start = time.process_time()
    barrow.write_table(table, tmp_path / "t.brw", text=dict.fromkeys(names, "small"))
    assert time.process_time() - start < 3


def test_errors(tmp_path):
    path = tmp_path / "t.brw"
    good = pa.table({"a": [1, 2]})
    barrow.write_table(good, path)
    with pytest.raises(barrow.BarrowError, match="'odd'"):
        barrow.write_table(pa.table({"odd": [[1]]}), path)
    with pytest.raises(barrow.BarrowError, match="max_depth"):
        barrow.write_table(good, path, max_depth=7)
    with pytest.raises(barrow.BarrowError, match="1000 rows"):
        barrow.write_table(good, path, rg_rows=1000)
    with pytest.raises(ValueError, match="lz4"):
        barrow.write_table(good, path, disable=["lz4"])
    with pytest.raises(ValueError, match="'tiny'; it must be one of fast, auto, small"):
        barrow.write_table(good, path, text="tiny")
    words = pa.table({"a": [1, 2], "b": ["x", "y"]})
    for text, message in (({"b": "tiny"}, r"text\['b'\] is 'tiny'; it must be one of fast, auto, small"), ({"*": None}, r"text\['\*'\] is None"),
                          ({"B": "small"}, "there is no column 'B'"), ({"a": "small"}, "the column has no text, its type is int64"),
                          ({1: "small"}, "there is no column 1"), (["b"], r"text is \['b'\]; .* small, or a dict from names of columns to these"),
                          (None, "text is None"), (2, "text is 2")):
        with pytest.raises(ValueError, match=message):
            barrow.write_table(words, path, text=text)
    for column in (pa.array([1.5, 2]), pa.array([True, False]), pa.array([1, 2], pa.timestamp("us")), pa.array([1, 1]).dictionary_encode(),
                   pa.ExtensionArray.from_storage(pa.bool8(), pa.array([0, 1], pa.int8()))):
        with pytest.raises(ValueError, match="the column has no text"):
            barrow.write_table(pa.table({"a": column}), path, text={"a": "small"})
    once = Once(words)
    for write in (barrow.write_table, barrow.append_table):
        with pytest.raises(ValueError, match="'tiny'"):
            write(once, path, text={"b": "tiny"})
    assert not once.taken                   # so a typing error does not cost the data, or the time of a query
    with pytest.raises(TypeError):
        barrow.write_table([1, 2], path)

    def broken():
        yield from pa.table({"a": np.arange(5000)}).to_batches()
        raise KeyError("the source failed")

    with pytest.raises(KeyError):
        barrow.write_table(pa.RecordBatchReader.from_batches(good.schema, broken()), path, rg_rows=1024)
    assert_same(path, good)                                     # the old file is still there
    assert [p.name for p in tmp_path.iterdir()] == ["t.brw"]    # and nothing else


def test_two_writers(tmp_path):
    """A file that is written while another writer replaces it. The last to finish wins."""
    path, other = tmp_path / "t.brw", tmp_path / "t.brw.tmp"
    other.write_text("mine")
    first, second = (pa.table({"a": np.random.default_rng(i).integers(0, 1 << 60, 5000)}) for i in range(2))

    def batches():
        yield first.slice(0, 2048).to_batches()[0]
        barrow.write_table(second, path, rg_rows=1024)
        assert_same(path, second, 1024)
        yield first.slice(2048).to_batches()[0]

    barrow.write_table(pa.RecordBatchReader.from_batches(first.schema, batches()), path, rg_rows=1024)
    assert_same(path, first, 1024)
    assert other.read_text() == "mine"
    assert sorted(p.name for p in tmp_path.iterdir()) == ["t.brw", "t.brw.tmp"]


def test_nulls_take_no_text(tmp_path):
    """The slot of a null does not hold a copy of the long string before it."""
    rng = np.random.default_rng(0)
    table = pa.table({"s": pa.array([rng.bytes(1_000_000)] + [None] * 400 + [b"%d" % i for i in range(600)])})
    barrow.write_table(table, tmp_path / "t.brw")
    assert_same(tmp_path / "t.brw", table)
    assert (tmp_path / "t.brw").stat().st_size < 1_010_000


@pytest.mark.parametrize("name", ["taxi_2019_01", "hits_0"])
def test_real_data(tmp_path, name):
    source = DATA / f"{name}.parquet"
    if not source.exists():
        pytest.skip(f"{source} is not there")
    table = pq.read_table(source)
    for text in ("fast", "auto"):             # the default, and zstd in dictionaries
        barrow.write_table(table, tmp_path / "t.brw", text=text)
        assert_same(tmp_path / "t.brw", table)
