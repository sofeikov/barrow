# barrow: report

barrow is a columnar file format and a small query engine, built on the kernels of hotkernels. All five steps of the roadmap work. This report says what won, what lost, and what is not known.

## Short answer

**Yes, there are wins.** The largest one comes from working on the encoded data: filters and group-bys run on packed integers and dictionary codes, and rows that fail are never decoded.

| Question | Result |
|---|---|
| Queries against DuckDB on its own file | Faster in 30 of 32. Mean 2.3x on 1 thread, 1.8x on 8 |
| Queries against DuckDB on zstd Parquet | Faster in 32 of 32. Mean 5.5x and 4.5x |
| 10 queries chosen to hurt barrow, against DuckDB's file | Loses 4 on 1 thread, 2 on 8 |
| Size against zstd Parquet (pyarrow) | Taxi 8% smaller, sensors 16% smaller, ClickBench **22% larger** |
| Write, 1 thread, against pyarrow with zstd | 1.6x to 4.1x faster |
| Open a file with 10,000 columns and read one | 0.13 ms. The best Parquet reader takes 8 to 10 ms |
| Read into Arrow, against Vortex | Faster in 6 of 8 cases. Slower on 3 ClickBench columns |

Three limits belong next to these numbers:

- barrow cannot run 17 of the 43 ClickBench queries. DuckDB is a full SQL system, and barrow is not.
- The files have 2 to 15 million rows and fit into memory. Nothing larger was tested.
- All speeds come from one Apple M1 Pro. On x86 the C tests pass, but no speed was measured.

## What was built

| Step | Content | State |
|---|---|---|
| 1. Format | Footer with fixed-size records, `mmap` reader, zone maps for row groups and blocks of 1,024 values, checksums | Works |
| 2. Encoder | Picks and nests nine encodings by sampling (constant, raw, bit-packed, decimal, dictionary, runs, sparse, FSST, common divisor) | Works |
| 3. Nulls and strings | Validity bitmaps, sorted dictionaries with shared prefixes left out, FSST, Arrow string views | Works |
| 4. Engine | Pruning, filters on encoded data, late materialization, hash group-by, hash join, parallel row groups | Works, with a small query language |
| 5. Access | `take` by row number, Arrow C data interface. pyarrow, DuckDB and polars read the results | Works |

The core has about 11,600 lines of C, without the kernels. A thin Python layer sits on top.

## Queries

Time in ms, fastest of 7 rounds, files in memory. "New" opens the file for each round. "Open" reuses the file, and then barrow keeps its dictionaries decompressed. "New" is the careful comparison.

| Query | Threads | barrow, new | barrow, open | DuckDB file | DuckDB, zstd Parquet |
|---|---|---|---|---|---|
| cb20: search a word in URLs | 1 | 37.1 | 15.6 | 95.7 | 182 |
| | 8 | 9.6 | 7.6 | 18.1 | 29.8 |
| cb33: group by URL | 1 | 76.5 | 59.3 | 109 | 214 |
| | 8 | 17.6 | 15.7 | 25.1 | 39.6 |
| taxi1: two filters and a sum | 1 | 8.8 | 4.9 | 37.7 | 103 |
| | 8 | 2.7 | 1.0 | 6.5 | 18.3 |
| taxi2: group by payment type | 1 | 42.6 | 38.1 | 85.3 | 190 |
| | 8 | 6.9 | 5.3 | 14.7 | 29.4 |

All 32 regular queries, new file handle, against DuckDB's own file. Within 10% counts as a tie.

| Data | 1 thread | 8 threads |
|---|---|---|
| All 32 | 30 won, 1 tie, 1 lost, mean 2.3x | 30 won, 2 lost, mean 1.8x |
| Without the synthetic sensors data | mean 2.0x | mean 1.8x |
| Rows in random order | 26 won, 4 ties, 2 lost, mean 2.0x | 29 won, 2 ties, 1 lost, mean 1.6x |
| File not in memory (14 queries) | not measured | 14 won, mean 1.9x |

### Where barrow loses

