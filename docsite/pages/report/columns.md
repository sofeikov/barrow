[% set taxi = data.columns.taxi %]
[% set col = {} %][% for c in taxi.columns %][% set _ = col.update({c.name: c}) %][% endfor %]
[% set plain = taxi.columns | sum(attribute="arrow") %]
[% set few, most = data.journey[0], data.journey[1] %]
[% set q = {} %][% for r in data.queries %][% set _ = q.update({r.name: r}) %][% endfor %]
[% set cold = {} %][% for r in data.cold.rows %][% set _ = cold.update({r.query: r}) %][% endfor %]
[% set off = {} %][% for r in data.switches %][% set _ = off.update({r.query: r}) %][% endfor %]
[% set noise = data.columns.sensors.columns | selectattr("name", "equalto", "noise") | first %]
<style>
.co-bytes { font-family: var(--mono); font-size: .88rem; line-height: 1.9; background: var(--code-bg); border: 1px solid var(--rule); border-radius: 10px; padding: .7rem 1.1rem; overflow-wrap: anywhere; }
.co-bytes b { font-weight: 600; background: var(--hot-soft); border-radius: 3px; padding: .12em .1em; }
.co-bytes i { font-style: normal; color: var(--muted); }
.co-idea { display: inline-block; min-width: 11rem; }
</style>
<p class="lede">What is the average fare of a long taxi trip? The table has [[ "%.1f" | format(taxi.rows / 1e6) ]] million trips and [[ taxi.columns | length ]] columns, and the question uses two of them. This chapter follows the bytes. Which ones must a computer read? How far away are they? And what happens to them before the answer is there? The last question is the reason for barrow: in many queries, most of that work is done for rows that the answer never uses.</p>

## One table, two files

On a screen, a table has rows and columns. A file has neither. A file is one long line of bytes, from the first to the last. So somebody has to decide in which order the table goes into that line. Take five trips:

<div>

| city | distance (km) | fare |
|---|---|---|
| Leeds | 1.5 | 5 |
| York | 12.0 | 25 |
| Leeds | 30.5 | 60 |
| Hull | 4.0 | 9 |
| York | 18.0 | 41 |

</div>

You can write one trip after another. A CSV file does that. Here ⏎ is the byte that ends a line, and distances and fares have a colour:

<p class="co-bytes">Leeds,<b>1.5</b>,<b>5</b><i>⏎</i>York,<b>12.0</b>,<b>25</b><i>⏎</i>Leeds,<b>30.5</b>,<b>60</b><i>⏎</i>Hull,<b>4.0</b>,<b>9</b><i>⏎</i>York,<b>18.0</b>,<b>41</b><i>⏎</i></p>

Or you can write one column after another. These are the same values in another order, and again 63 bytes:

<p class="co-bytes">Leeds,York,Leeds,Hull,York<i>⏎</i><b>1.5,12.0,30.5,4.0,18.0</b><i>⏎</i><b>5,25,60,9,41</b><i>⏎</i></p>

The first is a **row file**. The second is a **column file**, and a format that works like this is called **columnar**.

Now answer a question by hand: what is the average fare of the trips above 10 km? Three trips pass, with 12.0, 30.5 and 18.0 km. Their fares are 25, 60 and 41, so the average is 42. You looked at distances and fares, and never at a city. In the column file, everything you needed lay side by side, at the end. In the row file, you had to step over a city in each trip.

With five trips nobody cares. The next figure has eight trips and six columns, so that you can see each byte move. Below it, the same question goes to the real table.

<figure class="widget">
<div data-widget="layout"></div>
<figcaption>The same table as a file of rows and as a file of columns. Pick a question, then switch the file. Point at a cell to find its bytes in the file. The lower part has real sizes: New York taxi trips of January and February 2019. “Plain” means that a number or a time takes 8 bytes, and a text takes its letters and 4 bytes for its position. Try “Show me all of trip 5”: that is the question for which rows are the better order.</figcaption>
</figure>

