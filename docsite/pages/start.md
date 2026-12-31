<p class="lede">This page takes about a quarter of an hour. You build barrow, write a table with a million rows, look at what became of it, and ask it questions: in Python, in SQL and with polars. At the end you try it on a Parquet file of your own.</p>

## What you need

- A Mac with an ARM processor (M1 or later), or Linux on x86-64.
- GCC or Clang, `make` and `git`.
- Python 3.11 or newer, because the present pyarrow and DuckDB need it. barrow was tested with Python [[ data.run.machine.versions.python ]], pyarrow [[ data.run.machine.versions.pyarrow ]] and DuckDB [[ data.run.machine.versions.duckdb ]].
- `pyarrow` and `numpy`. DuckDB and polars are optional. This page uses both.

There is no `pip` package. You build the C library and tell Python where barrow is:

```bash
git clone [[ site.repo ]]
cd barrow
make -j8
python3 -m venv .venv
. .venv/bin/activate
pip install pyarrow numpy duckdb polars
export PYTHONPATH="$PWD/python"
python -c "import barrow"
```

No output from the last line means that it works. If Python cannot find the library, the error names the folder where it looked. `PYTHONPATH` lasts until you close the terminal. You need no other library. The one that barrow borrows, the compressor zstd, is part of its source code.

`make test` runs the tests. It takes Python from `.venv`, and needs `pytest` and `hypothesis` there as well.

## Write a file

Here is a table of made-up taxi trips. It is large enough to be interesting, and every run makes the same one:

```python
import numpy as np
import pyarrow as pa
import barrow as bw

n = 1_000_000
rng = np.random.default_rng(1)
distance = rng.gamma(2, 1.6, n).round(1)
names = ("Station", "Bridge", "Church", "Park", "Mill", "Garden")
kinds = ("Road", "Street", "Lane")
streets = [f"{name} {kind}" for name in names for kind in kinds]
seconds = np.sort(rng.integers(0, 90 * 86_400, n)).astype("timedelta64[s]")

trips = pa.table({
    "pickup": np.datetime64("2024-01-01") + seconds,
    "zone": rng.integers(1, 41, n),
    "distance": distance,
    "passengers": rng.choice([1, 2, 3, 4], n, p=[.75, .15, .06, .04]),
    "payment": rng.choice(["card", "cash", "free"], n, p=[.70, .28, .02]),
    "fare": (3 + 2.5 * distance).round(2),
    "address": [f"{number} {streets[k]}" for number, k in
                zip(rng.integers(1, 999, n), rng.integers(0, len(streets), n))],
})

bw.write_table(trips, "trips.brw")
```

You do not say how to store a column. The writer tries out what suits it ([chapter 5](/report/choosing/)). The table takes 67 MB in memory, and the file 6.2 MB.