| Query | Threads | barrow, new | DuckDB file | Reason |
|---|---|---|---|---|
| adv1: 90 sums of one column | 1 | 43.9 | 8.3 | DuckDB rewrites 90 sums into one |
| adv6: group by a time with many values | 1 | 31.8 | 20.6 | Groups are collected per worker and then merged |
| adv2: few rows join 2 million | 1 | 8.9 | 7.2 | The joined table is hashed on one thread |
| adv3: filter on a joined table | 1 | 8.4 | 7.6 | Same reason |
| cb40 | 1 | 6.8 | 6.0 | Small query. Opening the dictionaries costs more than it saves |
| cb38 | 8 | 7.4 | 5.7 | Same reason |
| cb41 | 8 | 2.7 | 2.2 | Same reason |

adv1 and adv2 also lose on 8 threads (7.7 against 6.7 ms, and 3.8 against 2.7 ms). The reason given for cb38, cb40 and cb41 is an inference: they win or tie when the file is already open.

## Size and write time

Size in MB. Write time in seconds, 1 thread / 8 threads. pyarrow writes on one thread only.

| | ClickBench | Taxi | Sensors (synthetic) |
|---|---|---|---|
| barrow | 231 (2.6 / 0.72) | 179 (1.9 / 0.42) | 93 (0.24 / 0.09) |
| Parquet snappy, pyarrow | 294 (3.5) | 257 (4.6) | 163 (0.79) |
| Parquet zstd, pyarrow | 190 (4.3) | 194 (5.2) | 111 (0.99) |
| Parquet zstd, DuckDB | **170** (3.6 / 0.67) | 188 (4.7 / 0.76) | 105 (0.69 / 0.15) |
| DuckDB file | 347 (5.8 / 1.05) | 305 (7.4 / 1.07) | **89** (1.30 / 0.21) |
| Vortex | 233 (5.3 / 1.32) | 191 (5.0 / 1.70) | 96 (0.58 / 0.15) |
| Lance | 691 (2.7 / 0.93) | 560 (1.1 / 0.50) | 208 (0.08 / 0.07) |

barrow has no general compressor. That is the reason for the loss on ClickBench: long URLs suit zstd better than FSST. One column, `OriginalURL`, takes 41 MB in barrow and 17 MB in Parquet.

## Reading into Arrow

Time in ms, plain strings, files in memory.

| | barrow | Parquet, best of pyarrow and polars | Vortex | Lance |
|---|---|---|---|---|
| ClickBench, all columns, 1 / 8 threads | 374 / 73 | 786 / 117 | 519 / 110 | 1,350 / 344 |
| ClickBench, 3 columns | 60 / 13 | 86 / 48 | **49 / 10** | 142 / 54 |
| Taxi, all columns | 320 / 62 | 959 / 144 | 501 / 84 | 570 / 134 |
| Taxi, 3 columns | 49 / 11 | 213 / 87 | 138 / 22 | 141 / 44 |

## Random rows

Median ms for 1 / 100 / 10,000 random rows of 4 columns.

| | ClickBench | Taxi |
|---|---|---|
| barrow, open file | 0.012 / 0.051 / 0.92 | 0.014 / 0.053 / 0.41 |
| Vortex, open file | 0.42 / 3.3 / 5.4 | 0.12 / 2.1 / 6.4 |
| Lance, open file | 0.30 / 4.1 / 82 | 0.19 / 4.5 / 83 |
| DuckDB file | 0.89 / 5.5 / 11 | 0.71 / 2.4 / 12 |
| barrow, new | 1.4 / 5.9 / 6.3 | 0.15 / 2.0 / 3.5 |
| Vortex, new | 0.76 / 4.7 / 6.4 | 0.40 / 2.8 / 7.8 |
| Parquet, pyarrow | 7.2 / 113 / 115 | 1.7 / 88 / 148 |

The fast "open file" rows have a price: barrow keeps 234 MB of decompressed ClickBench data in memory. With a new handle, Vortex wins for 1 and 100 rows of ClickBench.

## What each idea is worth

Each query idea can be switched off. The table shows how much slower a query gets (1 thread, open file).