Three things to take from it:

- **For a question about many rows, a row file is read as a whole.** The cost depends on the size of the table, and not on the question.
- **A column file is read in parts.** The cost depends on the columns in the question. The other [[ taxi.columns | length - 2 ]] columns of the taxi table could be ten times as large, and this question would not notice.
- **For one single row, the row file wins.** All of it lies in one place, and a column file has it in as many places as there are columns.

So both orders are right, for different work. A shop looks up one order, changes it, and adds the next. The databases behind such programs, for example PostgreSQL, MySQL and SQLite, store rows. A question such as "average fare by month" reads a few columns of very many rows. That is called an **analytical query**, and systems for it store columns: DuckDB and ClickHouse are databases of this kind, and Parquet is a file format. A database that stores tables column by column is a **column store**.

barrow is a columnar format as well. What it does about its weak side, the single row, has [a chapter of its own](/report/rows/).

## How far away a byte is

"Read fewer bytes" is good advice only if reading is slow. How slow it is depends on where the bytes are. Two numbers describe each place:

- **Latency** is the time until the first byte arrives. It is like the time that a parcel takes.
- **Throughput** is how much arrives in a second after that. It is like the size of the van.

These are typical values, and rounded. They are not measurements of this project. In the last column the clock runs a billion times slower, so that a person can feel them:

| The bytes are in | First byte after | Then, in one second | If a nanosecond were a second |
|---|---|---|---|
| the **cache**, a small memory inside the processor | 1 ns | 100 GB | 1 second |
| main memory | 100 ns | 10 GB and more | 2 minutes |
| a solid-state disk | 0.1 ms | 1 to 7 GB | a day |
| a disk with a spinning plate | 10 ms | 0.2 GB | 4 months |

The step from memory to a disk is the large one. It has two consequences.

**Read things in one piece.** A solid-state disk needs 0.1 ms to find one byte. In the same 0.1 ms it could deliver 100,000 bytes that follow one another. So no disk is ever asked for a single value. The operating system reads files in **pages**, which are pieces of fixed size: 4,096 bytes on most computers, and 16,384 on the Apple M1 Pro of this site. Memory works in the same way on a smaller scale. The processor fetches 64 or 128 bytes at a time, one **cache line**. This is why the gaps in a row file do not help: you pay for the bytes in the gaps too.

**Read things once.** After a program has read a page of a file, the operating system keeps it in memory that nobody else needs. This memory is the **page cache**. The next program that wants the page gets it from there, and the disk does nothing. A file that lies in the page cache is called **warm**, and one that has to come from the disk is **cold**.

One query shows the difference. It tests two conditions on all taxi trips, and adds up one column. barrow with 8 **threads**, which work on it at the same time, needs [[ cold.taxi1.barrow | ms ]] when the file is cold, and [[ q.taxi1.t8.new | ms ]] when it is warm.[^run]

Most measurements on this site are for warm files, because people ask a table more than one question. The disk is then out of the picture. How fast can bytes come from memory? One query of the benchmark adds up [[ data.columns.sensors.rows | n ]] random numbers, [[ noise.bytes | mb ]], that cannot be made smaller. With an open file, one thread of barrow needs [[ q.sens4.t1.open | ms ]]. That is about [[ "%.0f" | format(noise.bytes / q.sens4.t1.open / 1e6) ]] GB per second, with the adding.

Keep this number in mind, because it moves the question. The [[ (col.trip_distance.bytes + col.fare_amount.bytes) | mb ]] of the two taxi columns could come from memory in about [[ ((col.trip_distance.bytes + col.fare_amount.bytes) / noise.bytes * q.sens4.t1.open) | ms ]]. **When a query on a warm file takes much longer than that, the time does not go into reading. It goes into what the processor does with the bytes.** The rest of this chapter is about that work.

