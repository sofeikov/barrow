"""Damaged files. For a changed byte anywhere in a file, every way to read it gives an error or the right result."""

import struct

import duckdb
import numpy as np
import polars as pl
import pyarrow as pa
import pytest

import barrow as bw
from barrow import col

ERRORS = (bw.BarrowError, pl.exceptions.PolarsError, duckdb.Error, OSError)       # polars passes on what pyarrow raises
N, GROUP = 20_000, 8192        # a joined table of more than 16,384 rows is read in another way than a small one


@pytest.fixture(scope="module")
def good(tmp_path_factory):
    rng = np.random.default_rng(5)
    table = pa.table({
        "id": np.arange(N), "x": rng.integers(0, 1000, N), "raw": rng.random(N),
        "price": pa.array(np.round(rng.gamma(2, 8, N), 2), mask=rng.random(N) < 0.1),
        "kind": pa.array(["cash", "credit card", None, "a dispute that takes long"]).take(pa.array(rng.integers(0, 4, N))),
        "text": [f"https://example.com/{i * 7919 % N}/{i % 13}" for i in range(N)],
    })
    path = tmp_path_factory.mktemp("damage") / "good.brw"
    bw.write_table(table, path, rg_rows=GROUP)
    return path


def ways(f, good) -> dict:
    """Every way to get something out of `f`. `good` is the file without damage, to join with."""
    # polars and DuckDB add floats in any order, so they get integers.
    few = (col("x") == 5) & (col("id") < 9000)

    def duck():
        s = f.scan(["x", "kind"])
        return duckdb.sql("SELECT kind, sum(x) FROM s GROUP BY ALL ORDER BY ALL").to_arrow_table()

    def query(*select, **kw):
        return lambda: f.query(select, **kw)

    def joined(a, b, on, where=None):
        return lambda: a.query([bw.count(), bw.sum("x")], where, [bw.dim("kind")], join=bw.Join(b, on=on), order_by=0)
    return {
        "scan": lambda: f.scan().to_arrow(),
        "views": lambda: f.scan(["kind", "text"], strings="view").to_arrow(),
        "dictionaries": lambda: f.scan(["kind", "text"], strings="dict").to_arrow(),
        "filter": lambda: f.scan(["id", "text"], where=col("kind").startswith("c") & (col("price") > 30)).to_arrow(),
        "take": lambda: f.take([N - 1, 0, 9000]),
        "take many": lambda: f.take(np.arange(0, N, 7), ["price", "text"]),
        "top": lambda: f.top(7, [col("price").desc(), "text"], ["id", "kind"], col("x") < 900),
        "top text": lambda: f.top(20, "text", ["text"], offset=3),
        "sums": query(bw.sum("id"), bw.sum("raw"), bw.avg("price"), bw.count("kind")),
        "bounds": query(bw.min("x"), bw.max("price"), bw.min("text"), bw.max("kind")),
        "expression": query(bw.sum(col("price") * (1 - col("raw"))), where=col("text").contains("/12")),
        "groups": query(bw.count(), bw.sum("raw"), group_by=["kind", "x"], order_by=0, limit=50),
        "values": query(bw.count_distinct("text"), bw.count_distinct("x"), group_by="kind"), "all values": query(bw.count_distinct("kind"), bw.count_distinct("price")),
        "join": joined(f, good, "id"), "joined": joined(good, f, "id"),
        "join few": joined(f, good, "text", few), "joined few": joined(good, f, "text", few),
        "describe": lambda: [f.describe(name) for name in f.column_names],
        "footer": lambda: (f.num_rows, f.num_row_groups, f.schema, f.sizes()),
        "polars": lambda: bw.scan_polars(f).filter(pl.col("raw") > 0.5, pl.col("id") * 2 > pl.col("x")).group_by("kind").agg(pl.len(), pl.sum("x")).sort("kind").collect(),
        "duckdb": duck,
    }


def same(a, b) -> bool:
    return a.equals(b) if isinstance(a, (pa.Table, pl.DataFrame)) else a == b


