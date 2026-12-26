# Check of the report draft

## Numbers

All values come from `bench/results/*.json`, recomputed with my own code. "New" means `fresh` (a new handle per query).

## A. Wrong figures

1. **REPORT line 70:** "| cb38 | 8 | 7.4 | 5.7 |"
   - Evidence: `queries.json` cb38, 8 threads, fresh = 7.346.
   - Correct: 7.3.

2. **REPORT line 73:** "7.7 against 6.7 ms"
   - Evidence: `queries.json` adv1, 8 threads, native = 6.645.
   - Correct: "7.7 against 6.6 ms".

3. **REPORT line 83:** "190 (4.3)"
   - Evidence: `sizes.json` hits, parquet zstd = 4.247 s.
   - Correct: 4.2.

4. **REPORT line 87:** "691 (2.7 / 0.93)"
   - Evidence: `sizes.json` hits, lance, 1 thread = 2.64998 s.
   - Correct: 2.6.

5. **REPORT line 110:** "0.19 / 4.5 / 83"
   - Evidence: `takes.json` taxi, lance, 100 rows = 4.4475.
   - Correct: 4.4.
   - Items 1 to 5 look like values that were rounded twice.

6. **REPORT line 89:** "takes 41 MB in barrow and 17 MB in Parquet"
   - Evidence: the footers in `build/bench` give 17.3 MB for DuckDB's Parquet and 18.8 MB for pyarrow's. The "22% larger" headline compares with pyarrow.
   - Correct: "41 MB in barrow, 19 MB in pyarrow's Parquet and 17 MB in DuckDB's."

## B. A better result of a competitor is left out, or the choice flatters barrow

7. **REPORT line 114:** "| Parquet, pyarrow | 7.2 / 113 / 115 | 1.7 / 88 / 148 |" is the only Parquet row.
   - Evidence: `takes.json` also has "duckdb parquet", on the same file. ClickBench: 8.6 / 20.6 / 23.9. Taxi: 3.5 / 19.9 / 41.9. That is 3.5 to 5.5 times faster than the printed row for 100 and 10,000 rows. The report does not say it was left out.
   - Correct: add the row "Parquet, DuckDB | 8.6 / 21 / 24 | 3.5 / 20 / 42".

8. **REPORT line 116:** "With a new handle, Vortex wins for 1 and 100 rows of ClickBench."
   - Evidence: `takes.json` "lance fresh" also wins there. It has 0.95 and 5.1 ms, against 1.4 and 5.9 for barrow. The table has no "Lance, new" row.
   - Correct: "With a new handle, Vortex and Lance both win for 1 and 100 rows of ClickBench." Add the row "Lance, new | 0.95 / 5.1 / 81 | 0.47 / 6.2 / 88".

9. **README line 55:** "Files are 8% to 16% smaller than zstd Parquet for numbers, and 22% larger for ClickBench"
   - Evidence: this holds only for Parquet written by pyarrow. Against DuckDB's zstd Parquet (`sizes.json`), Taxi is 4% smaller, sensors 12% smaller and ClickBench 36% larger. Taxi also has 4 text columns out of 18.
   - Correct: "Against zstd Parquet, Taxi is 4% to 8% smaller, synthetic sensors 12% to 16% smaller, and ClickBench 22% to 36% larger. The range depends on who writes the Parquet file (DuckDB or pyarrow)."

10. **REPORT lines 14 and 15** (short answer): size "against zstd Parquet (pyarrow)", and "Write, 1 thread, against pyarrow with zstd | 1.6x to 4.1x faster"
    - Evidence: the label is honest and the full table has the rest. But the headline picks the weaker zstd Parquet writer for both rows. DuckDB's files are smaller on all three datasets and are written faster on all three. Against DuckDB, barrow writes 1.4x to 2.9x faster on 1 thread. On 8 threads DuckDB is faster on ClickBench (0.67 against 0.72 s).
    - Correct: give both. Size: "4% to 8% smaller, 12% to 16% smaller, 22% to 36% larger". Write: "1.6x to 4.1x faster than pyarrow, 1.4x to 2.9x faster than DuckDB".

