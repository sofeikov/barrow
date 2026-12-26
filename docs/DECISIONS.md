# Decisions

Decisions made while building this proof of concept without supervision. Each entry says what was chosen, why, and what it costs.

## Scope and setup

1. **The core is C11, with Python on top through `ctypes`.** The kernels are C already. `ctypes` needs no build step for each Python version. A call costs about a microsecond, which only matters for lookups of single rows.
2. **Kernels are copied from hotkernels without changes** (`src/kernels/VENDORED.md` names the commit). A fix belongs in hotkernels first.
3. **`_decimal` replaces `_alp_spike`.** Your note names the ALP spike. Since then hotkernels gained `_decimal`, which covers the same data and also compares without decoding. The spike decodes first, and its packing has no SIMD code.
4. **`_bp256` replaces the FastLanes lane order in your note.** hotkernels moved to a layout that decodes in array order. This matters here: packed dictionary codes unpack straight into `uint8` or `uint16` rows that the dictionary kernels read.
5. **The first version was built in a local repository.** It went to GitHub only after a check for private data. The log of the work sessions stayed out.
6. **NYC taxi data comes from the Apache Arrow project's public bucket.** The official download host answers scripts with a bot challenge, which I did not try to get around. The ClickBench files come from the official ClickHouse host.

## Format

7. **Row groups have 131,072 rows by default, and all but the last are full.** A row number then names its group by division. Dictionaries have at most 65,536 entries, so a code always fits `uint16`.
8. **Integers of every size are encoded as int64.** One set of kernels serves all types. The cost is a widening pass when writing.
9. **The footer has fixed-size records, not Thrift or FlatBuffers.** Opening one column of a very wide table does not parse the others.
10. **Block headers are stored compactly and expanded when a chunk is opened.** The in-memory form takes 50 bytes for 1,024 values, which is much for a column of 2-bit codes. On disk it is usually 3 to 5.
11. **Logical types are Arrow format strings.** This saves a type system and makes the export trivial.
12. **A null keeps a slot that repeats the previous value.** The alternative, storing only the values that are not null, is smaller for sparse columns but makes every row lookup a rank query. Strings that are stored as text, not as codes, keep an empty string in the slot instead. The first version repeated the string there as well: one blob of 1 MB with 400 nulls after it made a file of 401 MB.
13. **Checksums are verified on request, not by default.** pyarrow and DuckDB do the same with Parquet files. DuckDB does check the blocks of its own format when it reads them from the disk, so there it does more work than barrow. In the benchmarks this matters only for `bench/cold.py`: a warm DuckDB has its blocks in its buffer pool.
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

## After the review

Three independent reviews of the storage, the engine and the benchmarks came before these.

27. **A writer uses a temporary file of its own, and does not force it to the disk.** With one common name `path.tmp`, two writers of the same path wrote into the same file. Now the last one to finish wins, and nobody sees half a file. There is no `fsync`, as in pyarrow. It would make small files much slower to write. The cost: a loss of power soon after writing may damage a file, and only the checksums tell.
28. **The writer takes strings as `large_string`.** One row group with more than 2 GB of text failed before, because pyarrow joined its pieces with 32-bit offsets. Reading such a row group works as views. As `string` it is an error, because the Arrow type cannot hold it.
29. **A large joined table is read after the filter of the facts has run.** If that leaves few rows, the reader notes the hash of each key in a bitmap, and leaves out rows of the joined table whose key is not there. It also tests predicates before it reads group keys. Example: 2,000,000 rows joined with 2,000,000, where few facts pass, took 32 ms and now take 8. A joined table with fewer than 16,384 rows is read at once. The rows that are left stay in their order, so no result changes.
30. **Work on chosen data has a limit.** Someone who knows the hash function can choose values that all fall into one place of a hash table, and others that make quicksort slow. One column of 131,072 such values took 2.6 s to encode. Now the search for distinct values gives up after 32 steps for each value, and the sort falls back to `qsort`, and it takes 4 ms. The hash tables of groups and joins have no such limit.
31. **FSST trains less for a small chunk.** With 1,000 strings in a chunk, most of the time went into training the symbol table. A symbol must now earn the bytes that it takes in the table, and with less than 32 KB of text the training stops when a round gains less than 1%. Short strings in chunks of 1,024 rows are written 2.5 times as fast, and the files are a little smaller. pyarrow is still faster at such sizes.
32. **The reader announces each chunk to the system before it reads it** (`madvise`). Without it, a file that is not in the page cache is read in small pieces, one page fault after the other. `bench/cold.py` shows 1.1 to 3.7 times less time for its 14 queries. The cost is one system call for each chunk of 64 KB or more. When the file is in the page cache already, this makes a short query with a new handle slower by up to 0.2 ms: sens2 takes 0.97 ms and not 0.75.
33. **Scans do not keep the chunks they open.** Reading all columns of the ClickBench file once left 0.94 GB of decompressed dictionaries for a file of 0.23 GB. The cost: a second scan of all columns with the same handle takes as long as the first, 200 ms on one thread and not 120. Queries, `take` and the filters of scans keep theirs, because they often come back to the same columns.
34. **A dictionary of strings is written before the encoder decides for it.** The choice went by an estimate from a sample, and for some columns the file got a third larger than without a dictionary. Now the real size decides. The cost is some work that is thrown away when the text turns out to be smaller. For numbers the choice still goes by a sample. In 1 of 4,500 random columns it was 50% larger than the best one found.
