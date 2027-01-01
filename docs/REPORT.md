# barrow: report

barrow is a columnar file format and a small query engine, built on the kernels of hotkernels. All five steps of the roadmap work. This report says what won, what lost, and what is not known.

## Short answer

**Yes, there are wins.** The idea that helps queries most is to work on the encoded data. Filters run on packed integers and dictionary codes, and blocks where no row passes are never decoded.

| Question | Result |
|---|---|
| Queries against DuckDB on its own file | Faster in 29 of 33 on 1 thread and in 30 on 8. Mean 2.0x and 1.8x |
| The 22 ClickBench queries among them | Mean 1.6x and 1.7x |
| Queries against DuckDB on zstd Parquet | Faster in 32 of 33 on 1 thread and in all on 8. Mean 4.8x and 4.4x |
| 9 more queries written to hurt barrow, against DuckDB's file | Loses **3 on 1 thread**, 1 on 8 |
| Size against zstd Parquet from pyarrow / DuckDB | ClickBench 22% / 36% **larger**, taxi 8% / 4% smaller, sensors 16% / 12% smaller |
| The same with `text="small"` | ClickBench 20% / 10% smaller |
| Write, 1 thread, against zstd Parquet from pyarrow / DuckDB | 1.5x to 4.2x / 1.3x to 2.9x faster |
| Open a file with 10,000 columns and read one | 0.13 ms. Parquet takes 9 ms, or 8 ms when its footer is already parsed |
| Read into Arrow, against Vortex | Faster in 6 of 8 cases. Slower on 3 ClickBench columns |

All means of speed-ups are geometric means. These limits belong next to the numbers:

- barrow's own functions cannot express 2 of the 43 ClickBench queries: Q27 and Q28 need `having`, and Q28 a regular expression too. When the times above were taken, it was 5. Four more ran in a simpler form, in both systems. DuckDB is a full SQL system, and barrow is not. As SQL all 43 run on barrow files, 4 of them with the help of DuckDB: see "SQL".
- 11 of the 33 queries were written for this project: 7 on taxi data and 4 on synthetic sensor data. The sensor data is smooth and suits barrow.
- The files have 2 to 15 million rows and fit into memory. ClickBench here means 2 of its 100 files.
- The speeds come from one Apple M1 Pro, except in the part "On x86-64". Other programs used less than 10% of it, except where a section says otherwise. Differences of a few percent are noise.
- **The speed tables are from before two changes of the defaults.** Their files were written with `text="auto"`, and barrow did not compare checksums. Without zstd, the first query on long text is faster than in the tables: see "What zstd for long text gives and costs". With checksums, a first query is slower: see "What checksums cost". Sizes are those of the present default, unless a line says otherwise.
- Every writer has its default settings. DuckDB's Parquet with zstd at level 9 has 147 MB for ClickBench. barrow's smallest file has 153.

## What was built

| Step | Content | State |
|---|---|---|
| 1. Format | Footer with fixed-size records, `mmap` reader, zone maps for row groups and for blocks of 1,024 packed values, checksums | Works |
| 2. Encoder | Picks and nests ten encodings by size and reading cost, from estimates and trials (constant, raw, bit-packed, decimal, dictionary, runs, sparse, FSST, common divisor, and zstd on request) | Works |
| 3. Nulls and strings | Validity bitmaps, sorted dictionaries with shared prefixes left out, FSST, zstd for long text on request, Arrow string views | Works |
| 4. Engine | Pruning, filters on encoded data, late materialization, hash group-by, hash join, threads that share row groups and parts of them | Works, with a small query language |
| 5. Access | `take` by row number, Arrow C data interface. pyarrow, DuckDB and polars read the results | Works |

AI agents wrote the code. No person has reviewed all of it. The core has about 18,800 lines of C, without the kernels and zstd. A thin Python layer sits on top.

## Queries

Time in ms, fastest of 7 rounds, files in memory. "New" opens the file for each round. "Open" reuses the file, and then barrow keeps its dictionaries decompressed. "New" is the careful comparison.

| Query | Threads | barrow, new | barrow, open | DuckDB file | DuckDB, zstd Parquet |
|---|---|---|---|---|---|
| cb20: search a word in URLs | 1 | 48.4 | 15.5 | 95.6 | 180 |
| | 8 | 8.1 | 2.7 | 18.1 | 29.6 |
| cb33: group by URL | 1 | 88.0 | 59.2 | 108 | 211 |
| | 8 | 16.7 | 11.7 | 23.6 | 39.8 |
| taxi1: two filters and a sum | 1 | 9.3 | 4.9 | 36.8 | 103 |
| | 8 | 2.9 | 1.0 | 6.2 | 18.3 |
| taxi2: group by payment type | 1 | 42.5 | 38.0 | 85.2 | 190 |
| | 8 | 6.9 | 5.2 | 12.8 | 29.6 |

All 33 regular queries, new file handle, against DuckDB's own file. Within 10% counts as a tie.

| Data | 1 thread | 8 threads |
|---|---|---|
| All 33 | 29 won, 1 tie, 3 lost, mean 2.0x | 30 won, 1 tie, 2 lost, mean 1.8x |
| ClickBench (22) | 18 won, 1 tie, 3 lost, mean 1.6x | 19 won, 1 tie, 2 lost, mean 1.7x |
| Taxi (7) | 7 won, mean 2.6x | 7 won, mean 1.9x |
| Sensors, synthetic (4) | 4 won, mean 5.4x | 4 won, mean 2.4x |
| All 33, rows in random order | 26 won, 3 ties, 4 lost, mean 1.8x | 29 won, 1 tie, 3 lost, mean 1.6x |
| File not in memory (14 queries) | not measured | 14 won, mean 2.0x |

None of the queries that barrow loses in memory were in the last test.

**DuckDB's times include SQL planning, and barrow has none.** Without the planning time, the means of 31 queries would fall from 2.2x to about 2.0x on 1 thread, and from 1.8x to about 1.4x on 8. This leaves out Q29, and cb06, where DuckDB does nearly nothing but planning. The correction is rough, and it probably takes away too much.

### Where barrow loses

| Query | Threads | barrow, new | DuckDB file | Reason |
|---|---|---|---|---|
| ClickBench Q29: 90 sums of one column (`adv1` in the scripts) | 1 | 43.6 | 8.3 | DuckDB rewrites the 90 sums into one sum and one count (`EXPLAIN` shows it). barrow does the same since this run, and then takes 2.5 ms: decision 120 |
| | 8 | 7.6 | 6.6 | |
| cb38: group by URL for one site | 1 | 25.8 | 18.4 | Decompressing the URL dictionaries with zstd. With the present default it takes 17 ms, and barrow wins |
| | 8 | 6.2 | 5.6 | |
| adv6: group by a time with many values | 1 | 29.5 | 20.5 | Groups are collected per worker and then merged |
| adv2: few rows join a table of 2 million | 1 | 8.9 | 7.0 | barrow reads and tests all 2 million keys of the joined table |
| | 8 | 3.7 | 2.6 | |
| adv3: filter on a joined table of 2 million | 1 | 8.6 | 7.5 | barrow looks up all 2 million rows in a small hash table |
| cb40 | 1 | 6.6 | 5.8 | Small query |

