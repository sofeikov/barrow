<p class="lede">Somebody tells you that trip number 1,234,567 looks strange. You want to see it: one row, three or four columns. For a database that stores columns, this is the least convenient question of all. In a Parquet file, a reader may have to unpack 20,000 values to give you one. This chapter shows why, and what it takes to read only the one.</p>

[% set hits = data.takes.hits %]
[% set taxi = data.takes.taxi %]
[% set one = data.onerow.columns %]
[% set kept = data.onerow.kept %]

Everything before this chapter was about reading a lot at once. A filter goes through a column from the start to the end, and a decoder that does the same is a good partner for it. A single row needs the opposite. The reader must jump into the middle of compressed data and find one value there. This ability is called **random access**.

## One call: `take`

In barrow, the call for this is `take`. You give it row numbers and the names of columns. These are three trips from the file of [chapter 2](/report/file/):

```python
import barrow as bw

f = bw.open("trips.brw")
columns = ["pickup_datetime", "trip_distance", "payment_type"]
trips = f.take([200_000, 5, 17], columns)       # a pyarrow table
for trip in trips.to_pylist():
    print(*trip.values())
```

```text
2019-01-02 15:53:09 4.81 Cash
2019-01-01 16:51:54 2.83 Cash
2019-01-01 16:46:51 17.89 Credit card
```

The **row number** is the position of a row in the file, counted from 0. The numbers may come in any order and may repeat, and the rows come back in your order. A number that is too large raises an error, which says that this row is not in the file.

## Why one value costs so much in Parquet

[Chapter 1](/report/columns/) described how Parquet stores a column. A column chunk is cut into *pages*. With the default settings of pyarrow, a page ends after 20,000 values or about 1 MB of data, whichever comes first. Each page is compressed as a whole, for example with zstd.

Now ask for one value. A reader has to do this:

1. Find the page that has the row.
2. Read all of this page. When the column has a dictionary, read the dictionary page too.
3. Decompress them. When zstd meets something that it has seen before, it writes only a reference to the earlier place. So nothing in the middle makes sense without the bytes before it, and a reader cannot start there.
4. Decode the values up to the wanted one, and often to the end of the page.
5. Keep one value, and throw away the others.

This is not a mistake in the design. Parquet was made for reading long columns, and for that, large pages are good: they compress better, and a reader has fewer of them to manage. The price appears only when you want one row. And it appears again for each column of that row.

## Here, the place of a value can be computed

barrow has no pages that are compressed as a whole. For each of its encodings, one question matters here: can a reader find value number $i$ without decoding the ones before it? The figure shows the answer for six of them.

<figure class="widget">
<div data-widget="onerow"></div>
<figcaption>One value out of a row group, step by step. Pick an encoding and drag the row number. Small squares are bytes, and the coloured ones are read. The two bars below compare the bytes that are touched in both files, to one scale. Then switch to “was just opened”: the first value from a chunk is much more expensive. The columns are made up, and the files are real. For Parquet, this is the best case, a reader that finds the right page at once.</figcaption>
</figure>

Take the first one, a column of prices between 100 and 4,099. A price minus the smallest one fits in 12 bits. The steps for row 1,234,567 are:

- **Row group.** Each has 131,072 rows, so a division gives row group 9, and the rest is 54,919.
- **Block.** Each has 1,024 values ([chapter 3](/report/numbers/)). Another division gives block 53, and the rest is 647.
- **Bits.** Values of 12 bits have fixed places. The one with number 647 is in two bytes that can be computed. barrow loads them, shifts, cuts off what belongs to the neighbours, and adds the smallest value of the block.

That is all: two divisions, one look at the header of a block, and 2 bytes of the file. In the Parquet file with the same prices, the reader needs a page and the dictionary, [[ ((one.price.parquet.pages[0].bytes + one.price.parquet.pages[1].bytes) / 1000) | round | int ]] kB together, and it unpacks [[ one.price.parquet.pages[1]["values"] | n ]] values.

The other encodings need a little more, and each in its own way:

| Encoding | What barrow reads for one value |
|---|---|
| one value for all rows | that value |
| bit-packed | the header of the block, the one or two words that have the bits, and the list of exceptions if the block has one |
| decimals, common divisor | the same, and then one division or multiplication |
| dictionary | the code, as above, and then one entry of the dictionary |
| runs | up to about 20 ends of runs, and then the value of one run. The search takes steps of 1, 2, 4, 8 and so on until it has gone too far, and then halves what is left |
| one frequent value | the same search, in the list of the rows that are different |
| differences | the packed differences from the start of the block up to the value |
| text, FSST | two offsets, and then the bytes of this one text |
| text, zstd | two offsets, and then a complete frame, mostly of 256 to 512 kB of text |

