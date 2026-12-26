# barrow

A columnar file format and a small query engine, written to learn how such systems work. It is built on the SIMD kernels of [hotkernels](https://github.com/sofeikov/hotkernels).

The main idea: do the work on the encoded data. Filters run on packed integers, group-bys run on dictionary codes, and only the rows that pass are decoded.

This is a proof of concept. Do not keep your only copy of any data in it.

## Build

You need a C11 compiler, `make`, and Python with `pyarrow` and `numpy`.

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

Run it with `PYTHONPATH=python`. The results are Arrow tables, and DuckDB and polars can read a scan directly. See [docs/PYTHON_API.md](docs/PYTHON_API.md).

## Results in short

Measured on an Apple M1 Pro with a new file handle for each query and files in memory.

- Against DuckDB on its own file: faster in 30 of 32 queries, mean 2.3x on 1 thread and 1.8x on 8.
- It loses some queries, mainly joins with large tables and sums that DuckDB rewrites. It cannot run 17 of the 43 ClickBench queries.
- Files are 8% to 16% smaller than zstd Parquet for numbers, and 22% larger for ClickBench with its long URLs.

[docs/REPORT.md](docs/REPORT.md) has all numbers, the losses, and what is not tested.

## Test

```bash
make -j3 test-c
```

```bash
make test-py
```

`make -j3 asan` runs the C tests with address checking. `make test-long` runs many more random cases and takes several minutes.

## Documents

- [docs/REPORT.md](docs/REPORT.md): results
- [docs/FORMAT.md](docs/FORMAT.md): the file format
- [docs/DECISIONS.md](docs/DECISIONS.md): decisions and reasons
- [docs/reviews](docs/reviews): the review reports
