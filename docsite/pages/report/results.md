<p class="lede">barrow is faster than DuckDB in most of the queries that it can run at all. This chapter shows every one of them, the ones it loses, the sizes of the files, and the reasons to read all of it with care. The last part matters most: a number is only worth as much as you know about how it was made.</p>

## How the numbers were made

The opponent is [DuckDB](https://duckdb.org), a complete and very fast SQL system. It reads two kinds of file here: its own database file, and Parquet compressed with zstd. Its own file is the harder opponent, because it was made for DuckDB.

- **The data.** Three tables. *ClickBench* is a public benchmark: 2 million page views of a website, with 105 columns, 2 of its 100 files. *Taxi* has [[ data.columns.taxi.rows | n ]] taxi trips of New York, from January and February 2019. *Sensors* has 8 million made-up readings of a machine.
- **The queries.** 33 regular ones: 22 of ClickBench, and 11 that were written for this project. Nine more were written to be bad for barrow. All SQL texts are in [bench/queries.py](repo:bench/queries.py).
- **The clock.** Each query runs 7 times, and the fastest run counts. The files are in memory already. A separate test below reads them from the disk.
- **A new handle.** barrow opens its file again for every run. An open file keeps dictionaries that it has unpacked once, so later queries are faster. That would flatter barrow, so the careful comparison leaves it out. You can switch it on in the figure.
- **Checksums are on.** barrow compares each piece of the file with its checksum before it uses the piece. That is the default, and [chapter 11](/report/trust/) explains it. Two tests on this page are older and ran without this check. The text says which.
- **The computer.** An [[ data.run.machine.cpu ]] with DuckDB [[ data.run.machine.versions.duckdb ]], pyarrow [[ data.run.machine.versions.pyarrow ]] and Python [[ data.run.machine.versions.python ]].

[% if data.run.text != "fast" %]
::: note One setting of these files is not the present default
The files for the speed tests were written with `text="[[ data.run.text ]]"`, which was the default at that time. It compresses the entries of text dictionaries with zstd. The present default, `"fast"`, does not use zstd, and the first query on long text is then faster than shown here. [Chapter 4](/report/strings/) has the comparison. All file sizes on this page are for the present default, unless they say otherwise.
:::
[% endif %]

When a page says "[[ data.summary.t1.native.mean | x ]]", that is DuckDB's time divided by barrow's. A mean of such ratios is a **geometric mean**. Example: one query is 4 times as fast, and another takes 4 times as long, so 0.25x. The usual average is 2.1x and says "faster". The geometric mean is 1x and says "even", which is right.

## Every query

<figure class="widget">
<div data-widget="queries" data-hard="yes"></div>
<figcaption>All [[ data.queries | length ]] queries. The numbers in the row at the top count the 33 regular ones. Point at a bar to see its times and its SQL. Then try “zstd Parquet”, 8 threads, a barrow file that stays open, and the order by result. In a bar to the left, DuckDB takes less time.</figcaption>
</figure>

The same as a table. Within 10% counts as a tie.

[% macro time(query, threads, what) %][[ (data.sql.rows | selectattr("query", "equalto", query) | selectattr("threads", "equalto", threads) | first)[what] | ms ]][% endmacro %]
[% macro cell(s) %][[ s.won ]] won, [% if s.tied %][[ s.tied ]] tied, [% endif %][[ s.lost ]] lost, mean [[ s.mean | x ]][% endmacro %]
| barrow with a new handle against | 1 thread | 8 threads |
|---|---|---|
| **DuckDB's own file**, all 33 | [[ cell(data.summary.t1.native) ]] | [[ cell(data.summary.t8.native) ]] |
| the 22 of ClickBench | [[ cell(data.summary.t1.clickbench) ]] | [[ cell(data.summary.t8.clickbench) ]] |
| the 7 on taxi data | [[ cell(data.summary.t1.taxi) ]] | [[ cell(data.summary.t8.taxi) ]] |
| the 4 on sensor data | [[ cell(data.summary.t1.sensors) ]] | [[ cell(data.summary.t8.sensors) ]] |
| the 9 written to hurt barrow | [[ cell(data.summary.t1.hard) ]] | [[ cell(data.summary.t8.hard) ]] |
| **zstd Parquet**, all 33 | [[ cell(data.summary.t1.parquet) ]] | [[ cell(data.summary.t8.parquet) ]] |

The means differ a lot between the data sets. The sensor data is smooth, regular, and written for this project, so it suits barrow. ClickBench was made by others. On one thread it has the lowest mean of the three, and it is the most honest row of the table.

## Where barrow loses

[% set q29 = data.queries | selectattr("name", "equalto", "adv1") | first %]
[% set why = {
  "adv1": "90 sums of one column, `sum(x)`, `sum(x + 1)` and so on. DuckDB rewrites them into one sum and one count. barrow computed 90 expressions in this run",
  "cb38": "Few rows need long addresses. With zstd in the dictionaries, all entries of a piece must be decompressed for them. With the present default, barrow [wins this query](/decisions/#n79)",
  "cb40": "A small query. The cause was not looked for",
  "adv2": "Few rows are joined with a table of 2 million. barrow reads and tests all 2 million keys of that table",
  "adv3": "A filter leaves few rows of the joined table. barrow still looks up a key for each of the 2 million rows of the first table",
  "adv6": "Very many groups that are not next to each other. Each worker collects its own groups, and then they are merged"} %]
In each pair of times, the first is barrow's and the second is DuckDB's, on its own file. A query is here if it loses by more than 10% on 1 or on 8 threads.

| Query | 1 thread | 8 threads | What is known about the reason |
|---|---|---|---|
[% for q in data.queries if q.t1.native / q.t1.new < 1 / 1.1 or q.t8.native / q.t8.new < 1 / 1.1 %]
| [[ q.label ]] | [[ q.t1.new | ms ]] against [[ q.t1.native | ms ]] | [[ q.t8.new | ms ]] against [[ q.t8.native | ms ]] | [[ why.get(q.name, "Not examined") ]] |
[% endfor %]

The reasons for Q38, adv2 and adv3 were measured, and DuckDB's `EXPLAIN` shows the one sum of Q29. The others are inferences.

Q29 deserves a second look, because it shows a difference of kind. DuckDB has an **optimizer**: it changes a query into another one with the same answer and less work, before it reads any data. No encoding makes up for that. barrow had nothing like it when these times were taken. Since then, it has learned this one rule: `sum(x + 1)` is `sum(x)` plus the number of rows, so 90 such sums need one ([chapter 7](/report/engine/#values-that-are-not-in-the-file)). Q29 now takes 2.5 ms as a call, and [[ time("Q29", 1, "sql") ]] as SQL, because two programs read a text with 90 sums. On DuckDB's own file it is [[ time("Q29", 1, "native") ]].

## What the comparison leaves out

**DuckDB plans, and barrow does not.** DuckDB reads SQL, checks names, and makes a plan. That usually takes less than a millisecond, but that is a lot when the whole query takes only one or two. barrow gets its query as Python calls and has nothing to plan. Without the planning time, the mean of [[ data.summary.t1.with_planning.of ]] queries falls from [[ data.summary.t1.with_planning.mean | x ]] to [[ data.summary.t1.without_planning.mean | x ]] on 1 thread, and from [[ data.summary.t8.with_planning.mean | x ]] to [[ data.summary.t8.without_planning.mean | x ]] on 8. The correction is rough, and it probably takes away too much. (Q29 and Q6 are left out of it. For them, DuckDB does little else than planning: [[ q29.t1.plan | ms ]] of [[ q29.t1.native | ms ]] in Q29.)

**DuckDB can do far more.** barrow's own functions have no `having` and no regular expressions. Of the 43 ClickBench queries, 22 are among the 33 here. barrow could not do the others yet when these were chosen, such as the 8 with `count(distinct)`. Four of the 22 that are here are simpler here than in ClickBench, for both systems: Q35 has fewer keys, and Q38, Q40 and Q41 have no `offset`. As SQL all 43 run on a barrow file, with DuckDB's help for 4 of them. [Chapter 10](/report/sql/) shows how fast that is.

**The order of the rows matters.** ClickBench is stored in an order that puts the page views of one user next to each other. Equal values in a row are what encodings like. With all rows in random order, barrow wins [[ data.shuffled.t1.native.won ]] of the 33 on 1 thread and [[ data.shuffled.t8.native.won ]] on 8, with means of [[ data.shuffled.t1.native.mean | x ]] and [[ data.shuffled.t8.native.mean | x ]]. This run did not compare checksums. The same run without checksums, but in the stored order, has means of [[ data.unchecked.t1.native.mean | x ]] and [[ data.unchecked.t8.native.mean | x ]]. The files grow as well, in every format.

**The data fits into memory.** Nobody has tried barrow here with a table that is larger than the memory.

## Joins of several tables

All queries above read one table, or two. The [Star Schema Benchmark](https://www.cs.umb.edu/~poneil/StarSchemaB.PDF) is a test for more. It has 6 million order lines and four small tables around them: days, customers, suppliers and parts. Each of its 13 queries joins one to four of them.

Both engines get the same SQL here, so the times have the planning in them. barrow reads its files. DuckDB has the tables in its own format in memory in one column, and reads zstd Parquet files in the other. Eight threads:

| Query | barrow | DuckDB's tables | zstd Parquet |
|---|---|---|---|
[% for r in data.ssb.rows %]
| [[ r.query ]] | [[ r.barrow | ms ]] | [[ r.duckdb | ms ]] | [[ r.parquet | ms ]] |
[% endfor %]
| all 13 | [[ data.ssb.all.barrow | ms ]] | [[ data.ssb.all.duckdb | ms ]] | [[ data.ssb.all.parquet | ms ]] |

barrow plans with the help of DuckDB. That takes about 2 ms for each query, which is more than 40% of its time for all 13. [Chapter 7](/report/engine/#more-than-two-tables) explains how it joins. The rows are made by [a program of this project](repo:bench/ssb.py) after the published description, and not by the official generator. So do not compare these times with those that others publish.

**TPC-H** is the other well-known test. Its 22 queries are harder: they compare columns with one another, join on two columns, and nine of them have queries inside of queries. barrow answers [[ data.tpch.rows | selectattr("by", "equalto", "barrow") | list | length ]] of them alone. In [[ data.tpch.rows | selectattr("by", "equalto", "both") | list | length ]] more it makes the groups, and DuckDB does the last step. Most of those with queries inside [run in several steps](/report/sql/#queries-inside-of-queries). These are measured in the same way, with [data of our own](repo:bench/tpch.py) again:

| Query | barrow | DuckDB's tables | zstd Parquet |
|---|---|---|---|
[% for r in data.tpch.rows %]
| [[ r.query ]] | [[ r.barrow | ms ]] | [[ r.duckdb | ms ]] | [[ r.parquet | ms ]] |
[% endfor %]
| sum of these | [[ data.tpch["all"].barrow.barrow | ms ]] | [[ data.tpch["all"].barrow.duckdb | ms ]] | [[ data.tpch["all"].barrow.parquet | ms ]] |
| the other [[ data.tpch["all"].duckdb.queries ]] | [[ data.tpch["all"].duckdb.barrow | ms ]] | [[ data.tpch["all"].duckdb.duckdb | ms ]] | [[ data.tpch["all"].duckdb.parquet | ms ]] |

The last line is what barrow cannot do yet: these queries have a `like` with text at the end or on both sides of a `%`, such as `'%BRASS'` and `'%special%requests%'`. DuckDB answers them, and reads the columns from the barrow files. That is slower than from tables of its own.

## From the disk

In all tests above, the operating system holds the files in memory. When it does not, the bytes come from the disk first, and a small file has fewer of them. This test removes the files from memory before each run. It covers [[ data.cold.native.of ]] queries on 8 threads, without checksums. For queries on files that come from the disk, the check changes the times only a little ([decision 53](/decisions/#n53)).

| Query | barrow | DuckDB's file | zstd Parquet |
|---|---|---|---|
[% for r in data.cold.rows %]
| [[ (data.queries | selectattr("name", "equalto", r.query) | first).label ]] | [[ r.barrow | ms ]] | [[ r.native | ms ]] | [[ r.parquet | ms ]] |
[% endfor %]

barrow wins [[ data.cold.native.won ]] of [[ data.cold.native.of ]] against DuckDB's own file, with a mean of [[ data.cold.native.mean | x ]], and has a mean of [[ data.cold.parquet.mean | x ]] against Parquet. Among them is none of the regular queries that it loses in memory.

An early version lost or tied half of this test. The file came in as many tiny reads, one after the other. One hint to the operating system, "I will need this whole piece soon", repaired it: see [decision 32](/decisions/#n32).

## Size and writing

<figure class="widget">
<div data-widget="sizes"></div>
<figcaption>The same table in several kinds of file. Each program writes with its default settings. Two things are different: Parquet has the compression that its name says, zstd at level 3, and ClickBench is also there with the two other text settings of barrow. Switch between the data sets, and between size and the time to write.</figcaption>
</figure>

- **ClickBench is larger than Parquet by default**: [[ data.sizes.hits["barrow fast"].bytes | mb ]] against [[ data.sizes.hits["parquet zstd"].bytes | mb ]] from pyarrow and [[ data.sizes.hits["parquet zstd duckdb"].bytes | mb ]] from DuckDB. Three columns with long web addresses are the reason. zstd finds repeats that barrow's encoding for text does not see.
- **The price can be moved.** With `text="small"` the writer uses zstd wherever it helps, and the file has [[ data.sizes.hits["barrow small"].bytes | mb ]]. Then the first query on long text is slower. With `"small"` only for the two long columns that none of the 33 regular queries reads, it has [[ data.text_columns.size.stored.mixed | mb ]]. [Chapter 4](/report/strings/) explains the trade.
- **Numbers do well.** The taxi file is the smallest of all, and only DuckDB's own format stores the sensor data in less space.
- **DuckDB can write smaller Parquet** than its default does. With zstd at level 9, ClickBench has 147 MB ([report](repo:docs/REPORT.md)), less than barrow's smallest file.

## Reading into Arrow

Not every use is a query. Often a program wants whole columns as arrays. This table has the time to read a file into Arrow memory, on 1 and on 8 threads. The Parquet column takes the best of four combinations: pyarrow and polars, snappy and zstd.

| | barrow | Parquet, the best | Vortex | Lance |
|---|---|---|---|---|
[% for data_name, title in [("hits", "ClickBench"), ("taxi", "Taxi")] %][% for columns in ["all", "3 columns"] %]
[% set s = data.scans[data_name][columns] %]
[% macro best(names) %][% for t in ["1", "8"] %][% set ns = namespace(m=1e9) %][% for n in names %][% if s[n][t] < ns.m %][% set ns.m = s[n][t] %][% endif %][% endfor %][[ ns.m | ms ]][% if t == "1" %] / [% endif %][% endfor %][% endmacro %]
| [[ title ]], [[ "all columns" if columns == "all" else columns ]] | [[ best(["barrow"]) ]] | [[ best(["parquet snappy", "parquet zstd", "polars snappy", "polars zstd"]) ]] | [[ best(["vortex", "vortex mmap"]) ]] | [[ best(["lance"]) ]] |
[% endfor %][% endfor %]

[Vortex](https://vortex.dev) is a format that is newer than Parquet, with ideas like those of barrow and a team behind it. It is the nearest relative. It wins the three columns of ClickBench, one of which is the long `URL`.

## On another computer

All numbers above come from one laptop. The same scripts ran on an x86-64 desktop with Linux. Its processor has other vector instructions (AVX2), so barrow uses other kernels there. That run is from an older version than the one above.

| x86-64, against DuckDB's own file | 1 thread | 8 threads |
|---|---|---|
| All 33, with checksums | [[ cell(data.x86.summary.t1.native) ]] | [[ cell(data.x86.summary.t8.native) ]] |
| the 22 of ClickBench | [[ cell(data.x86.summary.t1.clickbench) ]] | [[ cell(data.x86.summary.t8.clickbench) ]] |
| the 9 written to hurt barrow | [[ cell(data.x86.summary.t1.hard) ]] | [[ cell(data.x86.summary.t8.hard) ]] |
| All 33, against zstd Parquet | [[ cell(data.x86.summary.t1.parquet) ]] | [[ cell(data.x86.summary.t8.parquet) ]] |

On one thread the mean is about the same as on the M1 Pro. On 8 threads it is smaller. The older version may be a part of the reason: in it, threads did not yet [share a row group](/decisions/#n70). Most of the queries that were written to hurt barrow are losses. Times on 8 threads vary a lot there, because the processor has fast and slow cores, and a query may get any of them.

## What the numbers do not say

- **Not how barrow does on your data.** Encodings live from regularity. Random numbers do not compress, and text that never repeats cannot use a dictionary. [Get started](/start/) shows how to try your own file in a few lines.
- **Not that barrow replaces DuckDB.** It answers a small set of questions, and DuckDB helps it with all others.
- **Not that small differences are real.** A few percent are noise on a computer that does other things as well.
- **Not what other settings could do.** Every program runs with its defaults, apart from the compression of Parquet. Somebody who tunes DuckDB may get better times.
- **Not that the choice of queries is neutral.** 11 of the 33 were written for this project. For a neutral view, look at the ClickBench row.

::: takeaway In one sentence
A small engine that works on encoded data can be as fast as a very good large one, or faster, for filters, groups and lookups that fit its language, but it cannot make up for an optimizer where a question needs one.
:::

## Run it yourself

The data sets have 0.5 GB. The scripts write about 12 GB to `build/bench`.

```bash
# two files of ClickBench and two months of taxi trips
bench/get_data.sh
# all queries, with 1 and 8 threads
.venv/bin/python bench/query_times.py
# the means, and the lists of wins and losses
.venv/bin/python bench/summary.py
```

Each script writes its numbers to [bench/results](repo:bench/results). This site is built from the files there. The files whose names end in `_checked` are the runs with checksums, and the tables of all queries on this page use those. The original [report](repo:docs/REPORT.md) of the project has more tables, among them runs without checksums.

The first version of these numbers was too good to be true. [The last chapter](/report/story/) tells how somebody noticed, and how barrow was built.
