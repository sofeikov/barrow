# barrow: report

barrow is a columnar file format and a small query engine, built on the kernels of hotkernels. All five steps of the roadmap work. This report says what won, what lost, and what is not known.

## Short answer

**Yes, there are wins.** The idea that helps queries most is to work on the encoded data. Filters run on packed integers and dictionary codes, and blocks where no row passes are never decoded.

| Question | Result |
|---|---|
| Queries against DuckDB on its own file | Faster in 30 of 33. Mean 2.1x on 1 thread, 1.8x on 8 |
| The 22 ClickBench queries among them | Mean 1.7x and 1.6x |
| Queries against DuckDB on zstd Parquet | Faster in 32 of 33 on 1 thread and in all 33 on 8. Mean 5.0x and 4.3x |
| 9 more queries written to hurt barrow, against DuckDB's file | Loses 3 on 1 thread, 1 on 8 |
| Size against zstd Parquet from pyarrow / DuckDB | Taxi 8% / 5% smaller, sensors 16% / 12% smaller, ClickBench **22% / 36% larger** |
| Write, 1 thread, against zstd Parquet from pyarrow / DuckDB | 1.6x to 4.1x / 1.4x to 2.9x faster |
| Open a file with 10,000 columns and read one | 0.13 ms. Parquet takes 10 ms, or 8 ms when its footer is already parsed |
| Read into Arrow, against Vortex | Faster in 6 of 8 cases. Slower on 3 ClickBench columns |

All means of speed-ups are geometric means. These limits belong next to the numbers:

- barrow cannot run 17 of the 43 ClickBench queries. Four more ran in a simpler form, in both systems. DuckDB is a full SQL system, and barrow is not.
- 11 of the 33 queries were written for this project: 7 on taxi data and 4 on synthetic sensor data. The sensor data is smooth and suits barrow.
- The files have 2 to 15 million rows and fit into memory. ClickBench here means 2 of its 100 files.
- All speeds come from one Apple M1 Pro. Other programs were running, so small differences are noise.

## What was built

| Step | Content | State |
|---|---|---|
| 1. Format | Footer with fixed-size records, `mmap` reader, zone maps for row groups and blocks of 1,024 values, checksums | Works |
| 2. Encoder | Picks and nests nine encodings by their estimated size (constant, raw, bit-packed, decimal, dictionary, runs, sparse, FSST, common divisor) | Works |
| 3. Nulls and strings | Validity bitmaps, sorted dictionaries with shared prefixes left out, FSST, Arrow string views | Works |
| 4. Engine | Pruning, filters on encoded data, late materialization, hash group-by, hash join, parallel row groups | Works, with a small query language |
| 5. Access | `take` by row number, Arrow C data interface. pyarrow, DuckDB and polars read the results | Works |

AI agents wrote the code. No person has reviewed it yet. The core has about 11,600 lines of C, without the kernels. A thin Python layer sits on top.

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

All 33 regular queries, new file handle, against DuckDB's own file. Within 10% counts as a tie.

| Data | 1 thread | 8 threads |
|---|---|---|
| All 33 | 30 won, 1 tie, 2 lost, mean 2.1x | 30 won, 3 lost, mean 1.8x |
| ClickBench (22) | 19 won, 1 tie, 2 lost, mean 1.7x | 19 won, 3 lost, mean 1.6x |
| Taxi (7) | 7 won, mean 2.7x | 7 won, mean 2.0x |
| Sensors, synthetic (4) | 4 won, mean 5.7x | 4 won, mean 2.4x |
| All 33, rows in random order | 26 won, 4 ties, 3 lost, mean 1.9x | 29 won, 2 ties, 2 lost, mean 1.6x |
| File not in memory (14 queries) | not measured | 14 won, mean 1.9x |

None of the queries that barrow loses in memory were in the last test.

**DuckDB's times include SQL planning, and barrow has none.** Without the planning time, the means of the other 32 queries (without Q29) would fall from 2.3x to about 1.9x on 1 thread, and from 1.8x to about 1.3x on 8. The correction is rough, and it probably takes away too much.

### Where barrow loses

