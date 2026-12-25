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
    order_by=0, descending=True,                     # index into select, or the name of a group key
    limit=10,
    join=bw.Join(zones, on=("pickup_location_id", "zone_id"), where=col("borough") != "EWR"),
    threads=8,
)                                                    # pyarrow Table: keys under their names, then the aggregates
f.last_stats                                         # rows scanned and passed, row groups pruned, bytes touched

bw.scan_polars("trips.brw")                          # polars LazyFrame with projection and predicate pushdown
```

- Group keys from the joined table are written `bw.dim("borough")`.
- Conditions: `>`, `>=`, `<`, `<=`, `==`, `!=`, `.between(lo, hi)`, `.isin(list)`, `.startswith(s)`, `.contains(s)`, `.not_contains(s)`, `.is_null()`, `.not_null()`, joined by `&`. Constants may be Python numbers, `str`, `bytes`, `bool`, `date`, `datetime` and `timedelta`; they are converted to the type of the column.
- `query(..., zonemap=False, pushdown=False, late=False, dict_group=False)` turns off one idea at a time, to measure what it is worth.
- Aggregates: `count()` (rows), `count("x")` (not null), `sum`, `min`, `max`, `avg`, each of a column name or an expression of `col`, numbers and `+ - * /`. `.alias("name")` names the output; the default is like `sum_x`.