11. **REPORT line 65:** "adv1: 90 sums of one column", listed with the "10 queries chosen to hurt barrow"
    - Evidence: `queries.py` says adv1 is ClickBench Q29. So an official ClickBench query that barrow loses by 5.3x is kept out of the "32 regular queries". The report never says this. It also breaks "Faster in 32 of 32" against zstd Parquet: 43.9 against 11.4 ms on 1 thread.
    - With Q29 counted as regular (33 queries): 30 won, 1 tie, 2 lost, mean 2.1x on 1 thread; 30 won, 3 lost, 1.8x on 8.
    - ClickBench alone (22 queries): 19 won, 1 tie, 2 lost, 1.7x on 1 thread; 19 won, 3 lost, 1.6x on 8.
    - Correct: "adv1 is ClickBench Q29. It is not in the 32." Give the ClickBench-only means.

12. **REPORT line 21, README line 54:** "cannot run 17 of the 43 ClickBench queries"
    - Evidence: the count of 17 is right. But cb35, cb38, cb40 and cb41 were changed (`queries.py`). cb35 drops three keys such as `ClientIP - 1`. The other three drop their OFFSET. `File.query` has no offset, and `group_by` takes only column names. The report does not say this, and "Known limits" does not list it.
    - Correct: "barrow cannot run 17 of the 43 ClickBench queries. Four more ran in a simpler form: cb35 without its computed keys, and cb38, cb40 and cb41 without OFFSET." Add both limits to "Known limits".

13. **README lines 53 and 54:** "faster in 30 of 32 queries" followed by "It loses some queries, mainly joins with large tables and sums that DuckDB rewrites."
    - Evidence: the joins and sums are not in the 32. The losses inside the 32 are cb40 (1 thread), and cb38 and cb41 (8 threads), which are neither joins nor sums. The README does not mention the 10 extra queries. Over all 42, barrow wins 36 on 1 thread and 38 on 8, with means of 2.0x and 1.7x.
    - Correct: "On 32 queries that barrow can express, it is faster in 30. On 10 more that were chosen to hurt it, it loses 4 on 1 thread and 2 on 8. Those are joins with a large table, 90 sums that DuckDB rewrites, and a group-by with many groups."

14. **REPORT lines 61 to 73**, "Where barrow loses", and **README line 57:** "has all numbers, the losses"
    - Evidence: the losses in random row order are counted in line 58 but never named. `queries_shuffled.json`, barrow against DuckDB's file: cb15 34.0 against 24.3 ms and cb35 34.6 against 21.3 ms (1 thread); cb03 1.29 against 0.86 ms (8 threads). In random order barrow wins only 4 of the 10 hard queries on 1 thread (4 ties, 2 losses). The report does not give that.
    - Correct: add these three rows, and the sentence "In random order it wins 4, ties 4 and loses 2 of the hard queries on 1 thread."

15. **REPORT line 59:** "File not in memory (14 queries) | ... 14 won, mean 1.9x"
    - Evidence: the numbers are right. But the list in `cold.py` has none of cb38, cb40, cb41 or adv1 to adv10. So it has no query that barrow loses with files in memory.
    - Correct: add "None of the queries that barrow loses in memory were in this test."

## C. Unsupported or misleading explanations

16. **REPORT line 129:** "Zone maps gave the least speed.", and line 127 "Almost nothing in most queries"
    - Evidence: the switch turns off only the zone maps of row groups. `DECISIONS.md` no. 26 says "the bounds of the blocks inside are still used". The fairness review says sens2 is answered mostly by block bounds. The report itself counts block bounds as zone maps (line 29).
    - Correct: "Zone maps of row groups gave the least speed. The bounds of the 1,024-value blocks stayed on in this test, so their worth was not measured."

17. **REPORT line 161:** "Queries under 1 ms mostly measure how long DuckDB plans the SQL. They can raise the mean."
    - Evidence: on 1 thread this is true for 1 of 3 such queries (cb06, 95%). For cb01 and cb07, planning is 46% and 47%. On 8 threads it is 59% to 96% for all 5. Without these queries the mean is 2.4x on 1 thread (higher, not lower) and 1.75x on 8.
    - The larger effect is missing. Planning is part of every DuckDB time. If the `plan` column is subtracted from all 32, the means fall from 2.3x to 1.9x and from 1.8x to 1.3x. This is an upper bound on the effect, because `plan` times EXPLAIN, and for adv1 on 8 threads that is longer than the query.
    - Correct: "DuckDB's times include SQL planning, and barrow has none. For most queries under 1 ms, planning is about half of the time or more. Without planning time, the means would be about 1.9x on 1 thread and 1.3x on 8."

