"""The 43 queries of ClickBench as SQL over a barrow file, by DuckDB alone and through bw.sql, against DuckDB on the
Parquet files that it was written from."""

import re

import common
import duckdb
import pytest
from clickbench import QUERIES

import barrow as bw

# Who answers in bw.sql. DuckDB has the rest.
BARROW = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 19, 20, 21, 22, 23, 24, 25, 26, 30, 31, 32, 33, 36, 37, 38, 40, 41}
BOTH = {34, 35}
PARTS = re.compile(r"(SELECT .*?)( FROM hits(?: WHERE (.*?))?(?: GROUP BY .*?)?)(?: ORDER BY (.*?))?(?: LIMIT (\d+))?(?: OFFSET (\d+))?")


@pytest.fixture(scope="module")
def con(files):
    data = bw.dataset(files("hits"))
    assert any("zstd" in d for d in files("hits").describe("URL"))        # so that DuckDB reads zstd, too
    con = duckdb.connect()
    con.execute("CREATE SCHEMA parquet")
    # The sources have days as numbers and text as bytes: see load_hits.
    con.execute(f"""CREATE VIEW parquet.hits AS SELECT * REPLACE (DATE '1970-01-01' + CAST(EventDate AS INTEGER) AS EventDate)
                    FROM read_parquet({[str(common.DATA / f'hits_{i}.parquet') for i in (0, 1)]}, binary_as_string = true)""")
    con.register("hits", data)
    return con, data


@pytest.mark.parametrize("number", range(43))
def test_query(con, number):
    con, data = con
    con.execute(f"CREATE OR REPLACE TEMP TABLE got AS {QUERIES[number]}")
    where = PARTS.fullmatch(QUERIES[number])[3]
    # DuckDB does LIKE itself. Every other condition gets to barrow.
    assert data.last_scan.tests == sum("LIKE" not in test for test in where.split(" AND ")) if where else data.last_scan.tests == 0
    assert data.last_scan.rest is None
    check(con, number)


@pytest.mark.parametrize("number", range(43))
def test_own_sql(con, number):
    con, data = con
    own = bw.sql(QUERIES[number], hits=data.file)
    assert own.schema == con.sql(f"FROM ({QUERIES[number]}) LIMIT 0").to_arrow_table().schema
    con.register("own", own)
    con.execute("CREATE OR REPLACE TEMP TABLE got AS FROM own")
    con.unregister("own")
    way = bw.explain(QUERIES[number], hits=data.file)
    assert way.startswith("barrow answers it" if number in BARROW else "barrow makes the groups" if number in BOTH else "DuckDB answers it"), way
    check(con, number)


def check(con, number):
    """Compare the table `got` with the rows of Parquet. Rows that are tied at a LIMIT may be any of them. So the result
    is compared with all rows, each with its place: ties share the places from `first` to `last`."""
    select, source, _, order, limit, offset = PARTS.fullmatch(QUERIES[number]).groups()
    over = f"OVER ({f'ORDER BY {order}' if order else ''})"
    con.execute(f"CREATE OR REPLACE TEMP TABLE every AS {select}, rank() {over} AS first, count(*) {over} AS last {source.replace('hits', 'parquet.hits', 1)}")
    total = con.sql("SELECT count(*) FROM every").fetchall()[0][0]
    start = int(offset or 0)
    end = start + int(limit) if limit else total
    assert con.sql("SELECT count(*) FROM got").fetchall()[0][0] == max(0, min(end, total) - start)
    rows = "SELECT * EXCLUDE (first, last) FROM every"
    if offset:                  # 2 of 100 files have few rows so far down, so all are compared as well
        assert con.sql(f"({select} {source} EXCEPT ALL {rows}) UNION ALL ({rows} EXCEPT ALL {select} {source})").fetchall() == [] and total > 10
    assert con.sql(f"{rows} WHERE first > {start} AND last <= {end} EXCEPT ALL FROM got").fetchall() == []
    assert con.sql(f"FROM got EXCEPT ALL {rows} WHERE last > {start} AND first <= {end}").fetchall() == []
    # The values that the rows are sorted by are defined, ties or not.
    key = {"COUNT(*) DESC": "count_star()", "DATE_TRUNC('minute', epoch_ms(EventTime * 1000))": "M"}.get(order, (order or "").removesuffix(" DESC"))
    if key in con.sql("FROM got").columns:
        assert con.sql(f'SELECT "{key}" FROM got').fetchall() == con.sql(f'SELECT "{key}" FROM every ORDER BY first LIMIT {end - start} OFFSET {start}').fetchall()
