<p class="lede">You have a table with 15 million rows, and a question that needs three of its columns. A database can answer in a hundredth of a second. This report explains how, with a system that is small enough to understand completely: one file format, [[ data.code.groups.core | n ]] lines of C around a set of copied loops, and a few ideas that carry all of it.</p>

It is written for someone who knows some Python or SQL and has never looked inside a database. It starts with a table of five trips on paper, and goes up to eight processor cores that share one query. Nothing in between needs more than the chapters before it.

barrow is a proof of concept. It was built to find out whether a query engine should decode its data at all. So this report also measures what the main ideas are worth, and shows where they fail.

[% set one = data.summary.t1.native %]
[% set q29 = data.queries | selectattr("name", "equalto", "adv1") | first %]
## The short version

- **A query needs few columns of many rows.** So a file should store the columns apart from each other. A plain reader still undoes the compression and rebuilds all values of these columns, also those that a filter then throws away. [Chapter 1](/report/columns/).
- **A file is a list of pieces and a table of contents.** The table of contents has fixed-size entries, so a reader finds any piece by arithmetic. From a file with 10,000 columns, one column takes [[ data.wide["barrow"].ms | ms ]] to open and read. [Chapter 2](/report/file/).
- **Most values need far fewer bits than their type has.** Numbers are stored as small offsets, differences, runs or codes. Text becomes codes for a sorted list of distinct strings, or short codes for frequent pieces. [Chapters 3](/report/numbers/) and [4](/report/strings/).
- **The writer chooses, not you.** It estimates the size of each encoding, puts encodings inside others, and keeps what is small and quick to read. [Chapter 5](/report/choosing/).
- **Filters run on the encoded form.** The condition is translated, not the data. For example, "was it paid in cash?" becomes "is the code 0?". That is the idea that helps most. [Chapter 6](/report/filters/).
- **Groups run on codes as well**, and a sum over a run of equal values is one multiplication. [Chapter 7](/report/engine/).
- **Threads share the work.** Each takes a piece of the table, and helps the others when no piece is left. The answer is the same to the last bit for any number of threads. [Chapter 8](/report/threads/).
- **The place of a value can be computed**, so one row can be read without its neighbours. A random row, with 4 of [[ data.columns.taxi.columns | length ]] columns, takes [[ data.takes.taxi["barrow warm"]["1"] | ms ]] from an open file with 14.7 million of them. The first use of a piece costs more. [Chapter 9](/report/rows/).
- **SQL comes from DuckDB**, which reads barrow files through Arrow, a common form for tables in memory, and hands over a part of its filters. [Chapter 10](/report/sql/).
- **Being fast is worth nothing without being right.** Checksums catch damaged files. Thousands of comparisons with DuckDB look for wrong results. [Chapter 11](/report/trust/).
- **Against DuckDB on its own file**, barrow is faster in [[ data.summary.t1.native.won ]] of [[ data.summary.t1.native.of ]] queries on one thread and in [[ data.summary.t8.native.won ]] on eight. Its mean speed is [[ data.summary.t1.native.mean | x ]] that of DuckDB on one thread, and [[ data.summary.t8.native.mean | x ]] on eight. On one thread, [% if one.tied %][[ one.tied ]] are within 10%, and [% endif %]it loses [[ one.lost ]]. The worst is Q29 of ClickBench, which takes [[ (q29.t1.new / q29.t1.native) | x ]] as long. (barrow has learned to [calculate less](/report/engine/#values-that-are-not-in-the-file) for it since then.) [Chapter 12](/report/results/).

## The system on one page

A **row group** in this picture is a piece of the table with 131,072 rows. Its **bounds** are the smallest and the largest value of a column in it. If the largest fare of a row group is 180 dollars, no fare above 500 is in there.

```mermaid From a table to a file, and from a file to an answer. The orange parts work on encoded data, where the encoding allows it. The blue one turns encoded data back into values, for the rows that are left.
flowchart TD
  table["<b>Your table</b><br/>pyarrow, pandas, polars, DuckDB"]
  writer["<b>Writer</b><br/>cuts it into row groups of 131,072 rows,<br/>picks an encoding for each column in each"]
  file["<b>The file</b><br/>column chunks, then a footer with<br/>place, bounds and checksum of each"]
  footer["<b>1. Read the footer</b><br/>rule out row groups by their bounds"]
  filter["<b>2. Filter</b><br/>decide blocks by their bounds,<br/>compare packed numbers and codes in the rest"]
  rows["<b>A bitmap</b><br/>one bit for each row: passes or not"]
  group["<b>3. Group and add up</b><br/>dictionary codes as array positions,<br/>runs instead of rows"]
  late["<b>4. Decode</b><br/>only what is still needed"]
  answer["<b>An Arrow table</b><br/>for Python, polars or DuckDB"]
  sql["<b>SQL</b><br/>DuckDB plans the query and asks<br/>for columns and conditions"]

  table --> writer --> file
  file --> footer --> filter --> rows --> group --> late --> answer
  rows --> late
  sql -.-> footer
  answer -.-> sql
  class filter,group,footer hot
  class late np
```

Three things in this picture carry the weight:

1. **The encodings.** Each one should make data small *and* leave it searchable. Those two wishes pull in different directions, and most of the design comes from that.
2. **The bitmap.** It is the only thing that a filter hands on. Every later step works from it, so a block of 1,024 rows in which none passed is not touched again.
3. **The kernels.** The innermost loops compare, unpack and add many values with one instruction. barrow did not invent them. They come from [hotkernels](https://sofeikov.github.io/hotkernels/), a sibling project whose [report](https://sofeikov.github.io/hotkernels/report/machine/) explains what a processor can do.

## Reading guide

The chapters build on each other. Each can also be read alone, and the [glossary](/glossary/) has every technical word in a sentence or two. If you want only the main idea, read chapters 1 and 6. If you want to use barrow first and understand it later, go to [Get started](/start/).

<ol class="chapter-cards">
[% for chapter in chapters[1:] %]
<li><a href="[[ root ]][[ chapter.url ]]"><span class="num">[[ chapter.chapter ]]</span><b>[[ chapter.title ]]</b><span class="what">[[ chapter.summary ]]</span></a></li>
[% endfor %]
</ol>

## Ground rules for the numbers

The numbers come from an [[ data.run.machine.cpu ]] with the files in memory, unless the text says otherwise. Where a number comes from a single experiment, a link next to it leads to the document that has it. Four words return in every chapter:

| Words | Meaning |
|---|---|
| **New handle** | `bw.open` is called again for each query, and nothing is kept from the last one. This is the careful comparison, and the headline numbers use it |
| **Open file** | The same handle for all queries. barrow then keeps dictionaries that it has unpacked, so it is faster |
| **DuckDB's own file** | The same data in DuckDB's database format. It is the harder opponent |
| **Mean** | The geometric mean of ratios: one query at 2x and one at 0.5x give 1x. [Chapter 12](/report/results/#how-the-numbers-were-made) says why |
