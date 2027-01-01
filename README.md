<h1 align="center">barrow</h1>

<p align="center">
  <b>A columnar file format and a small query engine that work on encoded data.</b><br>
  Filters on packed integers, groups on dictionary codes, single rows without decompression. In C, with Python on top.
</p>

<p align="center">
  <a href="https://sofeikov.github.io/barrow/"><b>Docs</b></a> ·
  <a href="https://sofeikov.github.io/barrow/start/">Get started</a> ·
  <a href="https://sofeikov.github.io/barrow/report/">How it works</a> ·
  <a href="https://sofeikov.github.io/barrow/report/results/">Results</a> ·
  <a href="docs/PYTHON_API.md">Python interface</a> ·
  <a href="docs/FORMAT.md">File format</a> ·
  <a href="docs/DECISIONS.md">Decisions</a>
</p>

<p align="center">
  <a href="https://github.com/sofeikov/barrow/actions/workflows/pages.yml"><img alt="Docs" src="https://github.com/sofeikov/barrow/actions/workflows/pages.yml/badge.svg"></a>
  <img alt="C11" src="https://img.shields.io/badge/core-C11-blue">
  <img alt="Platforms: macOS arm64 | Linux x86-64" src="https://img.shields.io/badge/platforms-macOS%20arm64%20%7C%20Linux%20x86--64-blue">
  <img alt="Proof of concept" src="https://img.shields.io/badge/status-proof%20of%20concept-orange">
  <a href="LICENSE"><img alt="MIT license" src="https://img.shields.io/badge/license-MIT-green"></a>
</p>

Most systems that read a columnar file first decompress it, then rebuild the values, and then throw most of them away in a filter. `barrow` asks how much of that work is needed at all.

1. **The file stays searchable.** Each column gets an encoding that makes it small and leaves it readable at any place: packed integers, dictionaries, runs, differences, decimals, and short codes for pieces of text.
2. **The query is translated, not the data.** `city = 'Leeds'` becomes a comparison of small codes that are still packed. Only the rows that pass are turned back into values.
3. **The ideas are measured.** Most can be switched off one at a time, so there is a number for what they are worth. The losses are in the tables too.