def layout(data: bytes) -> tuple[int, int, list[tuple[int, int]]]:
    """Where the chunk records and the names begin, and (offset, length) of each chunk: see docs/FORMAT.md."""
    footer, = struct.unpack_from("<Q", data, len(data) - 32)
    _, columns, groups = struct.unpack_from("<QII", data, footer)
    records = footer + 40 + 16 * columns
    return records, records + 64 * columns * groups, [struct.unpack_from("<QQ", data, records + 64 * i) for i in range(columns * groups)]


def places(data: bytes) -> dict[str, list[int]]:
    """Bytes in every region of a file."""
    rng = np.random.default_rng(6)
    records, names, chunks = layout(data)
    footer, ends = records - 40 - 16 * 6, [at + size for at, size in chunks]
    return {
        "chunks": [at + k for at, size in chunks for k in (int(rng.integers(16)), int(rng.integers(16, size)), size - 1)],
        "nothing": [8, 63] + [end for end, (at, _) in zip(ends, chunks[1:]) if end < at],
        "start": [0, 4],
        "footer": [footer + k for k in (0, 8, 12, 16, 20, 24, 32, 40, 44, 48, 52)],
        "chunk records": [records + 64 * 7 + k for k in range(0, 64, 4)],       # the zone maps too
        "names": [names, names + 3, footer + struct.unpack_from("<Q", data, len(data) - 24)[0] - 1],
        "tail": [len(data) - 32 + k for k in range(0, 32, 4)],
    }


def changed(good, path, at: int):
    data = bytearray(good.read_bytes())
    data[at] ^= 1 << at % 8
    path.write_bytes(data)
    return path


@pytest.fixture(scope="module")
def right(good):
    with bw.open(good) as f, bw.open(good, verify=False) as unchecked:
        results = {name: way() for name, way in ways(f, f).items()}
        assert all(same(way(), results[name]) for name, way in ways(unchecked, unchecked).items())
    return results


@pytest.mark.parametrize("region", ["chunks", "nothing", "start", "footer", "chunk records", "names", "tail"])
def test_every_region(good, right, tmp_path, region):
    failed, tried = set(), places(good.read_bytes())[region]
    assert tried
    with bw.open(good) as other:
        for at in tried:
            bad = changed(good, tmp_path / f"{at}.brw", at)
            if region not in ("chunks", "nothing"):
                with pytest.raises(bw.BarrowError, match=str(bad)):
                    bw.open(bad)
                with pytest.raises(bw.BarrowError):         # the footer is always checked
                    bw.open(bad, verify=False)
                continue
            with bw.open(bad) as f, pytest.raises(bw.BarrowError, match=str(bad)):
                f.verify()
            for name in right:
                with bw.open(bad) as f:
                    try:
                        got = ways(f, other)[name]()
                    except ERRORS as e:
                        assert "checksum" in str(e), (at, name)
                        failed.add(name)
                    else:
                        assert same(got, right[name]), f"byte {at}: {name} gives a wrong result and no error"
                        assert region == "nothing" or name not in ("scan", "describe"), (at, name)
            bad.unlink()
    # Only what is read from the footer never meets a damaged chunk.
    assert failed == (set(right) - {"footer"} if region == "chunks" else set())


def test_column_of_nulls(tmp_path):
    """It has no values that could be wrong. But a chunk that is damaged is an error, in whatever way it is read."""
    bw.write_table(pa.table({"none": pa.nulls(N), "k": np.arange(N) % 3}), tmp_path / "good.brw", rg_rows=GROUP)
    with bw.open(tmp_path / "good.brw") as f:
        assert f.take([0, N - 1], ["none"])["none"].to_pylist() == [None] * 2
    bad = changed(tmp_path / "good.brw", tmp_path / "bad.brw", 64)            # the first chunk begins there
    for way in (lambda f: f.scan(["none"]).to_arrow(), lambda f: f.take([0], ["none"]), lambda f: f.take(np.arange(N), ["none"]), lambda f: f.query(bw.count(), group_by="none")):
        with bw.open(bad) as f, pytest.raises(bw.BarrowError, match="'none', row group 0: .*checksum"):
            way(f)