18. **REPORT lines 67 and 68:** adv2 on 1 thread, "The joined table is hashed on one thread", and adv3 "Same reason"
    - Evidence: both rows are 1-thread runs, where DuckDB also has one thread. So this cannot be the reason. On 8 threads, where it could matter, barrow wins adv3 (2.3 against 2.6 ms).
    - Correct: "Reason not measured on 1 thread. On 8 threads, the joined table is hashed on one thread, and that probably explains the loss of adv2."

19. **REPORT line 16:** "0.13 ms. The best Parquet reader takes 8 to 10 ms"
    - Evidence: these are the fastest of 30 rounds, and each round reads another column. The median for barrow is 0.20 ms, and 8.5 to 10.3 ms for Parquet (`wide.json`). The 8 ms reader gets its footer from an earlier open.
    - Correct: "0.13 ms at best, 0.20 ms in the median. Parquet takes 10 ms, or 8 ms when the footer is already parsed."

20. **"Mean"** (REPORT lines 11, 12, 56 to 59; README line 53)
    - Evidence: these are geometric means, and neither file says so. The arithmetic means are higher (2.7x and 1.9x), so this does not flatter barrow.
    - Correct: write "geometric mean" once in each file.

21. **Bold marks in the size table (REPORT lines 81 to 87)**
    - Evidence: bold marks the smallest file for ClickBench (170) and sensors (89), but not for Taxi, where barrow's 179 is the smallest. No text explains bold.
    - Correct: bold 179 too, or remove the marks.

22. **"How far to trust this" (REPORT lines 148 to 161)** does not say that the machine was busy.
    - Evidence: the load average was 3.2 to 8.1 on 10 cores during the final run (`.work/final/*.load`). `fixes.md` says small differences are noise.
    - Correct: add "Other programs were running, so small differences are noise."

## D. Cannot be checked from the repo, or only from a review note

- "All 42 benchmark queries give the same rows as DuckDB": the tests cover 41. For adv5, `query_times.py` compares only the number of rows. The value check by hand is stated only in `fixes.md`.
- "On x86 the C tests pass": stated only in `fixes.md`. I found no log.
- "DuckDB rewrites 90 sums into one": no query plan is saved. The long planning time (6.9 of 8.3 ms) fits it.
- "Reading into Arrow": DuckDB as a reader of Parquet or of its own file was not measured. `formats.py` defines both readers, but `scans.py` leaves them out. So whether "best of pyarrow and polars" is the best Parquet reader is unknown.
- The reasons for the losses of cb38, cb40 and cb41. The report already calls them an inference.

## E. Checks that passed

- `bench/summary.py` is right: geometric mean, a tie is a ratio from 1/1.1 to 1.1, and its wins, ties, losses and means equal mine.
- "Loses 4 on 1 thread, 2 on 8" is right.
- "Best of pyarrow and polars" is right in all 8 cells.
- No rows or columns are swapped.
- The ablation factors, the row counts (2.0, 8.0 and 14.7 million) and the memory figures (234, 884 and 766 MB) are right.

I checked about 290 figures: 214 table and loss-list values by script (5 wrong), and about 75 figures in the text by hand.


## Statements

Paths are relative to the repository root. "My probe" means a small check I ran outside the repo and then deleted. No project file was changed.

# A. Statements that are wrong, unsupported or misleading

## A1. Wrong reasons and wrong facts

**1. REPORT, "Where barrow loses", adv2: "The joined table is hashed on one thread"; adv3: "Same reason"**
- Both rows are 1-thread measurements, where DuckDB also has one thread. So this cannot explain the loss.
- Almost nothing is hashed. `AdvEngineID <> 0` leaves 17,486 of 2,000,000 rows, and `src/exec_join.c` (`look_at_facts`, `find_rows`) drops the others before hashing.
- My probe, 1 thread: reading, hashing, matching and grouping 17,486 against 17,486 rows takes 0.21 ms. adv2 takes 7.7 ms and adv3 7.6 ms. 2M facts against a 17,486-row table take 7.1 ms.
- On 8 threads adv3 wins (2.30 against 2.63 ms, `bench/results/queries.json`).
- Correct: "adv2: barrow reads and tests the 2 million keys of the joined table. adv3: barrow looks up 2 million rows in a small hash table. Building the hash table takes under 0.3 ms."