Only the reasons for adv2, adv3 and cb38 were measured. The others are inferences. With an open file, barrow loses only Q29 and adv6 on 1 thread, and only Q29 on 8 (7.4 against 6.6 ms).

**Row order matters.** ClickBench is stored in an order that puts equal users next to each other, and that suits barrow. In random order it loses three other queries on 1 thread: cb15 (34 against 27 ms), cb35 (33 against 21) and cb16 (57 against 51). On 8 threads it loses two very short ones: cb03 (1.4 against 0.9 ms) and cb07 (1.0 against 0.8).

### SQL

`bw.sql` answers any `SELECT` on barrow files. DuckDB reads the text and makes the plan, and barrow's own engine answers what it can. Of the 43 ClickBench queries, it answers 39 alone. For the other 4, it makes the groups and DuckDB works on these. None is left to DuckDB as a whole. All 43 give the same rows as on the Parquet files.

The table compares `bw.sql` with DuckDB on its own file and on zstd Parquet. Then it does the same for DuckDB alone over `bw.dataset`. The 19 other queries are on taxi, sensor and ClickBench data, and barrow answers all of them alone. A number above 1x means that the barrow file is faster. A tie is within 10%.

| M1 Pro | 1 thread | 8 threads |
|---|---|---|
| **43 ClickBench queries, `bw.sql`**, against DuckDB's own file | 1.36x: 32 won, 3 tied, 8 lost | 1.16x: 27 won, 4 tied, 12 lost |
| against zstd Parquet | 3.05x: 42 won, 1 tied, 0 lost | 2.51x: 42 won, 0 tied, 1 lost |
| The same with DuckDB alone, against DuckDB's own file | 0.76x: 7 won, 15 tied, 21 lost | 0.69x: 2 won, 6 tied, 35 lost |
| against zstd Parquet | 1.70x: 33 won, 6 tied, 4 lost | 1.48x: 38 won, 4 tied, 1 lost |
| **19 other queries, `bw.sql`**, against DuckDB's own file | 1.70x: 16 won, 0 tied, 3 lost | 1.27x: 13 won, 2 tied, 4 lost |
| against zstd Parquet | 4.31x: 19 won, 0 tied, 0 lost | 3.24x: 19 won, 0 tied, 0 lost |
| The same with DuckDB alone, against DuckDB's own file | 0.73x: 5 won, 3 tied, 11 lost | 0.50x: 0 won, 1 tied, 18 lost |
| against zstd Parquet | 1.86x: 15 won, 1 tied, 3 lost | 1.28x: 15 won, 1 tied, 3 lost |

The files have the default settings, and checksums are compared. Each round opens the barrow file again. All queries were measured in five complete runs with four rounds each, and the fastest round counts. Other work was going on on the computer: other programs used 1.9 of the ten cores in the median, and 8.1 in the worst moment. But the five runs agree. No mean in the table moves by more than 0.13 when one run alone is taken.

- **`bw.sql` is faster than DuckDB over the same file.** The mean is 1.79x on 1 thread and 1.69x on 8 for the 43 ClickBench queries, and 2.32x and 2.53x for the other 19.
- **Calculated values are new in barrow's own engine.** Six queries need them, and DuckDB answered these before, over `bw.dataset`:

    | ms, 1 thread / 8 threads | What it calculates | `bw.sql` | DuckDB alone, barrow file | DuckDB's own file |
    |---|---|---|---|---|
    | Q18 | the minute of a time, as a key | 57 / 11.8 | 101 / 23 | 85 / 21 |
    | Q27 | the average length of a text | 41 / 13.0 | 67 / 22 | 63 / 11.2 |
    | Q28 | a regular expression, as a key | 722 / 186 | 1385 / 236 | 1042 / 187 |
    | Q29 | 90 sums: `x`, `x + 1`, `x + 2` and so on | 12.2 / 11.8 | 9.1 / 8.2 | 9.1 / 7.3 |
    | Q39 | a `case` on a text, as a key | 82 / 22 | 104 / 33 | 87 / 24 |
    | Q42 | the start of the minute, as a key | 4.5 / 3.2 | 10.8 / 5.7 | 10.2 / 3.6 |

    A run in turn with the version before this shows what it brings: these six are 1.8 times as fast on 1 thread and on 8, and all 43 are 1.14 and 1.18 times as fast. The other 37 gain too, because a plan now costs 0.2 ms less. Q29 is the only one of the 43 that DuckDB alone still wins. barrow needs one sum and one count for it, and `f.query` takes 2.5 ms. The rest of the 12 ms is the plan: DuckDB reads and binds 90 sums twice, and barrow translates them. DuckDB works on barrow's groups in four queries: Q27 and Q28 have a condition on the groups, and Q28 a regular expression too. Q34 has a constant beside its key, and Q35 has keys that are made of another one.

- **The first rows in an order.** Q23 to Q26 are `ORDER BY` with `LIMIT 10` and without groups. On 1 thread they take 17.3, 2.1, 5.7 and 2.1 ms, and 355, 8.7, 7.7 and 9.2 with DuckDB alone. On DuckDB's own file it is 39, 3.5, 9.6 and 3.8.
- **`count(DISTINCT x)` by groups** is in six queries. On 8 threads they take 4.8, 6.8, 2.5, 2.7, 6.8 and 7.9 ms, and 7.4, 11.9, 3.8, 3.8, 10.7 and 16.0 with DuckDB alone.
- **It is slower where DuckDB answers**, such as for a `median`. The query is planned twice then, which takes 2 to 3 ms. No query of ClickBench is of this kind any more.
- **The plan costs 1 to 2 ms** in this benchmark, which opens the file again each time, compared with the same query as a call of `f.query`. In a loop over one open file it is 0.5 to 0.8 ms for the smallest queries, and more for those with many conditions. DuckDB on its own file answers `SELECT count(*)` in 0.5 ms, and `bw.sql` in 1.3.
- **Two old weak points are gone.** The join of 15 million taxi rows with 265 zones took 441 ms through DuckDB, because DuckDB does not know the sizes of the tables. barrow does it in 47. ClickBench Q23, `SELECT *` with a `LIKE` and an `ORDER BY`, took 355 ms. Now barrow answers it in 17.3. On DuckDB's own file it is 39.
- With `bw.dataset` on a connection of your own, the numbers for "DuckDB alone" hold. For joins there, a setting of DuckDB that keeps the order of the query helps: it took 275 ms and not 433 on 1 thread, and 45 ms and not 251 on 8. See decision 67.

An older run on the x86-64 desktop has DuckDB alone, with `text="auto"` and without checksums: 0.80x and 0.62x against DuckDB's own file, and 1.59x and 1.20x against zstd Parquet.

`bench/sql.py` measures this, and `bench/results/sql.json` has all numbers.

## Size and write time

Size in MB. Bold is the smallest with default settings. Write time in seconds, 1 thread / 8 threads. pyarrow writes on one thread only.

