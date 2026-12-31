[% set d = data.damage %]
[% set null_count = data.x86.verify | selectattr("what", "equalto", "query count of null floats") | selectattr("threads", "equalto", 1) | first %]
[% set ns = namespace(most=0, over=0, of=0) %]
[% for r in data.verify if r.data == "memory" and r.threads == 1 and (r.what.startswith("query cb") or r.what == "query adv1") %][% set ns.of = ns.of + 1 %][% set x = r.on_ms / r.off_ms %][% if x > ns.most %][% set ns.most = x %][% endif %][% if x > 1.1 %][% set ns.over = ns.over + 1 %][% endif %][% endfor %]
[% set worst = data.verify | selectattr("what", "equalto", "scan noise") | selectattr("data", "equalto", "memory") | selectattr("threads", "equalto", 1) | first %]
<p class="lede">A database that is fast and wrong is worth nothing. A wrong answer is worse than no answer, because nobody looks for the mistake. Two things can make an answer wrong: the file is damaged, or the code is. This chapter shows what barrow does about both, and what it does not do.</p>

## One wrong bit

Files get damaged. A disk returns a bad byte. A copy over a network stops halfway. Another program writes into the wrong file. Often the damage is as small as one **bit**, a single 0 that became a 1.

Here is what that means for a small file. The program writes 300,000 taxi trips. Then it changes one bit in the middle of the file.

```python
import numpy as np
import pyarrow as pa
import barrow as bw

fares = np.random.default_rng(1).integers(3, 90, 300_000)    # whole dollars
bw.write_table(pa.table({"trip": range(300_000), "fare": fares}), "trips.brw")

data = bytearray(open("trips.brw", "rb").read())
data[len(data) // 2] ^= 1                    # flip one bit
open("damaged.brw", "wb").write(data)

f = bw.open("damaged.brw", verify=False)     # without the check
print(f.query(bw.sum("fare"))["sum_fare"][0], "is not", fares.sum())
```

```text
13793722 is not 13793721
```

The sum is wrong by one dollar. Nothing crashed, nothing looks odd, and no message appeared. That is the dangerous case.

It is also the normal case. For the next figure, a script took one piece of a small file: [[ d.bytes | n ]] bytes with [[ d.rows | n ]] fares. It flipped each of the [[ d.bits | n ]] bits, one after the other, and asked for the sum each time.

<figure class="widget">
<div data-widget="flipmap"></div>
<figcaption>Each square is one byte of the piece. Its colour shows the worst that a flip in this byte did to the sum. The bytes at the start describe how the values are packed, so a flip there often gives something impossible, and barrow notices that. The rest are the values. Switch to a file that is opened as usual to see the same flips with the check.</figcaption>
</figure>