## Why columns get small

The first figure showed a second saving. As plain values, the two columns take [[ (col.trip_distance.arrow + col.fare_amount.arrow) | mb ]]. In the barrow file they take [[ (col.trip_distance.bytes + col.fare_amount.bytes) | mb ]]. Where does the rest go?

A part of the answer is the order alone. In a column, neighbours are alike: a city stands next to a city, and a price next to a price. In a row, each value has neighbours of other kinds. A compressor looks for things that repeat, and it finds more of them when like stands next to like. You can test this with nothing but Python:

```python
import random, zlib

random.seed(1)
cities = ["Leeds", "York", "Hull"]
trips = []
for _ in range(100_000):
    city, distance = random.choice(cities), random.uniform(0.5, 30)
    trips.append((city, f"{distance:.1f}", str(random.randint(4, 60))))
rows = "\n".join(",".join(trip) for trip in trips)
columns = "\n".join("\n".join(column) for column in zip(*trips))

print(len(rows), len(columns))
print(len(zlib.compress(rows.encode())), len(zlib.compress(columns.encode())))
```
```text
1290810 1290810
323191 279728
```

The values are the same, the compressor is the same, and only the order is different. Even with random trips, the column file gets smaller than the row file.

The larger part of the answer is that a column has only one kind of content. So each column can be written in a way that fits it. Such a way is called an **encoding**. An encoding uses what is known about the values. Some columns of the taxi table:

[% set why = [
  ("payment_type", "four different texts", "give each text a small number, and store the numbers"),
  ("rate_code", "97 of 100 are `Standard rate`", "store the frequent value once, and a list of the exceptions"),
  ("passenger_count", "small numbers", "use 3 bits for each one, not 64"),
  ("pickup_datetime", "neighbours lie close together", "store the distance from the earliest time nearby"),
  ("trip_distance", "miles with two decimals", "store 307, and once for all: divide by 100"),
] %]
| Column | What is in it | Idea | Plain, bits per value | In barrow |
|---|---|---|---|---|
[% for name, what, idea in why %]
| `[[ name ]]` | [[ what ]] | <span class="co-idea">[[ idea ]]</span> | [[ "%.0f" | format(col[name].arrow * 8 / taxi.rows) ]] | [[ "%.1f" | format(col[name].bytes * 8 / taxi.rows) ]] |
[% endfor %]

A row file cannot do this well, because each value has a stranger as its neighbour.

[% set order = data.roworder %]
Both effects can be measured on real data. The first million taxi trips are [[ order.plain | mb ]] as text. zstd, a good compressor, makes [[ order.by_row | mb ]] of the text in row order, and [[ order.by_column | mb ]] of the same text in column order. A barrow file with the same trips has [[ order.barrow | mb ]], and used no compressor at all. Each column just has a fitting encoding. Chapters [3](/report/numbers/) and [4](/report/strings/) explain the encodings, one small idea at a time.

::: aside Encoding or compression?
The two words are often used for the same thing. On this site they are different, and the difference matters.

A **general compressor**, such as zstd or snappy, sees bytes and knows nothing about them. It replaces a repeated piece by a hint such as "the 12 bytes that stood 340 bytes ago". So nothing in the middle can be read until everything before it has been undone.

An **encoding** knows the values. If each passenger count takes 3 bits, then number 1,000 starts at bit 3,000, when you count from 0. You can go there, read 3 bits, and you have the value. You can also compare it, as it is. Everything that follows in this report comes from that.
:::

## What a reader of Parquet does

**Parquet** is the most common columnar file format, and a good one. Nearly every tool for data can read it. barrow borrows its general plan, so it helps to know what is in such a file.

