[% set lines = data.code.files %]
[% set parts = data.code.groups %]
[% set worst = data.verify | selectattr("what", "equalto", "scan noise") | selectattr("data", "equalto", "memory") | selectattr("threads", "equalto", 1) | first %]
[% set q29 = data.queries | selectattr("name", "equalto", "adv1") | first %]
[% macro total(names) %][% set ns = namespace(sum=0) %][% for name in names %][% set ns.sum = ns.sum + lines[name] %][% endfor %][[ ns.sum | n ]][% endmacro %]
<p class="lede">barrow was written in a few days in December 2026, by AI agents that followed a short plan. That is quick, and quick work deserves doubt. This chapter tells what the plan was, which claims along the way were wrong and how somebody noticed, and how you can use the code to learn from it.</p>

## Who wrote it

The owner of [the repository](https://github.com/sofeikov/barrow) wrote a plan of five steps for a proof of concept. **AI agents** did the rest. An agent is a program around a large language model. It reads files, writes code, runs it, looks at the result, and tries again. Agents wrote the code, the tests, the benchmarks, the documents, and these pages.

No person has reviewed all of the code. That is unusual, and you should know it before you trust the library with data that matters. [Chapter 11](/report/trust/) lists what was done instead, and what was not.

The history is public. It starts on 25 December 2026 with copied loops, one header file and a description of the format. The encodings, the reader and the writer came on the same day. The engine came on the next, followed by the first reviews, the fixes and the report. By 29 December there were five larger additions on top.

## Five steps, and what became of them

| Step | The idea | What there is now |
|---|---|---|
| 1. The format | A file that opens without parsing, with bounds to skip by | A footer with fixed-size records, bounds for each row group and for blocks of 1,024 values, and checksums. [Chapter 2](/report/file/) |
| 2. The encoder | Look at a sample, pick an encoding | Ten encodings that can be put inside of each other, chosen by estimated size. [Chapters 3](/report/numbers/) and [5](/report/choosing/) |
| 3. Nulls and text | Missing values, dictionaries, short codes for text | All of that, and zstd for long text when you ask for it. [Chapter 4](/report/strings/) |
| 4. The engine | Filter, group and join on encoded data, with threads | Works, with a small query language: one join, no `having`, no conditions on a calculated value. [Chapters 6](/report/filters/), [7](/report/engine/) and [8](/report/threads/) |
| 5. Access | Rows by number, and results for other programs | Works with pyarrow, polars and DuckDB. [Chapters 9](/report/rows/) and [10](/report/sql/) |

The core has [[ parts.core | n ]] lines of C. The two largest parts are the encodings, with [[ total(["src/node.c", "src/node_num.c", "src/enc_num.c", "src/node_str.c", "src/fsst.c", "src/frames.c"]) ]], and the engine, with [[ parts.engine | n ]]. The Python layer has [[ parts.python | n ]] lines. The tests have [[ (parts.tests_c + parts.tests_py) | n ]].

### Loops that were already there

A database spends its time in a few small loops. One unpacks 10-bit numbers, one compares them with a constant, one counts the ones in a bitmap. Such a loop is called a **kernel**. A good one handles many values with one instruction, and writing it takes longer than writing the code around it.

barrow did not write these. It copied them from [hotkernels](https://sofeikov.github.io/hotkernels/), another project of the same owner, where a program had checked and timed each of them. There are five families:

| Files | What they do |
|---|---|
| `_bp256` | Pack numbers into few bits, unpack them, add them up, and compare them while they are packed |
| `_bitpacked` | Blocks of 1,024 integers, as offsets or as differences, each with its smallest and largest value |
| `_dict_rle` | Look up dictionary codes, count them, and expand runs |
| `_decimal` | Compare prices such as 12.99 as whole numbers |
| `_bitmask` | Combine and count bitmaps, and list the positions of the ones |

The copies are unchanged, [[ parts.kernels | n ]] lines in all. A mistake in one of them must be fixed in hotkernels first ([decision 2](/decisions/#n2)). This also makes barrow a test for hotkernels: a loop that wins by itself may be worth little inside of a real query. [Chapter 12](/report/results/) shows the queries.

## How decisions were written down

There are [[ data.decisions | length ]] numbered decisions. Each one says what was chosen and why. Many also say what the other way was, and what the choice costs. The last part is the important one. "We chose X because it is fast" helps nobody later. "It costs 28 MB" does.

A decision that turned out wrong is not deleted. Number 13 says that checksums are not checked by default, and then: "This changed: see 53". So you can follow how an opinion changed, and why.

<figure class="widget">
<div data-widget="decisionlist"></div>
<figcaption>All [[ data.decisions | length ]] decisions. “Start here” has nine that explain much of the design, in a good order. Then try a search, for example <code>null</code>, <code>NaN</code> or <code>fork</code>. The same entries as one page: <a href="[[ root ]]decisions/">Decisions</a>.</figcaption>
</figure>

## How the work was checked

Authors are poor judges of their own work, and that holds for an agent, too. It tests what it thought of. So a round of work had a step in which separate agents looked for mistakes.

```mermaid One round of work. The second step finds what the author did not think of. The fix of a bug counts only with a test that fails without it.
flowchart TD
  build["<b>Build</b><br/>code, tests, and a comparison with DuckDB"]
  review["<b>Review</b><br/>separate agents try to break it"]
  fix["<b>Fix</b><br/>with a test that fails without it"]
  write["<b>Write down</b><br/>the decision, and what it costs on two computers"]
  build --> review --> fix --> write
  fix -.->|"new code, new review"| review
  class review hot
```

Three agents reviewed the first version: one the files, one the engine, one the benchmarks. Two more checked the report. One of them compared about 290 figures with the raw numbers and found five wrong values in the tables. They looked as if they had been rounded twice. Four agents reviewed the use of zstd, and two of these looked only at the fixes of the first two. The reports are in [docs/reviews](repo:docs/reviews). There are none yet for checksums, SQL and shared row groups.

[Chapter 11](/report/trust/#what-the-reviews-found) has the bugs that were found. The next section has the mistakes that were not in the code.

## Claims that turned out wrong

A bug gives a wrong number. A bad benchmark gives a right number that says the wrong thing. That is harder to notice, and it happened four times.

### "barrow beats DuckDB on every query"

The first table had 26 queries, and barrow won all 26. A reviewer found no trick in the times, and still called the claim misleading.

The question was who had chosen the queries. The list had only what the engine could run. ClickBench has 43 queries, and barrow's own query language could not express 17 of them then. But some that it could express were missing too. A note called the missing ones trivial, or close to one in the list. One of them was number 29, and barrow lost it by a factor of 7. Also, all files were in memory, and the rows lay in an order that suits barrow. With files that came from the disk, barrow won only 7 of 14 queries.

The disk was a real weakness, and one hint to the operating system fixed it ([decision 32](/decisions/#n32)). The list got queries that were written to hurt barrow, and those of ClickBench that were missing. [bench/queries.py](repo:bench/queries.py) now names each one that is left out, with the reason.

**What it teaches:** when somebody wins every race, ask who chose the races.

### The query that was left out

The next draft of the report had 32 "regular" queries and a separate list of hard ones. One of the hard ones asks for 90 sums at once, and barrow lost it clearly. The draft did not say that this is number 29 of ClickBench, so an official query.

The agent that compared the report with the code found it. Now Q29 counts like every other query. It took [[ q29.t1.new | ms ]] on one thread in the run of the report, and DuckDB needed [[ q29.t1.native | ms ]]. So the summary of [chapter 12](/report/results/) contains a clear loss.

**What it teaches:** each query was in the report, and the mean was still too good. A mean depends on what you leave out. So the list of what is left out belongs beside it.

### The default that passed its test

barrow can compress long text with zstd. Files get smaller, and the first read gets slower. Should it be on by default? A rule was written down **before** the measurement: no query of ClickBench may turn from a win of more than 10% into a loss of more than 10%.

zstd seemed to pass. Later, the same test ran with the rows in random order, and one query went from 17 to 140 ms. ClickBench stores equal addresses next to each other. This makes dictionaries work very well, and barrow then has little text to decompress. Most tables are not sorted like that ([decision 51](/decisions/#n51)).

**What it teaches:** a benchmark tests a program *and* a table. Change the table before you believe the result. And write the rule down first. Without it, somebody would have found a reason why this query does not count.

### The tie that was noise

One doubt was left. In the stored order, query 38 had been a tie with DuckDB without zstd, and a loss with it. A tie that becomes a loss does not break the rule.

But the computer had been busy with other work during that run. When it was quiet, the tie was a win of 1.13x. A win that becomes a loss does break the rule. For a while, zstd stayed on for dictionaries all the same, with the reason written down. Then the owner decided to follow the rule. Now the default is `text="fast"`, which never uses zstd. The price is a ClickBench file of [[ data.sizes.hits["barrow fast"].bytes | mb ]] and not [[ data.sizes.hits["barrow auto"].bytes | mb ]] ([decision 79](/decisions/#n79)).

**What it teaches:** noise does not only move numbers. It can move a number across a line, and then it changes a decision. So near a line, measure again on a quiet computer before you decide.

::: takeaway What to remember
All four mistakes supported what somebody already wanted to be true. That is no accident. A surprising loss is examined at once, and a pleasant result is not. So look hardest at the numbers that you like.
:::

## What the later rounds added

The first version was complete on 26 December. More additions followed. Each one is a pull request of its own.

| Addition | Why | What it cost |
|---|---|---|
| [zstd for long text](/report/strings/) | Columns of long web addresses made files larger than Parquet | [[ parts.zstd | n ]] lines of code from another project |
| [Checksums on every read](/report/trust/) | A flipped bit gave a wrong sum and no error | Up to [[ (worst.on_ms / worst.off_ms) | x ]] the time on the M1 Pro, where a call needs few bytes of large chunks. More [on x86-64](/report/trust/#what-it-costs) |
| [SQL through DuckDB](/report/sql/) | The small query language cannot express many questions | Some conditions still run on decoded data |
| [Threads that share a row group](/report/threads/) | With 16 uneven row groups, some of the 8 threads had nothing to do | More places where threads meet, and those are the hardest to test |
| [No zstd by default](/decisions/#n79) | The rule from above | Larger files |
| [Exact decimals](/decisions/#n82) | A sum of prices was a float, and could be off by a cent | A single value must fit into 64 bits |
| [OR and NOT in filters](/report/filters/) | One OR in SQL sent the whole condition to DuckDB | More rules for what may skip a block |
| [SQL on barrow's own engine](/report/sql/#answering-a-query-that-barrow-cannot-read) | Through DuckDB, groups and sums work on decoded data | Each query pays 1 to 2 ms for its plan |
| [`count(distinct x)` by groups](/report/engine/#how-many-different-ones) | Six ClickBench queries went to DuckDB for it | Memory for each different pair of group and value, in each thread that meets it |
| [The first rows in an order](/report/engine/#the-first-rows-in-an-order) | `ORDER BY … LIMIT 10` on plain rows went to DuckDB, and `SELECT *` was slow with it | The last sort runs on one thread, so large results are left to DuckDB |
| [Values that are not in the file](/report/engine/#values-that-are-not-in-the-file) | A group by the hour, a `case` or the length of a text went to DuckDB | A small calculator inside of the engine, and a new rule: arithmetic on integers is exact, and too large a result is an error |

## The code as a course

barrow is small enough to read in full, and large enough to be real. This order works well. Each step has one small exercise. To build and test the library, see [Get started](/start/).

| | Read | Lines | Exercise |
|---:|---|---:|---|
| 1 | [FORMAT.md](/format/), [format.h](repo:src/format.h), [file.c](repo:src/file.c), [writer.c](repo:src/writer.c) | [[ total(["src/format.h", "src/file.c", "src/writer.c"]) ]] | Write a reader for the footer in Python |
| 2 | [node.c](repo:src/node.c), [enc_num.c](repo:src/enc_num.c), [node_num.c](repo:src/node_num.c) without its filters | [[ total(["src/node.c", "src/enc_num.c", "src/node_num.c"]) ]] | Add an encoding |
| 3 | The filters in the same file, then [filter.c](repo:src/filter.c), [exec_scan.c](repo:src/exec_scan.c) and [scan.c](repo:src/scan.c) | [[ total(["src/filter.c", "src/exec_scan.c", "src/scan.c"]) ]] | Switch block bounds off, and measure |
| 4 | [fsst.c](repo:src/fsst.c), [node_str.c](repo:src/node_str.c) | [[ total(["src/fsst.c", "src/node_str.c"]) ]] | Decompress one FSST text in Python |
| 5 | [exec.h](repo:src/exec.h), [exec.c](repo:src/exec.c), [exec_group.c](repo:src/exec_group.c), [exec_agg.c](repo:src/exec_agg.c), [exec_calc.c](repo:src/exec_calc.c), [exec_distinct.c](repo:src/exec_distinct.c), [exec_join.c](repo:src/exec_join.c), [top.c](repo:src/top.c) | [[ total(["src/exec.h", "src/exec.c", "src/exec_group.c", "src/exec_agg.c", "src/exec_calc.c", "src/exec_distinct.c", "src/exec_join.c", "src/top.c"]) ]] | Add `offset` to a query |
| 6 | [file.py](repo:python/barrow/file.py), [duckdb.py](repo:python/barrow/duckdb.py) | [[ total(["python/barrow/file.py", "python/barrow/duckdb.py"]) ]] | Print the conditions that DuckDB hands over |

**1. A reader for the footer.** The first step teaches the most for each line. This start works, and it uses only the standard library:

```python
import struct

data = open("trips.brw", "rb").read()
footer, length, checksum, version, magic = struct.unpack("<QQQI4s", data[-32:])
rows, columns, groups, full = struct.unpack_from("<QIII", data, footer)
print(magic, rows, "rows,", columns, "columns,", groups, "row groups")

records = footer + 40 + 16 * columns
for i in range(groups * columns):
    at, size, xxh64, low, high = struct.unpack_from("<QQQqq", data, records + i * 64)
    print("group", i // columns, "column", i % columns, "from", low, "to", high)
    print("   ", size, "bytes at", at)
```

```text
b'BRW1' 300000 rows, 2 columns, 3 row groups
group 0 column 0 from 0 to 131071
    848 bytes at 64
group 0 column 1 from 3 to 89
    114880 bytes at 960
group 1 column 0 from 131072 to 262143
    848 bytes at 115840
...
```

This is the file with the taxi trips from [chapter 11](/report/trust/#one-wrong-bit). Now add the names of the columns, and compare the checksums. XXH64 is not in Python's standard library, but you can follow [util.c](repo:src/util.c). Then decode a chunk that is stored as RAW, so without any packing. The trips have none. A column of random numbers does: `np.random.default_rng(1).random(1000)`.

**2. A new encoding.** In that file, 131,072 trip numbers that rise by one take 848 bytes. A start and a step would take 48, with all headers. Add an encoding for this. Search for `BRW_ENC_SCALE` in the sources: it shows most places that an encoding needs, from the estimate of its size to the filter. Its name is also in two lists, in [node.c](repo:src/node.c) and in [_lib.py](repo:python/barrow/_lib.py). Then add it to the tests with damaged bytes.

**3. Without block bounds.** In `ranges_on_block`, one line accepts a whole block when its smallest and largest value lie inside the range of the filter. Take this line out, build, and time a filter on a sorted column. The line above it rejects a whole block. Before you take out that one as well, find out why the result would be wrong for a DELTA block.

**4. FSST by hand.** [The format](/format/) explains the compressed form in one paragraph: a table of up to 255 pieces of text, and one byte for each piece. A function that decompresses one text has about ten lines.

**5. `offset`.** `LIMIT 10 OFFSET 1000` asks for the rows after the first 1,000. barrow has only `limit`. Search for `limit` in [exec.c](repo:src/exec.c). The interesting part: how many groups must each task keep, so that the right ten are left at the end?

**6. What DuckDB hands over.** DuckDB plans the query and gives barrow a part of the conditions. Print them, for ten queries of your own. Which kinds never arrive? [Decision 65](/decisions/#n65) has one answer.

There is one more exercise, and it fits every step. Break a line on purpose, run `make test`, and see which test notices. If none does, you have found a test that is missing.

## What could come next

The [report](repo:docs/REPORT.md) names three steps, in order of value:

1. **Open dictionaries only as far as needed.** The first query on a new file unpacks whole dictionaries, even when it needs only three entries. The aim is to close the gap between a new and an open file.
2. **Measure a table that is larger than the memory.** Nobody has tried it.
3. **Let helping threads use dictionary codes as groups.** Today a helper looks up every text again that the first thread knows already. With many different texts as keys, that costs more than the help brings.

It also says what barrow should *not* become: one more general file format. [Vortex](https://vortex.dev) has similar ideas and an established project behind it, and its files are nearly as small. The part worth keeping is narrower. It is a small library in C that filters, groups and fetches rows from encoded columns, and that other tools could call.

This was the last chapter. If you have not run anything yet, [Get started](/start/) takes a quarter of an hour, and at its end you try barrow on a file of your own.
