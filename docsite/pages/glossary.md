<style>
.gl > h2 { margin-top: 2.8rem; }
.gl > h3 { font-size: 1.05rem; line-height: 1.4; margin: 0; padding: .95rem 0 .1rem; border-top: 1px solid var(--rule); scroll-margin-top: 6rem; }
.gl > p { font-size: 1rem; line-height: 1.6; margin: 0; padding: 0 0 .7rem; }
.gl-see { font-family: var(--sans); font-size: .8rem; white-space: nowrap; }
@media (min-width: 40rem) {
  .gl { display: grid; grid-template-columns: 10.5rem minmax(0, 1fr); }
  .gl > h2 { grid-column: 1 / -1; }
  .gl > h3 { grid-column: 1; padding: .85rem 1rem .85rem 0; }
  .gl > p { grid-column: 2; padding: .8rem 0 .85rem; border-top: 1px solid var(--rule); }
}
</style>
[% macro see(n) %][% set where = {
  1: ("Chapter 1", "/report/columns/"), 2: ("Chapter 2", "/report/file/"), 3: ("Chapter 3", "/report/numbers/"), 4: ("Chapter 4", "/report/strings/"),
  5: ("Chapter 5", "/report/choosing/"), 6: ("Chapter 6", "/report/filters/"), 7: ("Chapter 7", "/report/engine/"), 8: ("Chapter 8", "/report/threads/"),
  9: ("Chapter 9", "/report/rows/"), 10: ("Chapter 10", "/report/sql/"), 11: ("Chapter 11", "/report/trust/"), 12: ("Chapter 12", "/report/results/")}[n] %]<span class="gl-see">[[ "[" ~ where[0] ~ "](" ~ where[1] ~ ")" ]]</span>[% endmacro %]
<p class="lede">Each word has a few sentences, a small example where that helps, and the chapter that explains it. Where barrow uses a word in a narrower sense than other programs do, the entry says so.</p>

<div class="gl">

## A to B

### Aggregate

One value that is made from many: a count, a sum, an average, a smallest or a largest value. [[ see(7) ]]

### Arrow

A common way to lay out columns in memory. Programs that know it, such as DuckDB, polars and pyarrow, can hand a table to one another without a copy. barrow gives its results as Arrow data. [[ see(10) ]]

### Array

Values of one type that lie side by side in memory. The place of each one follows from its number: value 5 of an array of 8-byte numbers starts at byte 40, when you count from 0. [[ see(1) ]]

### Base