<figure class="diagram">
<svg class="dg" viewBox="0 0 900 236" style="min-width:46rem" role="img" aria-label="A Parquet file consists of row groups and a footer. A row group has one chunk for each column. A chunk consists of compressed pages.">
<text class="dg-label" x="10" y="14">The file</text>
[% for x, w, text in [(10, 200, "row group 1"), (214, 200, "row group 2"), (418, 60, "…"), (482, 200, "row group " ~ few.parquet_row_groups)] %]
<rect class="[[ "dg-hotbox" if x == 10 else "dg-box" ]]" x="[[ x ]]" y="22" width="[[ w ]]" height="32" rx="5"/><text x="[[ x + w / 2 ]]" y="43" text-anchor="middle">[[ text ]]</text>
[% endfor %]
<rect class="dg-box" x="686" y="22" width="204" height="32" rx="5"/><text x="788" y="43" text-anchor="middle">footer: where everything is</text>
<path class="dg-arrow" d="M10 54 L10 102 M210 54 L890 102" stroke-dasharray="3 3"/>
<text class="dg-label" x="24" y="94">One row group: a chunk for each column</text>
[% for x, w, text in [(10, 170, "pickup_datetime"), (184, 60, "…"), (248, 170, "trip_distance"), (422, 60, "…"), (486, 170, "fare_amount"), (660, 230, "…")] %]
<rect class="[[ "dg-hotbox" if x == 248 else "dg-box" ]]" x="[[ x ]]" y="104" width="[[ w ]]" height="32" rx="5"/><text x="[[ x + w / 2 ]]" y="125" text-anchor="middle">[[ text ]]</text>
[% endfor %]
<path class="dg-arrow" d="M248 136 L10 184 M418 136 L890 184" stroke-dasharray="3 3"/>
<text class="dg-label" x="262" y="176">One chunk: pages</text>
[% for x, w, text in [(10, 270, "page: the dictionary"), (284, 200, "page: codes"), (488, 200, "page: codes"), (692, 198, "…")] %]
<rect class="dg-box" x="[[ x ]]" y="186" width="[[ w ]]" height="32" rx="5"/><text x="[[ x + w / 2 ]]" y="207" text-anchor="middle">[[ text ]]</text>
[% endfor %]
</svg>
<figcaption>A Parquet file. The taxi file that DuckDB wrote for the benchmarks has [[ few.parquet_row_groups ]] row groups, and nearly all of its columns have a dictionary. Each page is compressed as a whole.</figcaption>
</figure>

The table is first cut across, into **row groups**, usually of a hundred thousand rows or more. Inside a row group, each column has its own piece, a **column chunk**. So a reader can take two columns and leave the others. A chunk consists of **pages**. (They have nothing to do with the pages of the operating system.) The values of a page are encoded, often with a dictionary, and then a general compressor packs the whole page once more.

To find the average fare of the long trips, a plain reader does this for each row group:

1. **Read** the pages of `trip_distance` and `fare_amount`.
2. **Decompress** each page. The encoded values appear.
3. **Decode** them. Each code becomes a number of 8 bytes. Now there are two arrays, as in NumPy.
4. **Compare** each distance with the limit.
5. **Keep** the fares of the rows that pass, and add them up.

Now count, for a million rows of which 1 in 100 passes. Step 3 writes two arrays of 8,000,000 bytes. After step 4, the array of distances is garbage: the answer never contains a distance, only a yes or a no for each row. Of the fares, 10,000 are used, and 990,000 were decoded for nothing. So 16,000,000 bytes were written, and 80,000 of them were worth it. **The filter throws away 99.5% of what the reader has just made.**

The order of the steps is to blame. The reader decodes first and asks afterwards.

::: note What good readers do better
Parquet does not forbid better ways, and good readers use some. They skip a row group when the smallest and largest value in the footer show that no row can pass. They test a condition on the entries of a dictionary, and not on each row. They decode the second column only where the first one left some rows. What they cannot avoid is step 2: nobody can look into a compressed page, so a page with one interesting value is decompressed as a whole. And many programs that read Parquet are plain readers.
:::