**2. REPORT: "rows that fail are never decoded". README: "only the rows that pass are decoded"**
- `src/exec_scan.c` reads rows one by one only when fewer than 1 in 10 rows of a row group pass (`SPARSE_SHARE 10`). Otherwise `brw_x_num` decodes the whole block of 1,024 and picks the rows. Strings do the same from 256 rows in a block on (`MANY_STRINGS`). `src/scan.c:32` says the same for scans.
- Correct: "Blocks where no row passes are not decoded. When fewer than 1 in 10 rows pass, only those rows are decoded. Otherwise whole blocks are."

**3. REPORT: "Zone maps gave the least speed." and the row "Zone maps | Almost nothing in most queries"**
- The switch turns off only the zone maps of row groups. DECISIONS 26: "the bounds of the blocks inside are still used". `ranges_on_block` in `src/node_num.c` always uses them. FORMAT.md calls them "the second level of zone maps", and the report's own table of steps counts them as zone maps.
- `docs/reviews/benchmark-fairness.md` F9 says sens2 is "answered mostly by block bounds".
- The comment on `BRW_Q_NO_ZONEMAP` in `include/barrow.h` ("row groups or blocks") is wrong too.
- Correct: "Zone maps of row groups gave little speed in these queries. The bounds of blocks were never switched off, so their value is not known."

**4. REPORT: "Zone maps still save reads from the disk."**
- Not measured. `bench/cold.py` has no run with zone maps off.
- Correct: "Zone maps should also save reads from the disk. This was not measured."

**5. REPORT: "Group-by on dictionary codes | cb37 4.1x, cb16 2.6x, taxi2 2.4x, cb15 2.3x"**
- cb15 groups by UserID. `describe()` on `build/bench/hits.brw` shows runs in 14 of 16 row groups, not a dictionary.
- The switch also turns off grouping by runs (`src/exec_group.c:630`).
- Correct: name the row "Group-by on dictionary codes and on runs", and say that cb15 gains from runs.

**6. REPORT: "The largest one comes from working on the encoded data" and "Filters on encoded data. This is where the speed comes from."**
- Too strong. From `ablation_switches.json` and `queries.json` (1 thread, open file, 32 queries): with encoded filters off, the mean lead over DuckDB's file falls from 4.6x to 2.7x. barrow still wins 31 of 32.
- By ratio, the largest win is opening the 10,000-column file (0.13 against 8.2 ms). The benchmark review calls that "barrow's clearest win".
- Correct: "Filters on encoded data are the idea that helps queries most. Without them the mean lead falls from 4.6x to 2.7x (1 thread, open file). The rest of the lead has other causes."

**7. REPORT, adv6: "Groups are collected per worker and then merged"**
- Worded as a fact, but no file has a measurement of it. The report marks only cb38, cb40 and cb41 as inferences.
- cb32 uses the same design with 2,000,000 groups and wins on 1 thread (65 against 123 ms).
- Correct: add adv6 to the sentence about inferences.

**8. REPORT, cb40: "Opening the dictionaries costs more than it saves"; cb41: "Same reason"**
- Both queries read no text column (`bench/queries.py`), so no text dictionary is decompressed.
- cb40 only ties with an open file (5.78 against 5.99 ms), so opening is not the whole story.
- Correct: "cb38: decompressing the URL dictionaries. cb40 and cb41: small queries where opening the columns takes a large share. Both only tie with an open file. This is an inference."

**9. REPORT: "In the worst case, 1 MB of data became a 401 MB file."**
- This was one test, not the worst case. The size had no bound: 11 MB became 4.41 GB (`docs/reviews/storage.md`, finding 1).
- Correct: "In one test, 1 MB of data became a 401 MB file. There was no upper limit."