| | ClickBench | Taxi | Sensors (synthetic) |
|---|---|---|---|
| barrow | 231 (2.5 / 0.69) | **179** (2.0 / 0.41) | 93 (0.24 / 0.09) |
| barrow, `text="auto"` | 203 (2.6 / 0.69) | the same | the same |
| barrow, `text="small"` | 153 (4.7 / 1.66) | the same | the same |
| Parquet snappy, pyarrow | 294 (3.7) | 257 (4.6) | 163 (0.80) |
| Parquet zstd, pyarrow | 190 (4.3) | 194 (5.2) | 111 (1.01) |
| Parquet zstd, DuckDB | **170** (3.6 / 1.02) | 188 (4.7 / 0.74) | 105 (0.69 / 0.14) |
| DuckDB file | 347 (5.9 / 1.08) | 305 (7.4 / 1.09) | **89** (1.30 / 0.20) |
| Vortex | 233 (5.2 / 1.31) | 191 (5.0 / 1.71) | 96 (0.56 / 0.15) |
| Lance | 691 (2.7 / 1.07) | 560 (1.1 / 0.48) | 208 (0.10 / 0.07) |

## What zstd for long text gives and costs

By default, barrow has no general compressor, and its ClickBench file is 22% larger than Parquet from pyarrow. Four text columns are the reason. The writer can compress long text with zstd. The option `text` says where.

| `text` | ClickBench | Used for |
|---|---|---|
| `"fast"`, the default | 231 MB | never zstd |
| `"auto"` | 203 MB | the entries of dictionaries, where zstd saves 15% of their text: addresses, page titles |
| `"small"` | 153 MB | all text where it saves 10% of the bytes, at level 9 |
| Parquet zstd, pyarrow / DuckDB | 190 / 170 MB | |

The taxi and sensor files have no long text and do not change.

**The price is the first read of long text.** zstd decompresses 2 to 4 times slower than FSST. This table has the queries where it matters. It shows DuckDB's time on its own file divided by barrow's with a new handle, on 1 / 8 threads. Below 1, barrow loses. It comes from a run of its own (`bench/text.py`), so it differs a little from the tables above.

| Query | `"fast"` | `"auto"` | `"small"` |
|---|---|---|---|
| cb20: a word in `URL` | 2.59 / 2.95 | 1.99 / 2.30 | 1.77 / 2.18 |
| cb21: the same, and more | 2.75 / 2.60 | 1.97 / 2.03 | 1.56 / 1.79 |
| cb33: group by `URL` | 1.43 / 1.58 | 1.24 / 1.47 | 1.21 / 1.40 |
| cb36: the same for one site | 1.36 / 1.51 | 1.03 / 1.45 | 1.11 / 1.30 |
| cb38: the same with fewer rows | 1.13 / 1.27 | **0.75** / 1.12 | **0.82** / 0.96 |
| adv4: group by `URL` of a joined table | 1.42 / 1.31 | 1.15 / 1.21 | 0.94 / 1.11 |
| adv7: a word in `OriginalURL` | 1.99 / 3.47 | 1.46 / 2.80 | 1.08 / 2.40 |
| adv8: smallest and largest strings | 1.72 / 1.79 | 1.15 / 1.30 | 1.11 / 1.21 |

Bold: barrow loses by more than 10%.

**The default was `"auto"` at first. Now it is `"fast"`.** I had set a rule before I measured: no ClickBench query may turn from a win of more than 10% into a loss of more than 10%. At first, `"auto"` also compressed text outside of dictionaries. That gave 165 MB, less than Parquet, and I said that it passed the rule. That was a mistake, for two reasons:

- I had tested only the stored order of ClickBench, which puts equal addresses next to each other. In random order, few addresses fit into dictionaries. Then cb38 took 140 ms and not 17, because zstd opens 256 KB of text to give one string. barrow went from 4.9x to 0.6x of DuckDB's speed. Most tables are not sorted like ClickBench.
- cb38 breaks the rule in the stored order as well. On a busy computer it had looked like a tie without zstd. On a quiet one it is a win of 1.13x.

So `"auto"` now uses zstd only for dictionaries, which a query needs as a whole anyway. In random order, no win is lost then. But cb38 in the stored order still goes from 1.13x to 0.75x on 1 thread. Taken strictly, the rule says that zstd should be off by default, and now it is. That costs 28 MB. Decisions 51 and 79 in [DECISIONS.md](DECISIONS.md) have the numbers and the reasons.

- **`"small"` is for files that you store, or read as a whole.** Its first queries are slower, and 100 random documents of 6 KB take 23 ms and not 4. With an open file it is the fastest of the three, because it keeps the text in memory: a search in `URL` takes 5 ms and not 16.
- **`"auto"` is for files that are mostly not in memory.** Then zstd costs almost nothing. On 8 threads, all 16 queries on text took between 6% less and 5% more time with `"auto"` than with `"fast"`. There is less to read.

### A setting for each column

The option `text` also takes a dict with a setting for each column. So a file can use zstd for the long text that queries rarely read, and FSST for the rest. In ClickBench, `Referer` and `OriginalURL` are such columns. None of the 33 queries reads them:

```python
bw.write_table(hits, "hits.brw", text={"Referer": "small", "OriginalURL": "small"})
```

Size in MB, and the time to write in seconds on 1 / 8 threads:

| | Stored order | Random order | Write |
|---|---|---|---|
| `"fast"`, the default | 231 | 438 | 2.5 / 0.7 |
| `"small"` for the two columns | 185 | 373 | 3.7 / 1.5 |
| `"small"` for all | 153 | 304 | 4.8 / 1.6 |
| Parquet zstd, pyarrow | 190 | 326 | |
| Parquet zstd, DuckDB | 170 | 315 | |

- **The file gets 20% smaller.** It is then 3% smaller than Parquet from pyarrow, and still 8% larger than from DuckDB.
- **In random order it stays larger than Parquet**, by 14% and 18%. By default it is 34% and 39% larger there. The reason is `URL`: without dictionaries it takes 101 MB with FSST, against about 50 in Parquet with zstd.
- **Every other column has the same bytes as before.** A test compares them. So only queries that read one of the two columns can change.

This table has all of these queries: DuckDB's time on its own file divided by barrow's with a new handle, on 1 / 8 threads. Below 1, barrow loses. The first three are from the 9 queries that were written to hurt barrow. The others are ClickBench as SQL over `bw.dataset`.

| Query | Stored: `"fast"` | the two `"small"` | all `"small"` | Random: `"fast"` | the two `"small"` | all `"small"` |
|---|---|---|---|---|---|---|
| adv7: a word in `OriginalURL` | 1.87 / 3.21 | 1.09 / 2.43 | 1.09 / 2.40 | 2.14 / 1.84 | 1.26 / 1.15 | 1.26 / 1.15 |
| adv8: smallest and largest strings | 1.62 / 1.74 | 1.33 / 1.41 | 1.10 / 1.18 | 1.21 / 1.24 | 0.95 / 1.01 | 0.76 / 0.81 |
| adv9: all columns of 232 rows | 1.55 / 1.79 | 1.25 / 1.49 | 1.07 / 1.32 | 1.66 / 1.51 | 1.24 / 1.19 | 0.97 / 0.94 |
| Q23 as SQL: the first 10 of these rows by time | 0.11 / 0.30 | 0.10 / 0.30 | 0.10 / 0.28 | 0.41 / 0.37 | 0.35 / 0.36 | 0.32 / 0.34 |
| Q28 as SQL: a regular expression on `Referer` | 0.76 / 0.80 | 0.75 / 0.79 | 0.75 / 0.79 | 1.16 / 1.14 | 1.12 / 1.11 | 1.12 / 1.09 |
| Q39 as SQL: group by `Referer` and more | 0.87 / 0.76 | 0.81 / 0.72 | 0.76 / 0.69 | 1.65 / 1.30 | 0.99 / 0.96 | 0.69 / 0.71 |