## Leave the data encoded

Here is the idea of barrow, in an example that is small enough to do by hand. Twelve trips were paid like this: four different texts, and 105 letters in all.

[% set paid = ["Credit card", "Cash", "Credit card", "Credit card", "Cash", "Credit card", "No charge", "Credit card", "Cash", "Credit card", "Credit card", "Dispute"] %]
[% set entries = paid | unique(case_sensitive=true) | sort(case_sensitive=true) | list %]
<figure class="diagram">
<svg class="dg" viewBox="0 0 900 312" style="min-width:52rem" role="img" aria-label="Twelve payment types, stored as a dictionary of four texts and twelve codes of two bits. The filter for Cash becomes a comparison of each code with 0, and gives one bit for each row.">
<text class="dg-label" x="12" y="14">The column: [[ paid | join | length ]] letters</text>
[% for p in paid %]
<rect class="dg-box" x="[[ 12 + loop.index0 * 73 ]]" y="22" width="70" height="30" rx="5"/><text x="[[ 47 + loop.index0 * 73 ]]" y="41" text-anchor="middle" style="font-size:11.5px">[[ p ]]</text>
[% endfor %]
<text class="dg-label" x="12" y="82">The dictionary: each text once, sorted</text>
[% for e in entries %]
<rect class="[[ "dg-hotbox" if e == "Cash" else "dg-box" ]]" x="[[ 12 + loop.index0 * 122 ]]" y="90" width="118" height="30" rx="5"/><text x="[[ 71 + loop.index0 * 122 ]]" y="109" text-anchor="middle" style="font-size:12px"><tspan style="font-family:var(--mono);font-weight:700">[[ loop.index0 ]]</tspan> [[ e ]]</text>
[% endfor %]
<text class="dg-label" x="540" y="82">The question, translated once</text>
<text x="540" y="109">paid = "Cash"</text><path class="dg-arrow dg-hot" d="M632 105 L668 105 M662 100 L668 105 L662 110"/><text x="680" y="109" style="font-weight:700">code = [[ entries.index("Cash") ]]</text>
<text class="dg-label" x="12" y="150">The codes: 2 bits each, 3 bytes in all</text>
[% for p in paid %]
<rect class="[[ "dg-hotbox" if p == "Cash" else "dg-box" ]]" x="[[ 12 + loop.index0 * 73 ]]" y="158" width="70" height="42" rx="5"/><text x="[[ 47 + loop.index0 * 73 ]]" y="176" text-anchor="middle" style="font-weight:700">[[ entries.index(p) ]]</text><text x="[[ 47 + loop.index0 * 73 ]]" y="192" text-anchor="middle" style="font-family:var(--mono);font-size:11.5px">[[ "{:02b}".format(entries.index(p)) ]]</text>
[% endfor %]
<text class="dg-label" x="12" y="230">Is it 0? The answer: one bit for each row</text>
[% for p in paid %]
<rect class="[[ "dg-hotbox" if p == "Cash" else "dg-box" ]]" x="[[ 12 + loop.index0 * 73 ]]" y="238" width="70" height="30" rx="5"/><text x="[[ 47 + loop.index0 * 73 ]]" y="258" text-anchor="middle" style="font-weight:700">[[ 1 if p == "Cash" else 0 ]]</text>
[% endfor %]
<text x="12" y="296">[[ paid | select("equalto", "Cash") | list | length ]] bits are set, so [[ paid | select("equalto", "Cash") | list | length ]] trips were paid in cash. No code was turned back into a text.</text>
</svg>
<figcaption>Twelve payment types and the question “which trips were paid in cash?”. Texts were compared only once: to find “Cash” in the dictionary.</figcaption>
</figure>

**Store it.** A **dictionary** has each different text once, in sorted order: Cash, Credit card, Dispute, No charge. The place in this list is the **code** of the text. In place of the texts, the column stores the codes 1, 0, 1, 1, 0, 1, 3, 1, 0, 1, 1, 2. Four codes need 2 bits each, so twelve codes fit into 3 bytes.

