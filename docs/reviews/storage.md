# Storage review: src/node_num.c, enc_num.c, node_str.c, fsst.c, file.c, writer.c, util.c, node.c

I found no wrong values, no wrong masks, no wrong zone maps, no memory errors and no thread races. There is one serious size bug: nulls in string columns. There is one way to lose a finished file: two writers on one path. There is also one Python bug that breaks files with an unnamed column.

Findings 1 to 7 were reproduced unless a line says otherwise. I tested a snapshot of the sources and compared it with `src/` and `python/barrow/` at the end; it is identical. The machine was busy (load 10 to 30), so read the speeds as rough.

Probes are in `build/rev_storage/`.

## Findings

### 1. SERIOUS (file size without a bound; also a misleading claim): a null in a string column stores a full copy of the string before it
**Where:** `src/writer.c:265` (`gather_str`: `out[i] = out[i - 1]`), written out by `put_raw` and `put_fsst` in `src/node_str.c:1055-1101`.

**Cause:** Strings have no RLE or SPARSE. Only DICT or CONST hides the copies. DICT needs at most `min(65536, n/2)` distinct values, so a column that is mostly unique and has nulls gets every copy.

**Minimal case:**
```python
v = [os.urandom(1_000_000)] + [None]*400 + [str(i).encode() for i in range(600)]
bw.write_table(pa.table({"s": pa.array(v, pa.binary())}), "x.brw")   # 1.0 MB in, 401 MB file
```

| Data | Arrow | File |
|---|---|---|
| 1 MB blob, 400 nulls, 600 short strings | 1.0 MB | 401 MB (Parquet: 1.0 MB) |
| the same with an 11 MB blob | 11 MB | 4.41 GB, 4.5 GB RSS while writing |
| 2^20-row group, 90% null, random 64 bytes | 11.1 MB | 67.3 MB |
| default group, 40% null, random 200 bytes | 16.3 MB | 26.2 MB |
| default group, 45% null, 25-word comments | 13.1 MB | 16.1 MB (8.8 MB for the same strings without nulls; Parquet zstd 6.1 MB) |
| default group, hex ids of 32 characters | 4.7 MB at 0% null, 3.1 MB at 40% | 2.23 MB and 2.25 MB: nulls save nothing |

The last three rows are ordinary data, so the owner can hit this.

**Claims to correct:**
- FORMAT.md, "Column chunk": "a null does not widen a block or end a run". This holds for numbers only.
- DECISIONS.md no. 12 gives the cost as "smaller for sparse columns". It does not say that strings are duplicated.

**Fix, prototyped in `build/rev_storage/fix/src`:**
- Add `const uint64_t *valid` to `brw_strs`. In `encode()`, count, train and write text nodes with an empty string for each null slot. DICT and CONST stay as they are.
- The reader needs no change, because `brw_chunk_mask` already ANDs with validity.
- The cases above drop to 1.002 MB, 7.8 MB, 15.9 MB, and 1.42 MB for the hex ids at 40% null. I did not rerun the 11 MB blob or the comments.
- `test_str` passes. The Python writer, stream, random-query and API tests pass, except `test_documentation`, which failed only because my copy had no `docs/`.
- In `test_file`, the only checks that fail are those that assert the old rule (`tests/c/test_file.c:372`). FORMAT.md needs the matching sentence.

### 2. SERIOUS (data loss): two writers on one path destroy a finished file
**Where:** `src/writer.c:125-130`. The temporary name is always `path.tmp`, opened with `"wb"`.

**Reproduction (`e2.py`):**
1. Writer A opens `p` and writes one group.
2. Writer B writes `p` completely. It returns success, and `verify()` passes.
3. A continues, and fails at close with "No such file or directory".
4. `p` is now corrupt: "row group 3: corrupt chunk head", and `verify()` reports a checksum error in row group 0.

**Cause:** B truncates A's inode and renames it to `p`. A then goes on writing into that same inode. This breaks the promise in `barrow.h` that "what was at `path` stays as it was".

**Related, reproduced:** a user's own file named `x.brw.tmp` is overwritten and then gone without a word.

**Fix:** a unique name in the same directory, opened exclusively (`mkstemp` with `path.XXXXXX`).

### 3. MEDIUM (error on valid data): a column with an empty name writes, but `schema`, `column_names` and `sizes()` fail
**Where:** `python/barrow/_lib.py:153`, `if not result:`. ctypes returns `b""` for an empty C string, and that is false.

**Reproduction:** `bw.write_table(pa.table({"": [1, 2], "a": [3, 4]}), p); bw.open(p).schema` raises `BarrowError('')`. After an earlier error, the message is that old, unrelated one. `scan()` and `take()` work. An unnamed first column is common in CSV and pandas exports.

**Second effect, from the code:** `_type_at` in `file.py` has a message for a corrupt column record (format `""`). It can never be shown, because `_text` raises first.

**Fix:** `if result is None:` for the two functions that return text.

### 4. MEDIUM (valid data refused): a chunked `string` column with more than 2 GB in one row group cannot be written
**Where:** `python/barrow/writer.py`, `_join` (`pa.concat_arrays`).

