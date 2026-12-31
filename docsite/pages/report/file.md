<p class="lede">Yesterday you wrote [[ data.anatomy.rows | n ]] taxi trips to a file. Today you want to know what these trips cost, so you need one column of six. The file has [[ data.anatomy.bytes | n ]] bytes. Which of them does the reader need, and how does it find them without looking at the others? This chapter walks through that file, from its first byte to its last.</p>

[% set trips = data.anatomy %]
[% set footer = trips.footer %]
[% set per_group = trips.row_group_rows %]
[% set distance = trips.chunks | selectattr("column", "equalto", 2) | list %]
[% set distance_bytes = distance | sum(attribute="length") %]

[Chapter 1](/report/columns/) ended with an idea: store each column in one piece, so that a query reads only the columns that it needs. A file that does this has two things to solve. It must cut the table into pieces. And it must tell a reader where each piece is.

## One real file, from end to end

The file has the first [[ trips.rows | n ]] rows of a public dataset, the yellow taxis of New York in January 2019. Six columns are in it: when a trip began, how many people were in the car, how far it went, where it began, how it was paid, and what it cost.

The writer first cuts the table across, into **row groups**. A row group is a block of consecutive rows. Here each has [[ per_group | n ]] rows, except for the last one, which gets what is left. So [[ trips.rows | n ]] rows make [[ trips.row_groups ]] row groups.

Then it cuts each row group into its columns. One column of one row group is a **column chunk**, or chunk for short. Three row groups with six columns make 18 chunks. The writer encodes each chunk on its own and puts them into the file one after the other: first all chunks of row group 0, then those of row group 1, and so on.

At the end of the file is a table of contents, the **footer**, and behind it the **tail**, which says where the footer begins.

<figure class="widget">
<div data-widget="anatomy"></div>
<figcaption>The real file. The three upper lines are to scale. The footer is so small that it is only a thin line there, so the fourth line shows both ends of the file enlarged. Click any piece to see what the footer knows about it, or move with the arrow keys. Then switch to “Ask a query”: choose columns and a condition, and see which chunks are read. Move the slider until a row group drops out.</figcaption>
</figure>

Look at column 2, `trip_distance`, with the switch at “its column”. Its three chunks have [[ distance_bytes | n ]] bytes together, which is [[ (distance_bytes / trips.bytes) | pct ]] of the file. A query that needs only the distances reads these three pieces and jumps over everything else.

That is why the table is cut into columns. But why cut it into row groups as well? There are three reasons:

- **A row group can be skipped.** The footer has the smallest and the largest value of each chunk. When you ask for trips of 60 miles or more, and the longest trip of a row group has [[ distance[2].max ]] miles, nobody has to look inside. The figure does exactly this.
- **A row group is a piece of work.** One thread can take one, and another thread the next. [Chapter 8](/report/threads/) builds on that.
- **The writer needs little memory.** When rows arrive as a stream, it collects one row group, writes it, and forgets it. So a file can be much larger than the memory of the computer.

## The reader starts at the end

A book has its table of contents at the front. A barrow file has it at the back, as a Parquet file does. The reason is the writer. When it writes the first chunk, it does not know yet how long that chunk will be, nor how many will follow. It knows all of this only at the end. So it writes the chunks first and the footer last.

The reader then has a new problem: the footer is somewhere near the end, but where does it begin? For this there is the tail. It is always the last 32 bytes, so the reader can find it when it knows nothing but the size of the file. The tail of this file says:

| Bytes of the tail | Field | In this file |
|---|---|---|
| 0 to 7 | where the footer begins | [[ footer.offset | n ]] |
| 8 to 15 | how long it is | [[ footer.length | n ]] |
| 16 to 23 | its checksum | `[[ footer.checksum ]]` |
| 24 to 27 | version of the format | [[ trips.version ]] |
| 28 to 31 | four letters | `[[ trips.magic ]]` |

The four letters are a **magic number**: a fixed mark that says what kind of file this is. They stand at the very start of the file too. A reader that finds other letters stops with a clear error, and does not try to make sense of a picture or of half a download.

