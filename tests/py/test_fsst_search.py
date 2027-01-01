"""Tests for direct FSST search (CONTAINS, PREFIX, LIKE / NOT LIKE) and fsst_search toggle."""

from pathlib import Path

import common
import duckdb
import pyarrow as pa
import pytest

import barrow as bw
from barrow import col


def _con_parquet():
    paths = [str(common.DATA / f"hits_{i}.parquet") for i in (0, 1)]
    for p in paths:
        if not Path(p).exists():
            pytest.skip(f"{p} is not there")
    con = duckdb.connect()
    con.execute(
        f"""CREATE VIEW hits AS SELECT * REPLACE (DATE '1970-01-01' + CAST(EventDate AS INTEGER) AS EventDate)
            FROM read_parquet({paths}, binary_as_string = true)"""
    )
    return con


@pytest.fixture(scope="module")
def hits_files(tmp_path_factory):
    """Both stored and shuffled hits with text='fast' so URL/Title use FSST."""
    for i in (0, 1):
        if not (common.DATA / f"hits_{i}.parquet").exists():
            pytest.skip("hits parquet files missing")
    out = tmp_path_factory.mktemp("fsst_hits")
    table = common.dataset("hits")
    stored = out / "hits_stored.brw"
    bw.write_table(table, stored, text="fast")
    # Deterministic shuffle of row order so dictionaries do not collapse FSST columns.
    con = duckdb.connect()
    con.register("t", table)
    shuffled_table = con.sql("SELECT * FROM t ORDER BY hash(EventTime, URL, UserID)").to_arrow_table()
    shuffled = out / "hits_shuffled.brw"
    bw.write_table(shuffled_table, shuffled, text="fast")
    f_stored = bw.open(stored)
    f_shuffled = bw.open(shuffled)
    assert any("fsst" in d for d in f_stored.describe("URL"))
    assert any("fsst" in d for d in f_shuffled.describe("URL"))
    yield {"stored": f_stored, "shuffled": f_shuffled}
    f_stored.close()
    f_shuffled.close()


CB_LIKE = {
    20: "SELECT COUNT(*) FROM hits WHERE URL LIKE '%google%'",
    21: "SELECT SearchPhrase, MIN(URL), COUNT(*) AS c FROM hits WHERE URL LIKE '%google%' AND SearchPhrase <> '' GROUP BY SearchPhrase ORDER BY c DESC LIMIT 10",
    22: "SELECT SearchPhrase, MIN(URL), MIN(Title), COUNT(*) AS c FROM hits WHERE Title LIKE '%Google%' AND URL NOT LIKE '%.google.%' AND SearchPhrase <> '' GROUP BY SearchPhrase ORDER BY c DESC LIMIT 10",
    23: "SELECT * FROM hits WHERE URL LIKE '%google%' ORDER BY EventTime LIMIT 10",
}


