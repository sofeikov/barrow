# Decisions

Decisions made while building this proof of concept without supervision. Each entry says what was chosen, why, and what it costs.

## Scope and setup

1. **The core is C11, with Python on top through `ctypes`.** The kernels are C already. `ctypes` needs no build step for each Python version. A call costs about a microsecond, which only matters for lookups of single rows.
2. **Kernels are copied from hotkernels without changes** (`src/kernels/VENDORED.md` names the commit). A fix belongs in hotkernels first.
3. **`_decimal` replaces `_alp_spike`.** Your note names the ALP spike. Since then hotkernels gained `_decimal`, which covers the same data and also compares without decoding. The spike decodes first, and its packing has no SIMD code.
4. **`_bp256` replaces the FastLanes lane order in your note.** hotkernels moved to a layout that decodes in array order. This matters here: packed dictionary codes unpack straight into `uint8` or `uint16` rows that the dictionary kernels read.
5. **The repository is local.** Nothing was pushed, and no GitHub repository was created. That is yours to decide.
6. **NYC taxi data comes from the Apache Arrow project's public bucket.** The official download host answers scripts with a bot challenge, which I did not try to get around. The ClickBench files come from the official ClickHouse host.

## Format

7. **Row groups have 131,072 rows by default, and all but the last are full.** A row number then names its group by division. Dictionaries have at most 65,536 entries, so a code always fits `uint16`.
8. **Integers of every size are encoded as int64.** One set of kernels serves all types. The cost is a widening pass when writing.
9. **The footer has fixed-size records, not Thrift or FlatBuffers.** Opening one column of a very wide table does not parse the others.
10. **Block headers are stored compactly and expanded when a chunk is opened.** The in-memory form takes 50 bytes for 1,024 values, which is much for a column of 2-bit codes. On disk it is usually 3 to 5.
11. **Logical types are Arrow format strings.** This saves a type system and makes the export trivial.
12. **A null keeps a slot that repeats the previous value.** The alternative, storing only the values that are not null, is smaller for sparse columns but makes every row lookup a rank query.
13. **Checksums are verified on request, not by default.** This matches the default of pyarrow and DuckDB, so benchmarks compare like with like.
14. **Integers with a common divisor are divided by it (SCALE).** Example: the taxi timestamps are milliseconds that fall on full seconds. They take 13.4 bits instead of 23.4, and the file is 10% smaller. Comparisons divide the constant once and lose no speed. Decoding costs one multiplication for each value.
15. **Dictionaries of strings leave out shared prefixes.** The entries are sorted, so neighbours often start alike. This makes the ClickBench file 17% smaller, and a chunk opens in about the same time, because there is less text to decompress. It is not used outside dictionaries, where reading one string would mean reading those before it.

## Queries

16. **Comparisons of floats follow IEEE 754.** NaN is not equal, smaller or larger than anything, and only `!=` is true for it. DuckDB and polars treat NaN as equal to itself and larger than all numbers. Example: for the values 1, 7 and NaN, `x > 5` finds 7 here, and 7 and NaN in DuckDB. The tests write the DuckDB filter so that it means the same: see `Test.sql` in `tests/py/tables.py`.
17. **MIN, MAX, groups and `order_by` do have a total order.** There, NaN is the largest number, all NaNs are one group, and 0.0 and -0.0 are one group, as in DuckDB. `==` also finds -0.0 for 0.0.
18. **Nulls are last, ascending or descending, and ties go by the keys.** With the same file and query, the result is the same to the last bit for every number of threads. Sums of floats are therefore added up for each row group first, and then in the order of the row groups. They can differ from DuckDB in the last digits.
19. **A sum of integers that does not fit into int64 is an error.** DuckDB returns a 128-bit integer. The check is on the final value, so a sum may leave the range on the way.
20. **A constant keeps its meaning, or is refused.** `n > 2.5` on integers becomes `n >= 3`. A mix of times with and without a zone, an int on a timestamp column, or a decimal that is no float64 are errors. The cost is some 200 lines of Python, and the C interface takes only constants of the type of the column.
21. **float32 columns are compared by their exact values.** `x == 0.1` finds nothing in a float32 column, because no float32 is equal to the float64 0.1. DuckDB rounds the constant to float32 first, and finds rows.
22. **pyarrow gets `string`, other readers get `string_view`.** Views need no copy, but pyarrow 27 cannot sort, filter or take them.
23. **The polars reader passes on only what means the same in both.** With `head()` before a filter, polars does the whole filter, because `n_rows` counts the rows before it.
24. **`brw_drop_cache` keeps the memory of dropped chunks while a result or stream of the file is alive.** Views point into it. The first version freed it, and arrays that were still in use pointed to freed memory.
25. **Threads take the largest row groups first.** A row group is the unit of parallel work. When a large one starts last, all other threads wait for it. The results are still put together in the order of the file.
26. **The switches turn off one idea, not every use of it.** `zonemap=False` reads all row groups, but the bounds of the blocks inside are still used. `late=False` changes nothing without a filter. `pushdown=False` decodes the values and then compares them.
