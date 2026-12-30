[% macro time(query, threads, what) %][[ (data.sql.rows | selectattr("query", "equalto", query) | selectattr("threads", "equalto", threads) | first)[what] | ms ]][% endmacro %]
[% macro score(s) %][[ s.mean | x(2) ]]: [[ s.won ]] faster, [[ s.tied ]] tied, [[ s.lost ]] slower[% endmacro %]
<p class="lede">You have a barrow file, and a question with <code>count(distinct zone)</code> and a <code>median</code> in it. barrow's own queries can do neither. Good SQL engines exist already. So barrow does not try to be one. It lends its rows to a program that knows SQL, and keeps the part of the work that it does well. This chapter shows how two programs share a table without copying it, how a <code>WHERE</code> is divided between them, and what that costs.</p>

This is the goal. The file has a million made-up taxi trips, the ones from [Get started](/start/#write-a-file):

```python
import duckdb
import barrow as bw

trips = bw.dataset("trips.brw")
duckdb.sql("""
    select payment, count(distinct zone) as zones, median(fare) as fare
    from trips
    where pickup >= '2024-03-20' and (passengers = 4 or payment = 'free')
    group by payment
    order by payment
""")
```

```text
┌─────────┬───────┬────────┐
│ payment │ zones │  fare  │
│ varchar │ int64 │ double │
├─────────┼───────┼────────┤
│ card    │    40 │   9.75 │
│ cash    │    40 │   10.0 │
│ free    │    40 │   9.75 │
└─────────┴───────┴────────┘
```

DuckDB knows nothing about barrow files, and barrow knows nothing about SQL. For this to work, they have to agree on two things: what a column looks like in memory, and who tests which part of the `WHERE`.

## A table that two programs can read

Take four fares: 5, 25, nothing, 9. Every program that holds them in memory has to decide where they lie. pandas may do it in one way, a database in another. When one hands the table to the other, somebody has to walk over all values and write them down again in the other layout. For a large table, this copying can take longer than the question.

**Apache Arrow** ends this with an agreement. It is not a program but a description: a column of 4-byte integers is *one* block of memory with the values one after another, and *one* block with a bit for each row that says whether the row has a value. Such a block is called a **buffer**. Any program can look at them:

```python
import numpy as np
import pyarrow as pa

fares = pa.array([5, 25, None, 9], pa.int32())
valid, values = fares.buffers()
bin(valid[0]), np.frombuffer(values, np.int32)
```

```text
('0b1011', array([ 5, 25,  0,  9], dtype=int32))
```

Read the bits from right to left: row 0 has a value, row 1 has one, row 2 has none, row 3 has one. In the second buffer, the slot of row 2 is there too, and nobody looks at it.

When both programs keep to this, there is nothing to translate. The giver only has to say *where* the two buffers are. For that, Arrow has the **C data interface**, and it is small. For each column, barrow hands over this struct, and another one with the name and the type:

```c
struct ArrowArray {
    int64_t length;                        /* 4 rows */
    int64_t null_count;                    /* 1 of them has no value */
    int64_t n_buffers;                     /* 2: the bits and the values */
    const void **buffers;                  /* where these two are */
    void (*release)(struct ArrowArray *);  /* call this when you are done */
    /* ... and a few more for nested columns and dictionaries */
};
```

<figure class="diagram">
<svg class="dg" style="min-width:600px" viewBox="0 0 720 236" role="img" aria-label="barrow owns two buffers in memory. A small struct points to them. The reader follows the pointers and calls release when it is done.">
<defs>
<marker id="sq-a" viewBox="0 0 8 8" refX="7" refY="4" markerWidth="8" markerHeight="8" orient="auto"><path class="dg-headfill" d="M0 0L8 4L0 8z"/></marker>
<marker id="sq-h" viewBox="0 0 8 8" refX="7" refY="4" markerWidth="8" markerHeight="8" orient="auto"><path class="dg-headfill-hot" d="M0 0L8 4L0 8z"/></marker>
</defs>
<text class="dg-label" x="16" y="22">Memory that barrow owns</text>
<text x="16" y="66">1 bit for each row</text>
<rect class="dg-hotbox" x="16" y="76" width="42" height="28"/><rect class="dg-hotbox" x="58" y="76" width="42" height="28"/><rect class="dg-hotbox" x="100" y="76" width="42" height="28"/><rect class="dg-hotbox" x="142" y="76" width="42" height="28"/>
<text x="37" y="95" text-anchor="middle">1</text><text x="79" y="95" text-anchor="middle">1</text><text x="121" y="95" text-anchor="middle">0</text><text x="163" y="95" text-anchor="middle">1</text>
<text x="16" y="142">4 bytes for each row</text>
<rect class="dg-hotbox" x="16" y="152" width="42" height="28"/><rect class="dg-hotbox" x="58" y="152" width="42" height="28"/><rect class="dg-hotbox" x="100" y="152" width="42" height="28"/><rect class="dg-hotbox" x="142" y="152" width="42" height="28"/>
<text x="37" y="171" text-anchor="middle">5</text><text x="79" y="171" text-anchor="middle">25</text><text x="121" y="171" text-anchor="middle" style="fill:var(--muted)">–</text><text x="163" y="171" text-anchor="middle">9</text>
<text class="dg-label" x="290" y="22">The struct</text>
<rect class="dg-box" x="290" y="36" width="170" height="164" rx="8"/>
<text x="306" y="62">length = 4</text>
<text x="306" y="88">null_count = 1</text>
<text x="306" y="118">buffers[0]</text>
<text x="306" y="146">buffers[1]</text>
<text x="306" y="184" class="dg-hottext" font-weight="650">release()</text>
<path class="dg-arrow" d="M298 114C250 114 240 91 190 91" marker-end="url(#sq-a)"/>
<path class="dg-arrow" d="M298 142C250 142 240 166 190 166" marker-end="url(#sq-a)"/>
<text class="dg-label" x="560" y="22">The reader</text>
<rect class="dg-box" x="560" y="36" width="144" height="164" rx="8"/>
<text x="632" y="84" text-anchor="middle">DuckDB</text><text x="632" y="110" text-anchor="middle">polars</text><text x="632" y="136" text-anchor="middle">pyarrow</text>
<path class="dg-arrow" d="M556 91H466" marker-end="url(#sq-a)"/><text x="511" y="82" text-anchor="middle" font-size="11" style="fill:var(--muted)">follows</text>
<path class="dg-arrow dg-hot" d="M556 180H466" marker-end="url(#sq-h)"/><text x="511" y="170" text-anchor="middle" font-size="11" class="dg-hottext">“I am done”</text>
<text x="360" y="226" text-anchor="middle" font-size="12" style="fill:var(--muted)">Only the struct changes hands. The buffers stay where they are.</text>
</svg>
<figcaption>Handing over a column of four fares. The reader gets a struct of 80 bytes, however long the column is.</figcaption>
</figure>

The function `release` settles the one question that remains: who gives the memory back, and when? The reader cannot, because it does not know how barrow got it. barrow cannot, because it does not know when the reader is finished. So barrow puts a function into the struct, and the reader calls it at the end. It means "I am done". Until then barrow keeps everything that the buffers need, even when you have closed the file.

You can check that nothing is copied. An address is the number of a place in memory. barrow fills a buffer with fares, pyarrow receives it, polars gets it from pyarrow, and both name the same place:

```python
import polars as pl

f = bw.open("trips.brw")
fare = next(iter(f.scan(["fare"]).reader()))["fare"]
in_polars = pl.from_arrow(fare).to_numpy(allow_copy=False)
hex(fare.buffers()[1].address), hex(in_polars.ctypes.data)
```

```text
('0x768d52c040', '0x768d52c040')
```

barrow has to decode the fares once, because its file has them packed ([chapter 3](/report/numbers/)). Even that step falls away when a column of numbers does not compress and is stored as it is. Then the buffer that DuckDB reads *is* the file, mapped into memory ([chapter 2](/report/file/)).

::: aside barrow reads through the same door
The interface works in both directions. `bw.write_table` takes anything that can hand over Arrow data: a pyarrow table, a polars or pandas frame, the result of a DuckDB query. Nothing in the writer is made for one of these programs in particular, apart from pyarrow, which it uses itself.
:::

### A stream: ask for more until there is no more

A file may be larger than memory, so nobody wants the whole table in one struct. Arrow has a second small struct for this, the **stream**. Its main function is `get_next`, and it means "give me the next piece". A piece is a **batch**: a table with some of the rows. barrow answers with one batch for each row group ([chapter 2](/report/file/)) that has rows to give:

```python
[batch.num_rows for batch in f.scan(["fare"]).reader()]
```

```text
[131072, 131072, 131072, 131072, 131072, 131072, 131072, 82496]
```

The reader takes a batch, works on it, calls `release`, and asks again. barrow works ahead a little, by at most two row groups for each thread. So the memory for a scan depends on the size of some row groups and not on the size of the file. An object with a stream in it is all that `f.scan` returns, and that is why polars, DuckDB and pyarrow read it without a line of code for barrow.

### Text: views and dictionaries

Text has no fixed length, so it needs one more idea. Arrow offers several layouts, and barrow chooses between two of them:

| Layout | One row is | Good for |
|---|---|---|
| **String view** | 16 bytes: the length, and either the text itself (up to 12 bytes) or its first 4 bytes and where the whole text is | Addresses, titles: mostly different texts |
| **Dictionary** | A number, and beside the column a list of the different texts | Payment types, cities: few different texts |

[Chapter 4](/report/strings/) explains both. They suit barrow, because a column that is a dictionary in the file can go out as one, and a view can point to text that is there already. For DuckDB, barrow takes the dictionary when a column needs at most 2 bytes for each row in every row group. It knows the sizes from the footer, so this costs nothing. In the trips, `payment` goes out as a dictionary and `address` as views.

That is worth something, because DuckDB can group by the numbers and look at each text once. Grouping 15 million taxi trips by payment type took 129 ms on one thread with dictionaries, and 326 ms without ([decision 63](/decisions/#n63)).

## A scan that knows the question

With `f.scan` *you* say which columns and rows you want, and the other program gets them:

```python
s = f.scan(["fare"], where=bw.col("passengers") == 4)
duckdb.sql("select median(fare) from s")
```

This works with every program that reads Arrow. But if you write the condition in the SQL instead, barrow decodes everything, and DuckDB throws most of it away. It would be better if the other program told barrow what it needs. This is called **pushdown**: a condition moves from the top of a query down to the place where the data is read.

**polars** has a place for that. `bw.scan_polars` gives polars a function, and polars calls it when the query runs. It passes the columns that the query needs, its filter, and a number of rows if there is a `head()`. barrow keeps the parts that compare one column with constants, also when they are joined by "or" and "not", and leaves the rest to polars:

```python
(bw.scan_polars("trips.brw")
   .filter(pl.col("payment") == "cash", pl.col("fare") > 4 * pl.col("distance"))
   .select(pl.len())
   .collect())
```

Here barrow tests `payment == "cash"` on the dictionary codes, and hands out the rows that pass. polars compares the two columns.

**DuckDB** passes columns and filters only to a few classes that it knows, and one of them is the dataset of pyarrow. So `bw.dataset` *is* one, at least to DuckDB: a subclass in which only two things work, the schema and the method `scanner(columns, filter)`. DuckDB finds the variable `trips` that you name in `FROM`, sees a class that it knows, and calls that method. A true extension of DuckDB in C++ would be the clean way, and far more work ([decision 58](/decisions/#n58)).

There is one strict rule in this deal. When DuckDB hands over a condition, it does **not** test it again. A row too many or too few would be a wrong answer, and nobody would notice. So barrow has to test every condition exactly as DuckDB means it, or say that it cannot.

## Who tests what

"Or say that it cannot" needs somebody else who can. That is pyarrow, which understands every condition that DuckDB hands over. So there can be three testers, one after another, and each gets only the rows that the one before let through:

1. **barrow** tests on the encoded data. That is the fast way: whole row groups fall away by their bounds, and the rest is compared in packed form ([chapter 6](/report/filters/)).
2. **pyarrow** is the safety net. It tests on the rows that are left, when there is something in the filter that barrow cannot do. These rows are decoded, but DuckDB has not seen them yet.
3. **DuckDB** tests what it did not hand over, on the decoded columns.

The net is empty most of the time. barrow can do all that DuckDB 2.0 hands over, except conditions that are nested more than 100 deep. But the next version of DuckDB may hand over more, or write it in another way.

<figure class="widget">
<div data-widget="pushdown"></div>
<figcaption>Who tests which part of a <code>WHERE</code>. Pick a condition, and follow the rows from the file to the answer. pyarrow is left out, because it has nothing to do in any of them. Compare <code>distance &lt;= 10</code> with <code>distance &gt; 10</code>, and the <code>LIKE</code> with the entry that follows it. The bars show how many rows are still there. The less barrow hands out, the less work is left for the others. Every entry was run with DuckDB [[ data.run.machine.versions.duckdb ]] on the million made-up trips. A <code>count(*)</code> needs no column, and then DuckDB asks for the first one.</figcaption>
</figure>

The pattern behind it:

| Condition | Who tests it |
|---|---|
| A column compared with a constant, `IN`, `NOT IN`, `IS NULL`, and any of these joined by `AND`, `OR` and `NOT` | barrow |
| `x = 1 OR x = 2` | barrow, as `IN` |
| `AND` and `OR` that are nested more than 100 deep | pyarrow |
| `>`, `>=`, `<>`, `NOT IN` and `BETWEEN` on floats, and an integer compared with `2.5` | DuckDB |
| `LIKE '%a%'`, `LIKE 'a%'`, other functions of a column, two columns compared | DuckDB. Some functions it rewrites as a range, such as `year(pickup) = 2024`, and that goes to barrow |
| An `OR` with one of these in it | DuckDB, the whole `OR` |

After each scan, `trips.last_scan` tells what happened. For the query at the top of this chapter:

```text
ScanInfo(columns=['zone', 'payment', 'fare'], tests=3, rest=None)
```

DuckDB asked for three of the seven columns. barrow tested all three conditions, the date and the two that are joined by `or`. `rest` is what pyarrow has to test, and here it is nothing. If there is a rest, it is the whole filter, also the parts that barrow has tested. That is a little waste. But to take these parts out, barrow would have to build a new expression from the pieces, and one more place for a mistake was not worth it ([decision 60](/decisions/#n60)).

When barrow knows only a part of a filter, it has to be careful in one direction. It may let through too many rows, because pyarrow tests them once more. It must never let through too few. In `a and b`, barrow can leave out a `b` that it does not know, and gets too many rows. In `a or b` it cannot: a row that fails `a` might pass `b`. So it leaves out the whole `or`. A `not` turns too many into too few, so barrow takes it only when it knows everything inside ([decision 96](/decisions/#n96)).

## How to read a filter that nobody shows you

DuckDB hands over the filter as an *expression* of pyarrow. You can print an expression, combine it with others, and let pyarrow run it. But pyarrow has no function that tells you what is *in* it. You hold a sealed box, and need to know if it says "passengers equals 4".

Reading the printed text would mean writing a parser for a format that was made for people. pyarrow can also write expressions in a public format called Substrait, but it refuses to when the table has a column of durations.

The third way is **pickle**, Python's method to turn any object into bytes, so that it can be sent to another process and put together again there. Whatever is needed to rebuild the box must be in these bytes. For an expression, pyarrow writes a tiny Arrow table. Its columns are the constants, in their exact types. Its metadata, a list of pairs of text that Arrow lets you attach to a table, is the expression itself. This is what barrow finds there for `passengers = 4 AND payment = 'cash'`:

```text
call       and_kleene
call       equal
field_ref  passengers
literal    0                  <- constant number 0, which is 4
end        equal
call       equal
field_ref  payment
literal    1                  <- constant number 1, which is 'cash'
end        equal
end        and_kleene
```

A `call` opens a bracket and an `end` closes it, so a short loop turns the list into a tree. (*Kleene* names the logic with three values, true, false and unknown, that SQL uses for nulls.) Even here is a trap. In Python, `schema.metadata` is a `dict`, and a `dict` has each key only once. Of these ten lines, it keeps four. So barrow reads the pairs through the C data interface, from the struct with the name and the type, now in the other direction.

pyarrow does not document this form, so the next version may change it. That is why a surprise ends in a safe place: if barrow does not recognize the form of a filter, it tests nothing, and pyarrow tests all of it. The answer stays right and only gets slower. The tests count the conditions that reach barrow, so a change like this would not go unnoticed ([decision 59](/decisions/#n59)).

::: aside A filter that ended the process
pyarrow works through an expression by recursion: a function that calls itself for each part. Every call needs a little of a fixed piece of memory, the stack. The threads of DuckDB have a small one on macOS, and 700 conditions joined by `OR` were enough to use it up. That does not raise an error, it ends the process. So barrow touches an expression only on the main thread, or on a thread with a stack of 16 MB ([decision 66](/decisions/#n66)).
:::

## The same word with another meaning

Two programs can agree on every byte and still not mean the same. Here is a column with the values 1, 7, NaN and -0.0. **NaN**, "not a number", is what 0/0 gives. How many values are greater than 5?

```python
bw.write_table(pa.table({"x": [1.0, 7.0, float("nan"), -0.0]}), "x.brw")

s = bw.dataset("x.brw")
bw.open("x.brw").query(bw.count(), where=bw.col("x") > 5)     # count: 1
duckdb.sql("select count(*) from s where x > 5")              # count: 2
bw.scan_polars("x.brw").filter(pl.col("x") > 5).collect()     # 2 rows
```

Nobody is wrong. barrow and pyarrow follow the standard for floats, IEEE 754, where NaN is not greater than anything. DuckDB and polars want to sort a column, so there NaN has a place: above all numbers. The rule here is that **the program you ask decides the meaning**: SQL means what DuckDB says it means. These are the four places where this took work:

| What | The difference | What happens |
|---|---|---|
| NaN | In DuckDB and polars, `x > 5` is true for NaN | DuckDB keeps `>` and `>=` on floats to itself. For polars, barrow looks at the largest value first. If that is NaN, polars tests `>` and `>=` itself |
| -0.0 | `x IN (0, 1)` finds -0.0 in DuckDB, but `isin` of pyarrow does not | DuckDB writes the zero as a comparison, `x = 0 OR ...`. barrow recognizes that form, and to it both zeros are equal |
| Times | A `TIMESTAMP` in DuckDB counts microseconds, and many files have seconds or milliseconds | The dataset shows microseconds. barrow keeps the stored unit for its tests. A constant between two seconds stays between them |
| Names | To DuckDB, `x` and `X` are one name | The second one is called `X_1` |

The third row is there for speed as well. DuckDB does not hand over a comparison of a column in milliseconds with a `TIMESTAMP`, and that is what people write. With microseconds, it does. A query for one day out of the 59 in the taxi file went from 60 to 3 ms. The price: pyarrow converts the times that go out, on one thread, so reading whole columns of times became slower ([decision 64](/decisions/#n64)).

A list like this is never complete by thinking alone. So the tests make random tables and random filters, with NaN, both zeros, nulls and times of every unit in them, and compare each answer with the one that DuckDB gives for a table of its own.

## When DuckDB keeps the condition to itself

`LIKE '%Bridge%'` is the painful case. barrow is good at it: in each row group it searches every different address once, and for the rows it only looks at their codes ([chapter 6](/report/filters/)). But DuckDB does not hand it over, so barrow decodes a million addresses only to have most of them thrown away.

barrow could look into the text of your SQL for a `LIKE`, but that needs a parser, and a wrong guess gives a wrong answer. Instead you can say it to barrow yourself, with a condition that belongs to the dataset:

```python
from barrow import col

bridge = bw.dataset("trips.brw", col("address").contains("Bridge"))
duckdb.sql("select payment, count(*) from bridge group by all")
```

This is safe without any knowledge of the query. To DuckDB, `bridge` is simply a table with fewer rows. The condition has barrow's meaning, so `col("x") > 5` does not find NaN here. When this was built, ClickBench Q23, which you will meet below, went from 433 to 167 ms, and `SELECT *` of the taxi trips above 100 dollars from 225 to 34 ms ([decision 65](/decisions/#n65)).

## What it is worth, and what it costs

ClickBench is a public list of 43 queries on the log of a web site. barrow's own `query` cannot express 17 of them. Through DuckDB all 43 run, and a test compares the rows with those from the Parquet files. The figure compares the times. The engine is DuckDB each time, and only the file differs: a barrow file, DuckDB's own format, or Parquet with zstd compression, which DuckDB reads itself. The files were written with `text="[[ data.sql.run.text ]]"`[% if data.sql.run.text != "fast" %], an earlier default[% endif %][% if not data.sql.run.checksums %], and barrow did not compare checksums in this run[% endif %].

<figure class="widget">
<div data-widget="sqltimes"></div>
<figcaption>All 43 ClickBench queries as SQL. Each column is one query. Above 1x it is faster on the barrow file, below 1x on the other. Compare with DuckDB's own file first, and then with Parquet. Click a column, or use the arrow keys, to read the query. An [[ data.run.machine.cpu ]], fastest of three rounds, files in memory.</figcaption>
</figure>

| 43 ClickBench queries, on a barrow file | 1 thread | 8 threads |
|---|---|---|
| Against DuckDB's own file, M1 Pro | [[ score(data.sql.clickbench_t1.native) ]] | [[ score(data.sql.clickbench_t8.native) ]] |
| Against zstd Parquet, M1 Pro | [[ score(data.sql.clickbench_t1.parquet) ]] | [[ score(data.sql.clickbench_t8.parquet) ]] |
| Against DuckDB's own file, x86-64 | [[ score(data.x86.sql.clickbench_t1.native) ]] | [[ score(data.x86.sql.clickbench_t8.native) ]] |
| Against zstd Parquet, x86-64 | [[ score(data.x86.sql.clickbench_t1.parquet) ]] | [[ score(data.x86.sql.clickbench_t8.parquet) ]] |

The first number is the geometric mean of the ratios, and within 10% counts as a tie. The runs on the x86-64 desktop come from an older version of barrow, with `text="auto"` and without checksums.

So: **mostly slower than DuckDB on its own file, and mostly faster than DuckDB on Parquet.** The first half is no surprise. DuckDB's format is made for DuckDB. Nothing has to be handed over, and its conditions reach the data without a border in between. The second half is the reason to do all this: a file in the size range of Parquet that answers faster ([results](/report/results/)).

barrow alone, without SQL, is faster than both on many of the queries that it can express. When it runs a query itself, the filter, the groups and the sums can all work on encoded data. Through DuckDB, only the filter does. The rest gets decoded columns, or dictionaries at best:

| Query, 1 thread | `f.query` | SQL on the barrow file | SQL on DuckDB's file | SQL on Parquet |
|---|---|---|---|---|
[% for q, what in [("Q12", "ClickBench Q12: the ten most frequent search phrases"), ("Q20", "ClickBench Q20: count the addresses with a word in them"), ("taxi1", "Taxi: two filters and a sum"), ("taxi2", "Taxi: group by payment type"), ("taxi7", "Taxi: join with the list of zones")] %]
| [[ what ]] | [[ time(q, 1, "call") ]] | [[ time(q, 1, "barrow") ]] | [[ time(q, 1, "native") ]] | [[ time(q, 1, "parquet") ]] |
[% endfor %]

Very small queries pay a fixed price. Q0 is `SELECT count(*)`, without a filter: [[ time("Q0", 1, "barrow") ]] on the barrow file, and [[ time("Q0", 1, "native") ]] on DuckDB's own. DuckDB knows how many rows its own table has. Of a dataset it does not know that, and it only asks for columns. So the file is opened, a stream starts, and the first column goes over the border to be counted.

### The worst query: Q23

```sql
SELECT * FROM hits WHERE URL LIKE '%google%' ORDER BY EventTime LIMIT 10
```

This query brings two problems together. The `LIKE` stays with DuckDB, so barrow does not know that only 232 of 2 million rows matter. And `*` means all 105 columns. barrow decodes all of them for all rows: [[ time("Q23", 1, "barrow") ]], against [[ time("Q23", 1, "native") ]] on DuckDB's own file and [[ time("Q23", 1, "parquet") ]] on Parquet. The `where` of the dataset is the cure here, too.

### Joins, or what happens when nobody knows the size

The last line of the table above looks bad, and on 8 threads it is worse: [[ time("taxi7", 8, "barrow") ]] on the barrow file, against [[ time("taxi7", 8, "native") ]] on DuckDB's own. The query joins 15 million trips with a list of 265 zones.

A join puts one of the two tables into a hash table in memory, and then looks up each row of the other ([chapter 7](/report/engine/)). Everybody wants the *small* table in memory. To choose, DuckDB has to know which one is small, but it does not ask a dataset for its number of rows. It assumes one row, for both. You can see it in the plan of a query:

```python
print(duckdb.sql("select pickup from trips where passengers >= 3").explain())
```

```text
╭─ Python Arrow Scan ─────────╮
│ Function: PYTHON_ARROW_SCAN │
│ Filters: "passengers" >= 3  │
│ Projections: pickup         │
│ ~1 row                      │
╰─────────────────────────────╯
```

With two tables of "1 row", either may go into memory, and here it is the trips: millions of rows in a hash table, to be looked up by 265 zones. A copy of the small table inside DuckDB does not help: then DuckDB knows that this one has 265 rows, and still believes in one row for the trips. What helps is to take the choice away from DuckDB, and to write the large table first:

```python
con = duckdb.connect()
con.register("trips", bw.dataset("trips.brw"))
con.register("zones", bw.dataset("zones.brw"))
con.execute("SET disabled_optimizers = 'join_order,build_side_probe_side'")
con.sql("""
    select z.area, count(*)
    from trips t join zones z on t.zone = z.id
    group by all
""")
```

In a test with 2,000,000 rows and 1,999 names, that brought a join from 50 ms down to 5 ([decision 67](/decisions/#n67)). For the 15 million trips and 265 zones it helped less: from 433 to 275 ms on one thread, and from 251 to 45 ms on eight ([report](repo:docs/REPORT.md)). It is a setting for the whole connection, so other queries on it lose the choice as well. For one join on one key, `f.query` with `bw.Join` needs no setting, and is much faster.

The table [Which one to use](/start/#which-one-to-use) says when SQL is the right way, and when it is not.

::: takeaway To remember
Arrow lets two programs share a table by handing over addresses instead of values. What crosses the border is cheap, and what has to be decoded for it is not. So the speed of SQL on a barrow file depends on how much of the `WHERE` barrow gets to see.
:::

All options are in the [reference](/api/#sql), and the whole connection to DuckDB is one file of Python that you can read in an evening: [duckdb.py](repo:python/barrow/duckdb.py). The next chapter asks a different question: why you should believe any of these answers.
