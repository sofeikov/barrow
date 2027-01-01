[% set cond = {} %]
[% for c in data.filters.conditions %][% set _ = cond.update({c.query ~ "." ~ c.column: c}) %][% endfor %]
[% set big = cond["taxi4.total_amount"] %]
[% set sw = {} %]
[% for s in data.switches %][% set _ = sw.update({s.query: s}) %][% endfor %]
[% set info = {} %]
[% for q in data.queries %][% set _ = info.update({q.name: q}) %][% endfor %]
[% set tree = {} %]
[% for d in data.columns.values() %][% for c in d.columns %][% set _ = tree.update({c.name: c.encoding}) %][% endfor %][% endfor %]
<p class="lede">Which taxi trips cost more than 500 dollars? In two months of New York, [[ big.passed ]] of [[ big.rows | n ]] did. A simple reader unpacks all of the amounts, compares each one, and throws nearly all of them away. barrow rules out [[ "%.0f" | format(100 - 100 * big.look * 1024 / big.rows) ]]% of the rows without looking at them, and compares the others while they are still packed. It unpacks an amount only when it is needed for the answer. This chapter shows how.</p>

## A question for each row

`WHERE total_amount > 500` is a question that every row answers with yes or no. A yes or a no fits into one bit. So the answer of a whole column is a row of bits, a **bitmap**: bit 0 belongs to row 0, bit 1 to row 1, and so on.

| Row | 0 | 1 | 2 | 3 | 4 | 5 | 6 | 7 |
|---|---|---|---|---|---|---|---|---|
| `fare` | 12 | 48 | 7 | 95 | 61 | 9 | 52 | 30 |
| `city` | Bern | Geneva | Bern | Bern | Zug | Bern | Bern | Geneva |
| `fare > 40` | 0 | **1** | 0 | **1** | **1** | 0 | **1** | 0 |
| `city = 'Bern'` | **1** | 0 | **1** | **1** | 0 | **1** | **1** | 0 |
| both | 0 | 0 | 0 | **1** | 0 | 0 | **1** | 0 |