| Idea | Effect when it is off |
|---|---|
| Filters on encoded data | cb21 9.4x, sens2 8.4x, taxi4 5.8x, cb20 2.9x, taxi1 2.6x |
| Late materialization | taxi4 10.2x, sens3 6.5x, cb21 3.8x, taxi1 1.9x |
| Group-by on dictionary codes | cb37 4.1x, cb16 2.6x, taxi2 2.4x, cb15 2.3x |
| Zone maps | Almost nothing in most queries. min and max of strings 3.2x, cb06 62x (0.85 to 0.01 ms) |

**Zone maps gave the least speed.** The filter kernels already answer constant and run-encoded chunks almost for free. Zone maps still save reads from the disk.

For the encoder, the table shows how much a file grows without one encoding.

| Left out | ClickBench, first file | Taxi, January |
|---|---|---|
| Dictionary | +166% | +54% |
| Bit-packing | +31% | +59% |
| FSST | +31% | 0% |
| Shared prefixes in dictionaries | +20% | 0% |
| Runs | +20% | +1% |
| Common divisor | 0% | +11% |
| Sparse | +2% | +1% |
| Decimal (the ALP idea) | 0% | +2% |

- **One level of nesting is almost enough.** It gives files 6% and 2% larger than the default of two levels. A third level gains nothing.
- **Decimal encoding hardly matters here.** Prices in the taxi data have few distinct values, so a dictionary already wins.
- **Large row groups hurt ClickBench.** With 1,048,576 rows the file is 2.8x as large, because a dictionary holds at most 65,536 entries. The default of 131,072 rows is a good choice for both files.

## How far to trust this

**Results are checked.** All 42 benchmark queries give the same rows as DuckDB. Random queries and random tables are compared with DuckDB as well. The C tests run with and without address checking.

**Three independent reviews tried to break it.** They found no wrong query result, but they did find real bugs. All of these are fixed:

- A null in a text column could store a copy of the string before it. In the worst case, 1 MB of data became a 401 MB file.
- Two writers on one path could destroy a finished file.
- The engine could read past the end of a buffer.
- With a file that was not in memory, barrow lost or tied half of the queries. One hint to the operating system fixed that.

**The first claim was misleading.** The first table said that barrow beats DuckDB on every query. The list held only queries that suited it. That is why this report has the queries it loses.

**Queries under 1 ms** mostly measure how long DuckDB plans the SQL. They can raise the mean.

### Not tested

- Files larger than memory, and peak memory during a query.
- Speed on x86, and the Python package on Linux.
- What happens when memory runs out. When it runs out while strings are read, the process ends.
- Power loss. A file written just before one may be damaged. `verify()` finds that.

### Known limits

- No `or`, `not`, `having` or `count(distinct)`, and no sorting of plain rows.
- A row group is the unit of parallel work. ClickBench has 16 uneven ones, so cb20 gains only 2x to 4x from 8 threads.
- Queries keep decompressed chunks in memory until the file is closed or `drop_cache()` is called. After all benchmark queries that is 884 MB, against 766 MB in DuckDB.

## Is this a standalone learning project?

**Yes, and it already is one.** The repository builds without hotkernels, because the kernels are copied in. I would order the parts like this for learning:

1. The file format and `mmap` reader. It is small, and it teaches the most per line.
2. Integer encodings and the sampling encoder.
3. Filters on encoded data. This is where the speed comes from.
4. Strings and FSST.
5. The engine. It is the largest part, about 3,600 lines.

As a product, I would not start one more general file format. Vortex has the same ideas, about the same file sizes, and a team. The part worth keeping is narrower: **a small C library that filters, groups and fetches rows from encoded columns without decoding them.** Other tools could call it.

## Next steps

In order of value:

1. **Add zstd for long text that is rarely filtered.** This targets the one clear size loss.
2. **Split row groups for parallel work.** This targets the weak scaling on ClickBench.
3. **Open FSST dictionaries only as far as needed.** This targets the gap between a new and an open file.
4. **Measure on x86**, and with a table larger than memory.

## Where things are

- [README](../README.md): build and use.
- [DECISIONS.md](DECISIONS.md): 34 decisions with reasons.
- [FORMAT.md](FORMAT.md): the file format.
- [reviews/](reviews): the full review reports and the list of fixes.
- `bench/`: all scripts. `bench/results/`: the raw numbers. `bench/summary.py` computes the means.

Everything is in a local git repository. Nothing was pushed.