- **No clear win turns into a clear loss.** Clear means more than 10%, as in decision 51. But some wins become ties: adv7 on one thread in the stored order, and adv8 and Q39 in random order.
- **With `"small"` for all columns, the rule breaks.** In random order, adv8 and Q39 are clear losses then.
- **The price is the first read of the two columns.** In the stored order and on one thread, a word in `OriginalURL` takes 48 ms and not 28. In random order, Q39 takes 228 ms and not 137. On 8 threads, 100 random rows of both columns take 13 ms and not 8.

`bench/text_columns.py` measures all of this, with checksums, and `bench/results/text_columns.json` has the numbers.

## What exact decimals cost

Money needs exact sums. With floats, the prices of the table below add up to 152,944,159,450.22998. The exact sum is 152,944,159,450.23. barrow stores a decimal as a whole number, here of cents, and adds up whole numbers. Decisions 82 to 89 have the details.

The table is invented. It has 4 million rows like `lineitem` of the TPC-H benchmark, and four of its eight columns are money: `decimal(15,2)`, or the same values as `float64`. Size in MB:

| | Decimals | Floats |
|---|---|---|
| barrow | **31.9** | **32.0** |
| Parquet zstd, DuckDB | 36.6 | 39.7 |
| DuckDB file | 40.4 | 35.9 |

Times in milliseconds, 1 thread / 8 threads. The queries are the sum of one column, and Q6 and Q1 of TPC-H. DuckDB computes with decimals in all three columns. All exact results are equal, to the last digit.

| | barrow, decimals | barrow, floats | DuckDB file | DuckDB on Parquet | DuckDB on barrow |
|---|---|---|---|---|---|
| Sum | **0.36** / **0.25** | 2.01 / 0.40 | 2.94 / 1.11 | 46.7 / 9.2 | 11.6 / 3.4 |
| Q6: three filters, one product | **0.70** / **0.25** | 0.84 / 0.26 | 3.05 / 1.46 | 16.8 / 5.2 | 2.4 / 2.1 |
| Q1: groups, eight aggregates | **26.0** / **3.9** | 27.5 / 4.0 | 34.4 / 7.1 | 122 / 21.4 | 118 / 23.3 |

- **Exact is not slower than rounded here.** The sum is 5.6 times faster on one thread, because it adds up packed integers without unpacking them into an array. For the products, the zone maps prove that 64 bits are enough, so no row is checked.
- **SQL through DuckDB can be slow.** Q1 takes 118 ms on a barrow file and 34 on DuckDB's own. The reading is not the reason: from an Arrow table in memory, DuckDB needs as long. With floats it takes about 16% less.
- **Reading costs twice as much as for floats.** The four columns take 18.3 ms and not 8.1 on one thread, and 4.5 and not 2.0 on 8. An Arrow decimal has 16 bytes and a float 8.
- **Tables without decimals pay nearly nothing.** Against the version before, the queries of this report take 0.8% more CPU time on average, on one thread. The largest difference that stayed when we measured again is 3%, for ClickBench Q31. The files are the same, byte for byte.

`bench/decimals.py` measures the two tables and the reading, and `bench/results/decimals.json` has the numbers. Other programs used the computer at the same time, so each time is the fastest of 60 rounds.

## What OR and NOT bring

At first, a filter could only join its conditions with AND. `query` and `scan` refused an OR between two columns, and in SQL pyarrow tested it on decoded columns. Now barrow tests AND, OR and NOT in any mix, also in joins, scans, polars and SQL. The files did not change. Decisions 92 to 98 have the details.

Seven queries, each with a count and one sum, on the taxi file and the ClickBench file. Times in milliseconds, 1 thread / 8 threads, with files that are open and in memory. The last column is SQL through `bw.dataset`.

| Filter | Rows that pass | barrow | DuckDB file | DuckDB on Parquet | DuckDB on barrow |
|---|---|---|---|---|---|
| `trip_distance < 1 OR trip_distance > 20` | 27.8% | **12.4** / **2.29** | 73.4 / 16.4 | 124 / 31.2 | 73.7 / 21.7 |
| `tip_amount > 20 OR fare_amount > 100` | 0.1% | **3.37** / **0.86** | 85.4 / 18.3 | 157 / 32.8 | 77.3 / 23.7 |
| `pickup_location_id IN (132, 138) OR dropoff_location_id IN (132, 138)` | 6.4% | **9.11** / **1.61** | 91.2 / 21.4 | 194 / 42.7 | 11.0 / 5.36 |
| `SearchPhrase <> '' OR AdvEngineID <> 0` | 10.5% | **1.68** / **0.47** | 12.9 / 4.51 | 36.9 / 15.5 | 3.41 / 2.97 |
| `URL LIKE '%google%' OR Title LIKE '%Google%'` | 0.1% | **18.8** / **3.65** | 143 / 25.9 | 358 / 84.3 | 146 / 37.7 |
| `(RegionID = 229 AND AdvEngineID <> 0) OR (CounterID = 62 AND ResolutionWidth > 1900)` | 8.1% | **1.41** / **0.38** | 8.48 / 2.76 | 17.8 / 6.23 | 3.09 / 2.58 |
| `RegionID NOT IN (229, 2, 208)` | 47.3% | **2.64** / **0.53** | 9.48 / 2.92 | 13.0 / 4.81 | 4.33 / 2.69 |

- **barrow is faster on all seven**, against DuckDB's own file by 3.6x to 25x on one thread. We chose queries that spend their time in the filter, and that is what barrow does best. barrow also keeps dictionaries of an open file in memory, and DuckDB's times include its planning. So do not read this as a mean over all queries.
- **SQL gains where DuckDB hands over the filter.** That is so for four of the seven. With the version before, the two lists took 235 / 277 ms, and `SearchPhrase <> '' OR AdvEngineID <> 0` took 32 / 34 ms, because pyarrow tested them.
- **For the other three, SQL stays as slow as before.** DuckDB 2.0 hands over no `>` on floats and no `LIKE`, and one such part keeps the whole OR. `where` of `bw.dataset` is the way around it.
- **An OR costs about as much as its parts, or less.** The second condition looks only at rows that did not pass the first. On one thread, the two lists take 9.11 ms together, and 6.78 and 4.26 ms alone. Over the six filters with an OR, the time is between 18% less and 4% more than the sum of the parts.
- **Long lists of numbers became quicker, also without OR and NOT.** On 2 million random numbers, `NOT IN` with 90 constants takes 7 ms in SQL on one thread, and took 28 ms before. Lists of 17 to 32,768 numbers gain.
- **Queries without OR and NOT take about as long as before.** Over the benchmark queries on one thread, the CPU time was 0.4% to 1.6% higher on average, in three runs. Queries of a millisecond or more were at most 4% slower. Some very short ones lose 0.01 ms, which is 5% of sens2.
- **This opened none of the ClickBench queries that `query` could not express then.** They needed `count(distinct)`, `having` or computed keys as well.