Two conditions with `AND` give two bitmaps. A bit of the result is 1 when it is 1 in both. A processor does that for 64 rows with one instruction. `OR` and `NOT` work on bitmaps too, with [a twist for each](#and-or-and-not).

The bitmap is the only thing that a filter hands on. So the values themselves are never needed, as long as something else can produce the right bits. There are four ways to save work on them:

```mermaid The path of a condition through one column. Each step has less data to look at than the one before.
flowchart LR
  q["<b>amount<br/>&gt; 500</b>"] --> one["<b>1. Row groups</b><br/>bounds in<br/>the footer"]
  one --> two["<b>2. Blocks</b><br/>bounds of<br/>1,024 values"]
  two --> three["<b>3. Values</b><br/>compared<br/>while packed"]
  three --> bits["<b>Bitmap</b>"]
  bits --> four["<b>4. Other<br/>columns</b><br/>decoded late"]
  class one,two,three hot
  class four np
```

## Level one: bounds of a row group

The footer of a file knows the smallest and the largest value of each column in each row group. [Chapter 2](/report/file/#what-the-footer-knows-about-a-chunk) called them **bounds**. If the largest amount in a row group is 180 dollars, no row in it can cost more than 500. barrow then skips the row group and does not touch its data.

You can watch it. The column `minute` rises from row to row, and `fare` is in no order:

```python
import barrow as bw
import numpy as np
import pyarrow as pa
from barrow import col

n = 1_048_576                                       # 8 row groups of 131,072 rows
rng = np.random.default_rng(1)
bw.write_table(pa.table({
    "minute": np.arange(n) // 700,                  # rises
    "fare": np.round(rng.gamma(3, 5, n), 2),        # in no order
}), "rides.brw")

f = bw.open("rides.brw")
f.query(bw.count(), where=col("minute") >= 1400)
print(f.last_stats.rgs_pruned, "of", f.last_stats.rgs_total, "row groups ruled out")
f.query(bw.count(), where=col("fare") >= 60)
print(f.last_stats.rgs_pruned, "of", f.last_stats.rgs_total, "row groups ruled out")
```

```text
7 of 8 row groups ruled out
0 of 8 row groups ruled out
```

Only one ride in two thousand costs 60 or more. But every row group has some of them, so its bounds say nothing.

## Level two: bounds of a block

One unusual value spoils the bounds of 131,072 rows. The remedy is to have bounds for smaller pieces as well. A column is cut into **blocks** of 1,024 values ([chapter 3](/report/numbers/)). For packed numbers, the file has the smallest and the largest value of each block. That costs at most 16 bytes for a block. For the question `x >= 40` there are three outcomes:

| Values from | Outcome | Work |
|---|---|---|
| 12 to 31 | **No row** passes | Write 1,024 zeros, which are 128 bytes |
| 44 to 90 | **Every row** passes | Write 1,024 ones |
| 25 to 60 | Not known: **look inside** | Compare the values |

The first two outcomes need a few comparisons for 1,024 rows, and the values stay untouched in the file. Here are real blocks. Each thin bar goes from the smallest to the largest value of one block.

<figure class="widget">
<div data-widget="zonemap" data-column="taxi.pickup_datetime"></div>
<figcaption>The first 512 blocks of six real columns, and the condition “at least the value at the line”. Move the slider, and watch how few blocks the line crosses. Then choose <code>trip_distance</code>. The same share of rows passes, but now the line crosses every bar. The frames in the background are the bounds of the row groups, which the footer has.</figcaption>
</figure>

**Order decides everything.** In a sorted column, the line crosses at most one block, no matter how long the file is. In a column that changes slowly, such as a temperature, neighbours are alike and the bounds are still narrow. In a column without order, each block has small and large values, and all bars reach from the bottom to the top.

`EventTime` in the figure is the case to remember. It is a time, so you would expect it to be in order. But this file is sorted by website and user first, and the times are in order only for each user. If you filter by time, sort by time before you write. barrow stores the rows in the order in which you give them.

These are conditions from the benchmark queries, each one alone and on a whole file. The three columns in the middle count blocks, in the row groups that the footer did not rule out. The last one is the share of all values that barrow compares:

| Condition | Rows that pass | Groups ruled out | No row | Every row | Look inside | Compared |
|---|---|---|---|---|---|---|
[% for c in data.filters.conditions %]
| `[[ c.column ]]` [[ c.words ]] | [[ c.passed | n ]] | [[ c.ruled_out ]] of [[ c.groups ]] | [[ c.none | n ]] | [[ c.every | n ]] | [[ c.look | n ]] | [% set share = 100 * c.compared / c.rows %][[ "100" if share > 99.9 else "under 0.1" if share < 0.1 else "%.1f" | format(share) ]]% |
[% endfor %]

The row with `total_amount` is the question from the start of this chapter. The amounts are in no order at all, but very large ones are rare. The footer still has to let [[ big.groups - big.ruled_out ]] row groups through. In them, the bounds of the blocks leave [[ big.look | n ]] of [[ (big.none + big.every + big.look) | n ]] blocks to look into.

[% if big.look > 2 * big.look_by_value %]
That row also shows a flaw. With the true smallest and largest amount of each block, only [[ big.look_by_value ]] blocks would be left. But the amounts are stored as a dictionary, and the blocks have the bounds of the codes. barrow sorts a dictionary of floats by their bits, and there a negative number comes after all positive ones. Some amounts are negative. A block with one of them seems to reach up to the end of the list, so barrow has to look inside.
[% endif %]

::: note Not every encoding has bounds for its blocks
Bit-packed numbers and decimals have them. A dictionary has them when its codes are bit-packed, as the smallest and the largest code. Plain numbers of 1, 2, 4 or 8 bytes have none, and all of their values are compared. Runs and exceptions do not need them, as you will see below.

A block of decimals may keep a few outliers apart. Its bounds leave them out, and barrow compares each of them alone. The table counts with these bounds. The figure shows the true smallest and largest value, so in it a few more blocks have to be looked into.
:::

## Translate the constant, not the data

Now a block is left in which some rows may pass. Its values are packed. Here are eight of them. The block stores its smallest value, 1000, and for each value the distance from it, in 3 bits:

| Value | 1007 | 1003 | 1001 | 1006 | 1003 | 1000 | 1005 | 1002 |
|---|---|---|---|---|---|---|---|---|
| Stored, 3 bits each | 7 | 3 | 1 | 6 | 3 | 0 | 5 | 2 |

The condition is `x >= 1003`. One way is to add 1000 to each stored number and then compare. The other way is to subtract 1000 from the constant, once:

$$x \ge 1003 \quad\Longleftrightarrow\quad 1000 + \text{stored} \ge 1003 \quad\Longleftrightarrow\quad \text{stored} \ge 3$$

| `stored >= 3` | 1 | 1 | 0 | 1 | 1 | 0 | 1 | 0 |
|---|---|---|---|---|---|---|---|---|

One subtraction has replaced eight additions. In a real block it replaces 1,024. This is the central idea of barrow: **the constant learns the language of the encoding.** Each encoding has its own translation:

| Encoding | What the file stores | `x > c` becomes |
|---|---|---|
| Bit-packed offsets | The distance from the smallest value of the block | distance > c − smallest |
| Common divisor | The distance divided by a step, such as 1,000 | quotient ≥ a limit, rounded up |
| Decimals | 12.35 as the whole number 1235 | number ≥ the first one that is above c |
| Sorted dictionary | The position of the value in a sorted list | code ≥ the first position above c |
| Runs | A value and the row where its run ends | The same question, once for each run |
| Exceptions | One frequent value, and the others with their places | Once for the frequent value, then for each exception |

Encodings can lie inside each other, and then the translations follow each other as well. `total_amount` is stored as `[[ tree["total_amount"] ]]`: a sorted list of distinct amounts, and a code of 12 bits for each row. barrow asks each amount in the list once whether it is above 500. Those that are lie next to each other, so they give one range of codes. The codes are bit-packed, so in each block the range moves by the smallest code. Only then are the packed numbers compared.

### When the constant falls between two values

Rounding has to be done with care. Say that a column of times has only full seconds. It stores seconds after 10:00:00, and the constant is 10:00:02.5. No stored number is 2.5, so the limit goes to a neighbour:

| Condition | Stored | Why |
|---|---|---|
| `t > 10:00:02.5` | `s >= 3` | 2 is too early |
| `t >= 10:00:02.5` | `s >= 3` | The same, because no row is at 2.5 |
| `t < 10:00:02.5` | `s <= 2` | 3 is too late |
| `t = 10:00:02.5` | No row | Known without a look at any stored number |
| `t > 10:00:02` | `s >= 3` | Here `>` and `>=` differ |
| `t >= 10:00:02` | `s >= 2` | |

The same happens with `col("n") > 2.5` on a column of whole numbers. Wrong rounding here gives a wrong count and no error. So a test tries many random constants, and compares the rows with those that Python finds.

Decimals have one more trap. The float 0.1 is not exactly one tenth, and 3 · 0.1 is not exactly 0.3. barrow does not calculate the limit. It searches for the first whole number that the decoder turns into a float above the constant. So the bits are the same as if every float had been decoded and compared.

::: aside What cannot be translated
A block may store the difference of each value to the one before. Then a single stored number says nothing about its value, and the block has to be added up first. That takes longer, so the writer is careful with it. In a block that is not sorted, it uses differences only when they take at most half of the space.
:::

## Compare many packed numbers at once

A processor usually works on one number at a time, in a **register**: a small box that holds 64 bits. Processors also have wider registers. On an ARM processor such as the M1 they hold 128 bits. They can be cut into equal **lanes**, for example 16 lanes of 8 bits. One instruction then does the same thing in every lane. This is called **SIMD**, for “single instruction, multiple data”.

A comparison is made for this. Load 16 numbers into the lanes of one register, and the constant into every lane of another. One instruction compares all 16 pairs.

The stored numbers have 3 bits and not 8, so they first have to get into the lanes. A few instructions shift and mask 16 of them into place. For `<`, `>` and ranges, the unpacked numbers only ever exist inside the register. They are not written to memory. For `=`, barrow first unpacks one block into a small buffer. In both cases the numbers keep their narrow lanes, and they are not made into 64-bit integers. What leaves the register is one bit for each number, and 64 of them make one word of the bitmap.

| Bits stored | Lane | Compared at once, with 128 bits |
|---|---|---|
| 1 to 8 | 8 | 16 |
| 9 to 16 | 16 | 8 |
| 17 to 32 | 32 | 4 |
| 33 to 64 | 64 | 2 |

So a small number pays twice: there are fewer bytes to load, and more answers from each instruction. On x86-64 processors with AVX2 the registers have 256 bits, and the last column doubles.

A loop of this kind is called a **kernel**. Those of barrow work through groups of 256 packed values, and there is a separate version for each number of bits from 1 to 32. They come from hotkernels, a sibling project. Its chapter on [what a processor can do](https://sofeikov.github.io/hotkernels/report/machine/) explains registers and lanes with pictures. The code is in [src/kernels](repo:src/kernels/_bp256.h).

## Runs: one comparison for many rows

Some columns repeat the same value for a long time. Then the file stores each **run** once, as a value and the row where it ends. The website number `CounterID` of ClickBench is `[[ tree["CounterID"] ]]` in the first row group. The number in brackets is the number of runs, for 131,072 rows.

barrow asks the question once for each run. For a yes, it sets a whole range of bits. That needs no block bounds: a few comparisons decide the row group. Exceptions work in a similar way. The frequent value decides nearly all bits at once, and the rare ones are then corrected one by one.

## Text: ask the dictionary

Text looks like the hard case. Strings have different lengths, and comparing them is slow. But most text columns repeat their values, so they are stored as a sorted dictionary and codes ([chapter 4](/report/strings/)). A condition on text then becomes a condition on small integers, and the kernels above do the rest.

<figure class="widget">
<div data-widget="codefilter" data-op="prefix" data-text="Br"></div>
<figcaption>48 rows with 8 distinct words. Try the four kinds of condition, or type your own text. “=”, “&gt;=” and “starts with” need a few comparisons in the sorted list, and give one range of codes. “contains” has to test every word, but each only once. Choose “=” and type a word that is not there, and the codes are not read at all. The figure leaves out the bounds of blocks.</figcaption>
</figure>

- **`=`, `<`, `>=` and “starts with”** use a **binary search**: look at the middle of the sorted list, continue in the half where the text must be, and repeat. In a list of 20,000 words that takes about 15 steps. The matching words are neighbours, so the result is a range of codes.
- **“contains”** cannot use the order. barrow tests each word of the dictionary once. In the first row group of ClickBench, `URL` starts with `[[ tree["URL"].split("(")[0] ]]`. So for 131,072 rows there are at most [[ tree["URL"].split("[")[1].split("]")[0] | int | n ]] tests. If up to 16 codes match, barrow compares the packed codes with them. If there are more, and they are not neighbours, it looks up each code in a table of yes and no.
- **Text without a dictionary** is mostly compressed with FSST, a code for frequent pieces of text. Two equal strings have [equal compressed bytes](/report/strings/#equal-strings-equal-bytes). So for `=`, barrow compresses the constant and compares the compressed bytes. The lengths come first, because they are packed numbers that a kernel can compare. Only strings of the right length are compared at all.
- **With zstd**, bytes cannot be compared. But the lengths are stored apart, so for `=` barrow decompresses only pieces of text that have a string of the right length.
- **“contains” on text without a dictionary** is the slow case. barrow has to decompress every block that still has rows. Only when at most 128 rows are left in a block, it takes their strings alone.

## AND, OR and NOT

A filter can have several conditions. Joining their bitmaps is quick. The real question is how much of the second condition barrow can save when it knows the first.

- **AND:** the second condition looks only at the rows that passed the first. All others are out already.
- **OR:** it is the other way round. The second condition looks only at the rows that did *not* pass the first. All others are in already.

Take `fare > 40 or city = 'Bern'` and the table at the top. The fare lets rows 1, 3, 4 and 6 through. So the city is asked only for rows 0, 2, 5 and 7, and it adds 0, 2 and 5. When no row of a block is open any more, barrow skips the block. When no row of the row group is open, it does not even open the next column.

The bounds of the row group help an `OR` as well. If they say "every row" for one condition, the whole `OR` is true, and no value is read. If they say "no row", this condition falls away, and the others decide.

**NOT looks trivial: turn every bit round. But that gives wrong answers when a value is missing.** Take a trip whose fare is not known, a **null**. Is it above 40? SQL says: unknown. Is it *not* above 40? Also unknown. So the trip belongs neither to `fare > 40` nor to `not (fare > 40)`. A bitmap has a 0 for this row. Turned round, the 0 becomes a 1, and the trip is in the answer.

barrow therefore moves each `NOT` down to the single conditions before it starts:

| You write | barrow tests |
|---|---|
| `not (a or b)` | `(not a) and (not b)` |
| `not (a and b)` | `(not a) or (not b)` |
| `not (not a)` | `a` |

Then only single conditions have a "not", and each of them leaves out its own nulls. The rest of the filter is made of `AND` and `OR`, and for these a null is simply a row that did not pass.

One more trap: `not (x > 5)` looks like `x <= 5`. With NaN, "not a number", it is not. NaN is not greater than 5, so it passes the first, and it is not smaller or equal either, so it fails the second. barrow keeps the comparison `x > 5` and turns its answer round, for the rows that have a value.

[% set said = {
  "two ranges": "Trips below 1 mile **or** above 20", "two columns": "A tip above 20 **or** a fare above 100", "two lists": "From **or** to one of two airports",
  "text or number": "With a search phrase **or** from an advertisement", "two searches": "“google” in the address **or** “Google” in the title",
  "OR of ANDs": "One region **and** an advertisement, **or** one website **and** a wide screen", "NOT IN": "**Not** from one of three regions"} %]
Here are seven such filters, on taxi trips and page views. Each query counts the rows and adds up one column, on one thread, with files that are open and in memory:

| Filter | Rows that pass | barrow | DuckDB, own file | DuckDB, zstd Parquet |
|---|---|---|---|---|
[% for r in data.conditions if r.threads == 1 %]
| [[ said[r.query] ]] | [[ "%.1f" | format(100 * r.passed) ]]% | [[ r.ms.barrow | ms ]] | [[ r.ms.duckdb | ms ]] | [[ r.ms["duckdb on parquet"] | ms ]] |
[% endfor %]

These queries were chosen for their filters, and that is the work barrow does best. The [results](/report/results/) have the whole picture.

## Which condition goes first

With several conditions, the order matters. With `AND`, the conditions that follow need not look at a block without any row left. So a cheap condition that removes many rows should go first. With `OR`, a cheap condition that lets many rows *through* should go first.

barrow sorts the conditions for you, separately in each row group. It guesses two things. The first is the cost: a range of integers counts as 1, a comparison of floats or text as 3, and a search in text as 50. The second is the share of rows that will be left, for integers from the bounds in the footer. For text and floats it takes a fixed share, such as 0.1 for `=` and 0.4 for a search in text. In an `AND`, the condition with the lowest value of

$$\frac{\text{cost}}{1.05 - \text{share}}$$

goes first. In an `OR` the rows that count are those that are *not* left, so the share is turned round, and barrow divides by 0.05 + share. Take `code <= 9` in a row group with codes from 0 to 99. It is guessed to leave a tenth of the rows, so it gets 1 / (1.05 − 0.1), about 1.1. A search in text gets 50 / (1.05 − 0.4), about 77, and has to wait. These are guesses, not measurements. If the values are not spread evenly between their bounds, the guess of the share is wrong. The answer is right in any order, and only the time changes.

`scan`, which returns rows, uses the same order.

## Decode late

The filter is done, and the bitmap has [[ big.passed ]] ones among [[ big.rows | n ]] bits. The query also asks for the average tip of these trips. That is a second column, and nothing in it has been touched so far.

To turn encoded data back into values is to **materialize** it. A simple engine does that first and filters afterwards. barrow does it last, and only where a bit is 1. That is **late materialization**. It has three stages:

1. **No row of the row group is left.** The other columns of this row group are not opened.
2. **Less than a tenth of the rows is left.** barrow reads single values. A packed value is at a known place, so it can be read alone. When a block has many of them, 64 for numbers of 12 bits, unpacking is quicker, and barrow does that.
3. **More rows are left.** Each block with at least one of them is decoded, and the others are skipped.

<figure class="widget">
<div data-widget="late" data-share="0.1" data-together="1"></div>
<figcaption>One row group with 128 blocks, and a second column of 12-bit numbers. Choose how many rows pass, and whether they lie alone or together. Set 10% and compare “Alone” with “In one piece”: the number of rows is the same, but the work is not. The rows are random, and the rules are those of <code>query</code> for packed numbers. Other encodings have other limits.</figcaption>
</figure>

Two things decide how much this saves. One is the share of rows that pass. The other is whether they lie together. With one row in a hundred at random places, every block has about ten of them. If a format can only decompress whole pages, it has to decompress all pages then. barrow can still read the single values, because its encodings let it [find one value](/report/rows/) without its neighbours.

## What it is worth

`query` has a switch for each idea, so the same query on the same file can run without it. `pushdown=False` decodes the values of a condition and then compares them. `late=False` decodes the other columns before the filter. `zonemap=False` ignores the bounds in the footer.

[% set n = data.switches | length %]
[% set slower = data.switches | selectattr("pushdown", "gt", 1.1) | list | length %]
The table has every query that takes at least twice as long without one of the first two. They ran on one thread of an [[ data.run.machine.cpu ]], with an open file in memory. The files of this run were written with `text="[[ data.run.text ]]"`, and it did not compare checksums.

| Query | What it does | All on | pushdown off | late off | zonemap off |
|---|---|---|---|---|---|
[% for s in data.switches | sort(attribute="pushdown", reverse=true) if s.pushdown >= 2 or s.late >= 2 %]
| [[ info[s.query].label ]] | [[ info[s.query].what ]] | [[ s.ms | ms ]] | [[ s.pushdown | x(1) ]] | [[ s.late | x(1) ]] | [[ s.zonemap | x(1) ]] |
[% endfor %]

A number such as [[ sw["cb21"].pushdown | x(1) ]] says how many times as long the query takes when one idea is off. Around 1.0x, the idea makes no difference, or the difference is lost in the noise. The chapter on the engine has [all queries in a figure](/report/engine/#what-each-idea-is-worth).

**Comparing on packed data helps most.** Without it, [[ slower ]] of [[ n ]] queries take more than 10% longer. The others have no condition, or the time goes into something else.

**Late decoding helps when few rows pass.** The question about 500 dollars takes [[ sw["taxi4"].late | x(1) ]] as long without it (taxi4 in the table). If a query needs all rows, there is nothing to save.

[% set foot = namespace(rules=0, slow=0, worst=1) %]
[% for s in data.switches if info[s.query].stats and info[s.query].stats.rgs_pruned %]
[% set foot.rules = foot.rules + 1 %][% if s.zonemap > 1.1 %][% set foot.slow = foot.slow + 1 %][% endif %][% if s.zonemap > foot.worst %][% set foot.worst = s.zonemap %][% endif %]
[% endfor %]
**The bounds in the footer gave little in this test.** They rule out row groups in [[ foot.rules ]] of the [[ n ]] queries. Without them, [[ foot.slow ]] of these take more than 10% longer, and the worst takes [[ foot.worst | x(1) ]] as long. A row group that the footer would rule out is then opened, and the second level rules out the same rows: by the bounds of its blocks, by its dictionary, or by its few runs.

The bounds are worth most when they are the answer. `min` and `max` of a whole column of numbers come from the footer, without reading the column. So [[ info["cb06"].label ]] takes [[ sw["cb06"].zonemap | x(0) ]] as long without them. For text, they come from the codes and the dictionary, and the switch turns that off as well ([[ info["adv8"].label ]], [[ sw["adv8"].zonemap | x(1) ]]). The footer should also save reading from the disk, but that was not measured: these files were in memory.

There is a gap in these measurements. The bounds of the blocks have no switch of their own, so their part of the gain is not known. The table of conditions above counts the blocks that they decide, but it does not say how much time that saves.

## Where it does not help

- **Rows in no order.** The bounds decide nothing, and every packed value is compared. That is still quicker than decoding first, as taxi1 in the table shows, but it takes time for each row. With files that are already open, barrow's mean against DuckDB's own file is [[ data.summary.t1.open.mean | x ]] in the original order, and [[ data.shuffled.t1.open.mean | x ]] with all rows shuffled. It does not fall further, because DuckDB takes longer as well. It uses bounds too, and it loses them.
- **Random numbers.** `noise` in the figure does not get smaller, so it is stored as plain 8-byte floats. There is nothing to translate and no block to rule out.
- **Searches in long text that does not repeat.** All of it must be decompressed. [Chapter 4](/report/strings/) has the times.
- **Questions that are not in the list.** barrow compares columns with constants, and joins these conditions with `AND`, `OR` and `NOT`. It can also compare two columns, but [not on the packed numbers](/report/engine/#a-comparison-of-two-columns). It has no functions such as `lower(city)`. With SQL, [DuckDB answers these](/report/sql/) on the decoded columns.

::: takeaway In short
A filter needs a bitmap, not values. The bounds in the footer and in the blocks decide many rows without looking at them, if the data has some order. For the rest, barrow translates the constant into the encoding once, and compares many packed numbers with each instruction. Other columns are decoded only where a row has passed.
:::

Next, the rows that passed have to be [grouped and added up](/report/engine/).