The number that a block subtracts from all its values before it packs them. For 1000, 1003 and 1005 the base is 1000, and the block stores 0, 3 and 5. See [frame of reference](#frame-of-reference). [[ see(3) ]]

### Bit-packing

Storing each number in only as many bits as the largest one needs, with no gaps. The numbers 0 to 7 need 3 bits each, so 1,024 of them take 384 bytes and not 8,192. [[ see(3) ]]

### Bitmap

One bit for each row: 1 for yes, 0 for no. The result of a filter is a bitmap. Two conditions are combined with an *and* of two bitmaps, for 64 rows or more at a time. [[ see(6) ]]

### Block

In barrow, 1,024 values of one column that follow one another. A block has its own base and width, and it can be skipped or decoded alone. [[ see(3) ]]

### Bounds

The smallest and the largest value of a piece of data. If the largest fare of a block is 40, then no row of it can have a fare above 50. See [zone map](#zone-map). [[ see(6) ]]

## C

### Cache

A small and very fast memory inside the processor. It keeps the bytes that were used last. Work that stays inside it is much faster than work that has to go to main memory. [[ see(1) ]]

### Cache line

The piece in which the processor moves bytes between memory and cache: 64 bytes on most computers, 128 on the Apple M1 Pro. Who reads one byte pays for the whole line. [[ see(1) ]]

### Calculated value

A value that is not in the file, and that a query makes for each row from what is there. Example: the hour of a time. [[ see(7) ]]

### Cascade

An encoding inside an encoding. Example: a dictionary turns texts into codes, bit-packing makes the codes small, and FSST makes the entries of the dictionary small. [[ see(4) ]]

### Checksum

A short number that is calculated from many bytes and stored beside them. If one of the bytes changes, the number no longer fits, and the reader reports damage and gives no wrong answer. [[ see(11) ]]

### Chunk

The values of one column in one row group. A chunk is the piece that a reader opens, and it has a checksum of its own. Parquet calls it a *column chunk*. [[ see(2) ]]

### Code

The small number that stands for a value in a dictionary. If the dictionary is Cash, Credit card, Dispute, then code 2 means Dispute. [[ see(1) ]]

### Cold and warm

A file is warm when its bytes are already in memory, from an earlier use. It is cold when they have to come from the disk. A query on a cold file is slower. [[ see(1) ]]

### Column store

A database that stores a table column by column, and not row by row. This suits questions that read a few columns of very many rows. [[ see(1) ]]

### Common divisor

A number that divides all values of a column. The values 100, 250 and 400 can be divided by 50, so barrow can store 2, 5 and 8, and the 50 once. [[ see(3) ]]

### Core

A part of a processor that runs a program on its own. Many laptops have eight or more. To use them all, a program needs several [threads](#thread). [[ see(8) ]]

## D to E

### Decode

To turn stored bytes back into plain values. barrow tries to do this late, and only for the rows that are left. [[ see(1) ]]

### Delta

The difference from the value before. The times 1000, 1003 and 1005 become 1000, +3 and +2. This is good for values that rise slowly. The price: to know one value, a reader has to add up those before it in the block. [[ see(3) ]]

### Dictionary

A list with each different value once. The column stores only the numbers of the entries. In barrow the list is sorted and has at most 65,536 entries. [[ see(4) ]]

### Encoding

A way to write the values of a column with fewer bytes, by using what is known about them. Bit-packing, delta and dictionary are encodings. barrow can often compute on encoded values without decoding them. [[ see(3) ]]

### Exception

A value that does not fit into the bits of its block. It is stored in a list beside the block, and the block stays narrow. See [patch](#patch). [[ see(3) ]]

## F

### Filter

The part of a query that says which rows count, such as `fare > 50`. In SQL it stands after `WHERE`. [[ see(6) ]]

### Footer

The part at the end of a file that says where everything is: columns, types, places, bounds and checksums. A reader begins there. It is at the end because the writer knows all this only when it has finished. [[ see(2) ]]

### Frame

A piece of text that zstd has compressed as a unit. One string in the middle costs the whole frame. barrow cuts long columns of text into frames, mostly of 256 to 512 kB, so that it does not cost the whole column. [[ see(4) ]]

### Frame of reference

Storing each number as its distance from a base that the block has once. The numbers 1000, 1003 and 1005 become 0, 3 and 5, and need 3 bits each. Often written as FOR. It has nothing to do with the *frame* above. [[ see(3) ]]

### Front coding

Storing a sorted string without the beginning that it shares with the one before. After `example.com/a` comes `example.com/b`, stored as "keep 12 characters, then b". This site also says *shared prefixes*. [[ see(4) ]]

### FSST

An encoding for text: a table of up to 255 frequent pieces of 1 to 8 bytes, each replaced by one byte. Each string can be decoded alone. The letters stand for "fast static symbol table". [[ see(4) ]]

## G to K

### Geometric mean

The right average for ratios: multiply *n* ratios, then take the *n*-th root. Twice as fast and twice as slow, 2 and 0.5, give 1. The usual average would give 1.25. [[ see(12) ]]

### Group by

To sort rows into groups that have the same key, and to calculate one aggregate for each group. Example: the average fare for each payment type. [[ see(7) ]]

### Handle

The object that `bw.open` returns: an open file. It remembers which chunks it has checked and set up, so a second query with the same handle is faster than the first. [[ see(9) ]]

### Hash table

A table that finds the place of a key by calculation, not by search. A *hash function* turns the key into a number, and the number says where to look. barrow uses hash tables for groups and joins. [[ see(7) ]]

### Join

To put two tables together with a key that both have. Example: trips have the number of a zone, and a second table has its name. [[ see(7) ]]

### Kernel

Here, a small C function that does one thing to many values, such as "compare 1,024 packed numbers with a constant". It has nothing to do with the kernel of an operating system. barrow takes many of its kernels from [hotkernels](https://github.com/sofeikov/hotkernels). [[ see(6) ]]

## L to O

### Late materialization

To fetch the values of the other columns only after the filter has finished, and only for the rows that are left. *Materialize* means: turn into real values in memory. [[ see(6) ]]

### Latency

The time until the first byte of an answer arrives. It is about 100 nanoseconds for main memory, and about 1,000 times as long for a solid-state disk. See [throughput](#throughput). [[ see(1) ]]

### Lock

A mark that only one thread can hold at a time. The others wait until it is free, so that two threads never change the same number at once. [[ see(8) ]]

### mmap

A service of the operating system: a file looks like a piece of memory, and its pages are read when a program touches them for the first time. barrow opens files in this way. [[ see(2) ]]

### NaN

"Not a number": a float that comes out of 0/0, for example. It is a value and not a null. In a filter of barrow it is not greater than 5, but in DuckDB it is. [[ see(10) ]]

### Null

"There is no value here." It is different from 0 and from an empty text. A null never passes a comparison, and a sum leaves it out. [[ see(3) ]]

### Offset

The distance from a start, usually in bytes. A column of text has one offset for each string: it says where the string begins. [[ see(4) ]]

### Optimizer

The part of a database that changes a query into another one with the same answer and less work, before any data is read. DuckDB has one. barrow only knows single rules of this kind, such as that `sum(x + 1)` needs just the sum of `x` and the number of rows. [[ see(12) ]]

## P to R

### Page

A piece of memory or of a file with a fixed size: 4,096 bytes on most computers, 16,384 on the Apple M1 Pro. The operating system reads files in pages. A page of a *Parquet* file is something else: a compressed piece of a column. [[ see(1) ]]

### Page cache

Memory in which the operating system keeps the pages of files that were read. This is why the second reading of a file is fast. [[ see(1) ]]

### Parquet

The most common columnar file format. Nearly every tool for data can read it. barrow is compared with it on this site, and does not replace it. [[ see(1) ]]

### Patch

To put an exception into its place after a block has been unpacked. The numbers 3, 1, 2, 900 and 0 are packed with 2 bits each, and the list of patches says "at place 3 there is 900". [[ see(3) ]]

### Predicate

Another word for a condition that is true or false for a row, such as `distance > 10`. A filter has one or more of them. [[ see(6) ]]

### Pushdown

To give a part of a query to the program that reads the file. Example: DuckDB tells barrow the condition `fare > 50`, and barrow does not hand over the other rows at all. [[ see(10) ]]

### Random access

To read single rows at any place, and not the table from start to end. Example: rows 5, 70,000 and 9 million. In barrow the function for this is `take`. [[ see(9) ]]

### Row group

A piece of a table with a fixed number of rows, 131,072 in barrow unless you ask for another number. Each row group has one chunk for each column. Threads work on different row groups at the same time. [[ see(2) ]]

### Run-length encoding

Storing equal neighbours once, together with their number. Mon, Mon, Mon, Tue, Tue becomes "3 times Mon, 2 times Tue". barrow stores where each run ends, here 3 and 5. [[ see(3) ]]

## S

### Selection

The rows that have passed the filter so far. barrow keeps it as a bitmap. Other systems also use a list of row numbers. [[ see(6) ]]

### SIMD

"Single instruction, multiple data": one instruction that does the same thing to several values at once. Example: compare 16 numbers of one byte each. See [vector register](#vector-register). [[ see(6) ]]

### Sparse

Having the same value nearly everywhere. The encoding of this name stores the frequent value once, and a list of the other values and their places. Example: the toll of a taxi trip, which is 0 for most trips. [[ see(3) ]]

### Stream

A table that arrives in pieces. The receiver asks for the next piece until there is none. So neither side needs memory for the whole table. [[ see(10) ]]

### String view

A layout of Arrow for text: 16 bytes for each string. A string of up to 12 bytes lies in them completely. For a longer one they have its length, its first 4 bytes, and the place of the text. [[ see(10) ]]

### Symbol table

The list of frequent pieces that FSST uses. Each chunk with FSST has its own, learnt from a sample of its strings. [[ see(4) ]]

## T to Z

### Thread

A line of work inside a program. A program with 8 threads can use 8 cores of the processor at the same time. [[ see(8) ]]

### Thread pool

Threads that wait for work and are used again. So a short query does not pay for starting them. barrow keeps one pool for all files of a program. [[ see(8) ]]

### Throughput

The amount of data that arrives or is processed in a second, such as 5 GB. A disk can have a good throughput and a bad latency at the same time, like a ship full of parcels. [[ see(1) ]]

### Validity

It says which rows have a value and which are null. barrow stores 1,024 bits for a block that has both kinds, and only a short note for a block that has one. [[ see(3) ]]

### Vector register

A wide place inside the processor that holds several values for one SIMD instruction. It has 16 bytes on the Apple M1 Pro, and barrow uses 32 bytes on x86-64 processors with AVX2. [[ see(6) ]]

### XXH64

The function that calculates the checksums of barrow, 8 bytes each. It is fast, and it finds damage that happens by accident. It does not protect a file from somebody who changes it on purpose. [[ see(11) ]]

### Zone map

The smallest and largest value of each piece of a column. A reader looks at them first, and skips the pieces in which no row can pass. barrow has them for each chunk and for blocks inside a chunk, and this site mostly calls them *bounds*. [[ see(2) ]]

### zstd

A general compressor. It usually makes text smaller than FSST does, but a frame has to be decompressed as a whole. barrow uses it only when you ask for it, with `text="auto"` or `text="small"`, for the whole file or for single columns. [[ see(4) ]]

</div>
