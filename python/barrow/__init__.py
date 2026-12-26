"""barrow: a columnar file format that is scanned without decoding it first."""

from ._lib import BarrowError
from .expr import Agg, Column, Condition, Expr, Join, avg, col, count, dim, max, min, sum
from .file import File, Scan, Stats, open
from .writer import write_table


def scan_polars(source, *, threads: int = 0):
    """A polars LazyFrame over a barrow file, given by its path or as an open File.

    barrow reads only the columns that the query needs, and only the rows that satisfy those parts
    of its filters that compare one column with constants. polars does the rest.
    """
    from .polars import scan_polars     # polars is needed only here
    return scan_polars(source, threads=threads)


def dataset(source, where: Condition | None = None, *, threads: int = 0):
    """A barrow file, given by its path or as an open File, as a table for DuckDB.

    Put it into a variable and name that in FROM. DuckDB asks for the columns that a query needs, and hands over
    those parts of its filters that compare a column with constants. barrow tests them on the encoded data.

    where      the table has only the rows that satisfy this. barrow tests it, so it is the fast way for what
               DuckDB does not hand over, such as LIKE: where=col("url").contains("google")
    threads    that decode; 0 takes all performance cores
    """
    from .duckdb import dataset         # pyarrow.dataset is needed only here
    return dataset(source, where, threads=threads)


__all__ = [
    "Agg", "BarrowError", "Column", "Condition", "Expr", "File", "Join", "Scan", "Stats", "avg", "col", "count", "dataset", "dim",
    "max", "min", "open", "scan_polars", "sum", "write_table",
]