`bench/conditions.py` measures the table, and `bench/results/conditions.json` has the numbers. Other programs used the computer heavily at the same time, so each time is the fastest of 15 rounds.

## Reading into Arrow

Time in ms, 1 thread / 8 threads, plain strings, files in memory. DuckDB was not measured as a reader.

| | barrow | Parquet, best of pyarrow and polars | Vortex | Lance |
|---|---|---|---|---|
| ClickBench, all columns | 438 / 77 | 764 / 114 | 498 / 104 | 1,324 / 338 |
| ClickBench, 3 columns | 69 / 14 | 84 / 46 | **48 / 10** | 141 / 53 |
| Taxi, all columns | 295 / 58 | 928 / 142 | 497 / 84 | 549 / 136 |
| Taxi, 3 columns | 48 / 11 | 210 / 85 | 136 / 22 | 140 / 44 |

One of the 3 ClickBench columns is `URL`. These files had `text="auto"`. In a run of its own, all columns of ClickBench take 373 / 74 ms with the present default, 416 / 76 with `"auto"`, and 435 / 75 with `"small"`.

## Random rows

Median ms for 1 / 100 / 10,000 random rows of 4 columns.

| | ClickBench | Taxi |
|---|---|---|
| barrow, open file | 0.012 / 0.047 / 0.82 | 0.013 / 0.056 / 0.42 |
| Vortex, open file | 0.39 / 3.3 / 4.7 | 0.11 / 2.0 / 5.7 |
| Lance, open file | 0.19 / 3.9 / 80 | 0.20 / 5.0 / 98 |
| DuckDB file | 0.89 / 5.3 / 11 | 0.75 / 2.5 / 11 |
| barrow, new | 1.2 / 7.4 / 7.9 | 0.12 / 1.9 / 2.9 |
| Vortex, new | 0.77 / 4.8 / 6.3 | 0.36 / 2.7 / 7.3 |
| Lance, new | 0.90 / 5.0 / 75 | 0.51 / 6.8 / 100 |
| Parquet, DuckDB | 8.6 / 21 / 23 | 3.5 / 20 / 42 |
| Parquet, pyarrow | 7.3 / 113 / 113 | 1.6 / 89 / 150 |

The fast "open file" rows have a price: barrow keeps 97 MB of decompressed ClickBench data in memory. With the present default it is more, because a dictionary without zstd gets room for 8 times its compressed size. With a new handle, Vortex wins in all three ClickBench cases, and Lance wins for 1 and 100 rows.

## Many files and new rows

`bw.open("logs/*.brw")` opens many files as one table, and `bw.append_table` adds rows to a file. This test has a made-up table of 4,000,000 rows, 200 days of trips in the order of time. It is cut into 1, 4, 200 and 2,000 files. Each engine takes 8 threads, the files are in memory, and the median of nine rounds counts.

| ms, 8 threads | 1 file: open | new | DuckDB | 200 files: open | new | DuckDB | 2,000 files: open | new | DuckDB |
|---|---|---|---|---|---|---|---|---|---|
| `sum(fare)` by a text with 500 values | 2.3 | 3.3 | 7.8 | 2.9 | 7.9 | 18.2 | 14.3 | 49 | 127 |
| count and average by a number, with a filter | 2.1 | 3.5 | 17.1 | 2.6 | 7.5 | 27 | 7.0 | 42 | 136 |
| `sum(fare)` of one day | 0.5 | 1.1 | 1.7 | 0.7 | 5.2 | 13.3 | 1.2 | 32 | 108 |
| `count(distinct id)`, all different | 23 | 24 | 38 | 29 | 34 | 46 | 32 | 64 | 144 |
| the ten dearest trips | 0.7 | 1.9 | 9.4 | 0.9 | 5.2 | 18.3 | 2.0 | 33 | 131 |
| 12,000 rows by a filter | 1.6 | 3.5 | 26 | 2.6 | 8.0 | 35 | 8.2 | 47 | 153 |

- **"open"** is `bw.sql` on a table that is open already. **"new"** has the pattern in the query, so it opens all files each time. **DuckDB** reads zstd Parquet files that are cut in the same way, also by a pattern, and keeps their footers in memory.
- **With the pattern in the query, barrow is 1.3x to 7.5x as fast as DuckDB on Parquet** in this test. DuckDB's times include the planning of its SQL, and so do those of barrow.
- **The number of files costs little until it is large.** To open one file takes 0.1 ms, 200 files 3.3 ms, and 2,000 files 31 ms. With 2,000 files, a row group has only 2,000 rows, and each needs a look at its own dictionaries. So on an open table the first query takes six times as long as on one file. With the opening, it is 15 times.
- **Files that cannot have matching rows cost nothing but their footers.** One day is in 10 of the 2,000 files. The sum takes 1.2 ms on the open table, and 32 ms with the opening.
- **2,000 files are larger than one.** They have 43 MB and one file has 37, because each has its own dictionaries. zstd Parquet has 70 and 60 MB.
- **On the x86-64 desktop, DuckDB counts different values faster.** `count(distinct id)` takes 70 to 91 ms in barrow and 27 to 59 in DuckDB. The other five queries take DuckDB 1.0x to 8.2x as long.

New rows for the file with all 4,000,000 rows, in ms on the M1 Pro with APFS:

| New rows | `append_table` | a file of their own | all rows again |
|---|---|---|---|
| 1 | 5.2 | 0.6 | 117 |
| 1,000 | 5.5 | 1.2 | 121 |
| 100,000 | 8.5 | 3.6 | 121 |
| 1,000,000 | 34 | 30 | 147 |

- **To add rows, the last row group is written again.** Its rows, here 67,840, are read back, encoded again and written. The other 30 row groups stay as they are.
- **A file of its own is cheaper for few rows.** But then the table has one more file to open.
- On a file system that cannot share the bytes of two files, such as ext4, a copy of the old bytes comes on top. On the x86-64 desktop with ext4 it was 19 ms for 1,000 rows, against 0.7 for a file of their own and 100 for all rows again. There, "all rows again" is the mean of two rounds only.

`bench/many.py` measures this, and `bench/results/many.json` has all numbers.

## Joins of several tables