At first, barrow looked for damage only when somebody asked for it. pyarrow and DuckDB do the same with Parquet files ([decision 13](/decisions/#n13)). In a test at that time, 95 of 100 damaged files gave a wrong sum without an error ([decision 53](/decisions/#n53)). Now the default is an error:

```python
f = bw.open("damaged.brw")
print(f.query(bw.sum("trip"))["sum_trip"][0])    # another column: fine
f.query(bw.sum("fare"))
```

```text
44999850000
BarrowError: damaged.brw: column 1 'fare', row group 1:
    the bytes do not match their checksum
```

The message names the file, the column and the row group. Both numbers count from 0.

## A number that stands for all the bytes

How can a reader know that a byte is wrong, when it does not know what was there before? The writer leaves a note. It computes one number from all bytes of a piece and stores it. The reader computes the number again and compares. That number is a **checksum**.

The simplest checksum is a sum. The bytes 5, 25 and 60 give 90. When 60 becomes 61, the sum is 91, and the damage is found. But a sum is a weak note. Swap two bytes, and it stays the same. Make one byte larger by 1 and another smaller by 1, and it stays the same too.

barrow uses **XXH64**, a public recipe that has 64 bits and mixes much better:

| Bytes | Sum | XXH64 |
|---|---:|---|
| 5, 25, 60 | 90 | `e1c70d87a4825d10` |
| 25, 5, 60 (two bytes swapped) | 90 | `46ac1557bb2d000e` |
| 5, 24, 61 (one up, one down) | 90 | `6c166d6fb107e8fd` |

The recipe keeps four running numbers. It takes 32 bytes at a time, 8 for each number. In each step it multiplies the new bytes by a large odd constant, adds them, rotates the bits of the number, and multiplies again. A multiplication carries a change towards the high bits, and a rotation brings it back to the low ones. After a few steps, every bit of the input has touched every bit of the number. Then the four numbers become one. The code has fewer than 40 lines, in [src/util.c](repo:src/util.c).

A damaged piece could still match by accident. With 64 bits, the chance is about one in 18 billion billion. That is good enough against accidents. It is no protection against a person who changes the file on purpose, because this person can compute the new checksum as well.

A barrow file has one checksum for each **chunk**, which is one column in one row group. It has one more for the footer, the table of contents that [chapter 2](/report/file/) describes. In the figure, you can break a file yourself.

<figure class="widget">
<div data-widget="damage"></div>
<figcaption>A model of a file with four row groups and two columns. Click a byte to flip one of its bits, and click it again to repair it. The checksums are real. First run <code>sum("fare")</code> on the file as it is: the damage is in another column, and the answer is right. Then open the file with <code>verify=False</code> and run <code>sum("tip")</code>. The model has one plain byte for each value. A real chunk is packed and begins with a short description of itself.</figcaption>
</figure>

### What is checked, and when

The rule is short: **bytes are checked before their first use**, and only then.

| You call | What is compared with its checksum |
|---|---|
| `bw.open(path)` | The footer. A file with a damaged footer never opens, not even with `verify=False` |
| `f.query`, `f.scan`, `f.take` | Each chunk that is needed, before any of its values is used |
| the same again | Nothing. An open file remembers which chunks matched, until you call `f.drop_cache()` |
| `f.verify()` | Everything, also the bytes between the chunks. It names the first damaged chunk and says how many there are |

Three things follow from the rule.

**Damage in a chunk that nobody reads is not reported.** Say that a filter asks for fares over 30, and the bounds of a row group say that its largest fare is 18. Then barrow skips this row group and never looks at its bytes ([chapter 6](/report/filters/)). The answer is right all the same. If you want to know whether the whole file is fine, for example after a copy, call `f.verify()`.

**A stream may give good rows first.** A scan hands out its result in batches. The batches before the damaged row group are right, and then comes the error. So a program that uses batches one by one must be ready for an error in the middle.

**Changes after the check are not noticed.** The file is not copied into memory. The operating system shows its bytes directly, so another program can still change them. When a chunk was checked at nine and changed at ten, the open file gives a wrong answer at eleven and no error. `f.verify()` finds the change, and so does a query after a new `bw.open`. When another program makes the file shorter while it is open, and barrow then reads a part that is gone, the operating system ends the process. A copy of every chunk would prevent all this, and would cost the main advantage of a mapped file ([decision 57](/decisions/#n57)).

### What it costs

One thread checks about 17 GB in a second ([decision 55](/decisions/#n55)). So the check costs little when a query does a lot with the bytes that it reads. On one thread, the [[ ns.of ]] queries of ClickBench take at most [[ (ns.most - 1) | pct ]] longer with it, and only [[ ns.over ]] of them more than 10%. Quick sums and filters over many bytes lose more: up to 1.9 times the time ([decision 53](/decisions/#n53)).

The trouble is that barrow often needs very few bytes. There is one checksum for a whole chunk. So a program that wants a single number must first read the whole chunk around it.

The worst case that was measured is a column of 8 million random numbers. Random numbers do not compress, so barrow stores them as they are: 64 MB. To read such a column, it only has to say where the numbers lie in memory. That takes [[ worst.off_ms | ms ]]. With the check, all 64 MB go through the processor once, and it takes [[ worst.on_ms | ms ]]: [[ (worst.on_ms / worst.off_ms) | x ]] as long.

<figure class="widget">
<div data-widget="verifycost"></div>
<figcaption>The time with the check divided by the time without it, on an Apple M1 Pro. Look at the first group: those calls need few bytes of the chunks that they open, or hand them out as they are. Then try 8 threads, a file that is not in memory, and a second read with the same open file.</figcaption>
</figure>

The files of this run were written with `text="[[ data.run.text ]]"`.

On an x86-64 desktop the worst case looks worse. There, the same calls are faster without the check. To count the nulls of 4 million random numbers takes [[ (null_count.on_ms / null_count.off_ms) | round | int ]] times as long with it: [[ null_count.on_ms | ms ]] and not [[ null_count.off_ms | ms ]] ([Damaged files](/api/#damaged-files)).

How much may a check cost? The limits were set before the measurement: 10% for queries and scans, and twice the time for any call. Several calls are above them. The check is the default all the same, for two reasons. People who never think about a default get it, so it should be the safe choice. And a check only for some kinds of calls would let wrong values out just where nobody expects them. If you know that your files are good, `bw.open(path, verify=False)` switches the check of the chunks off. You then take the risk of the first figure.

## Bytes that nobody would write

A checksum finds accidents. But what if somebody builds a file on purpose, with a checksum that matches? A careless reader could then be led to read outside of its memory. It might crash, or show data of another part of the program.

So barrow also checks the structure of each chunk when it opens it, with or without checksums. Example: a dictionary has 6 entries, and the values are stored as codes from 0 to 5. A code of 9 would point behind the dictionary. The reader makes sure that no code is too large, and refuses such a chunk. The errors in the figure of flipped bits came from such rules. These are some of them, without the name of the file and the column:

```text
[% for m in d.messages if "narrow" in m or "patch" in m or "flags" in m or "header" in m %]
[[ m | replace("trips.brw: column 2 'fare', row group 0: ", "") ]]
[% endfor %]
```

The aim is that no sequence of bytes makes barrow read or write outside of its memory. Such a file may give wrong values. It must not crash the program. It can still make a query very slow, when somebody chooses keys that all want the same box of a [hash table](/report/engine/#groups-for-someone-who-has-never-seen-a-hash-table).

An aim is not a proof, so there are tests that try to break it:

- [tests/c/test_file.c](repo:tests/c/test_file.c) takes two small files and changes a bit in **every** byte, one after the other. It also cuts them at every possible length. Each time the library must give an error. Only the zeros that fill the gaps between the pieces may change without one, and `f.verify()` finds these as well.
- The same test writes nonsense into footers and then *repairs the checksum*, so that only the rules for the structure are left. Other tests do this for each encoding.
- [tests/py/test_damage.py](repo:tests/py/test_damage.py) changes a byte in every region of a file, and then reads the file in 18 ways, also through polars and DuckDB. Each way must give an error or the right result.

A read outside of the memory often has no visible effect. So these tests also run with **sanitizers**. That is a special build of the program, which checks accesses to memory while it runs. It is slower, and it stops at the first wrong one that it sees, even of a single byte.

## Is the code right?

The other danger is a mistake in barrow itself. It cannot be found by reading a file twice, because the mistake is the same both times. It needs somebody else who knows the answer.

### Ask another database

In testing, a program that knows the right answer is called an **oracle**. barrow has a very good one. DuckDB answers the same questions, and different people wrote it.

```mermaid The test that carries the most weight. A seed is a start number, so a table that caused a failure can be made again.
flowchart TD
  seed["<b>Seed</b><br/>for example 7"]
  table["<b>Random table</b><br/>nulls, NaN, long runs,<br/>rare values, odd sizes"]
  query["<b>Random query</b><br/>filters, groups,<br/>sums, joins"]
  file["<b>barrow file</b>"]
  duck["<b>DuckDB</b>"]
  same{"the same<br/>rows?"}
  seed --> table
  seed --> query
  table --> file --> same
  table --> duck --> same
  query --> file
  query --> duck
  class file hot
  class duck np
```

- **The benchmark queries.** They run on the real data with barrow and with DuckDB, and the results must agree. A fast wrong answer would otherwise look like a win. One of the 42 queries is not in this test, because its result has nearly 700,000 rows of text. It was compared once by hand.
- **All of ClickBench.** Its 43 queries run as SQL over a barrow file ([chapter 10](/report/sql/)), once by DuckDB alone and once through `bw.sql`, and the rows are compared with those of the original Parquet files.
- **Random tables and queries.** Real data has few of the cases that break a program: an empty table, NaN, a column of nulls only, a number at the edge of what 64 bits can hold. So a program invents tables that are unpleasant on purpose, and queries for them. In [tests/py/test_shapes.py](repo:tests/py/test_shapes.py) each seed makes a few tables and 8 or 20 queries. [tests/py/test_sql.py](repo:tests/py/test_sql.py) does the same with SQL as text, and [tests/py/test_joins.py](repo:tests/py/test_joins.py) with trees of up to five tables.

"The same" needs care. When several rows tie for the last place of a `LIMIT 10`, both answers are right, and only the counts are compared. Sums of floating-point numbers depend on the order of the additions. So against DuckDB, such sums may differ in the ninth digit or later.

### Ask the same question in another way

An oracle has gaps, too. barrow can compare itself with itself, in ways where the answer must not change:

- **Switch an idea off.** `f.query(..., zonemap=False)` reads row groups that the zone maps would skip. `late=False` decodes everything first. There are four such switches ([decision 26](/decisions/#n26)). Each benchmark query runs with each of them off, and once with all of them off. If skipping lost a row, this would show it. The first wrong result that was found in the engine appeared only with two switches off.
- **Change the number of threads.** One thread and eight must give the same result **to the last bit**, also for sums of floats, and in the same order. (Only a result with more than 16,384 groups and no `order_by` may come in another order.) This is stricter than the comparison with DuckDB. It finds mistakes that show only when two threads meet.

The second rule has a price. One thread must add the floats of a row group in order, even when others are free. [Chapter 8](/report/threads/) explains it.

### Test the tests

A test that never fails proves little. Perhaps the code is right, and perhaps the test does not look. There is a simple way to find out, and it is called **mutation testing**: break the code on purpose, and see whether a test notices.

One reviewer did this with the engine. It wrote its own random tester, ran 126,444 queries against DuckDB, and found no wrong result. Then it planted 25 bugs in private copies. One made `max` ignore NaN. Another skipped the check for overflow after a join.

The random tester caught 20 of the 25. The other 5 are more interesting:

- 2 changed no result at all, as far as the reviewer could tell from the code.
- With 2 others, the run did not end in time. So for these, the test proved nothing.
- 1 was the overflow. The tester missed it, and a test made for this case found it.

The lesson: random tests are strong, but not at the edges that random numbers seldom reach. The [review of the engine](repo:docs/reviews/engine.md) has the details.

### How many tests

| Tests | Number | What they do |
|---|---:|---|
| C programs | [[ data.code.tests.programs ]] | Compare encodings, filters and the engine with plain loops, test the threads, and read damaged bytes |
| Python tests, each time | [[ data.code.tests.default | n ]] | DuckDB, polars and pyarrow as oracles, damaged files, and what the [Python interface](/api/) promises |
| Python tests, long run | [[ data.code.tests.long | n ]] more | The same random tests with many more seeds |

The number of tests says little by itself. One of the Python tests may contain hundreds of random queries, and another only looks at one error message. `make test` runs the first two rows, and [tests/README.md](repo:tests/README.md) explains each file.

## What the reviews found

Tests find what their author thought of. So separate AI agents read the code afterwards, with the task to break it. The first reviews found no wrong query result in an undamaged file. They did find real bugs, and these teach more than the tests that passed. The five below are fixed. [The list of fixes](repo:docs/reviews/fixes.md) also has what was left open. Later, each new part of the engine got reviews of its own before it was added. These did find wrong results, such as rows that got lost between threads. Each of them has a test now.

**1 MB of data became a file of 401 MB.** A null has no value, but it still takes a place in the column. barrow fills this place with the value before it, because repeated numbers compress well ([decision 12](/decisions/#n12)). For text, that rule was a trap. One text of 1 MB, followed by 400 nulls, was stored 401 times. Every test had passed, because every value came back right. Nobody had asked how large the file was. Now a null in such a column stores an empty text, and the file has 1 MB.

**Two writers destroyed a finished file.** barrow writes to a temporary file and renames it at the end, so nobody sees half a file. But the temporary name was always the same: `path.tmp`. When two programs wrote the same path, the second one finished, checked its file and found it good. Then the first one went on writing into the same bytes. Now each writer has a name of its own ([decision 27](/decisions/#n27)).

**The engine read one byte too many.** A query without groups looked at the first entry of an empty list. It never used what it read there, so no result was wrong. With a filter of 8,104 constants, that byte lay exactly behind the end of the memory, and the sanitizer stopped there. Without it, nobody would have known.

**A process hung after `fork`.** A copy of a running program waited for ever, for a lock that nobody could open any more ([chapter 8](/report/threads/#a-copy-of-a-program)). In a test made for this, 8 of 9 copies hung. The fix was reviewed again, and the second look found a rarer case in the fix itself: 25 of 2,800 ([decision 48](/decisions/#n48)).

**One search kept 421 MB in memory.** With zstd, an open file kept all text that it had decompressed. The file had 102 MB. The answer was right and fast, and the memory was gone. Now there is a limit of 256 MB ([decision 44](/decisions/#n44)).

None of these five is a wrong sum. They are about size, about two programs at once, about memory, and about time. A comparison with DuckDB cannot see any of them. That is the best argument for tests *and* reviews. The reports are in [docs/reviews](repo:docs/reviews), and [chapter 13](/report/story/#claims-that-turned-out-wrong) tells what they found in the benchmarks.

## What nobody tested

- **Files larger than the memory.** All test files fit.
- **A computer that is really full.** For the part with zstd, reviewers made 7,400 requests for memory fail on purpose ([review](repo:docs/reviews/long-text.md)). When memory runs out while text is read, the process ends with a message, and not with an error that a program can catch.
- **A loss of power.** barrow does not force a new file onto the disk. A file that was written just before may be damaged. The checksums are there to find that.
- **Keys that somebody chose to be slow.** The hash tables of groups and joins have no guard against them.
- **Years of use.** barrow is young, and few people have used it. Some bugs only show up in the data of others.
- **A person's eyes.** AI agents wrote the code and the tests, and AI agents reviewed them. No person has read all of it.

::: takeaway What to remember
A checksum for each chunk turns silent damage into an error that says where it is. For the code itself, the strongest test is another program that answers the same question. And after both, somebody still has to ask what no test asked.
:::

So much for right answers. The next chapter asks how fast they come, and where barrow loses: [Results, and what they do not say](/report/results/).