Two rows of this table are not as good as the others.

**Differences** cannot be computed alone. If a column stores only how much each value grew, you must add up all growth since the last known value. The block limits the damage. Its header has a start value, so the sum never reaches back more than 1,023 steps. barrow unpacks whole groups of 256 differences and stops after the group that it needs.

**zstd** brings Parquet's problem back. A *frame* is a piece of text that is compressed as a whole, and one text from it costs all of it. That is why barrow uses zstd only when you ask for it, and why it cuts long text into frames of a limited size. In one test with documents of 6 kB, 100 random ones took 23 ms with `text="small"` and 4 ms without zstd ([details](/api/#long-text)). [Chapter 4](/report/strings/) has the other side: zstd makes such text much smaller.

Encodings may be nested, and then the steps follow one another. The addresses of ClickBench are a good example. In some row groups, barrow searches in the runs of codes, reads a code, and takes this entry from the dictionary.

## From one row to ten thousand

With one row there is nothing to plan. With 10,000 there is:

- **Sort first.** `take` brings the row numbers into rising order. Then it visits each chunk once, and each block once. At the end it puts the rows back into your order.
- **Unpack whole blocks when it pays.** To pick one packed number takes about 2.6 ns on the M1 Pro. To unpack all 1,024 numbers of a block takes 110 to 360 ns, because the processor does many at a time. So when enough wanted rows are in one block, barrow unpacks it all. For values of 12 bits, the limit is 64 rows.
- **Share the work.** Threads take different columns, or different row groups, but only when there is enough to do. One row from an open file is the work of one thread.

So many rows cost less for each row than one does. In the ClickBench file, 10,000 random rows of four columns take [[ hits["barrow warm"]["10000"] | ms ]] when the file is open. That is [[ (hits["barrow warm"]["10000"] * 100) | round | int ]] ns for each row. One row alone takes [[ (hits["barrow warm"]["1"] * 1e6) | round(-2) | n ]] ns.

## The first value is the expensive one

All of this is true for a chunk that was used before. The first time is different. Before barrow hands out any value of a chunk, it does three things:

1. It reads the whole chunk and compares its checksum. There is one checksum for a chunk, and not one for each block.
2. It unpacks the headers of the blocks into a form that is quick to look at.
3. It opens the dictionary: all entries are decompressed, and the ends of runs are unpacked.

An open file remembers the result, so each chunk pays once. In Python, the open file is the object that `bw.open` returns. Such an object is often called a **file handle**. When you open the file again for each call, you get a *new* handle, which remembers nothing, and each call pays again.

How much is that? The benchmark fetches 1, 100 and 10,000 random rows, four columns each. All systems get the same row numbers, already sorted. All files are in memory already. The files of this run were written with `text="[[ data.run.text ]]"`, and barrow compares the checksums.

<figure class="widget">
<div data-widget="takes"></div>
<figcaption>Median time to fetch random rows with up to 8 threads. Farther left is faster. Start with one row of ClickBench: compare barrow in the two groups. Then switch to Taxi, and then to more rows. DuckDB and pyarrow are shown only with an open file, and for Parquet the footer was already parsed.</figcaption>
</figure>

**With an open file**, barrow is the fastest in all six cases of this benchmark. One row takes [[ hits["barrow warm"]["1"] | ms ]] on ClickBench and [[ taxi["barrow warm"]["1"] | ms ]] on the taxi data. The Parquet file needs [[ hits["parquet pyarrow"]["1"] | ms ]] and [[ taxi["parquet pyarrow"]["1"] | ms ]] with pyarrow, which reads the whole row group for the row. DuckDB on its own file needs [[ hits["duckdb"]["1"] | ms ]] and [[ taxi["duckdb"]["1"] | ms ]], and a part of this is spent on planning the SQL.

**With a new handle**, the picture changes. On ClickBench, one row takes barrow [[ hits["barrow fresh"]["1"] | ms ]]. Vortex needs [[ hits["vortex fresh"]["1"] | ms ]] and Lance [[ hits["lance fresh"]["1"] | ms ]]. Both are younger formats that care about random access as well. Both also win there with 100 rows[% if hits["vortex fresh"]["10000"] < hits["barrow fresh"]["10000"] %], and Vortex with 10,000[% endif %].

The reason is one column, the addresses of web pages. In most row groups, tens of thousands of different ones are in the dictionary. To give you one address, barrow decompresses all of them. The taxi data has only small dictionaries, and there barrow wins with a new handle as well: [[ taxi["barrow fresh"]["1"] | ms ]] for one row, against [[ taxi["vortex fresh"]["1"] | ms ]] for Vortex.