**Ask it.** The question is `paid = "Cash"`. barrow looks up "Cash" in the dictionary, once, and finds code 0. From now on the question is "is the code 0?". That is a comparison of small numbers, and a processor compares many of them with one instruction. The answer is one bit for each row, and this row of bits is called a **bitmap**. To count the cash trips, count the ones.

**Turn back only what is needed.** This question needs no text at all. If you had asked for the fares of these trips, three fares would be enough, and the other nine could stay encoded.

The same in Python, with the twelve payments repeated 10,000 times:

```python
import pyarrow as pa
import barrow as bw
from barrow import col

paid = ["Credit card", "Cash", "Credit card", "Credit card", "Cash", "Credit card",
        "No charge", "Credit card", "Cash", "Credit card", "Credit card", "Dispute"]
bw.write_table(pa.table({"paid": paid * 10_000}), "paid.brw")

f = bw.open("paid.brw")
print(f.sizes(), f.describe("paid"))
print(f.query(select=[bw.count()], where=col("paid") == "Cash").to_pylist())
```
```text
{'paid': 30320} ['dict[4](bitpack<for:2.0>, str(raw8))']
[{'count': 30000}]
```

The text would take 1,050,000 letters. The column takes 30,320 bytes: 30,000 for the codes, and 320 for the dictionary and everything else. The second value of the output says how it is stored: a dictionary with 4 entries, and codes that are packed into 2.0 bits each. In the real taxi table, `Dispute` and `No charge` are rare. So most codes get only 1 bit there, for `Cash` or `Credit card`, and the rare ones go on a list. A payment takes [[ "%.1f" | format(col.payment_type.bytes * 8 / taxi.rows) ]] bits on average, and [[ col.payment_type.arrow | mb ]] of text become [[ col.payment_type.bytes | mb ]].

A dictionary is only one of the encodings. But all of them follow the same three rules:

1. **Translate the question, not the data.** The question is one constant. The data is millions of values.
2. **Compute on the encoded values**, for as long as that is possible.
3. **Decode at the end**, and only what is left: single rows, or whole blocks where many rows are left.

These rules put a limit on the encodings. barrow uses those in which a single value, or at least a block of 1,024 values, can be found and read without the rest. By default it does not use zstd or any other general compressor, because that would lock the values up again. This has a price: a file with much long text is larger than Parquet. For the web data of the benchmarks it is [[ data.sizes.hits.against["parquet zstd"] | pct ]] to [[ data.sizes.hits.against["parquet zstd duckdb"] | pct ]] more, by the program that wrote the Parquet file. The files of the two other data sets are somewhat smaller than Parquet. [Chapter 5](/report/choosing/) has all sizes.

## One query, two ways

Now the same comparison with a real query and real sizes. One side is the plain reader of Parquet from above, the other side is barrow. Step through it, and look at step 3, where the order of the work changes.

<figure class="widget">
<div data-widget="journey"></div>
<figcaption>Two queries on [[ few.rows | n ]] taxi trips, and the bytes of each step. Measured: the bytes in both files, the pages after decompression, the rows that pass, and the memory that barrow keeps. Computed: arrays of 8 bytes for each value, and bitmaps of 1 bit for each row. The bytes of a step are summed over the whole query, and never lie in memory all at once. Go through the steps, then choose “Most rows pass”, and notice how little is left to save.</figcaption>
</figure>

In the first query, 1 trip in [[ "%.0f" | format(few.rows / few.passed) ]] passes. The plain reader writes [[ (few.rows * 24) | mb ]] of arrays, and uses [[ (few.passed * 8) | mb ]] of them. barrow decodes one value for each of the [[ few.passed | n ]] trips that pass, and beside them only the entries of its dictionaries.

