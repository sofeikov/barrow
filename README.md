# barrow

A columnar file format and a small query engine, written to learn how such systems work. It is built on the SIMD kernels of [hotkernels](https://github.com/sofeikov/hotkernels). A copy of zstd 1.6.0 can compress long text.

The main idea: do the work on the encoded data. Filters run on packed integers, group-bys run on dictionary codes, and blocks where no row passes are never decoded.

This is a proof of concept. Do not keep your only copy of any data in it. A file that was damaged before you open it gives an error and not a wrong result, because each column chunk is compared with its checksum before its first use. `bw.open(path, verify=False)` switches that off. See [Damaged files](docs/PYTHON_API.md#damaged-files) for the cost.

## Build

You need GCC or Clang, `make`, and Python with `pyarrow` and `numpy`.

```bash
make -j8
```

## Use

```python
import pyarrow as pa
import barrow as bw
from barrow import col

trips = pa.table({
    "city": ["Leeds", "York", "Leeds", None, "York"],
    "distance": [1.5, 12.0, 30.5, 4.0, 18.0],
    "fare": [5, 25, 60, 9, 41],
})
bw.write_table(trips, "trips.brw")

f = bw.open("trips.brw")
f.query(
    select=[bw.count(), bw.sum("fare")],
    where=col("distance") > 10,
    group_by=["city"],
)
f.scan(["city", "fare"], where=col("fare") > 20).to_arrow()
f.take([4, 0], ["city"])
```

DuckDB runs any SQL on a file. barrow then reads only the columns that are needed, and tests many filters on the encoded data:

```python
import duckdb

trips = bw.dataset("trips.brw")
duckdb.sql("select city, count(distinct fare) from trips where fare > 5 group by city")
```

Run it with `PYTHONPATH=python`. The results are Arrow tables, and DuckDB and polars can read a scan directly. See [docs/PYTHON_API.md](docs/PYTHON_API.md).

## Results in short

Measured on an Apple M1 Pro with a new file handle for each query and files in memory.

- Against DuckDB on its own file: faster in 29 of 33 queries on 1 thread and in 30 on 8. The geometric mean is 2.0x and 1.8x. DuckDB's times include SQL planning.
- The 33 are 22 ClickBench, 7 taxi and 4 synthetic queries. barrow's own `query` cannot run 17 of the 43 ClickBench queries, and it loses Q29 by 5x.
- As SQL through `bw.dataset`, DuckDB runs all 43. It is then slower than on its own file (0.76x on 1 thread, 0.68x on 8), and faster than on zstd Parquet (1.7x and 1.5x). Joins can be much slower.
- On 9 more queries written to hurt it, it loses 3 on 1 thread and 1 on 8.
- Against zstd Parquet from pyarrow / DuckDB with their default settings, taxi files are 8% / 4% smaller. ClickBench files are 22% / 36% **larger**.
- `write_table(..., text="small")` compresses all long text with zstd. Then ClickBench files are 20% / 10% smaller than Parquet, but the first query on such a column is slower.
- On an x86-64 desktop the wins are smaller: the means were 1.8x and 1.5x. That was measured with an older version, whose default for long text was `"auto"`.
- These speeds were measured with `text="auto"`, the default at that time, and without comparing checksums. With checksums, barrow wins 28 and 31 of the 33, and both means are 1.8x. Without zstd, now the default, the first query on long text is faster.

[docs/REPORT.md](docs/REPORT.md) has all numbers, the losses, and what is not tested.

## Test

The C tests need nothing else:

```bash
make -j3 test-c
```

The Python tests need a virtual environment in `.venv`:

```bash
python3 -m venv .venv && .venv/bin/pip install -r requirements-dev.txt
```

```bash
make test-py
```

`make -j3 asan` runs the C tests with address checking. `make test-long` runs many more random cases and takes several minutes.

## Benchmark

The benchmarks and some of the tests use two public data sets: two files of ClickBench and two months of NYC taxi trips, 0.6 GB in all. Tests that need them are skipped when they are missing.

```bash
bench/get_data.sh
```

Then run a script, for example `.venv/bin/python bench/query_times.py`. Each one writes its numbers to `bench/results/`, and `bench/summary.py` computes the means. The scripts write about 12 GB to `build/bench`.

## Documents

- [docs/REPORT.md](docs/REPORT.md): results
- [docs/FORMAT.md](docs/FORMAT.md): the file format
- [docs/DECISIONS.md](docs/DECISIONS.md): decisions and reasons
- [docs/reviews](docs/reviews): the review reports