@pytest.mark.parametrize("order", ["stored", "shuffled"])
@pytest.mark.parametrize("qnum", [20, 21, 22])
@pytest.mark.parametrize("threads", [1, 8])
def test_clickbench_like_parity(hits_files, order, qnum, threads):
    con = _con_parquet()
    f = hits_files[order]
    sql = CB_LIKE[qnum]
    want = con.sql(sql).fetchall()

    # Check bw.sql with fsst_search=True vs False (Wait: File.query exposes fsst_search directly).
    if qnum == 20:
        got_on = f.query(bw.count().alias("n"), where=col("URL").like("%google%"), threads=threads, fsst_search=True).column("n")[0].as_py()
        got_off = f.query(bw.count().alias("n"), where=col("URL").like("%google%"), threads=threads, fsst_search=False).column("n")[0].as_py()
        assert got_on == got_off == want[0][0]
    elif qnum == 21:
        w = col("URL").like("%google%") & (col("SearchPhrase") != "")
        t_on = f.query([bw.min("URL"), bw.count().alias("c")], where=w, group_by="SearchPhrase", order_by=col("c").desc(), limit=10, threads=threads, fsst_search=True)
        t_off = f.query([bw.min("URL"), bw.count().alias("c")], where=w, group_by="SearchPhrase", order_by=col("c").desc(), limit=10, threads=threads, fsst_search=False)
        assert t_on == t_off
        assert t_on.column("c").to_pylist() == [r[2] for r in want]
    elif qnum == 22:
        w = col("Title").like("%Google%") & col("URL").not_like("%.google.%") & (col("SearchPhrase") != "")
        t_on = f.query([bw.min("URL"), bw.min("Title"), bw.count().alias("c")], where=w, group_by="SearchPhrase", order_by=col("c").desc(), limit=10, threads=threads, fsst_search=True)
        t_off = f.query([bw.min("URL"), bw.min("Title"), bw.count().alias("c")], where=w, group_by="SearchPhrase", order_by=col("c").desc(), limit=10, threads=threads, fsst_search=False)
        assert t_on == t_off
        assert t_on.column("c").to_pylist() == [r[3] for r in want]

    got_sql = bw.sql(sql, hits=f, threads=threads).to_pydict()
    assert list(got_sql.values())[-1] == [r[-1] for r in want]


@pytest.mark.parametrize("order", ["stored", "shuffled"])
def test_clickbench_q23_sql(hits_files, order):
    con = _con_parquet()
    f = hits_files[order]
    sql = CB_LIKE[23]
    assert bw.explain(sql, hits=f).startswith("barrow answers it")
    want = con.sql(sql).fetchall()
    got = bw.sql(sql, hits=f).to_pylist()
    assert len(got) == len(want)
    assert [r["EventTime"] for r in got] == [r[list(got[0].keys()).index("EventTime")] for r in want]


@pytest.mark.parametrize("order", ["stored", "shuffled"])
@pytest.mark.parametrize(
    "pattern",
    [
        "%google%search%",
        "http://%google%",
        "%html",
        "____",
        "%a%b%c%",
        "http%://%.ru/%",
        "https://%",
        "%google%google%",
        "%",
        "%%",
    ],
)
def test_multi_wildcard_like_hits(hits_files, order, pattern):
    con = _con_parquet()
    f = hits_files[order]
    want_like = con.sql(f"SELECT count(*) FROM hits WHERE URL LIKE '{pattern}'").fetchall()[0][0]
    want_not = con.sql(f"SELECT count(*) FROM hits WHERE URL NOT LIKE '{pattern}'").fetchall()[0][0]

    got_on = f.query(bw.count().alias("n"), where=col("URL").like(pattern), fsst_search=True).column("n")[0].as_py()
    got_off = f.query(bw.count().alias("n"), where=col("URL").like(pattern), fsst_search=False).column("n")[0].as_py()
    assert got_on == got_off == want_like

    got_not_on = f.query(bw.count().alias("n"), where=col("URL").not_like(pattern), fsst_search=True).column("n")[0].as_py()
    got_not_off = f.query(bw.count().alias("n"), where=col("URL").not_like(pattern), fsst_search=False).column("n")[0].as_py()
    assert got_not_on == got_not_off == want_not

    sql_got = bw.sql(f"SELECT count(*) FROM hits WHERE URL LIKE '{pattern}'", hits=f).to_pylist()[0]
    assert list(sql_got.values())[0] == want_like


