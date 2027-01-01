# Python interface

`python/barrow` is a thin layer over `build/libbarrow`. Arrow data crosses the border between C and Python through the Arrow C data interface. It is not copied there, and any Arrow library works.

```python
import barrow as bw
from barrow import col

bw.write_table(table, "trips.brw")                   # from pyarrow, polars, DuckDB: anything with an Arrow stream
bw.write_table(table, "trips.brw", text="small")      # "fast", "auto" or "small": see "Long text"
bw.append_table(table, "trips.brw")                  # add rows to the file: see "Adding rows to a file"

f = bw.open("trips.brw")                             # verify=False skips the checksums: see "Damaged files"
logs = bw.open("logs/*.brw")                         # many files as one table: see "Several files as one table"
f.num_rows, f.num_row_groups, f.schema               # schema is a pyarrow Schema
f.describe("payment_type")                           # encoding tree of the column in each row group
f.sizes()                                            # {column: bytes}; columns with the same name are added up
f.verify()                                           # check all of the file

# Projection, filter, late materialization. The result has __arrow_c_stream__.
s = f.scan(["fare_amount", "tip_amount"], where=(col("trip_distance") > 10) & col("payment_type").isin(["Cash"]))
s.to_arrow()                                         # pyarrow Table
polars.DataFrame(f.scan(["fare_amount"]))            # polars reads the stream itself
duckdb.sql("select sum(fare_amount) from s")         # DuckDB finds the variable `s`

f.take([5, 1_000_000, 17], ["fare_amount"])          # rows by number, in that order: pyarrow Table
f.top(10, col("fare_amount").desc(), ["fare_amount", "extra"], col("extra") > 0)     # the ten dearest trips: pyarrow Table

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
bw.sql("select count(*) from 'trips.brw'")           # any SELECT: see "SQL"
bw.dataset("trips.brw")                              # a table for a connection of DuckDB
f.close()                                            # or `with bw.open(...) as f`; results stay valid
```

## The first rows

`f.top(n, order_by, columns, where)` gives the first `n` rows in an order. It is `select columns … where … order by … limit n` in SQL:

```python
f.top(10, "fare_amount")                                                  # the ten smallest fares, with all columns
f.top(10, col("fare_amount").desc(), ["fare_amount"], offset=20)          # places 21 to 30, from the largest
f.top(10, ["payment_type", col("extra").desc(nulls="first")])             # by payment type, and then by extra
f.top(10, where=col("fare_amount") > 100)                                 # without an order: the first ten in the file
```