A **checksum** is a number that is computed from many bytes, and that almost surely changes when one of them changes. The writer stores it, and the reader computes it again and compares. The footer has one, and so has each chunk. [Chapter 11](/report/trust/) shows what this catches and what it costs.

## Opening a file reads almost nothing

There are two ways to get at the bytes of a file. The usual one is to ask the system to *read*: it copies a part of the file into memory that the program has prepared. The program must know in advance which part it wants.

barrow uses the other one, a **memory map** (the call is `mmap`). The program asks the system: let this range of addresses stand for that file. The call comes back at once, and nothing has been read. From then on, the file looks like one long array of bytes in memory. When the program touches a byte for the first time, it has to wait. The system brings the *page* around this byte, 4 or 16 kB. Then the program goes on as if the byte had always been there.

This suits a file in which most pieces are not needed:

- The reader does not plan its reading. It follows an address, and what it touches gets loaded.
- When the data is already in the page cache, the part of memory where the system keeps files that were used before, nothing is copied. The reader works on the cached bytes themselves.
- Several programs that map the same file share one copy.

It has a price as well. Pages that come one by one are slow when the file is really on the disk. So before barrow uses a chunk of 64 kB or more, it tells the system that all of it will be needed soon. Queries on files that were not in memory became 1.1 to 3.7 times as fast by this ([decision 32](/decisions/#n32)). And when another program cuts the file short while it is mapped, the bytes behind an address are gone, and the system ends the process.

So this is all that happens when you open a barrow file:

1. Map the file.
2. Compare the letters and the version at both ends.
3. Compute the checksum of the footer and compare it.
4. Check that the counts and lengths in the footer fit together.

No chunk is touched. The names and types of the columns wait too, until somebody asks for a column. The work grows with the size of the footer, and not with the size of the file.

## A table of contents that needs no reading

Step 3 goes through all bytes of the footer, but it does not have to understand them. That is the difference that this section is about.

The footer has four parts, and the first three are made of **records**: small groups of fields which always have the same size.

| Part | Size | In this file |
|---|---|---|
| head: how many rows, columns and row groups | [[ footer.head ]] bytes | [[ footer.head ]] |
| one record for each column: where its name and type are | 16 bytes each | 16 × [[ trips.columns | length ]] = [[ 16 * trips.columns | length ]] |
| one record for each chunk: place, length, checksum, bounds | 64 bytes each | 64 × [[ trips.chunks | length ]] = [[ (64 * trips.chunks | length) | n ]] |
| names and types as text | what they need | [[ footer.strings ]] |

Think of a street where every house is 10 metres wide. To find house number 37, you do not walk past the first 36 and look at their signs. You go 360 metres. With records of one size, a reader finds any record like this. The records of the chunks are sorted by row group, and inside a row group by column. So before the record of column $c$ in row group $g$, there are $g \cdot \text{columns} + c$ others:

$$\text{place} = \text{footer} + 40 + 16 \cdot \text{columns} + 64 \cdot (g \cdot \text{columns} + c)$$

[% set g, c = 1, 2 %]
[% set record = trips.chunks[g * 6 + c].record %]
Take `trip_distance`, column [[ c ]], in row group [[ g ]]. There are 1 × 6 + 2 = 8 records before it. Its place is [[ footer.offset | n ]] + 40 + 96 + 64 × 8 = [[ record | n ]]. One multiplication, some additions, and the reader is there.

<figure class="widget">
<div data-widget="footer"></div>
<figcaption>Above: move the sliders, or click a record. The sum gives its place, and the table shows the 64 bytes that really are there, with their meaning. The numbers are little-endian: the lowest byte comes first. Below: a model of the same question for a table with 10,000 columns. It uses the sizes of two real footers and counts bytes, not time. Compare a small column number with a large one.</figcaption>
</figure>

The lower part of the figure is a comparison with Parquet. Parquet's footer is written with Thrift, a general notation for structured data. It is compact, because small numbers take fewer bytes than large ones. But then an entry has no fixed size, and only the end of one entry tells where the next one begins. The street has houses of all widths, and you must walk. Usual readers walk through the complete footer when they open a file, and build an object for each entry. This is called **parsing**.

For a table with six columns nobody notices. For [[ data.footer.wide.columns | n ]] columns it is a large part of the work. A benchmark opens such a file, reads one column by its name, and closes it again. It does so for 30 columns in random places. The files are in memory. Vortex and Lance are two columnar formats that are newer than Parquet:

| Reader | Fastest | Median |
|---|---|---|
[% for key, name in [("barrow", "barrow"), ("parquet pyarrow, footer given", "Parquet, with pyarrow and a footer that is already parsed"), ("parquet polars", "Parquet, with polars"), ("parquet pyarrow", "Parquet, with pyarrow"), ("vortex", "Vortex"), ("lance", "Lance")] -%]
| [[ name ]] | [[ data.wide[key].ms | ms ]] | [[ data.wide[key].ms_median | ms ]] |
[% endfor %]

These are numbers for the libraries as they are, called from Python. They do not show what is possible with each format. And opening a file quickly helps only when you open many files, or ask for little from each.

Two limits belong to this. A column that is asked for by its *name* has no place that can be computed. barrow compares the name with one column record after the other until it finds it. That is a very simple loop, but it is a loop. You can see it in the figure when you switch to “its name”. And a call that needs *all* columns of a wide table gains nothing. To take one row of all 10,000 columns, barrow must open and check 10,000 chunks, and that takes [83 ms on the M1 Pro](/api/#damaged-files).

## What the footer knows about a chunk

The 64 bytes of a chunk record are all that a reader needs to decide what to do with the chunk:

| Field | What it is good for |
|---|---|
| place and length | to go there |
| checksum | to notice damaged bytes before one of them is used |
| smallest and largest value | to skip the chunk, or to know that all of its rows pass |
| number of nulls | rows without a value; `count` without a condition needs nothing else |
| flags | whether there are bounds, whether a float column has NaN, and whether the values are sorted |

The smallest and the largest value are the **bounds** of the chunk. Other systems call them a *zone map*. They cost 16 bytes and can save the reading of 200,000. The figure above has a good example of their limit. Ask for `pickup_datetime` from 3 January on. Nearly all trips of row group 0 are from 1 January. But one single trip has a date on 3 January. So the largest value is late, and the row group must be read for this one row. Bounds work well when rows that are close in the file have similar values. [Chapter 6](/report/filters/) goes on from here, with bounds for blocks of 1,024 rows.

For text, a bound has only 8 bytes, so it keeps the first 8 letters. The largest payment type here is `No charge`, and the footer has `No charg`. The reader knows this, and treats the bound as “this, or something that begins with this”.

## Inside a chunk

A chunk has up to three parts, one after the other:

1. **A head of 16 bytes**: how many rows, how many of them are null, and how the nulls are stored.
2. **The validity**, only when some rows are null and others are not: one bit for each row that tells whether it has a value. Blocks of rows without a null, or with nothing else, need no bits. [Chapter 3](/report/numbers/) has more.
3. **The root node.** A *node* says how the values are encoded, for example “small numbers, packed with 12 bits each”. It may have other nodes inside. A dictionary has two: one for the codes and one for the distinct values. So the values of a chunk are a small tree. For row group 2 of `trip_distance`, barrow prints it as `[[ distance[2].encoding ]]`.

[% set kinds = distance | map(attribute="encoding") | list %]
Each row group gets its own tree, chosen from its own data. In this file, `trip_distance` is stored as `[[ kinds[0] ]]` in the first two row groups and as a `dict` in the last one, which is shorter and has fewer distinct values. [Chapter 5](/report/choosing/) explains how the writer decides.

Three small rules make reading simple for the processor:

- **Alignment.** Each chunk begins at a multiple of 64 bytes. Most processors load memory in lines of 64 bytes, so a chunk begins with a line of its own.
- **Padding.** Parts inside a chunk are filled with zeros up to a multiple of 8, so every 8-byte number stands where a processor likes to load it.
- **Little-endian.** Numbers are stored with their lowest byte first. Today's usual processors do the same in memory, so barrow can use a number as it stands in the file.

The price is a few wasted bytes: up to 56 behind each chunk, and up to 7 behind each part inside it.

## Read a footer yourself

You do not need the library to follow all of this. Python's `struct` module turns bytes into numbers. In its notation, `<` means little-endian, `Q` is an unsigned integer of 8 bytes, `I` one of 4 bytes, `d` a float of 8 bytes, and `4s` four letters. This program maps the taxi file and finds one chunk in it:

```python
import mmap
import struct

with open("trips.brw", "rb") as f:
    raw = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)

# 1. The tail: the last 32 bytes say where the footer is.
footer, length, checksum, version, magic = struct.unpack("<QQQI4s", raw[-32:])
print(magic, "version", version, "| footer at", footer, "with", length, "bytes")

# 2. The head of the footer. The names begin behind all records.
rows, columns, groups = struct.unpack_from("<QII", raw, footer)
strings = footer + 40 + 16 * columns + 64 * groups * columns
print(rows, "rows,", columns, "columns,", groups, "row groups")

# 3. One record for each column: where its name is.
names = []
for c in range(columns):
    at, size, _, _ = struct.unpack_from("<IIII", raw, footer + 40 + 16 * c)
    names.append(raw[strings + at : strings + at + size].decode())

# 4. The record of one chunk. No loop: its place is computed.
g, c = 1, names.index("trip_distance")
record = footer + 40 + 16 * columns + 64 * (g * columns + c)
place, size, checksum, low, high = struct.unpack_from("<QQQdd", raw, record)
print(names[c], "in row group", g, "| record at", record)
print("chunk at", place, "with", size, "bytes, values", low, "to", high)
```

```text
b'BRW1' version 1 | footer at 1890552 with 1400 bytes
300000 rows, 6 columns, 3 row groups
trip_distance in row group 1 | record at 1891200
chunk at 1099264 with 199368 bytes, values 0.0 to 86.9
```

These are the numbers from the figures. Try it with a file of your own: put the name of one of your float columns into step 4. For a column of integers, write `qq` in place of `dd`, because its bounds are integers. The [specification](/format/) has every other byte of the format.

## Why 131,072 rows

[[ per_group | n ]] is 2 to the power of 17. A reader finds the row group of a row by a division: row 200,000 is in row group 1, because 131,072 fits into 200,000 once, and it is number 68,928 there. This works because all row groups but the last are full.

But why not more rows, or fewer? The main reason is the dictionary, which stores each distinct value once and gives each row a small number, its code. barrow allows up to 65,536 entries, so that a code always fits in 16 bits. The more rows a chunk has, the more distinct values it meets. When there are too many for a dictionary, the writer must take an encoding that needs more space. This is what other sizes did to two files:

[% set hits = data.encodings.hits_0 %]
[% set taxi = data.encodings.taxi_1 %]
[% macro size_of(rows, variant) -%]
[%- set base = (rows | selectattr("variant", "equalto", "default") | first).bytes -%]
[%- set own = (rows | selectattr("variant", "equalto", variant) | first).bytes -%]
[[ own | mb ]], [[ (own / base) | x(2) ]]
[%- endmacro %]
| Rows in a row group | ClickBench, 1 million rows | Taxi, one month |
|---|---|---|
| 65,536 | [[ size_of(hits, "rows 65,536") ]] | [[ size_of(taxi, "rows 65,536") ]] |
| 131,072, the default | [[ size_of(hits, "default") ]] | [[ size_of(taxi, "default") ]] |
| 262,144 | [[ size_of(hits, "rows 262,144") ]] | [[ size_of(taxi, "rows 262,144") ]] |
| 1,048,576 | [[ size_of(hits, "rows 1,048,576") ]] | [[ size_of(taxi, "rows 1,048,576") ]] |

(The second number is the size compared with the default. The ClickBench files here were written with `text="[[ data.run.text ]]"`; [chapter 4](/report/strings/) explains this option.)

ClickBench is a log of page views with many long addresses, which repeat. In a large row group, there are more than 65,536 different ones. The dictionary is lost, and each address is stored again and again. The taxi data has few distinct values and hardly cares.

Smaller row groups have costs of their own. Each one repeats the dictionaries, adds a record for each column to the footer, and gives a thread less to do at once. The default is a compromise that suits both files. You can change it with `write_table(..., rg_rows=...)`, in steps of 1,024 rows.

## A new file appears at once

What does another program see while a file is being written? With a simple writer, it sees half a file. barrow avoids this with an old trick:

1. The writer creates a temporary file next to the target. Its name ends in `.tmp` and is used by no other writer.
2. It writes the chunks, the footer and the tail there.
3. When all of this has worked, it renames the temporary file to the real name. The system does this in one step.

So under the real name there is always a complete file: the old one until the last moment, and then the new one. When two programs write the same path at the same time, the last one to finish wins. When an error happens on the way, the old file is still there, untouched. Readers that have the old file open keep reading the old one.

One thing is *not* promised. The system writes files to the disk when it finds the time, some seconds later. A program can insist on it with a call named `fsync`. barrow does not do that, because small files would take much longer to write ([decision 27](/decisions/#n27)). If the power fails right after writing, the new file may be damaged. The checksums tell you so when you read it, but they do not bring the data back.

## More rows

All row groups but the last are full, and the whole arithmetic of this chapter needs that. So what happens when a table with 300,000 rows gets 1,000 more? Its third row group has 37,856 rows, and the new ones must fill it up first.

`bw.append_table(more, "trips.brw")` makes a new file, by the same trick as above. It keeps the bytes of the two full row groups. It reads the 37,856 rows of the last one back, and writes them again together with the new rows. Then come the footer and the tail, and the rename. Until then the new file is in a folder that only you may open, because it must not be easier to read than the old one ([decision 139](/decisions/#n139)). The result has the same bytes as a file that was written with all 301,000 rows at once.

But is it not slow to copy a large file for a few rows? The file systems of the Mac (APFS), and some of Linux (XFS and Btrfs), can make a copy without copying. The new file gets a list of the same places on the disk. Only what is written later gets a place of its own. For a file with 4,000,000 rows, 1,000 new rows took [[ data.many.new["1000"].append_table | ms ]] on the Mac, and to write all rows again [[ data.many.new["1000"]["all rows again"] | ms ]]. On ext4, the usual file system of Linux, barrow has to copy the bytes.

Two programs may add rows to one file at the same time. If both started from the same old file, the rows of one of them would be lost. So the second waits until the first is done, and then starts from its result ([decision 135](/decisions/#n135)).

## Many files, one table

Often there is one file for each day or month. `bw.open("logs/*.brw")` opens them all as one table. No file knows about the others. The reader puts their row groups into one list, one file after the other:

| Row group of the table | File | Row group in this file | First row |
|---|---|---|---|
| 0 | `monday.brw` | 0 | 0 |
| 1 | `monday.brw` | 1 | 131,072 |
| 2 | `tuesday.brw` | 0 | 200,000 |
| 3 | `wednesday.brw` | 0 | 290,000 |

The rest of the engine does not change. It asks for a column in a row group, and this list says where that is. But one piece of arithmetic is lost. Row 200,000 is in row group 2, and no division tells you that, because the last row group of Monday is short. So barrow searches in the column "First row" instead ([decision 130](/decisions/#n130)).

A file costs time even if a question does not need its rows, because its footer has to be read and checked. In a test with 4,000,000 rows, all in memory, opening them took [[ data.many.files["1"].open | ms ]] as one file, [[ data.many.files["200"].open | ms ]] as 200 files, and [[ data.many.files["2000"].open | ms ]] as 2,000. A file for each day is fine. A file for each minute is not.

::: aside Three versions
The number after `BRW1` is 1 for most files. It is 2 when a chunk has text that is compressed with zstd, which happens only when you ask for it. It stays 2 when rows are added to such a file. It is 3 when the table has a column of decimals, or one of Arrow's type `null`, which can hold nothing but nulls. The layout is the same in all of them. A reader that is too old can then say “this file is too new for me”, and need not guess why the bytes make no sense (decisions [47](/decisions/#n47) and [91](/decisions/#n91)).
:::

::: takeaway What to remember
A barrow file is a list of chunks and a footer. The footer has records of one size, so a reader computes where to look. It opens a file of any size by looking at its last bytes, and it touches only the chunks that a question needs.
:::

The reader now knows where a chunk is. The next question is what is inside: how 131,072 distances fit into [[ (distance[1].length / 1000) | round | int ]] kB. That is [chapter 3](/report/numbers/).