The [Star Schema Benchmark](https://www.cs.umb.edu/~poneil/StarSchemaB.PDF) has 13 queries. Each joins a table of 6 million order lines with one to four smaller tables: days, customers, suppliers and parts. `bench/ssb.py` makes the data itself, after the published description. So these are not the rows of the official generator, and the times cannot be compared with published ones. "barrow" is `bw.sql` on open files. DuckDB answers the same text, once on tables of its own in memory, and once on zstd Parquet files. All take 8 threads and give the same answers. The median of nine rounds counts:

| ms, 8 threads | barrow | DuckDB's tables | zstd Parquet | x86-64: barrow | DuckDB's tables | zstd Parquet |
|---|---|---|---|---|---|---|
| 1.1 | 2.9 | 4.8 | 18.4 | 3.6 | 5.3 | 16.5 |
| 1.2 | 2.1 | 4.2 | 16.9 | 2.8 | 4.4 | 14.8 |
| 1.3 | 2.1 | 3.7 | 16.4 | 2.5 | 3.9 | 13.1 |
| 2.1 | 4.7 | 7.7 | 26.4 | 5.8 | 7.5 | 23.3 |
| 2.2 | 4.1 | 7.4 | 26.3 | 5.0 | 7.5 | 21.0 |
| 2.3 | 3.9 | 5.7 | 22.9 | 5.1 | 5.7 | 19.4 |
| 3.1 | 5.9 | 9.8 | 25.5 | 7.2 | 9.3 | 21.0 |
| 3.2 | 4.1 | 6.2 | 20.1 | 4.8 | 6.2 | 18.3 |
| 3.3 | 3.5 | 4.9 | 17.1 | 4.2 | 5.3 | 15.9 |
| 3.4 | 3.1 | 4.7 | 14.0 | 4.0 | 4.9 | 12.5 |
| 4.1 | 6.5 | 10.9 | 34.7 | 8.8 | 10.4 | 29.4 |
| 4.2 | 7.5 | 11.8 | 34.8 | 8.0 | 11.4 | 29.5 |
| 4.3 | 5.3 | 8.3 | 30.7 | 5.7 | 8.2 | 26.6 |
| all 13 | 55.7 | 90.1 | 304 | 67.4 | 90.0 | 261 |

- **barrow is faster in all 13 queries.** On the M1 Pro, DuckDB takes 1.4x to 2.0x as long on tables of its own, and 4.3x to 8.0x on zstd Parquet. On the x86-64 desktop it is 1.1x to 1.6x, and 2.9x to 5.3x.
- **The SQL text costs about 2 ms for each query.** DuckDB reads it and makes a plan, and barrow translates that. Through `f.query`, all 13 queries take 30 to 34 ms on the M1 Pro, and 55 to 58 as SQL.
- **The five files have 109 MB**, and 182 as zstd Parquet.
- **The times vary a little.** In six runs on the M1 Pro, one of them with an earlier version, the sum was 55 to 58 ms for barrow and 87 to 95 for DuckDB. On the x86-64 desktop, other programs ran at the same time. In eight runs it was 67 to 103 ms, and 90 to 140. For each computer, the table has a run of the present version in which DuckDB was among its fastest.

Other kinds of joins, on a made-up table of 2 million rows, with 8 threads:

| ms | barrow | DuckDB on the barrow files | DuckDB's own tables |
|---|---|---|---|
| groups by a column of a table with 280 rows | 2.0 | 31 | 2.9 |
| the same, and a second table with a filter | 2.2 | 41 | 4.7 |
| the same as the first, as a `left join` | 2.0 | 30 | 7.8 |
| groups by a column of a table with 100,000 rows | 4.8 | 50 | 7.9 |
| the same, with a filter that leaves 1 of 72 of these rows | 1.5 | 15 | 2.8 |
| a table that is joined to a joined one | 3.2 | 25 | 4.7 |
| `sum(a.x * b.y)`, by a text of `a` with 500 values | 2.3 | 8.5 | 7.9 |
| `sum(case when b.y = … then a.x end)`, by the same text | 2.9 | 9.6 | 8.4 |
| `where x in (select …)` | 1.0 | 4.9 | 2.3 |
| `where x not in (select …)` | 1.2 | 5.2 | 3.1 |
| `where exists (…)` | 1.5 | 5.8 | 2.7 |
| `where not exists (…)` | 1.8 | 5.9 | 3.5 |
| `left join … where y is null` | 1.0 | 4.9 | 3.1 |
| 280 rows `left join` the 2 million | DuckDB answers | 25 | 8.1 |
| 100,000 rows `left join` the 2 million | DuckDB answers | 49 | 14 |

- **A small table that is left joined to a large one is the weak place.** The large one must be in memory, and one thread of barrow builds the table that finds its rows. So `bw.sql` hands it to DuckDB, which reads the barrow file ([decision 146](DECISIONS.md)). On its own tables, DuckDB is more than three times as fast as that.

`bench/ssb.py` measures the first table, and `bench/results/ssb.json` has its numbers. The second one is from single tries during the work.

### TPC-H

TPC-H has 22 queries over eight tables. They are harder than those above: they compare columns with one another, join on two columns, and nine of them have queries inside of queries. `bench/tpch.py` makes the data itself, as `bench/ssb.py` does, with 6 million order lines. So these are no official results. barrow answers 14 queries alone. In 5 more, 8, 11, 14, 17 and 22, it makes the groups, and DuckDB does the last calculation. Here are these 19, measured like the table above:

| ms, 8 threads | What is in it | barrow | DuckDB's tables | zstd Parquet | x86-64: barrow | DuckDB's tables | zstd Parquet |
|---|---|---|---|---|---|---|---|
| 1 | one table, 8 aggregates | 12.8 | 22.1 | 48.9 | 11.4 | 20.5 | 33.6 |
| 3 | 3 tables, the ten largest groups | 7.2 | 10.6 | 37.5 | 10.0 | 10.6 | 33.4 |
| 4 | `exists`, and `commit < receipt` in it | 11.0 | 9.4 | 22.8 | 13.1 | 8.7 | 18.1 |
| 5 | 6 tables, a circle of conditions | 10.3 | 11.5 | 41.3 | 12.4 | 10.0 | 31.6 |
| 6 | one table, one sum | 2.6 | 4.9 | 27.2 | 3.3 | 4.4 | 20.7 |
| 7 | 6 tables, `or` over two of them | 8.3 | 11.2 | 40.4 | 12.0 | 11.3 | 35.5 |
| 8 | 8 tables, `case` | 8.6 | 10.9 | 46.6 | 9.3 | 9.4 | 37.0 |
| 9 | 6 tables, a join on two columns | 22.4 | 29.8 | 78.9 | 35.2 | 26.0 | 67.3 |
| 10 | 4 tables, 7 keys | 12.6 | 22.4 | 69.6 | 15.7 | 23.3 | 63.7 |
| 11 | groups that are larger than a share of the whole | 7.5 | 3.7 | 11.5 | 7.3 | 3.5 | 9.2 |
| 12 | 2 tables, two comparisons of dates | 7.4 | 11.7 | 27.9 | 8.2 | 9.6 | 20.1 |
| 14 | 2 tables, `case` with `like` | 5.8 | 10.1 | 35.6 | 6.1 | 8.2 | 30.3 |
| 15 | a `with` that is used twice, for the largest group | 6.3 | 6.8 | 29.5 | 7.0 | 5.6 | 22.8 |
| 17 | less than a fifth of the average for the same part | 7.8 | 10.4 | 41.4 | 8.3 | 8.3 | 32.1 |
| 18 | `in` with the groups of a large table | 27.1 | 23.9 | 45.1 | 51.8 | 21.4 | 38.5 |
| 19 | 2 tables, `or` over both | 6.2 | 19.7 | 39.6 | 6.1 | 15.7 | 31.3 |
| 20 | `in` inside of `in`, and more than half of a sum | 10.5 | 9.7 | 31.9 | 11.5 | 9.0 | 28.9 |
| 21 | `exists` and `not exists` with `<>` | 30.0 | 21.0 | 69.7 | 37.6 | 19.3 | 61.1 |
| 22 | customers without orders, above the average | 14.1 | 13.3 | 30.3 | 13.5 | 13.3 | 27.5 |
| sum of 19 | | 219 | 263 | 776 | 280 | 238 | 642 |
| the other 3, by DuckDB | | 109 | 53 | 92 | 101 | 41 | 69 |

- **All 22 queries together take about as long as in DuckDB on the M1 Pro**: 328 ms, and 316 with its own tables. Before barrow could run queries of several steps, they took 1.5 times as long. On the x86-64 desktop they still take 1.4 times as long: 381 ms and 279.
- **barrow is faster in 13 of the 19 on the M1 Pro, and in 8 on the x86-64 desktop.** The mean is 1.24x and 0.95x against DuckDB's own tables, and 3.8x and 2.7x against zstd Parquet.
- **Seven of the 19 went to DuckDB before**, because they have queries inside of queries. These are 11, 15, 17, 18, 20, 21 and 22. When DuckDB read the barrow files, they took 239 ms in sum, and now they take 103. DuckDB on its own tables needs 89. So this is mostly a loss that became smaller, and a small win for 15 and 17.
- **Where barrow is slower:** 4 and 21 must compare two dates for each of the 6 million order lines. Such a comparison unpacks both columns, and no block can be skipped. 18 makes a group for each of 1.5 million orders, and its hash table does not fit into the cache. This costs more on the desktop: 52 ms against 21. In 11, each step is small, and DuckDB needs less than 4 ms for everything.
- **The other three are a loss.** DuckDB answers 2, 13 and 16, and needs twice as long over barrow files as over its own tables. What is missing is only a `like` with text at the end or on both sides of a `%`, such as `like '%BRASS'` and `like '%a%b%'`.

## On x86-64

All tables above are from the Apple M1 Pro. The same scripts ran on an x86-64 desktop with AVX2 and Linux, with the same versions of all programs. Other programs used little of it. The runs in this section are older than two changes: the default for long text was `text="auto"` (203 MB for ClickBench), and barrow did not compare checksums. They were not repeated. Only `bench/many.py`, `bench/ssb.py` and `bench/tpch.py` are newer. So do not compare these numbers directly with the tables above. With checksums, the means of all 33 were 1.8x and 1.5x: see "What checksums cost". New file handle, against DuckDB's own file:

| Data | 1 thread | 8 threads |
|---|---|---|
| All 33 | 27 won, 3 ties, 3 lost, mean 2.0x | 29 won, 2 ties, 2 lost, mean 1.7x |
| ClickBench (22) | 16 won, 3 ties, 3 lost, mean 1.6x | 18 won, 2 ties, 2 lost, mean 1.7x |
| Taxi (7) | 7 won, mean 2.6x | 7 won, mean 1.9x |
| Sensors, synthetic (4) | 4 won, mean 3.9x | 4 won, mean 1.5x |
| 9 queries written to hurt barrow | 3 won, 2 ties, 4 lost | 5 won, 1 tie, 3 lost |
| All 33, rows in random order | 25 won, 4 ties, 4 lost, mean 2.0x | 30 won, 1 tie, 2 lost, mean 1.6x |
| File not in memory (14 queries) | not measured | 12 won, 2 ties, mean 1.8x |
| All 33, against zstd Parquet | 32 won, 1 lost, mean 4.0x | 32 won, 1 lost, mean 3.6x |

**Times on 8 threads vary a lot there.** The processor has 6 fast and 8 slow cores, and a query may get any of them. In four runs, the mean of all 33 was 1.4x, 1.7x, 1.8x and 1.8x. So each time for 8 threads and the stored order is the median of four runs. The other rows come from one run.

- **The wins are there, but smaller.** DuckDB gains more from this computer than barrow does.
- **zstd in dictionaries (`text="auto"`) pays when files are not in memory.** 13 of 16 queries on text were faster than with `text="fast"`, by up to 22%.
- cb38 and Q29 are lost there as well, and cb40 on 1 thread. cb38 is lost because of zstd. With `text="fast"`, now the default, barrow is 1.13x as fast as DuckDB there on 1 thread, and 1.69x on 8.
- **On 8 threads, much of the lead is DuckDB's planning time.** Without it, barrow wins 17 of 32 queries, and DuckDB wins 9.
- Writing on 1 thread is 1.1x to 2.7x faster than zstd Parquet from pyarrow, and 1.4x to 2.5x faster than from DuckDB. On 8 threads, DuckDB writes ClickBench faster than barrow (0.86 and 1.15 s).

## What checksums cost

barrow compares each column chunk with its checksum before the first use. So a file that was damaged before it was opened gives an error and not a wrong result. Before this was the default, 95 of 100 files with one changed bit gave a wrong sum and no error.

DuckDB's time on its own file divided by barrow's, new file handle, geometric mean of the 33 regular queries:

| | Without the check | With it | All 42 queries take |
|---|---|---|---|
| M1 Pro, 1 thread | 2.0x, 29 won, 3 lost | 1.8x, 28 won, 3 lost | 5% longer |
| M1 Pro, 8 threads | 1.8x, 30 won, 2 lost | 1.8x, 31 won, 2 lost | 2% longer |
| x86-64, 1 thread | 1.9x, 27 won, 2 lost | 1.8x, 27 won, 5 lost | 9% longer |
| x86-64, 8 threads | 1.6x, 28 won, 2 lost | 1.5x, 24 won, 4 lost | 10% longer |

Single runs with 8 threads vary a lot on the x86-64 computer, because it has fast and slow cores. So that row has the medians of four runs each. The rows for x86-64 were measured before threads shared parts of a row group.

- An open file checks each chunk once, so later queries cost the same as without the check.
- Fast sums and filters over many bytes lose most: up to 1.9x as long on the M1 and 2.1x on the x86-64 computer.
- **Calls that need few bytes of large chunks are the worst case.** They take up to 3.3x as long on the M1, and up to 24x on the x86-64 computer. Example there: counting the nulls of 4 million random floats takes 2.3 ms and not 0.09. The reason is the format, which has one checksum for a whole chunk.
- A scan of all columns takes 1 to 2% longer on ClickBench and taxi data, and `take` with a new handle 2 to 30% longer.
- For files that are not in memory the difference is mostly small.

`bw.open(path, verify=False)` switches the check off. [PYTHON_API.md](PYTHON_API.md#damaged-files) has more numbers, and `bench/verify.py` measures them.

## What each idea is worth

Each query idea can be switched off. The table shows how much slower a query gets (1 thread, open file).

| Idea | Effect when it is off |
|---|---|
| Filters on encoded data | cb21 10x, sens2 8.2x, taxi4 5.7x, cb20 2.9x, taxi1 2.6x |
| Late materialization (decode a column only where rows pass) | taxi4 10x, sens3 6.3x, cb21 3.6x, taxi1 1.9x |
| Group-by on dictionary codes and on runs | cb37 4.0x, cb16 2.6x, taxi2 2.4x, cb15 2.3x |
| Zone maps of row groups | Almost nothing in most queries. min and max of strings 3.3x, cb06 63x (0.84 ms and not 0.01) |

**Filters on encoded data matter most.** Without them, the mean lead over DuckDB's file falls from 4.3x to 2.5x (1 thread, open file, 32 queries).

**Zone maps of row groups gave little.** The filter kernels already answer constant and run-encoded chunks almost for free. The bounds of the 1,024-value blocks stayed on in this test, so their value is not known. Zone maps should also save reads from the disk, but that was not measured.

For the encoder, the table shows how much a file grows without one encoding. These files were written with `text="auto"`.

| Left out | ClickBench, first file | Taxi, January |
|---|---|---|
| Dictionary | +229% | +54% |
| Bit-packing | +38% | +59% |
| Runs | +24% | +1% |
| zstd | +23% | 0% |
| Shared prefixes in dictionaries | +4% | 0% |
| Sparse | +3% | +1% |
| Common divisor | 0% | +11% |
| Decimal (the ALP idea) | 0% | +2% |
| FSST | 0% | 0% |

- **FSST and zstd do the same job in these files.** Nearly all long text of this file is in dictionaries. When FSST is missing, zstd takes over, and the file does not grow. With the present default nothing takes over: without zstd, leaving out FSST costs 31%.
- **One level of nesting is almost enough.** It gives files 7% and 2% larger than the default of two levels. A third level gains nothing.
- **Decimal encoding hardly matters here.** Prices in the taxi data have few distinct values, so a dictionary already wins.
- **Large row groups hurt ClickBench.** With 1,048,576 rows the file is 3.4x as large, because a dictionary holds at most 65,536 entries. The default of 131,072 rows is a good choice for both files.

## How far to trust this

**Results are checked.** The tests compare 41 of the 42 benchmark queries with DuckDB, and an agent compared the last one by hand. For rows tied at a `LIMIT`, only the counts are compared. More than 1,200 random tables and queries are compared as well. The C tests run with and without address checking. All tests pass on macOS (ARM) and on Linux (x86-64).

**Three AI agents reviewed the code separately, and two more checked this report.** They found no wrong query result. They did find real bugs, and these are fixed:

- A null in a text column could store a copy of the string before it, without a limit. In one test, 1 MB of data became a 401 MB file.
- Two writers on one path could destroy a finished file.
- The engine could read past the end of a buffer.
- With a file that was not in memory, barrow lost or tied half of the queries. One hint to the operating system fixed that.

**Four more agents reviewed the zstd part, in two rounds.** Again they found no wrong result in an undamaged file, but real bugs. All are fixed, and each fix has a test that fails without it. The worst ones:

- A damaged file could crash DuckDB, because strings of the result pointed outside of their memory.
- A process that called `fork` while another thread was reading could hang. The second round found a rarer form of this in the first fix.
- One search kept all decompressed text in memory: 421 MB for a file of 102 MB. Now a file keeps at most 256 MB.
- Short queries on small files had become slower, because too many threads were woken.

One wrong result was found and fixed before the reviews. It appeared only with two of the test switches off. Later, each new part of the engine got reviews of its own before it was added. These did find wrong results in the new parts, all fixed before the merge, and each has a test.

**Earlier claims were too good.** The first table said that barrow beats DuckDB on every query, but its list held only queries that suited it. The draft of this report kept ClickBench Q29 out of the main list, and barrow loses that query by 5x.

### Not tested

- Files larger than memory. Peak memory was measured only for a few queries.
- What happens when memory runs out. When it runs out while strings are read, the process ends.
- Power loss. A file written just before one may be damaged. Reading it then gives an error.

### Known limits

- **Damage after the check is not noticed.** An open file checks each chunk once. When another program changes the file after that, a result can be wrong without an error.
- **Queries:** no `having` or `offset`. Sorted rows need a limit: `f.top` keeps the first `n`, and sorts them on one thread. There are no full joins. To join with the groups of another query, make a table of them first, with `bw.in_memory`. `bw.sql` does this by itself. A join on several columns with text among them must be an inner one.
- **Types:** list and struct columns are refused. A decimal must fit into 64 bits without its point, so it may have 18 digits.
- **Different from DuckDB:** `x > 5` does not find NaN, and a sum of integers beyond 64 bits is an error.
- **Parallel work:** all 42 queries together get 4.9x faster with 8 threads, with a new handle and with an open file. DuckDB gets 4.7x. One thread adds sums of floats in a row group, so that results do not depend on the threads. Queries with very many groups gain little.
- **Order of groups:** without `order_by` and `limit`, up to 16,384 groups go by their keys, on any number of threads. The sort makes a query with 3,000 to 16,384 groups 9% to 70% slower on 8 threads, by up to 1 ms.
- **Memory:** queries keep decompressed chunks until the file is closed or `drop_cache()` is called. After all benchmark queries that is 442 MB with `text="auto"`, against 766 MB in DuckDB. Without zstd it was 884 MB in an older version. About half of that is reserved and never filled. Only the rows of zstd text have a limit (256 MB). Dictionaries have none.
- **Many files:** their columns must be equal in number, names, order and types. There is no column with the name of the file.
- **New rows:** rows can be added, but not changed or deleted. Each `append_table` writes the last row group again, so a few rows cost as much as up to 131,072.
- **Small text chunks** are written slower than pyarrow writes them.
- **Hostile data:** the hash tables of groups and joins have no guard against chosen keys.

## Is this a standalone learning project?

**Yes, and it already is one.** The repository builds without hotkernels, because the kernels are copied in. I would order the parts like this for learning:

1. The file format and `mmap` reader. It is small, and it teaches the most per line.
2. Integer encodings and the sampling encoder.
3. Filters on encoded data. This idea helps queries most.
4. Strings and FSST.
5. The engine. It has about 7,500 lines.

As a product, I would not start one more general file format. Vortex has similar ideas, and it is an established project. Its files are only 1% to 6% larger here. The part worth keeping is narrower: **a small C library that filters, groups and fetches rows from encoded columns without decoding them.** Other tools could call it.

## Next steps

In order of value:

1. **Open dictionaries only as far as needed.** This targets the gap between a new and an open file. On 8 threads, a new file takes 240 ms for all queries and an open one 139.
2. **Measure with a table larger than memory.**
3. **Let helping threads use dictionary codes as groups.** This targets queries with many different strings as keys, where help costs more than it brings now.

## Where things are

- [README](../README.md): build and use.
- [DECISIONS.md](DECISIONS.md): 162 decisions with reasons.
- [FORMAT.md](FORMAT.md): the file format.
- [reviews/](reviews): the full review reports and the list of fixes.
- `bench/`: all scripts. `bench/results/`: the raw numbers, with those of the x86-64 desktop in `x86-64/`. The files `*_checked.json` are with checksums. `bench/summary.py` computes the means.

Code, documents and results are in this repository. The test data (0.5 GB) and the generated files in `build/` (13 GB) are not in git. You can delete `build/bench`, and the scripts write it again.