**10. REPORT: "One column, `OriginalURL`, takes 41 MB in barrow and 17 MB in Parquet."**
- 17.3 MB is DuckDB's Parquet. The 22% headline compares with pyarrow, where the column takes 18.8 MB.
- Correct: "`OriginalURL` takes 41 MB in barrow, 19 MB in pyarrow's Parquet and 17 MB in DuckDB's."
- The stated reason holds. URL, Referer and OriginalURL together are 49 MB larger than in pyarrow's file, and the whole file is 41 MB larger.

**11. REPORT: "Queries under 1 ms mostly measure how long DuckDB plans the SQL. They can raise the mean."**
- On 1 thread there are three. Planning is 46%, 47% and 95% of DuckDB's time. Leaving them out moves the mean from 2.31x to 2.36x, so they lower it.
- On 8 threads there are five. Planning is 59% to 96%. Leaving them out moves the mean from 1.84x to 1.75x.
- Correct: "For queries under 1 ms, planning is about half to nearly all of DuckDB's time. They raise the mean on 8 threads (1.84x, 1.75x without them), but not on 1 thread."

**12. REPORT, step 2: "Picks and nests nine encodings by sampling"**
- Numbers: one pass over all values plus a sample (`src/enc_num.c`, top comment). Text: the dictionary is written and its real size decides (DECISIONS 34).
- Correct: "Picks and nests nine encodings by estimated size. Text dictionaries are chosen by their real size."

**13. README: "It loses some queries, mainly joins with large tables and sums that DuckDB rewrites."**
- The losses among the 32 queries named just above it are cb38, cb40 and cb41. They are small filtered group-bys, not joins or sums.
- Of three joins with a 2M-row table, adv4 wins, adv3 loses only on 1 thread, and adv2 loses.
- Correct: "In the regular list it loses three small filtered queries. In the list chosen to hurt it, it loses 90 sums that DuckDB rewrites, two joins and one group-by."

**14. README: "Files are 8% to 16% smaller than zstd Parquet for numbers, and 22% larger for ClickBench"**
- True only for pyarrow's Parquet. Against DuckDB's zstd Parquet (`sizes.json`): taxi 5% smaller, sensors 12% smaller, ClickBench 36% larger.
- The REPORT's short answer also gives only the pyarrow side. `docs/reviews/fixes.md` lists both under "What the owner must be told".
- Correct: "Against zstd Parquet from pyarrow / DuckDB: taxi 8% / 5% smaller, synthetic sensors 16% / 12% smaller, ClickBench 22% / 36% larger."

**15. README: "You need a C11 compiler, `make`, and Python with `pyarrow` and `numpy`." and "make test-py"**
- The Makefile uses `-std=gnu11`, and the code uses `__int128` and `__builtin_*`. So it needs GCC or Clang.
- `make test-py` calls `.venv/bin/python`, which is not in git. The tests also need pytest, hypothesis, duckdb and polars. No file lists them.
- Correct: "You need GCC or Clang, `make`, and Python with `pyarrow` and `numpy`. The Python tests need a `.venv` with `pytest`, `hypothesis`, `duckdb` and `polars` as well."

## A2. True, but misleading as it stands

**16. "barrow cannot run 17 of the 43 ClickBench queries."**
- Four more run only in a changed form (`bench/queries.py`): cb35 without three of its keys, and cb38, cb40 and cb41 without OFFSET. DuckDB ran the same changed SQL.
- Correct: "barrow cannot run 17 of the 43. Four more ran in a simpler form, in both systems."

**17. "All 32 regular queries"**
- 21 are from ClickBench. The other 11 (7 taxi, 4 sensors) were written for this project. ClickBench here is 2 of its 100 files. The zones table in taxi7 has made-up boroughs (`bench/common.py`).
- Correct: add these facts to the limits under the short answer.

**18. "Queries against DuckDB on zstd Parquet ... Mean 5.5x and 4.5x"**
- zstd is the slowest codec for DuckDB. The review measured 5.9x for zstd, 4.4x for snappy and 3.7x for uncompressed (1 thread, provisional, `benchmark-fairness.md` section 2).
- Correct: add "With snappy or uncompressed Parquet the lead is smaller."