One more thing can be seen in the lower group. On ClickBench, 100 rows take [[ hits["barrow fresh"]["100"] | ms ]] and 10,000 rows [[ hits["barrow fresh"]["10000"] | ms ]]. That is nearly the same. The file has only [[ kept.hits_fast.row_groups ]] row groups, and 100 random rows fall into nearly all of them. So nearly all dictionaries are opened anyway, and the rows themselves cost almost nothing.

Opening a dictionary only as far as it is needed would close much of this gap. It is on the list of [what could come next](/report/story/). The price of the checksum has the same shape: it is small compared with a scan, and large compared with one value. On the x86-64 computer and with one thread, the calls of this benchmark took between 1.1 and 6.9 times as long with the check as without it ([table](/api/#damaged-files)).

## What an open file keeps in memory

Speed on the second call is paid for with memory. An open file keeps for each chunk that `take` or a query used:

- the unpacked headers, about 50 bytes for each block of 1,024 values;
- the entries of the dictionaries, decompressed;
- the ends and the values of runs, and the lists of rare values;
- frames of zstd text that were used.

The packed values themselves stay where they are, in the mapped file. This is what the four columns of the benchmark leave behind when a `take` has touched all of their chunks:

| File | The four columns in the file | Memory that barrow keeps |
|---|---|---|
| ClickBench, `text="fast"`, the default | [[ kept.hits_fast.in_file | mb ]] | [[ kept.hits_fast.bytes | mb ]] |
| ClickBench, `text="auto"` | [[ kept.hits_auto.in_file | mb ]] | [[ kept.hits_auto.bytes | mb ]] |
| Taxi | [[ kept.taxi.in_file | mb ]] | [[ kept.taxi.bytes | mb ]] |

Look at the first line. The memory is several times what the columns take in the file. Nearly all of it is for the addresses. With the default, a dictionary is compressed with FSST, and nothing in the file says how long its text will be. One byte of FSST stands for up to 8 bytes of text. So barrow reserves 8 times the compressed size, and a part of it stays unused. The last line is large for another reason. barrow reserves at least 64 kB for each chunk that it opens. These are 4 chunks in each of [[ kept.taxi.row_groups ]] row groups, and most of them need much less.

There is a limit only for zstd text outside of dictionaries: an open file keeps at most 256 MB of it ([decision 44](/decisions/#n44)). Dictionaries have none. If you walk through many large files, close each one, or call `f.drop_cache()`. Both give the memory back. Scans do not have this problem. They forget a chunk when they are done with it, except for the columns of their filter ([decision 33](/decisions/#n33)).

## What it is good for

**Samples.** To get a feeling for a large table, 10,000 random rows are often enough:

```python
import numpy as np

rows = np.random.default_rng(1).choice(f.num_rows, 10_000, replace=False)
sample = f.take(rows, ["total_amount"])["total_amount"].to_numpy()
print("mean of 10,000 trips:", round(sample.mean(), 2))
print("mean of all trips:   ", f.query([bw.avg("total_amount")]).to_pylist())
```

```text
mean of 10,000 trips: 16.68
mean of all trips:    [{'avg_total_amount': 16.70769263333332}]
```

**Joins by row number.** Many tools answer with positions. A search index says which documents match. A nearest-neighbour index says which vectors are close. Neither has the other columns. `take` fetches them from the file, and nothing has to be loaded before.

**Batches for training.** A model is trained on small batches in random order. With random access, the table can stay in its file, and each batch is one `take`.

**Looking at a record.** The strange trip from the beginning of this chapter.

And it has clear limits:

- **`take` needs row numbers.** It does not find the row in which `order_id` is 4711. barrow has no index for that, and a filter with `scan` is the way to do it. That is quick when the column is sorted, because the bounds rule out nearly everything ([chapter 6](/report/filters/)).
- **A row number is a position, and not a name.** When you write the file again in another order, the same number is another row.
- **Each column costs.** A row of four columns is four values in four places. A table with 10,000 columns needs 10,000 chunks for one row.
- **Files that are really on a disk are slower.** All times here are for files in memory. Otherwise the first value from a chunk waits for the disk, and barrow asks for the whole chunk.

::: takeaway What to remember
A value can be fetched alone when its place can be computed, and that is a property of the encoding. Keep the file open when you fetch rows again and again. The first value from a chunk pays for the checksum and the dictionary. The next one costs microseconds.
:::

So far, every question went to barrow in its own words: `scan`, `query`, `take`. Most people ask in SQL. [Chapter 10](/report/sql/) shows how DuckDB and polars read barrow files.