In the second query, [[ (most.passed / most.rows) | pct ]] of the trips pass, and it needs three more columns of each. There is little to throw away, so there is little to save. barrow still compares without decoding, but then it has to decode nearly everything as well. **The gain comes from work that is not done. So it can never be larger than the work that the answer does not need.**

What does it do to the time? These are times for one thread and warm files, and the file is opened again for each query:

<div>

| Query | barrow | DuckDB on the Parquet file |
|---|---|---|
| few rows pass | [[ q.taxi1.t1.new | ms ]] | [[ q.taxi1.t1.parquet | ms ]] |
| most rows pass | [[ q.taxi6.t1.new | ms ]] | [[ q.taxi6.t1.parquet | ms ]] |

</div>

Read this table with care. It compares two whole programs, and they differ in more than one idea. DuckDB also plans its SQL, and undoing zstd takes time of its own. A fairer test of the idea keeps the program and switches the idea off. barrow has such switches. With an open file, the first query takes [[ off.taxi1.pushdown | x ]] as long when barrow has to decode a column before it compares, and the second one [[ off.taxi6.pushdown | x ]]. That is the shape you should expect from the figure. [Chapter 7](/report/engine/) does this for every idea, and [chapter 12](/report/results/) has the full comparison with DuckDB, also with its own file format, where the distance is smaller.

[^run]: The files of this run were written with `text="[[ data.run.text ]]"`, an earlier default of barrow. For the taxi and sensor tables in this chapter that changes nothing, because they have no long text. barrow compared the checksums of what it read, which is the default. Only the run with the cold file is older, and did not compare them. For a cold file the check [adds little](/api/#damaged-files).

## What barrow is not

- **It is not a database.** It has no server, no users and no transactions. A file holds one table. You write it once, and there is no way to change a row or to add one later.
- **It does not know SQL.** It has a small query function in Python, with filters, groups and one join. For everything else, [DuckDB can run SQL](/report/sql/) on a barrow file.
- **It is not a replacement for Parquet.** Nearly every tool reads Parquet. Only this library reads barrow. It also has no decimal, list or struct columns.
- **It is not faster at everything.** It loses some queries against DuckDB, and [the results](/report/results/) name them. What it avoids best is work for rows that do not pass. Where all rows pass, there is much less to avoid.
- **It is not finished software.** It is a proof of concept, made to find out what these ideas are worth. Do not keep your only copy of any data in it.

::: takeaway The sentence to remember
Columns let a query read only what it needs. Encodings that can be searched let it *decode* only what it needs. Parquet gives you the first. barrow is an experiment with the second.
:::

## Where the next chapters go

Each chapter answers one question that this one left open.

| If you ask yourself | Read |
|---|---|
| What exactly is in the file, and how does a reader find a column? | [2. Anatomy of a file](/report/file/) |
| How does a 64-bit number fit into 3 bits, and what about the one that does not fit? | [3. Encodings I: numbers](/report/numbers/) |
| What about text that never repeats? | [4. Encodings II: text](/report/strings/) |
| Who decides which encoding a column gets? | [5. How the writer chooses](/report/choosing/) |
| How do you compare numbers that are packed into 3 bits? | [6. Filtering without decoding](/report/filters/) |
| And groups, sums and joins? | [7. Grouping, adding up and joining](/report/engine/) |
| What do eight cores do with one file? | [8. Eight cores, one answer](/report/threads/) |
| What about the question that rows are better at? | [9. One row out of millions](/report/rows/) |
| Can I use SQL? | [10. SQL through DuckDB, and other friends](/report/sql/) |
| Why should I believe the answers? | [11. Why believe any of this](/report/trust/) |
| Is it fast? | [12. Results, and what they do not say](/report/results/) |
| Who built this, and what went wrong on the way? | [13. How it was built](/report/story/) |

The technical words of all chapters are in the [glossary](/glossary/), each with a short explanation.