| Query | Threads | barrow, new | DuckDB file | Reason |
|---|---|---|---|---|
| ClickBench Q29: 90 sums of one column (`adv1` in the scripts) | 1 | 43.9 | 8.3 | DuckDB probably rewrites 90 sums into one |
| | 8 | 7.7 | 6.6 | |
| adv6: group by a time with many values | 1 | 31.8 | 20.6 | Groups are collected per worker and then merged |
| adv2: few rows join a table of 2 million | 1 | 8.9 | 7.2 | barrow reads and tests all 2 million keys of the joined table |
| | 8 | 3.8 | 2.7 | |
| adv3: filter on a joined table of 2 million | 1 | 8.4 | 7.6 | barrow looks up all 2 million rows in a small hash table |
| cb40 | 1 | 6.8 | 6.0 | Small query. It only ties with an open file |
| cb38 | 8 | 7.3 | 5.7 | Decompressing the URL dictionaries |
| cb41 | 8 | 2.7 | 2.2 | Small query. It only ties with an open file |

Only the reasons for adv2 and adv3 were measured. The others are inferences.

**Row order matters.** ClickBench is stored in an order that puts equal users next to each other, and that suits barrow. In random order it loses two more queries on 1 thread: cb15 (34 against 24 ms) and cb35 (35 against 21 ms). On 8 threads it loses cb03 (1.3 against 0.9 ms).

## Size and write time

Size in MB, the smallest in bold. Write time in seconds, 1 thread / 8 threads. pyarrow writes on one thread only.

| | ClickBench | Taxi | Sensors (synthetic) |
|---|---|---|---|
| barrow | 231 (2.6 / 0.72) | **179** (1.9 / 0.42) | 93 (0.24 / 0.09) |
| Parquet snappy, pyarrow | 294 (3.5) | 257 (4.6) | 163 (0.79) |
| Parquet zstd, pyarrow | 190 (4.2) | 194 (5.2) | 111 (0.99) |
| Parquet zstd, DuckDB | **170** (3.6 / 0.67) | 188 (4.7 / 0.76) | 105 (0.69 / 0.15) |
| DuckDB file | 347 (5.8 / 1.05) | 305 (7.4 / 1.07) | **89** (1.30 / 0.21) |
| Vortex | 233 (5.3 / 1.32) | 191 (5.0 / 1.70) | 96 (0.58 / 0.15) |
| Lance | 691 (2.6 / 0.93) | 560 (1.1 / 0.50) | 208 (0.08 / 0.07) |

barrow has no general compressor. That is the reason for the loss on ClickBench: long URLs suit zstd better than FSST. One column, `OriginalURL`, takes 41 MB in barrow, 19 MB in pyarrow's Parquet and 17 MB in DuckDB's.

## Reading into Arrow

Time in ms, 1 thread / 8 threads, plain strings, files in memory. DuckDB was not measured as a reader.

| | barrow | Parquet, best of pyarrow and polars | Vortex | Lance |
|---|---|---|---|---|
| ClickBench, all columns | 374 / 73 | 786 / 117 | 519 / 110 | 1,350 / 344 |
| ClickBench, 3 columns | 60 / 13 | 86 / 48 | **49 / 10** | 142 / 54 |
| Taxi, all columns | 320 / 62 | 959 / 144 | 501 / 84 | 570 / 134 |
| Taxi, 3 columns | 49 / 11 | 213 / 87 | 138 / 22 | 141 / 44 |

## Random rows

Median ms for 1 / 100 / 10,000 random rows of 4 columns.

| | ClickBench | Taxi |
|---|---|---|
| barrow, open file | 0.012 / 0.051 / 0.92 | 0.014 / 0.053 / 0.41 |
| Vortex, open file | 0.42 / 3.3 / 5.4 | 0.12 / 2.1 / 6.4 |
| Lance, open file | 0.30 / 4.1 / 82 | 0.19 / 4.4 / 83 |
| DuckDB file | 0.89 / 5.5 / 11 | 0.71 / 2.4 / 12 |
| barrow, new | 1.4 / 5.9 / 6.3 | 0.15 / 2.0 / 3.5 |
| Vortex, new | 0.76 / 4.7 / 6.4 | 0.40 / 2.8 / 7.8 |
| Lance, new | 0.95 / 5.1 / 81 | 0.47 / 6.2 / 88 |
| Parquet, DuckDB | 8.6 / 21 / 24 | 3.5 / 20 / 42 |
| Parquet, pyarrow | 7.2 / 113 / 115 | 1.7 / 88 / 148 |