- `order_by` is a column or a list of them. A name or `col("x")` puts the smallest value first. `.desc()` puts the largest first. Nulls come last in both cases, and first with `nulls="first"`.
- Rows that are equal in all these columns stay in the order of the file. So the result is always the same, on any number of threads.
- A NaN is the largest number, `0.0` equals `-0.0`, and text sorts by its bytes. DuckDB has the same rules.
- barrow skips row groups and blocks whose smallest and largest value show that they cannot be among the first `n`. It reads the other columns only for the rows of the result.
- Text with many different values has no dictionary. To sort by it, barrow must decompress it for all rows that pass the filter, except where the bounds of a row group rule it out. Without a filter, this can take longer than in DuckDB.
- The rows that it keeps in memory grow with `n + offset` and not with the file. The parts of the columns that it reads stay open, as after a query. For the rows of the result, that is one part of every output column in each row group that has such a row. So with all columns of a wide file it can be a lot: ten rows of ClickBench from two row groups leave 118 MB with 105 columns, and 0.2 MB with one. See [Threads and memory](#threads-and-memory).
- The last step sorts these rows on one thread. So for a sorted result of 100,000 rows or more, DuckDB can be faster on many threads.

## Queries

- `group_by` takes the name of a column, a [calculated value](#calculated-values), a condition, or a list of these. Columns of a joined table are written `bw.dim("borough")`, or `zone["borough"]` when `zone` is its [`Join`](#joins).
- Conditions: `>`, `>=`, `<`, `<=`, `==`, `!=`, `.between(lo, hi)`, `.isin(list)`, `.startswith(s)`, `.contains(s)`, `.not_contains(s)`, `.is_null()`, `.not_null()`, joined by `&` (and), `|` (or) and `~` (not). Constants may be Python numbers, `str`, `bytes`, `bool`, `date`, `datetime` and `timedelta`; they are converted to the type of the column.
- Two columns can be compared, and so can [calculated values](#calculated-values): `col("tip") > col("fare")`, `(col("fare") + col("tip")).between(10, 20)`. In a query with a [join](#joins), the columns may be from several tables: `col("fare") > zone["limit"]`. Text is compared byte by byte. Such a condition reads its columns for all rows that the other conditions leave, and it cannot skip a part of the file by its bounds. So `col("fare") > 50` is faster than `col("fare") * 2 > 100`. For a calculated value, `.isin(list)` compares it with each constant, so it is slow for a long list. `.is_null()` reads only the nulls of the columns, unless the value has `+`, `-`, `*` or a cast to an integer in it. Then it calculates the value, and raises an error when a number does not fit.
- Put each comparison in brackets: `(col("x") > 5) | ~(col("y") == 2)`. `a < x < b`, `and`, `or` and `not` raise `TypeError`, because Python would drop a part of them without a word.
- A null passes neither a condition nor its opposite, as in SQL. `~(col("x") > 5)` leaves out the rows where `x` is null. To have them too, write `~(col("x") > 5) | col("x").is_null()`. NaN is not a null: `~(col("x") > 5)` finds it. Each comparison with NaN is false, except `!=`, also between two columns.
- `|` between equalities of one column makes a list: `(x == 1) | (x == 2)` is `x.isin([1, 2])`. `&` and `|` may be nested 100 deep, and `a | b | c` is not nested.
- `query(..., zonemap=False, pushdown=False, late=False, dict_group=False)` turns off one idea at a time, to measure what it is worth.
- Aggregates: `count()` (rows), `count("x")` (not null), `sum`, `min`, `max`, `avg`, each of a column name or a [calculated value](#calculated-values). `.alias("name")` names the output; the default is like `sum_x`.
- `count_distinct("x")` is the number of different values in each group, as `count(distinct x)` in SQL. It takes a column of any type, or a calculated value. A null is not counted, NaN is one value, and `0.0` and `-0.0` are the same one. A query may count several of them.
- Names in a result are unique: a second `sum_x` is called `sum_x_2`.
- `order_by` takes the name of a column of the result, or the number of an aggregate, or a list of these: `order_by=["borough", col("n").desc()]`. `descending=True` turns round all that have no direction of their own. Nulls come last in both directions, except with `col("n").desc(nulls="first")`. Groups that are equal in all of these go by their keys. Without `order_by` and `limit`, up to 16,384 groups go by their keys, on any number of threads. The order of more groups is not defined.
- `sum` of integers that does not fit into int64 raises `BarrowError`. Sums of [decimals](#decimals) have 128 bits.
- `query` has no `having` and no `offset`: use [SQL](#sql) for these. 
## Calculated values

A group key or an aggregate can use a value that barrow calculates for each row:

```python
from barrow import col, when

t = col("pickup_datetime")
f.query(bw.count(), group_by=t.hour().alias("hour"))                         # trips for each hour of the day
f.query([bw.count(), bw.avg("fare_amount")], group_by=t.trunc("month"))      # and for each month

size = when(col("passenger_count") <= 1, "alone").when(col("passenger_count") <= 4, "some").otherwise("many")
f.query([bw.count(), bw.sum(col("fare_amount") * 100 + 5)], group_by=[size.alias("size"), col("extra") > 0])
```

| To calculate | Write |
|---|---|
| with numbers | `+ - * /`, and `x // 7` and `x % 7` for an integer and a positive constant. These two round down, as in Python: `-7 // 2` is -4 |
| parts of a date or a time | `.year()`, `.quarter()`, `.month()`, `.day()`, `.dayofyear()`, `.isoweekday()` (Monday is 1), `.week()` and `.isoyear()` (ISO 8601), `.hour()`, `.minute()`, `.second()`. The result is an int64 |
| the start of a period | `.trunc("month")`, or `"year"`, `"quarter"`, `"week"`, `"day"`, `"hour"`, `"minute"`, `"second"`. The type stays the same |
| the length of a text | `.length()` in characters, `.byte_length()` in bytes of UTF-8. Binary data has bytes only, so both give the same |
| one of several values | `when(condition, value).when(condition, value).otherwise(value)`. The first condition that is true decides. Without `otherwise`, the rest is null. There can be thousands of conditions |
| another type | `.cast("float64")`, `"date32"`, `"timestamp[ms]"` and so on. Integers and conditions can also become another integer type, but not `"uint64"`. Floats and decimals cannot become integers. A finer time becomes a coarser one by rounding down |

- `.alias("name")` names a key. Without it, a calculated key is called `expr`. A condition as a key is true, false or null, and `(col("extra") > 0).alias("paid")` gives it a name.
- A value is null when a value that it needs is null. `when` only needs the value that it takes.
- **Integers and decimals are calculated exactly**, in 64 bits, and floats in `float64`. A value is a `float64` as a whole when it has a float column, a Python `float`, or a division with `/`. So `* 1.0` asks for floats, and `bw.sum(col("x") + 1)` of an integer column is an int64. For decimals, see [below](#decimals).
- A row that needs more than 64 bits raises `BarrowError`, and so does a cast to a type that is too small. Rows that the filter leaves out do not count, and neither does the value that `when` does not take. `.cast("float64")` or `* 1.0` helps.
- Times are those that are stored. For a column with a time zone, only UTC works.
- Columns of joined tables work as well: `bw.sum(col("fare_amount") * zone["factor"])`. So do conditions on them: `bw.sum(bw.when(zone["borough"] == "Queens", col("fare_amount")))`. But the columns of one condition of a `when` must all come from the same file, and a condition on a joined file cannot have another `when` in it.
- The conditions of `when` are tested before the joins. So a number that needs more than 64 bits there raises `BarrowError` even if a join leaves out its row.
- An expression may keep at most 64 values at once. Only a chain nested to the right gets there: `a - (b - (c - ...))`. More raise `BarrowError`.

## Decimals

A decimal column holds exact numbers, such as amounts of money:

```python
from decimal import Decimal
import pyarrow as pa

table = pa.table({"price": pa.array([Decimal("19.99"), Decimal("5.01")], pa.decimal128(15, 2)), "discount": pa.array([Decimal("0.10"), None], pa.decimal128(4, 2))})
bw.write_table(table, "sales.brw")
f = bw.open("sales.brw")
f.query([bw.sum("price"), bw.sum(col("price") * (1 - col("discount")))])      # 25.00 and 17.9910, as decimals
f.query(bw.count(), col("price") == Decimal("19.99"))                         # 1
```

- All four Arrow types work: `decimal32`, `decimal64`, `decimal128` and `decimal256`. The type comes back as it was.
- **A value must fit into 64 bits without its point.** Up to 18 digits always do, before and behind the point together. The precision of the type may be larger: only the values count. A value that is too large stops the write, and the error names its row and column. There can be 0 to 38 digits behind the point.
- `sum` gives `decimal128(38, s)`, where `s` is the number of digits behind the point. `min` and `max` keep the type of the column. `avg` is a `float64`.
- An expression with a decimal column is computed exactly, and its result is a `decimal128(38, s)`. A product has the digits behind the point of both sides together: `price * discount` above has four. A sum has as many as the longer side. Zeros at the end of a constant do not count: `Decimal("1.10")` has one digit behind the point. Integer columns, `int`, `Decimal` and `Fraction` may be in it.
- As for all [calculated values](#calculated-values), the whole expression is computed in `float64` when it has a float column, a Python `float`, or a division. So `col("price") * 1.0` is the way to ask for floats. Each decimal then becomes the nearest `float64`. Every constant in it must then be exact as a `float64`: write `col("price") / 1.19`, because `/ Decimal("1.19")` raises `ValueError`.
- Each step of an exact expression must fit into 64 bits, for each row that counts. Otherwise the query raises `BarrowError`. Example: the product of two prices with 11 digits each. The result can have at most 38 digits behind the point, and the two sides of a `+` or `-` may differ by at most 18 of them. `* 1.0` helps in all these cases.
- **Compare with a `Decimal` or an `int`.** Python's `19.99` is really 19.989999999999998436805981327779591083526611328125, and no price is equal to that. So `col("price") == 19.99` raises `ValueError`, and the message shows what to write. Floats that are what they seem to be work, such as `2.5`.
- In a join, both keys need the same number of digits behind the point. An integer has none.

A column of the type `null` has no values at all. `pa.nulls(10)` makes one, and so does a query that selects `NULL`. It can be written and read, every row passes `.is_null()`, and its `sum` is null.

## SQL

`bw.sql` answers any `SELECT` on barrow files, and gives a pyarrow Table:

```python
bw.sql("select payment_type, count(*) from 'trips.brw' where extra > 0 group by payment_type")

bw.sql("""
    select z.borough, count(*) as trips, avg(t.fare_amount) as fare
    from trips t join zones z on t.pickup_location_id = z.zone_id
    where t.trip_distance > 10
    group by z.borough having count(*) > 100
    order by trips desc
""", trips="trips.brw", zones=bw.open("zones.brw"))  # paths, patterns, lists or open Files, by their names in the query
```

DuckDB reads the text and makes a plan of it. barrow's own engine answers as much of this plan as it can, on the encoded data. `bw.explain` tells which case a query is:

| Case | Example | What `bw.explain` says |
|---|---|---|
| barrow answers the query | the first query above | `barrow answers it.` |
| barrow does so in several steps | `select count(*) from trips where extra > (select avg(extra) from trips)` | `barrow answers it in 2 steps.` |
| barrow makes the groups, and DuckDB works on them | the second one, for its `having` | `barrow makes the groups, and DuckDB does the rest: SELECT …` |
| DuckDB answers the query, over `bw.dataset` | `select median(extra) from trips` | `DuckDB answers it. barrow does not do this: …` |

- **The result is the one of DuckDB in all cases**: values, names, types, and the order that `order by` asks for. Sums and averages of floats can differ in the last digits, because the two add in another order. So can the average of decimals, because DuckDB divides by the scale and the count in one of two orders. Without `order by`, and among equal rows, the order can differ too. So with a `limit`, the two may also keep other rows, where several are equal in the `order by` or where there is none. barrow keeps those that come first in the file. When a group has both `0.0` and `-0.0`, `min` and `max` may give either.
- **barrow answers** groups by columns and by calculated values, `distinct`, the aggregates `count`, `sum`, `avg`, `min`, `max` and `count(distinct x)`, also of a calculated value such as `sum(fare * (1 - tax))`, joins of any number of tables, plain rows, sorted rows of at most 100,000, and the first rows with `limit`, with or without an `order by` of plain columns. A join can give rows as well, up to 1,000,000, or 250,000 with long texts.
- **Queries inside of queries run one after the other.** The result of each step is a table in memory, or a constant if it is a single value. This covers a join with the groups of another query, groups of groups, a `with` that is used several times, `in` and `exists`, and a subquery that gives one value, such as `price < (select avg(price) from …)`. Such a subquery may name columns of the query around it, if it compares them with `=`. An `exists` may have one other comparison as well, such as `b.supplier <> a.supplier`. First barrow checks that it can do all steps, and reads almost nothing for that. `bw.explain` counts the steps, and it has to run all but the last one for this.
- **A step makes only what later steps need.** Columns of a `with` that nobody reads cost nothing. A condition on a key of its groups, such as `where day = '2026-05-01'` around it, leaves out the rows before the groups are made.
- **Two kinds of steps go to DuckDB because it is faster**: a `distinct` or `group by` of a large table that leaves nearly all rows, and a join on a calculated value such as `a.shop = b.shop and a.day = b.day + 1`, if each row has many matches for the other columns.
- **It calculates** arithmetic, `case`, `coalesce`, `filter (where …)`, `year`, `extract`, `date_trunc` and `time_bucket`, a date plus or minus days, a timestamp plus or minus an interval without months (but not one in nanoseconds), `length` and `strlen`, and casts from one integer type to another except `ubigint`, from an integer, a float or a decimal column with up to 15 digits to `double`, and between dates and timestamps.
- **DuckDB works on the groups** for `having`, and for calculations on aggregates such as `sum(a) / count(*)`. It also does this for keys with about 50 common functions that barrow does not have, such as `upper(city)` or `regexp_replace(…)`: barrow groups by `city`, and DuckDB makes larger groups of these. Then the function runs once for each city and not for each row. The same holds for a key that is calculated from a joined table with less than a tenth of the rows of the largest one. This happens only when the file shows that the values repeat.
- **DuckDB answers the rest**: `median`, `sum(distinct x)`, all other functions, functions of columns whose values hardly repeat and most functions of floats, windows, `union`, rows of one table with a calculated column, and more than 100,000 sorted rows (those of the `offset` count). For as many sorted rows of a join, barrow makes the rows, and DuckDB sorts them. Of joins, DuckDB does full joins, joins on floats, joins without any pair of equal columns, more than 1,000,000 rows of a join, and its first rows without an `order by`. Joins that are not inner ones need equal columns only, and at most one pair when these are text. It also answers these: a `left join` with a condition in `on` for the first table, a `where` that keeps rows because they have no match (barrow knows only `key is null`), `in (select …)` or `exists` beside an `or`, a subquery that compares a column of the query around it in another way than with `=` (except for the one comparison in an `exists`), a `like` with text on both sides of a `%`, and sums of more than 18 digits in a step. Two more cases are only faster there: a calculated value `in` a list of more than 10 constants, and a `case` with more than two conditions on values that are calculated from text. When such a query reads a file once, barrow still tests the whole `where` that it knows, with `like '%a%'`, `like 'a%'` and `>` on floats. DuckDB alone would not hand these over.
- `tables` can also be a dict: `bw.sql(text, {"trips": f})`. A name in quotes that ends in `.brw` is a path or a pattern. It needs no entry.
- A table can be a `bw.dataset` with a condition. A table of pyarrow, polars or pandas works too, and then DuckDB answers the query. Python variables are not looked up.
- `threads` is for both engines. 0 takes all performance cores in barrow, and all cores in DuckDB.
- `engine="barrow"` raises a `BarrowError` with the reason where DuckDB would help. `engine="duckdb"` never asks barrow's engine.
- The meaning is the one of SQL and DuckDB: `x > 5` finds NaN, which `f.query` does not. `trips` and `TRIPS` are the same name.
- **When the equal columns of several tables go round in a circle, barrow chooses** those that leave the fewest matches, and compares the others afterwards. Example: `a.x = b.x and b.y = c.y and c.z = a.z`. For this it guesses from the encodings how many different values a column has. The order in the text does not matter.
- In joins, barrow reads the largest table row by row and keeps what it needs of the others in memory, whatever their order in the text. In `small left join large`, it must read the small one row by row. The same holds for `in (select … from large)`, `not in` and `exists`, but these need only the keys, and there is no limit. For a `left join` it does so when the large table has at most 1,000,000 rows, or ten times those of the small one. When a condition leaves at most a quarter of the small table, 4,000,000 rows are fine as well. With more, DuckDB answers, if the query needs a column of the large table.
- Each query has a fixed price for its plan, because DuckDB reads the text. See the [report](REPORT.md#sql) for times. `f.query` does not have it.
- DuckDB stops with an error in four cases where barrow gives the result. The first is a product of decimals with more digits than its type can hold, which still fits into 64 bits. The second is an error in a row that `filter (where …)` leaves out. The third is a step that overflows in a row whose value is null in the end. The fourth is a change of type for a date or time near the year 294,247 or after it.
- `bw.sql` has connections of DuckDB of its own. Tables that you create elsewhere are not visible in them. Several threads can call it at the same time. If a program makes new processes with `fork`, the new ones can use it as well.
- DuckDB has a limit of its own for very long conditions. With thousands of parts such as `a = 1 and b = 2 or …`, it can end the process. A list, `a in (…)`, has no such limit.

### Files in a connection of DuckDB

`bw.dataset` makes a file a table for a connection of your own. Use it to join files with the tables there, to write results into them, or for DuckDB's own relations:

```python
import duckdb

trips = bw.dataset("trips.brw")                      # what bw.open takes, or an open File
duckdb.sql("""
    select payment_type, count(distinct pickup_location_id), avg(tip_amount)
    from trips
    where passenger_count >= 2 and (payment_type = 'Cash' or extra is null)
    group by payment_type having count(*) > 10
""").to_arrow_table()
trips.last_scan                                      # the columns, and tests=3: barrow tested all three conditions
```

- DuckDB does the work here, and barrow's engine does not take part. barrow reads the columns and tests conditions.
- DuckDB finds the variable `trips`. `con.register("trips", trips)` gives it a name of its own on one connection.
- DuckDB asks for the columns that a query needs, and hands over a part of the filter. barrow tests what it can of that part on the encoded data, and skips row groups. pyarrow tests the rest.
- barrow tests comparisons of a column with a constant, `IN`, `IS NULL` and `IS NOT NULL`, joined by `AND`, `OR` and `NOT`. That is all that DuckDB 2.0 hands over. Only `AND` and `OR` that are nested more than 100 deep are not tested here. Then pyarrow tests the whole filter on the rows that barrow leaves, and `last_scan.rest` shows it.
- DuckDB 2.0 does not hand over everything. These run in DuckDB, on the decoded column: `LIKE '%a%'`, `LIKE 'a%'` and other functions, comparisons of two columns, `>`, `>=`, `<>`, `NOT IN` and `BETWEEN` on floats, a boolean column alone (`WHERE paid`, but `paid = true` is handed over), an integer column with a constant such as `5.5`, a decimal column with a constant that has more digits behind the point, durations, and times in nanoseconds. DuckDB rewrites a few functions first, such as `year(t) = 2024`, and hands over the range. When one part of an `OR` is on this list, DuckDB keeps the whole `OR`: `a = 1 OR s LIKE '%a%'`.
- `where` is for such conditions. barrow tests it, and the dataset has only the rows that pass:

```python
from barrow import col

long = bw.dataset("trips.brw", col("trip_distance") > 100)
duckdb.sql("select payment_type, count(*) from long group by all")
```

- `where` uses the names of the file, and the meaning is the one of `f.scan`: `col("x") > 5` does not find NaN. The filter of the query comes on top of it.
- `last_scan` tells what happened in the last scan: the columns, the number of conditions of DuckDB that barrow tested, and the filter if pyarrow had to test it. A query that names the dataset twice scans it twice, and only the later scan is there.
- `file` is the open file. `trips.file.num_rows` needs no query, and `trips.file.close()` closes it.
- The meaning of a filter is the one of DuckDB: `x > 5` finds NaN, and `x IN (0.0)` finds -0.0.
- DuckDB has decimals of up to 128 bits. A `decimal256` with more digits is a `DECIMAL(38, s)` there, and every value fits. The same holds for `scan_polars`.
- Timestamps in seconds and milliseconds without a time zone are `TIMESTAMP` in DuckDB, which has microseconds. A time that does not fit, more than about 290,000 years away, raises an error.
- `count(*)` reads the first column. When that is long text, it takes as long as reading this text.
- To DuckDB, `x` and `X` are the same name. So a second `x`, and also an `X`, is called `x_1` or `X_1`. A column without a name is called `v` and its number.
- `bw.dataset(..., threads=1)` sets the threads that decode. DuckDB has its own, set by `SET threads = 1`.
- Only DuckDB can read a dataset. Its methods for pyarrow and polars raise `NotImplementedError`. `pyarrow.dataset.Scanner.from_dataset` cannot be stopped in this way, and ends the process.
- While barrow finds no row that passes, DuckDB cannot stop the query, so Ctrl-C waits for the end of the scan.
- With more than about 900 conditions joined by `OR`, DuckDB tests a filter itself. 20,000 conditions joined by `AND` work, and 60,000 end the process. DuckDB's own tables have a lower limit on macOS: 3,000 end the process.

DuckDB does not know how many rows a dataset has, and assumes one. For a join it may then put the large table into memory in place of the small one. In a test with 2,000,000 rows and 1,999 names, that took 50 ms, and 5 ms in the right order. A copy of the small table inside DuckDB does not help. To set the order yourself, turn off two optimizers and write the large table first:

```python
con = duckdb.connect()
con.execute("SET disabled_optimizers = 'join_order,build_side_probe_side'")
con.execute("select z.borough, count(*) from trips t join zones z on t.pickup_location_id = z.zone_id group by all")
```

## Several files as one table

`bw.open` takes one path, a pattern, or a list of both. All files together are one table:

```python
f = bw.open("logs/2026-*.brw")                       # all files that match, sorted by their paths
f = bw.open(["old.brw", "logs/*.brw"])               # first the rows of old.brw
f.paths                                              # the files that it found
f.query(bw.count(), group_by="city")                 # everything works as on a single file

bw.sql("select city, count(*) from 'logs/2026-*.brw' group by city")
bw.sql("select count(*) from t", t=["old.brw", "logs/*.brw"])
bw.scan_polars("logs/*.brw")
bw.dataset("logs/*.brw")
```

- In a pattern, `*` stands for any text without a `/`, `?` for one character, `[ab]` for one of these, and `**` for any number of folders. Hidden files, which begin with a dot, do not match, and neither does a file that `write_table` or `append_table` has not finished. With `**`, a file counts once, also when symbolic links lead to it in several ways. A file whose own name is `x[1].brw` is found by this name. For a folder with such a name and a pattern in it, use `glob.escape(folder) + "/*.brw"`.
- The files must have the same columns: number, names, order and types. If not, `bw.open` raises a `BarrowError` that names the file and what is different.
- The rows are in the order of the files, and `f.take` and `f.top` count them in this order. Paths are sorted as text, so `10.brw` comes before `9.brw`. A list keeps its own order.
- The files are looked up once, in `bw.open`. Open the table again to see new files and new rows. `bw.sql` with a pattern in its text does that each time.
- The smallest and largest values of each row group are known without reading it. So a condition on a column such as `day` leaves out all files of other days.
- One file opens in 0.03 to 0.1 ms, when the system has it in memory. With hundreds of files, each one costs 6 to 16 µs. With thousands of files, open the table once and give it to `bw.sql` as `t=f`.
- A file may be there twice, and then its rows are there twice. Files without rows are fine. A pattern that finds no file raises `FileNotFoundError`.
- There is no column with the name of the file.

## Adding rows to a file

```python
bw.append_table(more, "trips.brw")                   # `more` is anything that write_table takes
```

- The new rows come behind the old ones. They must have the columns of the file, in the same order and of the same types. `more.cast(bw.open("trips.brw").schema)` may help.
- The result is the same file, byte for byte, that `write_table` makes of all rows at once. That holds if the options are the same. One number may differ: with zstd, the version of the file can be higher, when only the old last rows needed it. `append_table` has the options of `write_table`, without `rg_rows`, and the file does not remember them. So a file that was written with `text="small"` needs that again.
- The new file takes the place of the old one when it is complete. After an error, the old one is there as it was. Ctrl-C may come when the new one is already in its place. So look at `num_rows` before you add the same rows again. Who has it open keeps the old rows, and has to open it again to see the new ones.
- Threads and programs that add rows to the same file wait for each other, so no rows are lost. `write_table` does not wait. When it replaces the file in the meantime, `append_table` raises a `BarrowError`. New rows must not come from a generator that adds rows to the same file: this would wait for itself.
- Full row groups stay as they are. The last one is written again, with the new rows. So one new row costs as much as up to 131,072. For rows that come in small portions, write each portion into a file of its own, and open all of them as one table.
- On APFS, XFS and Btrfs, the old and the new file share their bytes on the disk until the old one is gone. On other file systems, such as ext4, the bytes are copied, so a large file takes longer.
- The file must exist. `write_table` makes a new one. A symbolic link stays, and the file that it leads to gets the rows. The owner, the group, the access list and the mode of the file stay, as far as you may set them. When you may not, others get fewer rights and never more. Until the file is complete, only you can read it. A second hard link keeps the old rows.
- The names in `disable` and `text` and the type of the data are checked first. Other errors, such as a wrong `max_depth` or a column that is not there, come after the stream was taken from the data. A source that gives its stream only once is then used up.

## Joins

A `bw.Join` is another file and the columns that must be equal. A query takes one, or a list:

```python
zone = bw.Join(zones, on=("pickup_location_id", "zone_id"), where=col("borough") != "EWR")
kind = bw.Join(payments, on=("payment_type", "name"), how="left")

f.query([bw.count(), bw.sum(col("fare_amount") * kind["factor"])], group_by=[zone["borough"], kind["group"]], join=[zone, kind])
```

A table can also be joined to a joined one. Here the trips have a zone, and the zone has a borough:

```python
borough = bw.Join(boroughs, on=("borough", "name"), where=col("people") > 1_000_000)
zone = bw.Join(zones, on=("pickup_location_id", "zone_id"), join=borough)

f.query(bw.count(), group_by=borough["name"], join=zone)
```

Several columns that must all be equal are a list of pairs. A name alone stands for a column that both files have. `where` of the query can use columns of all tables:

```python
price = bw.Join(prices, on=["day", ("payment_type", "name")])         # day = day and payment_type = name

f.query(bw.count(), where=(col("fare_amount") > price["limit"]) | (price["group"] == "card"), join=price)
```

| `how` | What it does |
|---|---|
| `"inner"` | Each row is paired with every row of `file` that has the same key. Rows without a match go. This is the default |
| `"left"` | The same, but rows without a match stay, once. The columns of `file` are null for them |
| `"semi"` | A row stays when it has a match, and is not repeated for several ones |
| `"anti"` | A row stays when it has no match |
| `"not in"` | The same as SQL has it for `NOT IN (SELECT …)`: no row stays when `file` has a null in this column, and a row with a null goes, unless `file` has no rows |

- `zone["borough"]` is a column of the joined file, for `group_by`, aggregates and calculated values. `bw.dim("borough")` is shorter, and works when only one of the joined files has a column of this name. The columns of `"semi"`, `"anti"` and `"not in"` cannot be used.
- `where` of the `Join` tests rows of the joined file before the join, with `col`. `where` of the query is tested after the join, with `zone["borough"] == "Queens"` for a joined file. For `"inner"` both give the same. For `"left"`, the first one leaves trips without a zone, with nulls, and the second one removes them. barrow tests each part of the `where` as early as it can, so neither is slower.
- The order of the pairs in a list does not matter. They become one key. A tuple is one pair, and a list is several: `on=("a", "b")` is `a = b`, and `on=["a", "b"]` is `a = a and b = b`.
- With several pairs, text is possible only for `"inner"`, and not in a table that is joined to one with another `how`. The same holds for numbers that are so far apart that all pairs together need more than 62 bits. `"not in"` takes one pair.
- What is joined to a joined table comes first. With `bw.Join(zones, …, how="left", join=borough)`, a zone without a borough is no match, and its trips stay with nulls.
- A null is equal to nothing, not even to another null.
- The keys may be integers of any two types, two booleans, decimals with equally many digits behind the point, text or binary, or two times of the same type and unit. An integer also goes with a decimal that has no digits behind the point. Both times have a time zone or none has. Which zone does not matter: it changes how a time is shown, not when it is. All other pairs raise `BarrowError`, floats too.
- **Query the largest file, and join the smaller ones to it.** Its rows are read one after the other. Of the others, the keys and the columns that the query uses stay in memory, for the rows that pass `where`. When few rows of the queried file can count, only rows that can have a match are kept.
- Each `Join` stands for one use of a table. To join the zones twice, for the start and the end of a trip, make two.
- A table that is joined to a joined table is merged into it. When its rows make the other one much longer, by several matches for each, this can need too much memory. Above 256 MB barrow raises `BarrowError`. Then query that table, and join the others to it.

## Tables in memory

`bw.in_memory(data)` makes a `File` without a file. It takes what `write_table` takes. The result can do what other files can: queries, scans, `take`, joins, and a place in `bw.sql`. So the result of one query can be a table of the next one. How many trips of each city had its highest fare?

```python
best = bw.Join(bw.in_memory(f.query(bw.max("fare"), group_by="city")), "city")
f.query(bw.count(), col("fare") == best["max_fare"], group_by="city", join=best)
```

- The values are stored as they are, without any encoding. So a table takes the memory of its columns, and is made quickly: 150,000 rows with two columns take 0.4 ms. A filter on it is slower than on a file with encodings.
- The memory is free when the `File` is closed or nobody has it any more. Results that came from it stay valid.
- To keep the table, write it: `bw.write_table(t.scan(), "best.brw")`. `append_table` needs a file on the disk.
- `pickle` copies all rows, because there is no path that another process could open.

## Constants

A constant is converted to the type of the column, and the meaning of the comparison stays the same. Example: `col("n") > 2.5` on an integer column becomes `n >= 3`, and `col("n") == 2.5` finds no rows.

- Integers outside the range of the column work: `col("small") < 10**30` is true for every value that is not null.
- `datetime`, `date`, `time`, `timedelta` and their numpy forms go with temporal columns. A `datetime` with microseconds on a column of seconds is handled like 2.5 above.
- A `datetime` with a time zone needs a column with one, and one without needs a column without. A mix raises `ValueError`.
- A float32 column is compared by its exact value, so `col("f32") == 0.1` finds nothing, and `col("f32") == np.float32(0.1)` does.
- What cannot be converted exactly raises an error. Examples: `Decimal("0.1")` on a float column, and the float `0.1` on a [decimal](#decimals) column.

## Strings

`scan(..., strings=...)`, `take(..., strings=...)` and `top(..., strings=...)` choose how text columns are handed over.

| `strings` | Arrow type | |
| --- | --- | --- |
| `"view"` | `string_view` | mostly the fastest, and the default when polars, DuckDB or pyarrow read a scan |
| `"utf8"` | `string` | the default of `to_arrow()`, `take()` and `top()`, because pyarrow 27 cannot sort or filter views |
| `"dict"` | `dictionary<uint32, string>` | each batch has a dictionary of its own |
| `"auto"` | either | `"dict"` for columns that take at most 2 bytes for each row, in the whole table and in every row group, and at most 4 MB in each row group, `"view"` for the others. A row group that is much smaller than the largest one counts only in the sum. `bw.dataset` uses it |

Results of `query` have `string` columns.

A `string` column holds at most 2 GB in one batch. For a row group with more text, use `"view"`.

## Long text

`write_table(..., text=...)` chooses where long strings are compressed with zstd. This makes them smaller than the usual encoding, FSST, and takes 2 to 4 times as long to decompress. By default, zstd is not used. With `"auto"` and `"small"`, the writer decides for each column and row group.

| `text` | zstd is used | ClickBench, 2 files |
| --- | --- | --- |
| `"fast"`, the default | never | 231 MB |
| `"auto"` | for the entries of a dictionary, where it saves 15% or more of their text compared with FSST: addresses, page titles | 203 MB |
| `"small"` | wherever the strings take 10% less, and at a higher level: also strings that do not repeat, such as sentences, log lines and JSON | 153 MB |

A query needs the entries of a dictionary all together. It often needs only a few of the strings that are not in a dictionary. FSST opens single strings, and zstd opens 256 KB or more at once. So `"auto"` leaves such strings to FSST.

Times in ms for the column `URL` of ClickBench, 1 thread / 8 threads, files in memory (M1 Pro):

| | `"fast"` | `"auto"` | `"small"` |
| --- | --- | --- | --- |
| `count` with `contains`, new `File` | 37 / 9.6 | 49 / 9.4 | 53 / 9.2 |
| the same again with this `File` | 16 / 8.0 | 16 / 8.1 | 5.1 / 1.4 |
| scan | 56 / 13 | 68 / 14 | 71 / 14 |

- With `"small"`, a `File` keeps the text that it decompressed, at most 256 MB of it. So later queries are faster.
- With `"small"`, single rows of long text take longer. Example: 100 random documents of 6 KB take 23 ms on one thread, and 4 ms with the other two.
- ClickBench takes 1.9 times as long to write with `"small"` as with `"fast"` on 1 thread, and 2.4 times on 8. `"auto"` takes about as long as `"fast"`.
- Columns without text are the same in all three. Text with few different short values is the same or nearly so. Short strings with many different values, such as names, also get zstd with `"small"`, and can take half the space. `disable=["zstd"]` does the same as `"fast"`.
- A file with zstd needs a version of barrow that knows it. An older one raises an error that names the version of the file. Files without zstd are the same as before.

### A setting for each column

`text` also takes a dict from names of columns to settings. The name `"*"` stands for all columns that the dict does not name. Without `"*"`, these are `"fast"`.

```python
bw.write_table(t, "hits.brw", text={"Referer": "small", "OriginalURL": "small"})
bw.write_table(t, "hits.brw", text={"URL": "fast", "*": "small"})                    # "*": all that are not named
```

Use `"small"` for long text that queries rarely read, and `"fast"` for text that they filter, group by, or fetch in single rows. Example: with the first line, ClickBench has 185 MB and not 231. Of its 43 queries, only Q23, Q28 and Q39 read one of these two columns. Every other column has the same bytes as with `"fast"`.

`File.sizes()` shows which columns are large. A file can be written again with other settings, without the source:

```python
with bw.open("default.brw") as f:              # written without `text`
    sizes = f.sizes()
    print(sorted(sizes, key=sizes.get, reverse=True)[:3])        # ['URL', 'Referer', 'OriginalURL']
    bw.write_table(f.scan(), "smaller.brw", text={"Referer": "small", "OriginalURL": "small"})
```

- The new file does not take over the settings of the old one. A column that is not named is `"fast"` again.
- A name that is not in the table, or whose columns have no text, raises `ValueError`. So a typing error does not pass in silence. `"*"` may also stand for columns without text. They are the same with every setting.
- Several columns may have the same name. Then the setting holds for all of them that have text.
- A column that is itself called `*` cannot be named. It gets the setting of `"*"`.

## Files

- A new file appears under its name only when it is complete. Until then it has another name that ends in `.tmp`, or is in a folder with such a name. Two calls of `write_table` may write the same path at once, and the last one to finish wins. For `append_table` see "Adding rows to a file".
- The data is not forced to the disk (`fsync`). After a loss of power, a file written shortly before may be damaged. Reading it gives an error then.
- Names of columns may be empty, and several columns may have the same one. A name with a zero byte raises `ValueError`.

## Damaged files

A file has a checksum for each column chunk, which is one column in one row group, and one for the footer with the schema and the zone maps.

- `bw.open` checks the footer, and raises `BarrowError` when it is damaged.
- Each chunk is checked before any of its values is used. This holds for `scan`, `take`, `query`, joins, `describe`, `scan_polars` and what other libraries read from a scan. The error names the file, the column and the row group. Example: `trips.brw: column 1 'fare', row group 2: the bytes do not match their checksum`. Both numbers count from 0, and the first one tells columns with the same name apart. Only the end of a very long path is shown.
- A stream gives the batches before the damaged row group, and then the error. polars, DuckDB and pyarrow raise it as an error of their own.
- Chunks that a query does not need are not checked. Example: when the zone maps rule out a row group, damage in it changes nothing.
- `f.verify()` checks all of the file as it is now, also the bytes that no checksum covers. The error names the first damaged chunk and says how many there are.

`bw.open(path, verify=False)` does not check the chunks. Damage may then give a wrong result and no error. The footer is still checked. For polars, give the open file to `scan_polars`.

**What it costs.** One thread checks about 17 GB of the file in a second. Each open file pays once for each chunk, and not again before `f.drop_cache()`: repeated scans with the same `f` take the same time as without the check. This is the time with the check, divided by the time without, for a new file handle, one thread, and files in memory. The first computer is an Apple M1 Pro, the second an x86-64 desktop with Linux:

| | M1 Pro | x86-64 |
| --- | --- | --- |
| 22 ClickBench queries | 1.00 to 1.12 | 0.99 to 1.14 |
| 7 queries on taxi data | 1.04 to 1.52 | 1.04 to 1.72 |
| 4 queries on sensor data | 1.15 to 1.91 | 1.13 to 2.06 |
| 9 queries written to hurt barrow | 1.00 to 1.36 | 1.01 to 1.35 |
| scan of all columns: ClickBench, taxi, sensors | 1.01, 1.05, 1.25 | 1.07, 1.03, 1.29 |
| `take` of 1 to 10,000 rows of 4 columns | 1.03 to 1.76 | 1.11 to 6.9 |

On 8 threads these queries take at most about 1.2 times as long on the M1, and 1.5 times on the x86-64 computer.

The check reads whole chunks. So it costs most where a call needs few bytes of large chunks, or hands out the bytes of the file as they are. That is so for numbers that do not compress, and for large row groups. On the M1, such calls take up to 3.3 times as long. On the x86-64 computer they are much faster without the check, and take up to 24 times as long with it. Examples with one thread, in ms without and with the check:

| | M1 Pro | x86-64 |
| --- | --- | --- |
| scan of a column of 8 million random floats | 1.7, 5.5 | 0.25, 4.6 |
| the same, and pyarrow adds them up | 4.0, 7.8 | 3.5, 7.6 |
| `take` of 100 rows spread over that column | 1.8, 5.8 | 0.41, 4.8 |
| count of the nulls among 4 million random floats | 1.0, 3.1 | 0.09, 2.3 |
| `take` of 1 random float from a row group of 1 million rows | 0.3, 0.8 | 0.03, 0.44 |
| `take` of 1 row of all 10,000 columns of a table | 34, 83 | 31, 87 |

More threads help when there are several chunks, because one thread checks a whole chunk. The fifth example takes as long on 8 threads.

For a file that is not in memory the difference is mostly small, because barrow asks the system for whole chunks in both cases. The largest was again the scan of the random floats: 26 and 31 ms on the M1, 20 and 49 ms on the x86-64 computer.

**What is not noticed.** The file is mapped into memory, and each part of it is checked once. So a change to the file while it is open can give a wrong result and no error:

- in a chunk, after the chunk was checked;
- in the footer, at any time after `bw.open`. Example: with another zone maximum, a filter skips a row group that has matching rows. `f.drop_cache()` does not help here.

`f.verify()` finds such a change, and so does a new file handle. When another program cuts the file while it is open, the process ends with a signal (`SIGBUS`).

## Threads and memory

- `threads=0`, the default, takes all performance cores on macOS, and elsewhere all processors that the system shows. A query never uses more threads than that.
- Threads share row groups, and those without one help inside of others. So a file with a single row group gains, too. Only sums of floats are added by one thread for each row group, so that no result depends on `threads`.
- A `File` may be used by several Python threads at once. `last_stats` then belongs to the query that ended last.
- A `File` keeps the chunks that `query`, `top`, `take` and filters opened, with their dictionaries decompressed. So later queries on the same columns are faster. This memory may be several times the size of these chunks in the file. It has a limit only for rows of long text that are compressed with zstd: a `File` keeps 256 MB of their text, and decompresses the rest again for each query. Example: the queries of `bench/queries.py` leave 0.45 GB for three files of 0.48 GB with `text="auto"`, and up to twice as much with the default. `f.drop_cache()` or `f.close()` gives it back. While a stream, or a result of `scan` or `take`, is alive, `f.drop_cache()` keeps the memory, and the next call after that frees it. Until then, dropped text counts for the 256 MB, so less of other text is kept.
- A scan does not keep what it reads, except for the columns of its filter. So a loop over a large file needs little memory.
- Results and streams stay valid after `f.drop_cache()` and `f.close()`.
- After a `fork`, the child can use the same `File`, also when threads of the parent were reading.
- When there is no memory left, most calls raise `BarrowError`. Reading compressed strings is the exception: it ends the process with a message.

## Scans in polars and DuckDB

- `scan_polars` reads only the columns that a query needs. It passes on the parts of a filter that compare one column with constants, and polars does the rest. Example: of `(pl.col("a") > 5) & (pl.col("b") > pl.col("c"))`, barrow does the first part.
- A filter with a Python function, such as `map_elements`, needs the package `cloudpickle`. polars asks for it, for every reader of this kind.
- NaN is the largest number in polars, so `x > 5` is true for it there. When a column has a NaN, `>` and `>=` on it are left to polars, and the result is the same.
- DuckDB reads a scan as a stream, and asks for it several times to learn its schema. It does not pass its filters on to a scan, so put them into `scan`, or use `bw.dataset`.
