"""Every benchmark query gives the same result as in DuckDB, on the real data."""

import functools
import math

import common
import duckdb
import pytest
from oracle import SWITCHES
from queries import QUERIES

import barrow as bw

NEEDS = {"hits": ["hits_0", "hits_1"], "taxi": ["taxi_2019_01", "taxi_2019_02"], "sensors": []}


@pytest.fixture(scope="session")
def files(tmp_path_factory):
    """name -> an open file with this dataset, written when it is first used."""
    path = tmp_path_factory.mktemp("data")

    @functools.cache
    def get(name):
        bw.write_table(common.dataset(name), path / f"{name}.brw")
        return bw.open(path / f"{name}.brw")
    return get


@functools.cache
def in_duckdb(sql: str, data: str) -> tuple[list[str], list[tuple]]:
    con = duckdb.connect()
    con.register(data, common.dataset(data))
    con.register("zones", common.dataset("zones"))
    result = con.execute(sql.format(t=data))
    return [d[0] for d in result.description], result.fetchall()


def equal(a, b) -> bool:
    return math.isclose(a, b, rel_tol=1e-9) if isinstance(a, float) else a == b and type(a) is type(b)


def assert_same_rows(got: list[tuple], want: list[tuple]) -> None:
    by_key = functools.partial(sorted, key=lambda r: [(v is None, v) for v in r])
    for g, w in zip(by_key(got), by_key(want), strict=True):
        assert all(map(equal, g, w)), (g, w)


def compare(query, rows: list[tuple]) -> None:
    names, want = in_duckdb(query.sql, query.data)
    assert len(rows) == len(want) and rows
    if "ORDER BY c DESC" not in query.sql:
        return assert_same_rows(rows, want)
    c = names.index("c")
    assert [r[c] for r in rows] == [r[c] for r in want]
    # Of the rows that are tied at the cut, DuckDB may choose others.
    cut = want[-1][c] if len(want) == 10 and "LIMIT 10" in query.sql else -1
    assert_same_rows([r for r in rows if r[c] > cut], [r for r in want if r[c] > cut])


@pytest.mark.parametrize("query", QUERIES, ids=lambda q: q.name)
def test_query(files, query):
    for name in NEEDS[query.data]:
        if not (common.DATA / f"{name}.parquet").exists():
            pytest.skip(f"data/{name}.parquet is not there")
    file, dims = files(query.data), {"zones": files("zones")}
    variants = [(1, {}), (8, {}), *[(8, {s: False}) for s in SWITCHES], (1, dict.fromkeys(SWITCHES, False))]
    tables = []
    for threads, switches in variants:
        table = query.run(file, dims, threads, **switches)
        compare(query, list(zip(*(c.to_pylist() for c in table.columns))))
        tables.append(table)
    small = tables[0].num_rows <= 1000                      # then the order is defined
    assert not small or tables[0].equals(tables[1])         # to the last bit, whatever the threads