`write_table` takes anything that can hand over its data as Arrow, a common way to lay out tables in memory ([chapter 10](/report/sql/#a-table-that-two-programs-can-read)):

| You have | Write it with |
|---|---|
| A pyarrow table | `bw.write_table(table, "x.brw")` |
| A DataFrame of pandas or polars | `bw.write_table(df, "x.brw")` |
| The result of a DuckDB query | `bw.write_table(duckdb.sql("select ..."), "x.brw")` |
| A Parquet file | `bw.write_table(pq.read_table("x.parquet"), "x.brw")` |

A Parquet file that is larger than your memory can go through in pieces. barrow writes each group of rows as it arrives:

```python
import pyarrow.parquet as pq

pq.write_table(trips, "trips.parquet", compression="zstd")   # your large file

big = pq.ParquetFile("trips.parquet")
pieces = pa.RecordBatchReader.from_batches(big.schema_arrow, big.iter_batches())
bw.write_table(pieces, "copy.brw")
```

A file appears under its name only when it is complete. If something goes wrong on the way, the old file is still there.

## Look inside

```python
f = bw.open("trips.brw")
f
```

```text
<barrow.File 'trips.brw': 1,000,000 rows, 7 columns, 8 row groups>
```

A **row group** is a slice of the table, normally 131,072 rows, with all its columns ([chapter 2](/report/file/)). `f.schema` has the names and types. `f.sizes()` says how many bytes each column takes, and that is often a surprise:

```python
f.sizes()
```

```text
{'pickup': 758120, 'zone': 751640, 'distance': 994440, 'passengers': 251544,
 'payment': 252400, 'fare': 938976, 'address': 2246280}
```

A payment type takes 4 bytes or more as text. Here, a million of them take 252,400 bytes, or about 2 bits each. `f.describe` tells how, with one line for each row group. These are the first ones:

```python
for name in ("payment", "pickup", "address"):
    print(name, f.describe(name)[0])
```

```text
payment dict[3](bitpack<for:2.0>, str(raw8))
pickup bitpack<delta:6.0+patches>
address dict[17956](bitpack<for:15.0>, front fsst(bitpack<delta:1.0>))
```

Read it from the outside to the inside:

- `payment` is a **dictionary** with 3 entries. A row is only the number of its entry, and is packed into 2 bits. The entries are plain text.
- `pickup` is sorted, so the writer keeps the **differences** between neighbours, in 6 bits. The few that are too large for that are *patches*, which are stored on the side.
- `address` has 17,956 different texts in this row group. A row is a number of 15 bits. The texts themselves are sorted, equal beginnings are stored once (*front*), and frequent pieces of text become one byte (*fsst*).

[Chapter 3](/report/numbers/) explains the numbers, and [chapter 4](/report/strings/) the text.

## Ask questions

`f.query` computes counts, sums, minima, maxima and averages. The result is a pyarrow table. Start with the whole file:

```python
from barrow import col

f.query([bw.count(), bw.avg("fare")]).to_pylist()
```

```text
[{'count': 1000000, 'avg_fare': 10.99502725}]
```

**Filter.** `where` takes conditions on columns. Join them with `&` for *and* and `|` for *or*, turn one round with `~`, and put each one in parentheses:

```python
f.query([bw.count(), bw.avg("fare")],
        where=(col("distance") > 10) & (col("payment") == "cash")).to_pylist()
```

```text
[{'count': 3792, 'avg_fare': 32.69969672995781}]
```

Trips that are very short or paid in cash, but not those with four passengers:

```python
short_or_cash = (col("distance") < 1) | (col("payment") == "cash")
f.query(bw.count(), where=short_or_cash & ~(col("passengers") == 4)).to_pylist()
```

```text
[{'count': 351043}]
```

**Group.** One result for each payment type. polars prints it more nicely:

```python
import polars as pl

pl.DataFrame(f.query([bw.count(), bw.avg("fare")],
                     where=col("distance") > 10, group_by=["payment"]))
```

```text
shape: (3, 3)
┌─────────┬───────┬───────────┐
│ payment ┆ count ┆ avg_fare  │
│ ---     ┆ ---   ┆ ---       │
│ str     ┆ i64   ┆ f64       │
╞═════════╪═══════╪═══════════╡
│ card    ┆ 9517  ┆ 32.631002 │
│ cash    ┆ 3792  ┆ 32.699697 │
│ free    ┆ 278   ┆ 32.564748 │
└─────────┴───────┴───────────┘
```

**Calculate, order, limit.** An aggregate can have an expression in it, and `alias` gives it a name. Which three zones have the highest fare per mile, for addresses with "Bridge" in them?

```python
pl.DataFrame(f.query(
    [bw.count(), bw.avg(col("fare") / col("distance")).alias("per_mile")],
    where=(col("distance") > 0) & col("address").contains("Bridge"),
    group_by=["zone"], order_by="per_mile", descending=True, limit=3))
```

```text
shape: (3, 3)
┌──────┬───────┬──────────┐
│ zone ┆ count ┆ per_mile │
│ ---  ┆ ---   ┆ ---      │
│ i64  ┆ i64   ┆ f64      │
╞══════╪═══════╪══════════╡
│ 26   ┆ 4259  ┆ 4.391424 │
│ 34   ┆ 4144  ┆ 4.374732 │
│ 17   ┆ 4044  ┆ 4.365985 │
└──────┴───────┴──────────┘
```

**Group by a value that is not in the file.** barrow calculates the month of each trip, and whether more than two people were in the car:

```python
pl.DataFrame(f.query(
    [bw.count(), bw.avg("fare")],
    group_by=[col("pickup").trunc("month").alias("month"),
              (col("passengers") > 2).alias("group")]))
```

```text
shape: (6, 4)
┌─────────────────────┬───────┬────────┬───────────┐
│ month               ┆ group ┆ count  ┆ avg_fare  │
│ ---                 ┆ ---   ┆ ---    ┆ ---       │
│ datetime[ms]        ┆ bool  ┆ i64    ┆ f64       │
╞═════════════════════╪═══════╪════════╪═══════════╡
│ 2024-01-01 00:00:00 ┆ false ┆ 310440 ┆ 10.983808 │
│ 2024-01-01 00:00:00 ┆ true  ┆ 34646  ┆ 10.969239 │
│ 2024-02-01 00:00:00 ┆ false ┆ 289743 ┆ 10.999487 │
│ 2024-02-01 00:00:00 ┆ true  ┆ 32232  ┆ 10.996153 │
│ 2024-03-01 00:00:00 ┆ false ┆ 299533 ┆ 11.006917 │
│ 2024-03-01 00:00:00 ┆ true  ┆ 33406  ┆ 10.979652 │
└─────────────────────┴───────┴────────┴───────────┘
```

There are more of these, such as `.hour()`, `.length()` for a text, `x // 10`, and `when(condition, value).otherwise(other)`. The [Python reference](/api/#calculated-values) lists them.

**Join.** A second file says in which area each zone is. `on` names the two columns that must be equal: `zone` of the trips and `id` of the zones. `bw.dim` names a column of the second file, and the `where` of the join filters that file:

```python
areas = [("north", "south", "centre")[zone % 3] for zone in range(1, 40)]
areas.append("airport")
bw.write_table(pa.table({"id": range(1, 41), "area": areas}), "zones.brw")
zones = bw.open("zones.brw")

no_airport = bw.Join(zones, on=("zone", "id"), where=col("area") != "airport")
f.query(bw.count(), group_by=[bw.dim("area")], join=no_airport).to_pylist()
```

```text
[{'area': 'centre', 'count': 325187},
 {'area': 'north', 'count': 324984},
 {'area': 'south', 'count': 324749}]
```

There can be several joins, in a list, and a joined file can have joins of its own. `how="left"` keeps the rows without a match. In SQL you write the same as always, and barrow reads the largest file row by row:

```python
bw.sql("""
    select z.area, count(*) as trips
    from 'trips.brw' t left join 'zones.brw' z on t.zone = z.id and z.area <> 'airport'
    group by z.area order by trips desc
""").to_pylist()
```

```text
[{'area': 'centre', 'trips': 325187},
 {'area': 'north', 'trips': 324984},
 {'area': 'south', 'trips': 324749},
 {'area': None, 'trips': 25080}]
```

**How much work was it?** `f.last_stats` knows:

```python
import datetime as dt

f.query(bw.max("distance"), where=col("pickup") >= dt.datetime(2024, 3, 20))
f.last_stats
```

```text
Stats(rows_scanned=213568, rows_passed=122255,
      rgs_total=8, rgs_pruned=6, bytes_touched=230320)
```

The trips are sorted by time, and the file knows the first and the last time of each row group. So 6 of 8 row groups were never read: `rgs` stands for row groups, and *pruned* for left out ([chapter 6](/report/filters/)). If you often filter by one column, sort the table by it before you write it.

## Get rows

When you want rows and not sums, there are two ways. `f.scan` finds them by a condition:

```python
s = f.scan(["pickup", "fare", "address"], where=col("distance") > 26)
s.to_arrow()          # a pyarrow table
pl.DataFrame(s)       # or a polars one
```

Without `to_arrow`, nothing is read yet: `s` is a recipe, and the program that takes it gets one row group after another. So a scan can be larger than memory.

`f.take` gets rows by their number, in the order that you ask for. Numbers start at 0:

```python
f.take([999_999, 0, 500_000], ["pickup", "address"]).to_pylist()
```

```text
[{'pickup': datetime.datetime(2024, 3, 30, 23, 59, 43),
  'address': '663 Garden Lane'},
 {'pickup': datetime.datetime(2024, 1, 1, 0, 0, 3),
  'address': '624 Church Road'},
 {'pickup': datetime.datetime(2024, 2, 14, 22, 39, 5),
  'address': '906 Church Street'}]
```

It decodes only these rows, or a little around them ([chapter 9](/report/rows/)).

## The same in SQL and polars

If you know SQL, you need none of the functions above. `bw.sql` takes any `select`, with the name of the file as a table:

```python
bw.sql("""
    select payment, count(*) as trips, avg(fare) as avg_fare
    from 'trips.brw'
    where distance > 10
    group by payment
""")
```

DuckDB reads the text, and barrow's engine answers the query when it can. This one it can. It has no `median`, so DuckDB answers a query with one, over the same file:

```python
query = """
    select payment, count(distinct address) as addresses,
           median(fare) as median_fare
    from trips
    where distance < 1 or passengers = 4
    group by payment
    having count(*) > 5000
    order by payment
"""
pl.DataFrame(bw.sql(query, trips="trips.brw"))
```

```text
shape: (2, 3)
┌─────────┬───────────┬─────────────┐
│ payment ┆ addresses ┆ median_fare │
│ ---     ┆ ---       ┆ ---         │
│ str     ┆ i64       ┆ f64         │
╞═════════╪═══════════╪═════════════╡
│ card    ┆ 17919     ┆ 4.75        │
│ cash    ┆ 16366     ┆ 4.75        │
└─────────┴───────────┴─────────────┘
```

The result is the same, whoever answers. `bw.explain` tells who it is, and what kept barrow from it:

```python
bw.explain(query, trips="trips.brw")
```

```text
DuckDB answers it. barrow does not do this: the aggregate median.
```

If you work with DuckDB anyway, a file can be a table on your own connection, next to the others there. DuckDB finds the Python variable `trips` by itself:

```python
import duckdb

trips = bw.dataset("trips.brw")
duckdb.sql("select payment, count(*) from trips group by payment")
```

polars gets a *lazy frame*: a query that runs only when you call `collect`. Its simple filters go to barrow, too:

```python
(bw.scan_polars("trips.brw")
   .filter(pl.col("payment") == "cash", pl.col("fare") > 4 * pl.col("distance"))
   .group_by("passengers").agg(pl.col("fare").median())
   .sort("passengers")
   .collect())
```

[Chapter 10](/report/sql/) shows who does what.

## More files, and more rows

Data often arrives in portions. There are two ways to add one. The first is one more file. Here are the trips in one file for each month, and then all of them as one table:

```python
import datetime as dt
import os

os.makedirs("logs", exist_ok=True)
starts = [dt.datetime(2024, month, 1) for month in (1, 2, 3, 4)]
for first, end in zip(starts, starts[1:]):
    month = f.scan(where=(col("pickup") >= first) & (col("pickup") < end))
    bw.write_table(month, f"logs/{first:%Y-%m}.brw")

logs = bw.open("logs/*.brw")
logs
```

```text
<barrow.File 'logs/*.brw': 3 files, 1,000,000 rows,
 7 columns, 9 row groups>
```

A pattern stands for all files that match, sorted by their names. Everything on this page works on such a table. SQL takes a pattern in place of a file:

```python
bw.sql("""
    select count(*) as trips from 'logs/*.brw'
    where pickup >= '2024-03-20'
""").to_pylist()
```

```text
[{'trips': 122255}]
```

barrow does not read the trips of January and February for this. The latest `pickup` in each of these files is too early. All files must have the same columns, with the same names, order and types.

The second way is to add rows to a file:

```python
bw.append_table(f.take(range(1000)), "logs/2024-03.brw")
logs.num_rows, bw.open("logs/*.brw").num_rows
```

```text
(1000000, 1001000)
```

A table that is open keeps the rows that it had. Open it again to see the new ones. `append_table` writes only the last row group again. So the time does not grow with the file, on a disk where two files can share their bytes ([chapter 2](/report/file/#more-rows)). Here it is about 10 milliseconds. When you have only a few rows at a time, collect some first, or give each portion a file of its own.

## Which one to use

| If you want to ... | use ... |
|---|---|
| count, count different values, add up or average, by group, with simple conditions | `f.query`. It is the fastest way |
| ask the same in SQL, or use `having`, `median`, windows, or any other SQL | `bw.sql`. It takes about a millisecond more than `f.query` where barrow answers, because DuckDB reads the text first |
| ask many files at once | a pattern: `bw.open("logs/*.brw")`, and `from 'logs/*.brw'` in SQL |
| join files | `bw.sql`, or `f.query` with `bw.Join`. Each join compares one pair of columns |
| use a file next to other tables in DuckDB | `bw.dataset` on your connection. Joins can be [very slow](/report/sql/#joins-or-what-happens-when-nobody-knows-the-size) there |
| work with polars expressions | `bw.scan_polars` |
| hand many rows to another program | `f.scan(columns, where=...)` |
| get the ten largest, or the last ones before a certain time | `f.top(10, col("fare").desc(), columns, where)` |
| get a few rows by their number | `f.take(rows, columns)` |
| see what a file is made of | `f.schema`, `f.sizes()`, `f.describe(column)` |
| check that a file is undamaged | `f.verify()` |

## Options that matter

Most of the time you need none of them.

| Option | What it does | Advice |
|---|---|---|
| `write_table(text="fast")` | The default. Long text gets FSST, and any single row is quick to read | Keep it, unless the file is too large |
| `text="auto"` | Dictionaries of long text are also compressed with zstd, where that saves much | For columns with long texts that repeat, such as web addresses |
| `text="small"` | zstd wherever it makes long text at least 10% smaller | For logs, comments, JSON. Smallest file, slowest to write, and single rows of long text take longer |
| `text={"note": "small"}` | A setting for each column. The others are `"fast"`, or what `"*"` says | For a large file with long text that your queries rarely read |
| `write_table(rg_rows=131072)` | Rows in a row group, a multiple of 1,024 | Keep it |
| `threads=0` | For writing, `scan`, `take` and `query`: 0 takes all processors, on a Mac all performance cores | `threads=1` leaves the others to other programs |
| `open(verify=True)` | Compares the checksum of each piece of the file when it is used first | Keep it. Without, damage can give a wrong answer and no error ([chapter 11](/report/trust/)) |

The [reference](/api/#long-text) has sizes and times for the three settings of `text`.

## Try your own Parquet file

Put your file, your columns and your question into this:

```python
import os
from timeit import repeat

mine, copy = "trips.parquet", "copy.brw"
bw.write_table(pq.read_table(mine), copy)

for path, sql in {mine: duckdb.sql, copy: bw.sql}.items():
    query = f"select payment, avg(fare) from '{path}' group by payment"
    best = min(repeat(lambda: pa.table(sql(query)), number=1, repeat=9))
    print(f"{path}: {os.path.getsize(path) / 1e6:.1f} MB, {best * 1000:.1f} ms")
```

```text
trips.parquet: 7.0 MB, 9.2 ms
copy.brw: 6.2 MB, 1.2 ms
```

The same SQL runs on both files, in DuckDB on the first and in barrow on the second. The times change a little from run to run. Do not expect the same gap from your data. This table is small, regular and in memory. Over the 43 queries of ClickBench, a public benchmark on the log of a web site, SQL on the barrow file was [[ data.sql.clickbench_t1_own.parquet.mean | x ]] as fast as DuckDB on Parquet, as a mean on one thread. Not every query was faster. Long text can make the file larger than Parquet, and then `text="small"` is worth a try. [Results](/report/results/) has the whole picture.

## Good to know

**Some types are refused.** Lists, structs, half floats and binary of a fixed length raise a `BarrowError` that names the column. Integers, floats, decimals, booleans, text, binary, dates, times, timestamps and durations work. A column of categories comes back as plain text.

**Some questions are refused.** `f.query` has no `having` and no `offset`, and it cannot compare two columns. If you write `and` for `&` or `or` for `|`, you get an error and not half of your filter. SQL is the way around all of these.

**Money is exact.** A column of decimals stays exact, and so do its sums. Compare it with `Decimal("19.99")` and not with the float `19.99`, which is a slightly smaller number. barrow raises an error for such a float. [More about decimals](/api/#decimals).

**Nulls** never pass a condition, `!=` included. Only `is_null()` finds them. In a result they come last, in both directions.

**NaN**, "not a number", is what 0/0 gives for floats. It is a value and not a null, so one NaN makes a sum NaN. `f.query` does not count it as greater than 5, and DuckDB does ([why](/report/sql/#the-same-word-with-another-meaning)).

**An open file keeps memory.** `query`, `take` and filters keep what they have opened, so that the next query on these columns is faster. That can be several times the size of these parts in the file. `f.drop_cache()` gives it back, and so does `f.close()`. A `with` block closes the file for you: `with bw.open("trips.brw") as f:`.

**A damaged file raises an error** as soon as you use the damaged part, and the error says where it is. Other columns still work:

```text
BarrowError: bad.brw: column 6 'address', row group 3:
the bytes do not match their checksum
```

**Rows cannot be changed or deleted.** To correct a value, write a new file. To add rows, use `bw.append_table`.

## What it is for, and what it is not for

barrow is a proof of concept, and a system to learn from. It is good for trying out ideas about storage and queries, and for asking many questions of a table that only grows. It is tested with care ([chapter 11](/report/trust/)). But nothing is released yet, and nobody has promised that a later version will read the files of today.

::: warning Keep your originals
Do not let a barrow file be the only copy of data that you need. It has no transactions, no encryption, and only C and Python can read it. For data that has to last or that others must read, use Parquet. For a database, use a database.
:::

Every function, option and error is in the [Python interface](/api/). If you wonder why a million payment types fit into 252,400 bytes and can be searched there, start with [chapter 1](/report/columns/).