def test_switched_off(good, right, tmp_path):
    """Without the checks some of these results are wrong, and nothing says so. f.verify() still does."""
    silent = 0
    for at in places(good.read_bytes())["chunks"]:
        bad = changed(good, tmp_path / f"{at}.brw", at)
        with bw.open(bad, verify=False) as f:
            for name in ("scan", "sums"):
                try:
                    silent += not same(ways(f, f)[name](), right[name])
                except bw.BarrowError as e:
                    assert "checksum" not in str(e)
            with pytest.raises(bw.BarrowError, match="checksum"):
                f.verify()
        bad.unlink()
    assert silent > 10


@pytest.mark.parametrize("threads", [1, 4])
def test_stream(good, tmp_path, threads):
    """Batches that went out before the damaged row group are right, and then comes the error, which says where."""
    at, size = layout(good.read_bytes())[2][2 * 6 + 1]
    bad = changed(good, tmp_path / "bad.brw", at + size // 2)
    with bw.open(good) as f, bw.open(bad) as g:
        reader = g.scan(["id", "x"], threads=threads).reader()
        want = f.scan(["id", "x"]).reader()
        for _ in range(2):
            assert reader.read_next_batch().equals(want.read_next_batch())
        for _ in range(2):
            with pytest.raises((OSError, pa.ArrowException), match="bad.brw: column 1 'x', row group 2: .*checksum"):
                reader.read_next_batch()
        assert g.scan(["id"]).to_arrow().equals(f.scan(["id"]).to_arrow())
        assert g.query(bw.sum("x"), where=col("id") < GROUP) == f.query(bw.sum("x"), where=col("id") < GROUP)


def test_top_and_later_damage(tmp_path):
    """The first rows come out when the damage is in a part that they do not need, on any number of threads. Threads read ahead."""
    n = 8 * 36 * 1024
    table = pa.table({"id": np.arange(n), "text": [f"https://example.com/{i * 7919 % n}/{i % 13}" for i in range(n)]})
    bw.write_table(table, tmp_path / "good.brw", rg_rows=n // 8)
    at, size = layout((tmp_path / "good.brw").read_bytes())[2][2 * 7 + 1]
    bad = changed(tmp_path / "good.brw", tmp_path / "bad.brw", at + size // 2)
    want = [i for i, text in enumerate(table["text"].to_pylist()) if "7" in text][:40_000]
    for threads in (1, 8):
        for _ in range(5):
            with bw.open(bad) as f:
                got = f.top(40_000, columns=["id"], where=col("text").contains("7"), threads=threads)["id"].to_pylist()
                assert got == want
                assert f.top(3, "id", ["id"], col("text").contains("7"), threads=threads)["id"].to_pylist() == got[:3]
                with pytest.raises(bw.BarrowError, match="column 1 'text', row group 7: .*checksum"):
                    f.top(n, columns=["id"], where=col("text").contains("7"), threads=threads)


@pytest.mark.parametrize("first", ["query", "scan", "take", "verify"])
def test_checked_once(good, right, tmp_path, first):
    """A chunk that matched its checksum is not compared again before drop_cache(). A scan does not do it either."""
    data = good.read_bytes()
    at, size = layout(data)[2][1]
    path = tmp_path / "t.brw"
    path.write_bytes(data)
    with bw.open(path) as f:
        uses = {"query": lambda: f.query(bw.sum("x")), "scan": lambda: f.scan(["x"]).to_arrow(), "take": lambda: f.take([0]), "verify": f.verify}
        uses[first]()
        with open(path, "r+b") as file:
            file.seek(at + size // 2)
            file.write(bytes([data[at + size // 2] ^ 1]))
        assert not f.scan(["x"]).to_arrow().equals(right["scan"].select(["x"]))
        with pytest.raises(bw.BarrowError, match="column 1 'x', row group 0"):
            f.verify()
        f.drop_cache()
        for use in uses.values():
            for _ in range(2):
                with pytest.raises(bw.BarrowError, match="column 1 'x', row group 0"):
                    use()


def test_verify_after_a_change(good, tmp_path):
    """verify() looks at the file as it is now, also at what bw.open has already compared."""
    data = good.read_bytes()
    path = tmp_path / "t.brw"
    path.write_bytes(data)
    tried = [*range(8), *range(len(data) - 32, len(data)), *places(data)["footer"], *places(data)["nothing"]]
    with bw.open(path) as f, open(path, "r+b", buffering=0) as file:
        for at in tried:
            for value, fails in ((data[at] ^ 1 << at % 8, True), (data[at], False)):
                file.seek(at)
                file.write(bytes([value]))
                if fails:
                    with pytest.raises(bw.BarrowError, match="t.brw: "):
                        f.verify()
                else:
                    f.verify()


def test_message(good, tmp_path):
    """The error tells columns with the same name apart, and verify() says how much is damaged."""
    twice = tmp_path / "twice.brw"
    bw.write_table(pa.table([range(5000), range(5000)], names=["n", "n"]), twice)
    for i in (0, 1):
        bad = changed(twice, tmp_path / "bad.brw", sum(layout(twice.read_bytes())[2][i]) - 1)
        with bw.open(bad) as f, pytest.raises(bw.BarrowError, match=f"bad.brw: column {i} 'n', row group 0: .*checksum$"):
            f.scan().to_arrow()
    chunks = layout(good.read_bytes())[2]
    for i in (16, 9, 4):
        bad = changed(good if i == 16 else bad, tmp_path / "more.brw", chunks[i][0] + 20)
    with bw.open(bad) as f, pytest.raises(bw.BarrowError, match=r"column 4 'kind', row group 0: .*checksum \(3 of 18 chunks are damaged\)$"):
        f.verify()


def test_long_path(good, tmp_path):
    """Each message keeps the end of a long path, and the reason."""
    folder = tmp_path / ("a" * 200) / ("b" * 200) / ("c" * 200)
    folder.mkdir(parents=True)
    data, path = good.read_bytes(), folder / "bad.brw"

    def fails(why, use=lambda: bw.open(path).verify()):
        with pytest.raises(bw.BarrowError, match=r"^\.\.\.c+/bad.brw: " + why):
            use()
    fails("No such file")
    for content, why in ((b"", "too short"), (b"x" * 200, "not a barrow file"), (data[:-5], "the end is missing")):
        path.write_bytes(content)
        fails(why)
    for at, why in ((4, f"corrupt, the format version is {data[4] ^ 16} in front"), (len(data) - 100, "the footer does not match"), (9, "byte 9 belongs to no chunk"),
                    (layout(data)[2][0][0] + 20, "column 0 'id', row group 0: .*checksum$")):
        changed(good, path, at)
        fails(why)
    fails("column 0 'id', row group 0: .*checksum$", lambda: bw.open(path).query(bw.sum("id")))


@pytest.mark.parametrize("extra", range(4))
def test_cut_names(tmp_path, extra):
    """Long names are not cut inside a character. DuckDB would raise a UnicodeDecodeError without the message."""
    name = "x" * extra + "\N{MUSICAL SYMBOL G CLEF}" * 40               # four bytes each
    path = tmp_path / ("y" * extra + "\N{MUSICAL SYMBOL G CLEF}" * 55) / "t.brw"
    path.parent.mkdir()
    bw.write_table(pa.table({name: range(5000)}), path)
    bad = changed(path, path.with_name("bad.brw"), sum(layout(path.read_bytes())[2][0]) - 1)
    s = bw.open(bad).scan()
    with pytest.raises(duckdb.Error, match=r"\.\.\.\N{MUSICAL SYMBOL G CLEF}+/bad.brw: column 0 'x{%d}\N{MUSICAL SYMBOL G CLEF}+', row group 0: .*checksum" % extra):
        duckdb.sql("SELECT * FROM s").fetchall()
