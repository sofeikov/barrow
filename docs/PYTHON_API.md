# Python interface

`python/barrow` is a thin layer over `build/libbarrow`. Arrow data crosses the border between C and Python through the Arrow C data interface. It is not copied there, and any Arrow library works.

```python
import barrow as bw
from barrow import col

bw.write_table(table, "trips.brw")                   # pyarrow Table, RecordBatchReader, polars, duckdb: anything with __arrow_c_stream__

f = bw.open("trips.brw")                             # verify=True checks each chunk's checksum
f.num_rows, f.num_row_groups, f.schema               # schema is a pyarrow Schema
f.describe("payment_type")                           # encoding tree of the column in each row group
f.sizes()                                            # {column: bytes}; columns with the same name are added up
f.verify()                                           # compare all bytes with their checksums

# Projection, filter, late materialization. The result has __arrow_c_stream__.
s = f.scan(["fare_amount", "tip_amount"], where=(col("trip_distance") > 10) & col("payment_type").isin(["Cash"]))
s.to_arrow()                                         # pyarrow Table
polars.DataFrame(f.scan(["fare_amount"]))            # polars reads the stream itself
duckdb.sql("select sum(fare_amount) from s")         # DuckDB finds the variable `s`

f.take([5, 1_000_000, 17], ["fare_amount"])          # rows by number, in that order: pyarrow Table

f.query(
    select=[bw.count(), bw.avg("tip_amount"), bw.sum(col("fare_amount") * (1 - col("extra")))],
    where=col("passenger_count").between(2, 4),
    group_by=["payment_type"],
    order_by=0, descending=True,                     # index into select, or the name of a column of the result
    limit=10,
    join=bw.Join(zones, on=("pickup_location_id", "zone_id"), where=col("borough") != "EWR"),
    threads=8,
)                                                    # pyarrow Table: keys under their names, then the aggregates
f.last_stats                                         # rows scanned and passed, row groups pruned, bytes touched

bw.scan_polars("trips.brw")                          # polars LazyFrame; an open File works too
f.close()                                            # or `with bw.open(...) as f`; results stay valid
```

## Queries

- Group keys from the joined table are written `bw.dim("borough")`.
- Conditions: `>`, `>=`, `<`, `<=`, `==`, `!=`, `.between(lo, hi)`, `.isin(list)`, `.startswith(s)`, `.contains(s)`, `.not_contains(s)`, `.is_null()`, `.not_null()`, joined by `&`. Constants may be Python numbers, `str`, `bytes`, `bool`, `date`, `datetime` and `timedelta`; they are converted to the type of the column.
- `query(..., zonemap=False, pushdown=False, late=False, dict_group=False)` turns off one idea at a time, to measure what it is worth.
- Aggregates: `count()` (rows), `count("x")` (not null), `sum`, `min`, `max`, `avg`, each of a column name or an expression of `col`, numbers and `+ - * /`. `.alias("name")` names the output; the default is like `sum_x`.
- Names in a result are unique: a second `sum_x` is called `sum_x_2`.
- Nulls come last in both directions, and ties go by the keys. Without `order_by` and `limit`, the order of many groups is not defined.
- `sum` of integers that does not fit into int64 raises `BarrowError`.
- There is no `or`, no `not`, and no comparison between two columns. `a < x < b`, `and` and `or` raise `TypeError`, because Python would drop a part of them without a word.
- An expression may keep at most 64 values at once. Only a chain nested to the right gets there: `a - (b - (c - ...))`. More raise `BarrowError`.

## Joins

- Each fact row is paired with every row of the second table that has the same key. Rows without a match are left out, and so are null keys.
- The keys may be integers of any two types, or text and binary, or two columns of the same kind of time. Both times have a time zone or none has. Which zone does not matter: it changes how a time is shown, not when it is. All other pairs raise `BarrowError`, floats too.
- The rows of the second table that pass its filter stay in memory during the query. When the facts have a filter as well, and it leaves few rows, only rows that can have a match are kept.

## Constants

A constant is converted to the type of the column, and the meaning of the comparison stays the same. Example: `col("n") > 2.5` on an integer column becomes `n >= 3`, and `col("n") == 2.5` finds no rows.

- Integers outside the range of the column work: `col("small") < 10**30` is true for every value that is not null.
- `datetime`, `date`, `time`, `timedelta` and their numpy forms go with temporal columns. A `datetime` with microseconds on a column of seconds is handled like 2.5 above.
- A `datetime` with a time zone needs a column with one, and one without needs a column without. A mix raises `ValueError`.
- A float32 column is compared by its exact value, so `col("f32") == 0.1` finds nothing, and `col("f32") == np.float32(0.1)` does.
- What cannot be converted exactly raises an error. Example: `Decimal("0.1")` on a float column.

## Strings

`scan(..., strings=...)` and `take(..., strings=...)` choose how text columns are handed over.

| `strings` | Arrow type | |
| --- | --- | --- |
| `"view"` | `string_view` | mostly the fastest, and the default when polars, DuckDB or pyarrow read a scan |
| `"utf8"` | `string` | the default of `to_arrow()` and `take()`, because pyarrow 27 cannot sort or filter views |
| `"dict"` | `dictionary<uint32, string>` | each batch has a dictionary of its own |

Results of `query` have `string` columns.

A `string` column holds at most 2 GB in one batch. For a row group with more text, use `"view"`.

## Files

- A new file appears under its name only when it is complete. Until then it has another name that ends in `.tmp`. Two programs may write the same path at once; the last one to finish wins.
- The data is not forced to the disk (`fsync`). After a loss of power, a file written shortly before may be damaged. `f.verify()` finds that.
- Names of columns may be empty, and several columns may have the same one. A name with a zero byte raises `ValueError`.

## Threads and memory

- `threads=0`, the default, takes all performance cores.
- A `File` may be used by several Python threads at once. `last_stats` then belongs to the query that ended last.
- A `File` keeps the chunks that `query`, `take` and filters opened, with their dictionaries decompressed. So later queries on the same columns are faster. This memory has no limit, and may be several times the size of these chunks in the file. Example: the queries of `bench/queries.py` leave 0.9 GB for three files of 0.5 GB. `f.drop_cache()` or `f.close()` gives it back.
- A scan does not keep what it reads, except for the columns of its filter. So a loop over a large file needs little memory.
- Results and streams stay valid after `f.drop_cache()` and `f.close()`.
- When there is no memory left, most calls raise `BarrowError`. Reading compressed strings is the exception: it ends the process with a message.

## polars and DuckDB

- `scan_polars` reads only the columns that a query needs. It passes on the parts of a filter that compare one column with constants, and polars does the rest. Example: of `(pl.col("a") > 5) & (pl.col("b") > pl.col("c"))`, barrow does the first part.
- A filter with a Python function, such as `map_elements`, needs the package `cloudpickle`. polars asks for it, for every reader of this kind.
- NaN is the largest number in polars, so `x > 5` is true for it there. When a column has a NaN, `>` and `>=` on it are left to polars, and the result is the same.
- DuckDB reads a scan as a stream, and asks for it several times to learn its schema. It does not pass its filters on, so put them into `scan`.