The fast "open file" rows have a price: barrow keeps 234 MB of decompressed ClickBench data in memory. With a new handle, Vortex and Lance both win for 1 and 100 rows of ClickBench.

## What each idea is worth

Each query idea can be switched off. The table shows how much slower a query gets (1 thread, open file).

| Idea | Effect when it is off |
|---|---|
| Filters on encoded data | cb21 9.4x, sens2 8.4x, taxi4 5.8x, cb20 2.9x, taxi1 2.6x |
| Late materialization (decode a column only where rows pass) | taxi4 10.2x, sens3 6.5x, cb21 3.8x, taxi1 1.9x |
| Group-by on dictionary codes and on runs | cb37 4.1x, cb16 2.6x, taxi2 2.4x, cb15 2.3x |
| Zone maps of row groups | Almost nothing in most queries. min and max of strings 3.2x, cb06 62x (0.85 to 0.01 ms) |

**Filters on encoded data matter most.** Without them, the mean lead over DuckDB's file falls from 4.6x to 2.7x (1 thread, open file, 32 queries).

**Zone maps of row groups gave little.** The filter kernels already answer constant and run-encoded chunks almost for free. The bounds of the 1,024-value blocks stayed on in this test, so their value is not known. Zone maps should also save reads from the disk, but that was not measured.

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

**Results are checked.** The tests compare 41 of the 42 benchmark queries with DuckDB, and an agent compared the last one by hand. For rows tied at a `LIMIT`, only the counts are compared. More than 1,200 random tables and queries are compared as well. The C tests run with and without address checking.

**Three AI agents reviewed the code separately, and two more checked this report.** They found no wrong query result. They did find real bugs, and these are fixed:

- A null in a text column could store a copy of the string before it, without a limit. In one test, 1 MB of data became a 401 MB file.
- Two writers on one path could destroy a finished file.
- The engine could read past the end of a buffer.
- With a file that was not in memory, barrow lost or tied half of the queries. One hint to the operating system fixed that.

One wrong result was found and fixed before the reviews. It appeared only with two of the test switches off.

**Earlier claims were too good.** The first table said that barrow beats DuckDB on every query, but its list held only queries that suited it. The draft of this report kept ClickBench Q29 out of the main list, and barrow loses that query by 5x.

### Not tested

- Files larger than memory, and peak memory during a query.
- Speed on x86, and the Python package on Linux. The C tests passed on x86 Linux before one last small edit.
- What happens when memory runs out. When it runs out while strings are read, the process ends.
- Power loss. A file written just before one may be damaged. `verify()` finds that.

### Known limits

- **Damaged files are not noticed by default.** Checksums are checked only with `verify=True` or `verify()`. Without them, a changed byte can give a wrong result and no error.
- **Queries:** no `or`, `not`, `having`, `offset` or `count(distinct)`, no computed group keys, no comparison of two columns, and no sorting of plain rows. A query has at most one inner join on one key.
- **Types:** decimal, list and struct columns are refused.
- **Different from DuckDB:** `x > 5` does not find NaN, and a sum beyond 64 bits is an error.
- **Parallel work:** the unit is a row group. ClickBench has 16 uneven ones, so cb20 gains only 2x to 4x from 8 threads. DuckDB gains 5x.
- **Memory:** queries keep decompressed chunks until the file is closed or `drop_cache()` is called. After all benchmark queries that is 884 MB, against 766 MB in DuckDB.
- **Small text chunks** are written slower than pyarrow writes them.
- **Hostile data:** the hash tables of groups and joins have no guard against chosen keys.

## Is this a standalone learning project?

**Yes, and it already is one.** The repository builds without hotkernels, because the kernels are copied in. I would order the parts like this for learning:

1. The file format and `mmap` reader. It is small, and it teaches the most per line.
2. Integer encodings and the sampling encoder.
3. Filters on encoded data. This idea helps queries most.
4. Strings and FSST.
5. The engine. It is the largest part, about 3,600 lines.

As a product, I would not start one more general file format. Vortex has similar ideas and about the same file sizes, and it is an established project. The part worth keeping is narrower: **a small C library that filters, groups and fetches rows from encoded columns without decoding them.** Other tools could call it.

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

Code, documents and results are in a local git repository. Nothing was pushed. The test data (0.5 GB) and the generated files in `build/` (13 GB) are not in git. You can delete `build/bench`, and the scripts write it again.
