# Reviews of zstd for long text

Four agents reviewed this part in two rounds. The first round looked at the whole change: one agent at correctness, one at size and speed. The second round looked only at the code that the first fixes had added: one agent at the life of decompressed text, one at threads, `fork` and the table of frames. A last check of the default came after that.

No reviewer found a wrong result in an undamaged file. All bugs below are fixed, and each fix has a test that fails without it.

## First round

| Finding | What was done |
|---|---|
| A damaged dictionary gave strings that point outside of their memory. DuckDB crashed on them | The offsets of a dictionary are checked when it is opened |
| After `fork`, a child could wait for ever for a lock of a thread that does not exist there | The locks are open again and the pool is empty in the child |
| One filter left all decompressed text in memory: 421 MB for a file of 102 MB | A file keeps at most 256 MB of the text of rows |
| One random row of a column with documents of 6 KB took 5 ms | Frames may end inside of a block. Now 1.3 ms |
| An older library called a new file damaged | Files with zstd have format version 2 |
| An error in damaged text did not say where | It names the column and the row group |
| A process without free thread keys was ended | Each call then makes its own zstd context |
| `"auto"` gave up good dictionaries for a small gain | A dictionary is kept |
| `"small"` was hardly smaller than `"auto"` | It uses level 9 |

The fixes also made idle threads help with decompression inside of a row group. An old write of 4 bytes past the end of a buffer in `src/exec_group.c` was found on the way and fixed.

## Second round

| Finding | What was done |
|---|---|
| A child could still hang when `fork` fell into the first use of the library: 25 of 2,800 children in a test made to hit it | The library registers its handlers when it is loaded. 0 of 2,800 after |
| Queries on few row groups were slower, because all threads were woken | A call wakes only the threads that can help |
| `max` of rising text kept each better string: 1.1 GB for 4 million rows | Old copies are freed. 0.28 GB after, of which the file keeps 256 MB |
| `drop_cache` in a loop with a live stream added up to 256 MB in each round | Dropped text counts for the limit until it is freed |
| `take` of the same row many times copied its text each time | Equal neighbours share one copy |
| ThreadSanitizer saw races on cached checks of the processor | The checks are made once when the library is loaded |

The reviewers ran about 67,000 random queries with address checking, 160,000 damaged files, 7,400 failing allocations, and about 150 million tasks in the thread pool. After the last fixes, these found no error.

## The default

The rule for the default was written down before the measurements: with zstd, no ClickBench query may turn from a win of more than 10% into a loss of more than 10%. The default passed with ClickBench in its stored order. The last run of all benchmarks also had the rows in random order, and there it failed. cb38 went from 16 to 137 ms, and from 4.9 times as fast as DuckDB to 0.6 times.

The reason: in random order, addresses are stored as rows and not as a dictionary. A query that needs a few rows then decompresses nearly all frames. So now the default uses zstd only for dictionaries, which are needed as a whole anyway. `text="small"` still uses it everywhere. Entry 51 of [DECISIONS.md](../DECISIONS.md) has the numbers.

## Left open

- With `"small"`, 100 random documents of 6 KB take 31 ms and not 2.
- With `"small"`, a query that filters by a long column and also returns it decompresses it twice when it has more than 256 MB of text.
- The memory for dictionaries has no limit.
- Not tested: the Python tests with address checking on the Mac, and `drop_cache` at the same time as another call, which the header forbids.
