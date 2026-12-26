# Python interface

`python/barrow` is a thin layer over `build/libbarrow`. Arrow data crosses the border through the Arrow C data interface, so nothing is copied and any Arrow library works.

```python
import barrow as bw
from barrow import col

bw.write_table(table, "trips.brw")                   # pyarrow Table, RecordBatchReader, polars, duckdb: anything with __arrow_c_stream__

f = bw.open("trips.brw")                             # verify=True checks each chunk's checksum
f.num_rows, f.num_row_groups, f.schema               # schema is a pyarrow Schema
f.describe("payment_type")                           # encoding tree of the column in each row group
f.sizes()                                            # {column: bytes}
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

## Constants

A constant is converted to the type of the column, and the meaning of the comparison stays the same. Example: `col("n") > 2.5` on an integer column becomes `n >= 3`, and `col("n") == 2.5` finds no rows.

- Integers outside the range of the column work: `col("small") < 10**30` is true for every value that is not null.
- `datetime`, `date`, `time`, `timedelta` and their numpy forms go with temporal columns. A `datetime` with microseconds on a column of seconds is handled like 2.5 above.
- A `datetime` with a time zone needs a column with one, and one without needs a column without. A mix raises `TypeError`.
- A float32 column is compared by its exact value, so `col("f32") == 0.1` finds nothing, and `col("f32") == np.float32(0.1)` does.
- What cannot be converted exactly raises an error. Example: `Decimal("0.1")` on a float column.

## Strings

`scan(..., strings=...)` and `take(..., strings=...)` choose how text columns are handed over.

| `strings` | Arrow type | |
| --- | --- | --- |
| `"view"` | `string_view` | the fastest, and the default when polars, DuckDB or pyarrow read a scan |
| `"utf8"` | `string` | the default of `to_arrow()` and `take()`, because pyarrow 27 cannot sort or filter views |
| `"dict"` | `dictionary<uint32, string>` | each batch has a dictionary of its own |

Results of `query` have `string` columns.

## Threads and memory

- `threads=0`, the default, takes all performance cores.
- A `File` may be used by several Python threads at once. `last_stats` then belongs to the query that ended last.
- A file keeps its opened chunks, so later queries on the same columns are faster. `f.drop_cache()` closes them. Results and streams stay valid after it, and after `f.close()`.

## polars and DuckDB

- `scan_polars` reads only the columns that a query needs. It passes on the parts of a filter that compare one column with constants, and polars does the rest. Example: of `(pl.col("a") > 5) & (pl.col("b") > pl.col("c"))`, barrow does the first part.
- NaN is the largest number in polars, so `x > 5` is true for it there. When a column has a NaN, `>` and `>=` on it are left to polars, and the result is the same.
- DuckDB reads a scan as a stream, and asks for it several times to learn its schema. It does not pass its filters on, so put them into `scan`.