**19. "Rows in random order | 26 won, 4 ties, 2 lost"**
- The report never names these losses, and "Where barrow loses" leaves them out. From `queries_shuffled.json`: cb15 34.0 against 24.3 ms, cb35 34.6 against 21.3 ms (1 thread), cb03 1.3 against 0.9 ms (8 threads).
- Correct: add them, with: "In the original order UserID and ClientIP are stored as runs. That order suits barrow."

**20. "Random rows" table, row "Parquet, pyarrow"**
- DuckDB on Parquet was measured too and is left out. It is 3.5 to 5.5 times faster than pyarrow at 100 and 10,000 rows. `takes.json`: ClickBench 8.6 / 20.6 / 23.9 ms, taxi 3.5 / 19.9 / 41.9 ms.
- Correct: add the row "Parquet, DuckDB".

**21. "All 42 benchmark queries give the same rows as DuckDB."**
- 41 are in the tests. adv5 was compared by hand (`fixes.md`). For rows tied at a LIMIT only the counts are compared, and floats may differ by 1e-9 (`tests/py/test_queries.py`).
- Correct: "41 of the 42 queries are compared with DuckDB in the tests, and one was compared by hand. For rows tied at a LIMIT only the counts are compared."

**22. "Three independent reviews tried to break it. They found no wrong query result ... All of these are fixed"**
- The reviewers were three AI agents started by the same workflow (`.work/workflow3.js`). The report does not say so.
- `PROGRESS.md` records a silent wrong result found and fixed before the reviews (only with `late=False, pushdown=False` on FSST columns), and a use after free in `brw_drop_cache`. The report has neither.
- Some findings are only partly fixed or left open (`fixes.md`, "Left open"). Small text chunks still write slower than pyarrow (178 against 63 ms for 500 columns x 1,000 rows). The hash tables of groups and joins have no guard against crafted keys.
- Correct: "Three AI agents reviewed the code separately. No person has reviewed it. They found no wrong query result. One had been found and fixed before, in a test-only setting. The bugs below are fixed. Two smaller points are still open: slow writing of small text chunks, and crafted keys."

**23. "All speeds come from one Apple M1 Pro."**
- The machine was not idle. Load averages at the start of the final scripts were about 3 to 8 (`.work/final/*.load`). `fixes.md` says "small differences are noise".
- Correct: add "Other programs were running. Small differences are noise."

**24. "Everything is in a local git repository."**
- `data/` (536 MB), `build/` (13 GB) and `.work/` are ignored by git. "Nothing was pushed" is right: there is no remote.
- Correct: "Code, documents and result files are in a local git repository. The data and generated files are not."

# B. Missing from "Known limits" and "Not tested"

- **Damage is not noticed by default.** Checksums are checked only with `verify=True` or `verify()` (DECISIONS 13). My probe changed one data byte in each of 100 copies of a small file. 98 gave a wrong sum without an error. The report's table only says "checksums ... Works".
- **Column types.** Decimal, list, struct, null, float16 and fixed-size binary columns are refused (checked with `write_table`).
- **Queries.** One inner join on one key. No comparison of two columns. Group keys must be plain columns (`docs/PYTHON_API.md`, `python/barrow/file.py`).
- **Different results from DuckDB.** `x > 5` does not find NaN in barrow, and does in DuckDB (DECISIONS 16, confirmed). A sum beyond int64 is an error in barrow (DECISIONS 19).
- **Disk space.** `build/bench` holds 12 GB and can be deleted. `fixes.md` lists this under "What the owner must be told".
- **x86 machine.** Agents copied the sources to the owner's x86 machine and removed them (`fixes.md`, `engine.md`). The report does not mention it.

# C. Cannot be checked from the repo

- "On x86 the C tests pass": only the review texts say so. There is no log. The last full x86 run was before a small final edit in `exec_join.c`.
- "With a file that was not in memory, barrow lost or tied half of the queries": the "before" numbers are only in the review (7 of 14).
- "Vortex has the same ideas ... and a team": the file sizes are confirmed, the rest is not in the repo.
- The external link to hotkernels on GitHub: I did not open it.
- "teaches the most per line" and the order for learning are opinions.

I checked about 110 statements that are not numbers, including all 10 relative links in README and REPORT (all resolve) and the README example (it runs).