It is a proof of concept, and a system to learn from: about 18,800 lines of C, with a [documentation site](https://sofeikov.github.io/barrow/) that explains all of it from the ground up, with figures that you can play with.

## Build & quickstart

You need GCC or Clang, `make`, and Python 3.11 or newer with `pyarrow` and `numpy`. There is no `pip` package yet.

```bash
git clone https://github.com/sofeikov/barrow
cd barrow
make -j8
export PYTHONPATH=$PWD/python
```

```python
import pyarrow as pa
import barrow as bw
from barrow import col

trips = pa.table({
    "city": ["Leeds", "York", "Leeds", None, "York"],
    "distance": [1.5, 12.0, 30.5, 4.0, 18.0],
    "fare": [5, 25, 60, 9, 41],
})
bw.write_table(trips, "trips.brw")       # picks an encoding for each column

f = bw.open("trips.brw")
f.query(
    select=[bw.count(), bw.sum("fare")],
    where=col("distance") > 10,
    group_by=["city"],
)                                        # Leeds: 1 trip, 60. York: 2 trips, 66

dear_or_short = (col("fare") > 20) | ~(col("distance") > 2)
f.scan(["city", "fare"], where=dear_or_short).to_arrow()      # rows, as an Arrow table
f.top(2, col("fare").desc(), ["city", "fare"])                # the two dearest trips
f.take([4, 0], ["city"])                                      # single rows by number
```

Five rows stay as they are. With many rows, `distance` becomes packed integers, and the filter runs on those. `city` becomes a dictionary, and its codes are the positions in an array of groups. `f.describe("city")` shows what the writer chose.

The same in SQL, or any other `select`:

```python
bw.sql("select city, count(*), sum(fare) from 'trips.brw' where distance > 10 group by city")
bw.sql("select count(*) from t a where fare < (select avg(fare) from t b where b.city = a.city)", t=f)
bw.sql("select city, median(fare) from t group by city having count(*) > 1", t=f)
```

DuckDB reads the text and plans the query. If barrow's engine can do what the plan says, it answers, on the encoded data. That holds for the first two queries. The second one takes two steps: the average of each city becomes a small table in memory, and the trips are joined with it. What barrow cannot do, DuckDB answers over the file, as in the last one. The result is the same, and `bw.explain` tells who it is.

New data can go into one more file, or into an old one. Many files with the same columns are one table:

```python
bw.write_table(january, "trips/2026-01.brw")
bw.write_table(february, "trips/2026-02.brw")
bw.append_table(late_trips, "trips/2026-02.brw")         # rows behind those of the file

bw.sql("select city, sum(fare) from 'trips/*.brw' group by city")
bw.open("trips/*.brw").query(bw.count(), where=col("distance") > 10)
```

Results are Arrow tables: `pl.DataFrame(result)` makes one of polars, and `result.to_pandas()` one of pandas. `bw.scan_polars(path)` gives a polars `LazyFrame`. More in [Get started](https://sofeikov.github.io/barrow/start/).

## Results

### Queries

Compared with DuckDB on DuckDB's own file format, `barrow` is faster in **28 of 33** queries on one thread and in **31 of 33** on eight. The geometric mean is **1.8x** on both. Compared with DuckDB on zstd Parquet, the mean is **4.2x** and **4.4x**.

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/queries-dark.svg">
  <img src="docs/images/queries-light.svg" alt="Bar chart of 33 queries. Bars above 1x mean that barrow is faster than DuckDB on its own file: 28 queries, up to 5.5x. Below 1x are Q7, Q29 at 0.2x, Q36, Q38 and Q40.">
</picture>

Some of them in ms, on one thread. The full table is on the [results page](https://sofeikov.github.io/barrow/report/results/).

| Query | What it does | barrow | DuckDB, own file | DuckDB, zstd Parquet | against own file |
|---|---|---|---|---|---|
| sens2 | two filters on decimals, 8 million rows | 1.7 | 9.2 | 13.7 | **5.5x** |
| taxi4 | a filter that keeps few of 14.7 million rows | 4.0 | 13.1 | 31.8 | **3.3x** |
| taxi1 | two filters and a sum | 11.8 | 37.1 | 103 | **3.2x** |
| ClickBench Q20 | search a word in long addresses | 50.1 | 95.5 | 180 | **1.9x** |
| ClickBench Q33 | group by long text | 89.8 | 108 | 211 | **1.2x** |
| ClickBench Q38 | few rows, long text | 26.7 | 18.1 | 49.6 | 0.68x |
| ClickBench Q29 | 90 sums that DuckDB turns into one | 43.8 | 8.3 | 11.4 | 0.19x |

What you should know about these numbers:

- They come from an Apple M1 Pro, with the files in memory, a new file handle for each query, and checksums compared. DuckDB's times include the planning of its SQL. Without that, the means would be about 0.2x and 0.4x lower.
- **As SQL, with `bw.sql`, all 43 ClickBench queries run.** barrow answers 39 of them alone, and makes the groups for the other 4. The means are 1.36x on one thread and 1.16x on eight against DuckDB's own file, and 3.05x and 2.51x against zstd Parquet. `barrow`'s own functions cannot express some of these queries, because they have no `having` and no regular expressions.
- **With joins:** on the 13 queries of the Star Schema Benchmark, which join up to five tables, `bw.sql` takes 56 ms in sum, and DuckDB 90 on its own tables. Of the 22 queries of TPC-H, barrow answers 19, in 219 ms against 263. The other 3 go to DuckDB. Reading them from `barrow` files, it takes twice as long as from its own tables. So all 22 take about as long as in DuckDB: 328 ms and 316. [Both tables](https://sofeikov.github.io/barrow/report/results/#joins-of-several-tables) have all queries.
- Q29 is a loss from before `barrow` could calculate less. Now it needs one sum as well, and takes 2.5 ms and not 43.8.
- On 9 more queries that were written to hurt it, `barrow` loses 3 on one thread and 1 on eight.
- On an x86-64 desktop the means are 1.8x and 1.5x, and `barrow` loses most of the 9 hard queries. That was measured with an older version.
- The files for these runs were written with `text="auto"`, an earlier default. With the present one, `"fast"`, the first query on long text is faster: in a test of its own, without checksums, Q38 went from 0.75x to 1.13x.

### File size

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/sizes-dark.svg">
  <img src="docs/images/sizes-light.svg" alt="Bar chart of file sizes in MB. ClickBench: barrow 231, barrow with text small 153, Parquet zstd from pyarrow 190 and from DuckDB 170, DuckDB 347. Taxi: 179, 194, 188, 305. Sensors: 93, 111, 105, 89.">
</picture>

Numbers do well. Long text does not, with the default setting: ClickBench is 22% larger than zstd Parquet from pyarrow, and 36% larger than from DuckDB. With its rows in random order, it is 34% and 39% larger. `write_table(..., text="small")` uses zstd for long text and makes the smallest file of the five, and then the first query on such a column is slower.

You can also choose this for each column. Use `"small"` for long text that your queries rarely read:

```python
bw.write_table(hits, "hits.brw", text={"Referer": "small", "OriginalURL": "small"})
```

None of the 33 queries reads these two columns. The file then has 185 MB, 3% less than Parquet from pyarrow, and every other column has the same bytes as before.

### Single rows and wide tables

| | barrow | the best of the others |
|---|---|---|
| One random row out of 14.7 million, open file | **0.014 ms** | 0.12 ms (Vortex) |
| The same with a new file handle | **0.16 ms** | 0.37 ms (Vortex) |
| One random row of ClickBench, new handle | 1.3 ms | **0.76 ms** (Vortex) |
| Open a file with 10,000 columns and read one of them | **0.13 ms** | 8.2 ms (Parquet, footer given) |

An open file is fast because it keeps text dictionaries in memory. [Chapter 9](https://sofeikov.github.io/barrow/report/rows/) says how much.

## What it covers

| Area | What works |
|---|---|
| **Types** | integers of 8 to 64 bits, `float32`, `float64`, exact decimals of up to 18 digits, booleans, strings, binary, dates, times, timestamps, durations, each with nulls |
| **Encodings** | bit-packing with a base for each block, differences, patches for outliers, decimals, common divisors, runs, one frequent value, sorted dictionaries with shared prefixes, FSST for text, zstd on request. They nest, and the writer chooses |
| **Filters** | comparisons of a column with constants, with another column, or of two calculated values, also from several joined tables. `between`, `isin`, nulls, *starts with* and *contains*, joined with *and*, *or* and *not* |
| **Queries** | `count`, `count(distinct)`, `sum`, `avg`, `min`, `max`, `group by` on several keys, `order by` several columns, `limit`. Keys and aggregates can use values that are calculated for each row: arithmetic, parts of dates, `case`, lengths of texts. The first rows in an order, by several columns |
| **Joins** | any number of tables, also those that are joined to a joined one: `inner`, `left`, `right`, `semi`, `anti`, `in (select …)`, `not in`, `exists`, each on one or several pairs of columns. In most joins all tables but the largest stay in memory |
| **Many files** | files with the same columns are one table, given by a pattern or a list. The zone maps leave out whole files. Rows can be added to a file. With the same options, the result is the file that one write of all rows gives |
| **SQL** | any `select`, through `bw.sql`. barrow answers what it can, and DuckDB the rest. `bw.dataset` is a table for a connection of DuckDB |
| **Exchange** | Arrow tables and streams, polars, pandas, DuckDB, without a copy where the layout allows it |
| **Threads** | row groups are shared, and so are parts of a row group. Every value of a result has the same bits for any number of threads |

What the engine does not have: sorted rows without a limit, `having`, full joins, and joins with the groups of another query. DuckDB fills these gaps. What nothing fills: changing or deleting rows, and columns of the types list and struct.

## Why trust it

| Check | Evidence |
|---|---|
| **Same results as DuckDB** | The benchmark queries, all 43 ClickBench queries as SQL, and more than 1,200 random tables and queries give the same results in both. So do 10,000 random queries as SQL. |
| **Same results without the tricks** | Each query also runs with each idea switched off, and with 1 and 8 threads. |
| **Damage is found** | Each chunk and the footer have a checksum. The tests change one byte in every region of a file, and each way to read it gives an error or the right result. |
| **Memory-safe by test** | The C tests read damaged bytes under AddressSanitizer and UndefinedBehaviorSanitizer. |
| **Decisions are written down** | [174 entries](https://sofeikov.github.io/barrow/decisions/) with the reasons, and the measurement where there is one, also those that turned out wrong. |

And why not to: AI agents wrote this code and these documents, and no person has reviewed all of it. Do not keep your only copy of any data in a `barrow` file.

## How it works

The [technical report](https://sofeikov.github.io/barrow/report/) explains the system in 13 chapters for a reader who knows some Python or SQL and nothing about databases.

| Chapters | |
|---|---|
| [Rows, columns, and where the time goes](https://sofeikov.github.io/barrow/report/columns/) | why a file stores columns, and what a reader of Parquet does for nothing |
| [Anatomy of a file](https://sofeikov.github.io/barrow/report/file/) | one real file, byte by byte |
| [Numbers](https://sofeikov.github.io/barrow/report/numbers/), [text](https://sofeikov.github.io/barrow/report/strings/), [choosing](https://sofeikov.github.io/barrow/report/choosing/) | the encodings, and how the writer picks one |
| [Filtering without decoding](https://sofeikov.github.io/barrow/report/filters/) | the idea that helps most |
| [Groups and joins](https://sofeikov.github.io/barrow/report/engine/), [threads](https://sofeikov.github.io/barrow/report/threads/), [single rows](https://sofeikov.github.io/barrow/report/rows/) | the engine |
| [SQL](https://sofeikov.github.io/barrow/report/sql/) | how barrow answers a query that it cannot read, and what DuckDB does |
| [Why believe any of this](https://sofeikov.github.io/barrow/report/trust/), [results](https://sofeikov.github.io/barrow/report/results/), [how it was built](https://sofeikov.github.io/barrow/report/story/) | tests, losses, wrong claims, and the code as a course |

## Develop

```bash
make -j3 test-c                                                        # the C tests need nothing else
python3 -m venv .venv && .venv/bin/pip install -r requirements-dev.txt    # Python 3.12 or newer
make test-py                                                           # the Python tests
make -j3 asan                                                          # the C tests with address checking
bench/get_data.sh                                                      # the data for benchmarks and some tests, 0.6 GB
```

- **Tests:** [tests/README.md](tests/README.md) lists what each file compares. Tests that need the data are skipped without it.
- **Benchmarks:** run a script, such as `.venv/bin/python bench/query_times.py`. Each writes its numbers to `bench/results/`. They need about 12 GB in `build/bench`.
- **Site:** `pip install -r docsite/requirements.txt`, then `python -m docsite serve`. It reads its numbers from `bench/results/`. `python -m docsite charts` draws the two charts above again.

## Documents

- [docs/REPORT.md](docs/REPORT.md): all measurements, the losses, and what is not tested
- [docs/PYTHON_API.md](docs/PYTHON_API.md): the Python interface
- [docs/FORMAT.md](docs/FORMAT.md): the file format
- [docs/DECISIONS.md](docs/DECISIONS.md): decisions and reasons
- [docs/reviews](docs/reviews): what the reviews found

## License and thanks

MIT, see [LICENSE](LICENSE). The SIMD kernels come from [hotkernels](https://github.com/sofeikov/hotkernels), and so does the design of the site. `src/zstd` is a copy of [zstd](https://github.com/facebook/zstd) 1.6.0 with its own license. FSST is a published method by Boncz, Neumann and Leis; the code here is its own version.