@pytest.mark.parametrize("text_mode", ["fast", "auto", "small"])
def test_synthetic_fsst_search_and_utf8(tmp_path, text_mode):
    base = [
        "",
        "a",
        "ab",
        "aba",
        "ababa",
        "http://www.example.com/index.html",
        "https://www.google.com/search?q=barrow",
        "http://café.example.org/über/path",
        "αβγδ",
        "😀😃😄😁",
        "a😀b",
        "prefix_" + "x" * 130 + "_suffix",
        "0123456789abcdef" * 10,
        "google" + "!" * 70,
        None,
    ]
    rows = [base[i % len(base)] for i in range(6000)]
    # Make rows distinct enough that text="fast" uses FSST instead of DICT.
    rows = [None if r is None else f"{r}#r{i}" if i % 3 == 0 and r and len(r) < 100 else r for i, r in enumerate(rows)]
    bin_rows = [None if r is None else r.encode("utf-8") for r in rows]
    table = pa.table({"s": pa.array(rows, pa.string()), "b": pa.array(bin_rows, pa.binary())})
    path = tmp_path / f"syn_{text_mode}.brw"
    bw.write_table(table, path, text=text_mode)
    con = duckdb.connect()
    con.register("t", table)

    patterns = [
        "%",
        "%%",
        "____",
        "a_b%",
        "%caf_%",
        "α_γδ%",
        "a😀b%",
        "%google%search%",
        "http://%html%",
        "%x" * 1 + "prefix_%" + "_suffix%",
        "%abcdefghijklmnopqrstuvwxyz0123456789abcdefghijklmnopqrstuvwxyz0123456789%",
        "%a______b%",
    ]
    contains = ["", "g", "oo", "google", "http://", "café", "😀", "0123456789abcdef" * 4, "0123456789abcdef" * 5]
    prefixes = ["", "h", "http://", "https://", "αβ", "a😀"]

    with bw.open(path) as f:
        for pat in patterns:
            want = con.sql(f"SELECT count(*) FROM t WHERE s LIKE '{pat}'").fetchall()[0][0]
            on = f.query(bw.count().alias("n"), where=col("s").like(pat), fsst_search=True).column("n")[0].as_py()
            off = f.query(bw.count().alias("n"), where=col("s").like(pat), fsst_search=False).column("n")[0].as_py()
            assert on == off == want, (text_mode, pat, on, off, want)
            want_n = con.sql(f"SELECT count(*) FROM t WHERE s NOT LIKE '{pat}'").fetchall()[0][0]
            on_n = f.query(bw.count().alias("n"), where=col("s").not_like(pat), fsst_search=True).column("n")[0].as_py()
            off_n = f.query(bw.count().alias("n"), where=col("s").not_like(pat), fsst_search=False).column("n")[0].as_py()
            assert on_n == off_n == want_n, (text_mode, "NOT", pat, on_n, off_n, want_n)
            # Binary column: `_` matches 1 byte, so `α_γδ` (utf-8 2-byte β) does NOT match.
            b_on = f.query(bw.count().alias("n"), where=col("b").like(pat.encode("utf-8")), fsst_search=True).column("n")[0].as_py()
            b_off = f.query(bw.count().alias("n"), where=col("b").like(pat.encode("utf-8")), fsst_search=False).column("n")[0].as_py()
            assert b_on == b_off, (text_mode, "binary", pat, b_on, b_off)

        # Verify UTF-8 vs binary `_` difference explicitly.
        assert f.query(bw.count().alias("n"), where=col("s").like("a_b"), fsst_search=True).column("n")[0].as_py() > 0
        assert f.query(bw.count().alias("n"), where=col("b").like(b"a_b"), fsst_search=True).column("n")[0].as_py() == 0

        for sub in contains:
            on = f.query(bw.count().alias("n"), where=col("s").contains(sub), fsst_search=True).column("n")[0].as_py()
            off = f.query(bw.count().alias("n"), where=col("s").contains(sub), fsst_search=False).column("n")[0].as_py()
            want = con.execute("SELECT count(*) FROM t WHERE contains(s, ?)", [sub]).fetchall()[0][0]
            assert on == off == want, (text_mode, "contains", len(sub), on, off, want)

        for pre in prefixes:
            on = f.query(bw.count().alias("n"), where=col("s").startswith(pre), fsst_search=True).column("n")[0].as_py()
            off = f.query(bw.count().alias("n"), where=col("s").startswith(pre), fsst_search=False).column("n")[0].as_py()
            want = con.execute("SELECT count(*) FROM t WHERE starts_with(s, ?)", [pre]).fetchall()[0][0]
            assert on == off == want, (text_mode, "prefix", pre, on, off, want)
