"""barrow: a columnar file format that is scanned without decoding it first."""

from ._lib import BarrowError
from .expr import Agg, Column, Condition, Expr, Join, avg, col, count, count_distinct, dim, max, min, sum, when
from .file import File, Scan, Stats, open
from .writer import append_table, in_memory, write_table


def scan_polars(source, *, threads: int = 0):
    """A polars LazyFrame over a barrow file, given as an open File or by what bw.open takes.

    barrow reads only the columns that the query needs, and only the rows that satisfy those parts
    of its filters that compare columns with constants. polars does the rest.
    """
    from .polars import scan_polars     # polars is needed only here
    return scan_polars(source, threads=threads)


def dataset(source, where: Condition | None = None, *, threads: int = 0):
    """A barrow file, given as an open File or by what bw.open takes, as a table for DuckDB.

    Put it into a variable and name that in FROM. DuckDB asks for the columns that a query needs, and hands over
    those parts of its filters that compare a column with constants. barrow tests them on the encoded data.

    where      the table has only the rows that satisfy this. barrow tests it, so it is the fast way for what
               DuckDB does not hand over, such as LIKE: where=col("url").contains("google")
    threads    that decode; 0 takes all performance cores
    """
    from .duckdb import dataset         # pyarrow.dataset is needed only here
    return dataset(source, where, threads=threads)


def sql(text: str, tables: dict | None = None, *, threads: int = 0, engine: str = "auto", **more):
    """The result of a SELECT over barrow files, as a pyarrow Table.

        bw.sql("select city, count(*) from trips group by city", trips="trips.brw")
        bw.sql("select city, count(*) from 'trips.brw' group by city")
        bw.sql("select city, count(*) from 'trips/2026-*.brw' group by city")

    DuckDB reads the text. If barrow's own engine can answer the query, it does. If not, DuckDB answers it over
    bw.dataset. Values, names and types are those of DuckDB in both cases, and `explain` tells who answers.

    tables     by their names in the query, as a dict or as keywords: paths, patterns, lists of these, open Files, or bw.dataset. Tables of
               pyarrow, polars or pandas work too, and then DuckDB answers. A name that ends in .brw is a path or a pattern itself
    threads    of the two engines; 0 takes all performance cores in barrow and all cores in DuckDB
    engine     "barrow" raises an error in place of a query by DuckDB, and "duckdb" never asks barrow's engine
    """
    from .translate import sql                # DuckDB is needed only here
    return sql(text, tables, threads=threads, engine=engine, **more)


def explain(text: str, tables: dict | None = None, **more) -> str:
    """Who answers a query of `sql`, and what keeps barrow from it. The last step of the query does not run. If there are others, they do run,
    because the last one depends on their results. And for a small table that is left joined to a much larger one, barrow may count the rows
    of the small one that pass the condition.

    Some things show only in the last step, and then DuckDB answers after all: a sum of integers or a calculated value that needs more than
    64 bits, more than 2 GB of text in one part of a column, and the rows of a join if they are too many or have both 0.0 and -0.0."""
    from .translate import explain
    return explain(text, tables, **more)


__all__ = [
    "Agg", "BarrowError", "Column", "Condition", "Expr", "File", "Join", "Scan", "Stats", "append_table", "avg", "col", "count", "count_distinct", "dataset", "dim",
    "explain", "in_memory", "max", "min", "open", "scan_polars", "sql", "sum", "when", "write_table",
]