**Reproduction:** 132 chunks of 1,000 strings of 17,000 bytes, default options. It raises pyarrow's `ArrowInvalid: offset overflow while concatenating arrays`, not a `BarrowError`. At the default group size this starts at about 16 KB per value.

**Fix:** use `large_string` / `large_binary` when the parts of a group exceed 2^31 - 1 bytes. Both are stored as `u` / `z` already. The C core has no such limit: I wrote and read a chunk of 4.4 GB.

### 5. SLOW: small chunks of text write at 6 to 47 MB/s per thread
**Where:** `src/fsst.c:402-439`. It always runs 8 training rounds, from 512 bytes of text on (`FSST_LEAST`, `node_str.c:1190`).

| Text, 1 thread | Speed |
|---|---|
| `rg_rows=1024`, 6-digit numbers | 5.7 MB/s |
| `rg_rows=1024`, short sentences | 17 MB/s |
| `rg_rows=2048`, "user N" | 25 MB/s |
| `rg_rows=4096`, "user N" | 47 MB/s |
| 500 string columns x 1,000 rows | 20.5 MB/s (127 MB/s on all cores) |

For the last row, pyarrow took 63 ms to write Parquet. barrow took about 460 ms on one thread and 75 ms on all cores.

Training takes 0.35 ms for 3.7 KB, 0.8 ms for 19 KB and at most about 1.3 ms. So it does not matter at the default group size. Shrinking the candidate table does not help; I tried it.

**Fix (not tried):** fewer rounds, or a sample of at most a quarter of the text, for chunks under about 64 KB.

### 6. MINOR (slow, crafted input only)
- **Integer hash table, `src/enc_num.c:162`:** `brw_mix` has no seed and can be inverted. 60,000 crafted int64 values, each twice, take 2.7 s (0.35 MB/s) against 2.8 ms for random values. Fix: a seed, or give up on DICT after too many probes.
- **String sort, `src/node_str.c:940` (`sort_items`):** median-of-three quicksort without a fallback. A crafted order of 21,800 strings takes 144 ms against 7 ms shuffled. With 65,536 strings and FSST disabled it takes 1.24 s. Eleven natural orders (sorted, reversed, organ pipe, interleaved and so on) are all fine. Fix: a depth limit that falls back to `qsort`.

### 7. MINOR
- **DICT can miss its 10% margin (`DICT_MARGIN`, `node_str.c:1184`).** For half-frequent, half-unique short digit strings it was 31% larger than FSST (383 KB against 293 KB). This was the worst of about 6,000 random string columns. `codes_cost` assumes sparse codes, but the codes kid chose raw16.
- **A table with rows but no columns** gives "a row group of 0 rows".

### From the code only, not reproduced
- `finish()` renames without `fsync`. After a power loss the new name may point to incomplete data.
- When memory runs out while strings are read, `need()` (`node_str.c:22`) calls `abort()`, which ends the Python process. `internal.h` says so; `barrow.h` and PYTHON_API.md do not.

## Clean areas, and what I tried

| Area | What ran | Result |
|---|---|---|
| Numeric nodes | about 1.1 million random nodes: all encodings, forced and free, depth 0 to 4, blocks of mixed kinds, outliers at block edges, DELTA with patches, INT64 limits, NaN payloads, -0.0, float32. Checked: full, partial and narrow decode, gather, sum, bounds, masks with and without `sel`. Most up to 6,000 values, some up to 2^24 | 0 differences |
| String nodes | about 90,000 random nodes up to 1.1 million rows: 0 to 3,000 bytes, 11/12/13 bytes, NUL and 0xFF bytes, front coding, all operators | 0 differences |
| Zone maps | 780,000 chunks: minimum, maximum, nulls, NaN and sorted flags against pyarrow/numpy | 0 differences |
| Round trip | every supported type at its extremes, uint64 around 2^63, slices with odd offsets, 0 to 99% nulls, n from 1 to 50,000, four option sets. Also groups of 131,073, 2^20, 2^20 + 1 and 2^21 rows, one 50 MB string, 100,000 distinct strings, all empty, zero rows | bit-exact |
| Writer input | 6,200 files from Arrow buffers of exactly the needed size, offsets on struct and children, under ASan/UBSan | clean |
| Corrupt bytes, no checksum | about 340,000 damaged nodes that still opened, in buffers of exact size. About 6,000 damaged files read through scan, query and take, half of them with a wrong footer and a valid footer checksum. ASan/UBSan | no crash, no bad read |
| Threads | 8 readers plus `verify` on one file under ThreadSanitizer, `drop_cache` between rounds; 200 forks while the pool was in use | clean |
| Over 4 GB | one chunk and file of 4.41 GB: write, verify, scan, take; offsets read in the code | correct |
| Disk full | simulated with a file size limit, in the data and at the footer | clear error, no file left |
| Numeric size and speed | 13,300 random columns of 131,072 rows | never above raw size; at least 175 MB/s; once 1.5 times the best alternative |
| x86-64 | the same fuzzers and the fork test on your Linux machine (scratch directory removed) | clean |

LeakSanitizer reported four blocks on x86. They are buffers of my fuzzer's `main`, not of barrow.

**Not covered:** real out-of-memory (read in the code only), a real full disk, power loss, big-endian machines.

**Fix order for tomorrow:** 1, then 2 and 3, which are a few lines each.
