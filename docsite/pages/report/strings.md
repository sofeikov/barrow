[% set hits = data.columns.hits %]
[% set texts = hits.columns | selectattr("type", "equalto", "string") | list %]
[% set others = hits.columns | rejectattr("type", "equalto", "string") | list %]
[% set four = texts | selectattr("name", "in", ["URL", "Referer", "OriginalURL", "Title"]) | list %]
[% set steps = data.strings.steps %]
[% set url, original = steps[0], steps[2] %]
[% set orders = data.strings.order %]
[% set training = data.strings.training %]
[% set symbols = data.symbols %]
[% set sizes = data.sizes.hits %]
[% set full = 65536 %]
<p class="lede">A website keeps one row for each page view: a time, a user, a country, and the address of the page. The time takes 8 bytes, and <a href="[[ root ]]report/numbers/">chapter 3</a> brought it down to about two. The address takes [[ (url.text / url.rows) | round | int ]] bytes in the data set of this chapter, and packing bits does nothing for it. What can be left out of an address, when every letter must come back in the end?</p>

## A column of text in memory

Numbers are easy to store. Each takes the same space, so number 1,000 lies at 1,000 times the size of one. Strings have different lengths. The usual way is to use two pieces of memory. It is also the way of **Arrow**, the form in which programs such as pyarrow, polars and DuckDB hand tables to each other ([chapter 10](/report/sql/)). The **bytes** of all strings lie one after another, with nothing between them. A list of **offsets** says where each string starts.

<figure class="diagram">
<svg class="dg" viewBox="0 0 620 232" style="min-width:36rem" role="img" aria-label="Four strings as offsets and bytes: the offsets 0, 3, 8, 8, 11 point into the bytes oakmaplefir">
<defs><marker id="st-arrow" viewBox="0 0 8 8" refX="7" refY="4" markerWidth="7" markerHeight="7" orient="auto"><path class="dg-headfill" d="M0 0 L8 4 L0 8 Z"/></marker></defs>
<text class="dg-label" style="font-size:12px" x="0" y="26">Column</text>
[% for text, x, w in (("\"oak\"", 172, 76), ("\"maple\"", 322, 92), ("\"\"", 440, 44), ("\"fir\"", 542, 76)) %]
<rect class="dg-box" x="[[ x - w / 2 ]]" y="8" width="[[ w ]]" height="28" rx="6"/><text x="[[ x ]]" y="27" text-anchor="middle">[[ text ]]</text>
[% endfor %]
<text class="dg-label" style="font-size:12px" x="0" y="91">Offsets</text>
[% for offset, x, to in ((0, 120, 120), (3, 240, 240), (8, 412, 434), (8, 468, 446), (11, 560, 560)) %]
<rect class="dg-hotbox" x="[[ x - 21 ]]" y="72" width="42" height="28" rx="6"/><text x="[[ x ]]" y="91" text-anchor="middle">[[ offset ]]</text>
<path class="dg-arrow" d="M[[ x ]] 101 L[[ to ]] 142" marker-end="url(#st-arrow)"/>
[% endfor %]
<text class="dg-label" style="font-size:12px" x="0" y="165">Bytes</text>
[% for letter in "oakmaplefir" %]
<rect class="dg-box" x="[[ 120 + 40 * loop.index0 ]]" y="146" width="40" height="28"/><text x="[[ 140 + 40 * loop.index0 ]]" y="165" text-anchor="middle">[[ letter ]]</text>
<text class="dg-label" style="font-size:12px;letter-spacing:0" x="[[ 140 + 40 * loop.index0 ]]" y="190" text-anchor="middle">[[ loop.index0 ]]</text>
[% endfor %]
<text x="340" y="222" text-anchor="middle">String 1 goes from offset 3 to offset 8. String 2 goes from 8 to 8: it is empty.</text>
</svg>
<figcaption>Four strings in memory. There is one offset more than there are strings, so that the last string has an end as well.</figcaption>
</figure>

String number `i` starts at offset `i` and ends at offset `i + 1`. So any string can be found with two lookups, without a look at the others. Some of the ideas below keep this property, and some give it up.

The offsets are numbers, and they rise. barrow stores them as [chapter 3](/report/numbers/) describes: as differences, packed into a few bits. The difference of two offsets is the length of a string. For the addresses in this chapter that takes about [[ ((url.plain - url.text) * 8 / url.rows) | round(1) ]] bits, and not the 32 bits of an offset in memory. So the offsets are solved. The bytes are the problem.

## Text fills the file

The examples come from ClickBench, a public data set for comparing databases. It has real page views of websites: here [[ hits.rows | n ]] rows with [[ hits.columns | length ]] columns, of which [[ texts | length ]] are text.

<figure class="diagram">
<svg class="dg" viewBox="0 0 640 180" style="min-width:36rem" role="img" aria-label="The share of each column in memory and in a barrow file">
[% for kind, title, what, y in (("arrow", "In memory", "Arrow, not compressed", 28), ("bytes", "In the barrow file", "with the default settings", 130)) %]
[% set total = hits.columns | sum(attribute=kind) %]
[% set at = namespace(x=0) %]
<text x="0" y="[[ y - 10 ]]" style="font-weight:650">[[ title ]]</text><text x="640" y="[[ y - 10 ]]" text-anchor="end" style="fill:var(--muted)">[[ what ]]: [[ total | mb ]]. Text is [[ (texts | sum(attribute=kind) / total) | pct ]] of it</text>
[% for group, fill, stroke in ((texts, "var(--e-text-soft)", "var(--e-text)"), (others, "var(--panel)", "var(--rule-strong)")) %]
[% for c in group | sort(attribute=kind, reverse=true) %]
[% set w = 640 * c[kind] / total %]
<rect x="[[ at.x | round(2) ]]" y="[[ y ]]" width="[[ w | round(2) ]]" height="46" style="fill:[[ fill ]];stroke:[[ stroke ]];stroke-width:.7"/>
[% if w > 6.6 * c.name | length + 4 %]<text x="[[ (at.x + w / 2) | round(2) ]]" y="[[ y + 28 ]]" text-anchor="middle" style="font-size:12px">[[ c.name ]]</text>[% endif %]
[% set at.x = at.x + w %]
[% endfor %]
[% endfor %]
[% endfor %]
</svg>
<figcaption>Each rectangle is a column of ClickBench, and its width is its share of all bytes. The purple ones are text, the others are numbers and dates. The two bars are drawn equally long, but the lower one stands for far fewer bytes.</figcaption>
</figure>

Four columns with long text, three with addresses and one with page titles, take [[ four | sum(attribute="bytes") | mb ]] of the [[ sizes["barrow fast"].bytes | mb ]] of the file, or [[ (four | sum(attribute="bytes") / sizes["barrow fast"].bytes) | pct ]]. The other [[ hits.columns | length - 4 ]] columns share the rest. So a format that wants small files must above all be good at long text.

Text shrinks because it repeats itself. It does so in three ways, and each has its own answer:

| What repeats | Example | Answer |
|---|---|---|
| the whole string | many visits to the same page | a dictionary |
| its start | `https://example.com/garden/rake` and `https://example.com/garden/spade` | leave out what the neighbour has |
| pieces anywhere in it | `https://`, `example`, `?id=` | a table of frequent pieces: FSST, or zstd |

## The same string again: a dictionary

Take eight rows of a column with cities:

```text
Oslo  Lima  Oslo  Oslo  Cairo  Lima  Oslo  Cairo
```

These are 34 bytes of text, but only three different strings. A **dictionary** keeps each of them once, as an **entry**. Each row then keeps only the number of its entry, its **code**. Chapter 3 did the same with numbers.

| Part | Content | Size |
|---|---|---|
| Entries | 0 is `Cairo`, 1 is `Lima`, 2 is `Oslo` | 13 bytes |
| Codes | 2, 1, 2, 2, 0, 1, 2, 0 | 2 bits each, 2 bytes in all |

34 bytes have become 15. With a hundred thousand rows and the same three cities, the entries would still take 13 bytes.

### Why the entries are sorted

barrow sorts the entries by their bytes before it gives out the codes. That costs time when the file is written, and it pays twice.

**The codes have the same order as the strings.** `Cairo` comes before `Lima`, and 0 is less than 1. So the condition `city < 'Lima'` means `code < 1`. "Starts with L" is a range of codes as well, because all strings with the same start lie next to each other. No row needs its text. [Chapter 6](/report/filters/) builds on this.

**Neighbours look alike.** After `https://example.com/garden/rake` comes `https://example.com/garden/spade`. The next section uses that.

### Codes are numbers

Everything from the last chapter works on codes. They are packed into a few bits. Where equal rows lie next to each other, they become runs. An encoding inside another one is called a **cascade**, and `describe` shows what barrow built. This script writes 100,000 visits to 2,000 made-up pages in three ways:

```python
import random
import barrow as bw, pyarrow as pa

pages = [f"https://example.com/{room}/{thing}-{size}"
         for room in ("garden", "kitchen", "library", "garage")
         for thing in ("chair", "table", "lamp", "shelf", "mirror")
         for size in range(100, 200)]
visits = pa.table({"url": random.Random(1).choices(pages, k=100_000)})

ways = {"plain": ["dict", "fsst"], "no dictionary": ["dict"], "default": []}
for name, disable in ways.items():
    bw.write_table(visits, "visits.brw", disable=disable)
    with bw.open("visits.brw") as f:
        print(f"{name}: {f.sizes()['url']:,} bytes")
        print("   ", f.describe("url")[0])
```

```text
plain: 3,675,936 bytes
    str(bitpack<delta:2.0>)
no dictionary: 656,560 bytes
    fsst(bitpack<delta:1.9+patches>)
default: 142,904 bytes
    dict[2000](bitpack<for:11.0>, front str(bitpack<delta:1.0+patches>))
```

Read the last line from left to right. There is a dictionary with 2,000 entries. The codes are packed into 11 bits each, because 11 bits count to 2,047. For 100,000 rows that is 137,500 bytes, nearly all of the column. The entries are stored without their shared starts (`front`), as plain bytes (`str`), with packed offsets. All 2,000 addresses together take less than 6,000 bytes. The next section shows how that is possible.

### When nearly every string is different

A dictionary helps when strings repeat. When they do not, it keeps all of the text and the codes on top. So it has a limit: at most **65,536 entries**, and at most half as many as there are rows. With 65,536 entries a code always fits into 16 bits, and the query engine relies on that.

Each [row group](/report/file/), a slice of 131,072 rows, has its own dictionary. For a full row group, both limits are the same number. The writer counts the different strings and gives up when it finds one too many. Then every row keeps its own text, and only the third answer of the table above can help.

Whether a column stays below the limit depends on the order of the rows. ClickBench is stored so that visits of the same website and user lie close together. The table shows how many different strings a full row group has, in this order and after mixing all rows:

| Column | Stored order | Too many for a dictionary | Random order | Too many |
|---|---|---|---|---|
[% for o in orders %]
[% set stored, random = o.stored[:-1], o.random[:-1] %]
| `[[ o.column ]]` | [[ stored | min | n ]] to [[ stored | max | n ]] | [[ stored | select("gt", full) | list | length ]] of [[ stored | length ]] groups | [[ random | min | n ]] to [[ random | max | n ]] | [[ random | select("gt", full) | list | length ]] of [[ random | length ]] |
[% endfor %]

[% set large = original.chunks | sort | reverse | list %]
A row group without a dictionary is expensive. For `OriginalURL`, the two largest of the [[ original.chunks | length ]] row groups are those two, and they take [[ ((large[0] + large[1]) / original.fast) | pct ]] of the column. In random order, no full row group can have a dictionary for `URL` or `Referer`. The same rows then make a much larger file: 438 MB and not 231 ([decision 51](/decisions/#n51)). The order of the rows comes back at the end of the chapter, as the reason for a mistake.

## The same start: leave out what the neighbour has

Look at three entries of a sorted dictionary:

| Entry | Shares with the one before | What is stored |
|---|---|---|
| `https://example.com/garden` | nothing: it is the first | 0 and `https://example.com/garden` |
| `https://example.com/garden/rake` | its first 26 bytes | 26 and `/rake` |
| `https://example.com/garden/spade` | its first 27 bytes | 27 and `spade` |

Each entry keeps one number: how many bytes it has in common with the entry before. The number takes one byte, so it ends at 255. After it comes only the rest. This is called **front coding**, or `front` in barrow. The three entries have 89 bytes of text. Stored this way, they take 36, and 3 more for the numbers.

<figure class="widget">
<div data-widget="prefixes"></div>
<figcaption>Twelve entries of a dictionary. Grey text is what the entry above has as well, so it is not in the file. Click on an entry to see where its bytes come from: the blue parts are borrowed, the orange one is its own. Then try “Mixed up” to see what sorting is worth, and “Names”, where barrow does not use front coding at all.</figcaption>
</figure>

There is a price. An entry alone is not readable any more. Entry 7 in the figure needs the start of entry 6, and that one borrowed its start as well. The property from the beginning of the chapter is gone: a string cannot be found without a look at the others.

barrow gets it back in two ways. It uses front coding only inside a dictionary, never for text in rows. And when it opens a **column chunk**, the part of a column in one row group, it puts all entries together at once, from the first to the last. In this order the start of each entry is always there already, in the entry just finished. After that, the dictionary is an ordinary piece of memory with offsets. This happens once for each opened chunk, however many rows use it, and later queries on the same open file find it ready.

The writer uses front coding where the entries share at least 4 bytes on average. Below that, the numbers and the extra work are not worth it.

[% set without, with = steps | sum(attribute="dict_fsst"), steps | sum(attribute="fast") %]
In the dictionaries of `URL`, an entry has [[ (url.entry_bytes / url.entries) | round | int ]] bytes on average, and shares [[ (url.shared_bytes / url.entries) | round | int ]] of them with the one before. The four long columns take [[ with | mb ]] with front coding and [[ without | mb ]] without it. A chunk opens in about the same time either way, because there is less text to decompress ([decision 15](/decisions/#n15)).

## The same pieces: FSST

What is left is still text: `/rake`, `spade`, or whole addresses where there is no dictionary. The same pieces come again and again: `example`, `.com/`, `?id=`. A general compressor, like the one in a zip program, would find them. But it compresses a large piece of text as a whole, and then no string can be read without those before it.

**FSST** is made for this case. The name stands for “fast static symbol table”, and it comes from a paper of 2020.[^1] Make a table of up to 255 **symbols**: pieces of 1 to 8 bytes that are frequent in this column. Then write each string as a list of symbols, with one byte for each.

An example with a tiny table: symbol 0 is `https://`, symbol 1 is `example`, symbol 2 is `.com/`, and symbol 3 is `a`.

| Text | Stored | Size |
|---|---|---|
| `https://example.com/` | 0, 1, 2 | 20 bytes become 3 |
| `https://example.com/a` | 0, 1, 2, 3 | 21 bytes become 4 |
| `https://example.com/b` | 0, 1, 2, 255, `b` | 21 bytes become 5 |

The last line has a letter without a symbol. The code 255 is not a symbol but the **escape**: it says that the next byte stands for itself. So every text can be stored, but a byte without a symbol takes two.

Often more than one symbol matches at a place. The writer always takes the longest one. It never looks ahead and never tries two ways. This is called a **greedy** choice.[^2]

The table in the figure is real. barrow made it from [[ symbols.strings | n ]] invented web addresses, [[ symbols.plain | mb ]] of text that became [[ symbols.compressed | mb ]].

<figure class="widget">
<div data-widget="fsst"></div>
<figcaption>A text, cut into symbols. Under each piece stands the byte that is stored for it. Click on a piece to see which symbols matched there, or go through the text with “Step”. Then try the other examples, or write your own text: the less it looks like the addresses, the worse the table fits. The slider goes back to earlier rounds of the training.</figcaption>
</figure>

### How the table is learnt

Which 255 pieces are the best? There are far too many to try them all. FSST starts with nothing and gets better in rounds. Follow them with the slider in the figure.

**A sample.** The writer takes about 32 kB of the text, in pieces of at most 512 bytes from all over the column. For the figure, these were [[ training.pieces ]] of the [[ symbols.strings | n ]] addresses. The steps between the pieces look random but follow a fixed rule, so the same data always gives the same file.

**A round.** Compress the sample with the present table. In the first three rounds, a part of the sample is enough. Count how often each symbol was used, and how often each pair of symbols stood side by side. Now every used symbol is a candidate, and every pair, joined into one longer symbol and cut off after 8 bytes. The **gain** of a candidate is its count times its length: the bytes that it would cover. The 255 candidates with the largest gain are the next table. But of candidates that start with the same three bytes, only the best one gets in. So the writer never has to try many symbols to find the longest one that fits.

Before the first round the table is empty. Every byte is an escape, and the sample doubles from [[ training.sample | n ]] bytes to [[ training.rounds[0]["size"] | n ]]. The first round can only join single bytes, so its symbols have at most two. With them the sample takes [[ training.rounds[1]["size"] | n ]] bytes. The second round joins those to four, the third to eight, and the sample is down to [[ training.rounds[3]["size"] | n ]]. After that, progress is slow and not steady. In this example round 7 is worse than round 6. There `library/` takes the place of `library`, and `weather/` that of `weather`. Where no slash follows, these words now often fall apart into single letters. So barrow makes eight tables and keeps the best: here the one of round [[ training.best ]], with [[ training.rounds[training.best]["size"] | n ]] bytes.

Two details in [`src/fsst.c`](repo:src/fsst.c) make a difference. Single bytes count as if they were 8 bytes long. That keeps escapes rare, and escapes make reading slow. And a symbol must earn its place: the table is stored in the file, so a symbol that saves less than it takes there is left out.

### One string at a time

The table has at most 2,296 bytes, and the reader loads it once for each column chunk. With it, any string can be opened alone: take its bytes from offset to offset, and replace each code by its symbol. So text in rows keeps the property from the beginning of the chapter.

It is also fast. The reader copies 8 bytes for every code, whatever the length of the symbol is, and then moves on by the real length. The next copy overwrites what was too much. So the program never has to choose between a short and a long copy, and such choices are slow. barrow decompresses 2.5 to 7 MB of text in a millisecond this way ([decision 35](/decisions/#n35)). An address of [[ (url.text / url.rows) | round | int ]] bytes takes well under a tenth of a microsecond.

### Equal strings, equal bytes

The greedy rule has a second effect. The table is fixed for the chunk, and the writer never has a choice. So **the same text always becomes the same bytes**. And two different texts never have the same bytes, because the bytes must give the text back.

The condition `url = 'https://example.com/a'` uses this. barrow compresses the constant once with the table of the chunk, and gets 0, 1, 2, 3 in the tiny example. Then it looks for rows with exactly these four bytes. The lengths come first. They are in the packed offsets, and they rule out most rows before any text is read. No row is decompressed.

It works only for “equal”, “not equal” and lists of constants. The codes are numbered by gain and not by the alphabet, so `<` cannot be answered from them. Neither can a search for a word, because the word may start in the middle of a symbol. For these, the reader decompresses 1,024 strings at a time and tests them. [Chapter 6](/report/filters/) has more.

### What FSST cannot do

A symbol has at most 8 bytes, so nothing gets more than eight times smaller. On the four long columns of ClickBench it is about two times. On the made-up addresses of this chapter, which repeat more, it is about five. When a path of 60 bytes comes back in every third address, FSST pays 8 bytes for it each time. barrow uses FSST where it saves at least 15%, and never for less than 512 bytes of text, where the table would cost more than it saves.

## Repeats further apart: zstd

**zstd** is a general compressor. Parquet files usually use it, or a similar one. It does two things that FSST cannot:

- **It finds repeats of any length.** When a path of 60 bytes comes back, zstd writes “copy 60 bytes from 4,310 bytes ago”. That takes a few bytes, however long the repeat is.
- **It gives frequent things fewer bits.** An FSST code always takes 8 bits. zstd counts what occurs how often, and gives short codes to what is frequent.

Both have the same price. A reader can copy from 4,310 bytes ago only if it has decompressed that part already. So zstd text can only be opened from its beginning. barrow keeps the beginning near: it cuts the text into **frames**, and compresses each frame on its own. For text in rows, a frame mostly has 256 to 512 kB.

Now count what one string costs. About [[ (262144 / (url.text / url.rows)) | round(-2) | int | n ]] addresses of [[ (url.text / url.rows) | round | int ]] bytes fit into 256 kB. To read one of them, the reader decompresses all of them, in about 0.2 ms ([decision 38](/decisions/#n38)). The frame then stays in memory, so its other rows are free. Smaller frames would make a string cheaper and the file larger. Equal strings lose their equal bytes as well, because what zstd writes depends on what came before.

::: aside Where a frame costs nothing extra
The entries of a dictionary are needed all together anyway: for their shared starts, and to look up a constant. So it does no harm to compress them as a whole. Only the speed counts. zstd decompresses 1 to 1.7 MB of text in a millisecond, FSST 2.5 to 7 MB ([decision 35](/decisions/#n35)). The setting `"auto"` below is built on this difference between entries and rows.
:::

## Four columns, step by step

This is what each idea gives on the four long columns of ClickBench. Each line adds something that the writer may use:

| The writer may use | [% for s in steps %]<code style="font-size:1em">[[ s.column ]]</code> | [% endfor %]

|---|---|---|---|---|
[% for key, name in (("plain", "only packed offsets"), ("dict", "+ dictionaries"), ("dict_front", "+ front coding"), ("fast", "+ FSST. This is `\"fast\"`"), ("auto", "+ zstd in dictionaries, or `\"auto\"`"), ("small", "+ zstd everywhere, or `\"small\"`")) %]
| [[ name ]] | [% for s in steps %][[ s[key] | mb ]] | [% endfor %]

[% endfor %]

No idea wins everywhere. Titles repeat as a whole, so the dictionary does most of the work there. Most of `OriginalURL` lies in the two row groups without a dictionary. There only FSST and zstd can help.

## Three settings and their price

barrow uses FSST with every setting, where it helps. Whether it may use zstd as well is your choice, with one option:

```python
bw.write_table(visits, "visits.brw", text="small")
```

| <code style="font-size:1em">text=</code> | zstd is used | ClickBench | Written in |
|---|---|---|---|
| `"fast"`, the default | never | [[ sizes["barrow fast"].bytes | mb ]] | [[ sizes["barrow fast"].seconds["1"] | round(1) ]] s |
| `"auto"` | for the entries of a dictionary, where it saves 15% of their text compared with FSST | [[ sizes["barrow auto"].bytes | mb ]] | [[ sizes["barrow auto"].seconds["1"] | round(1) ]] s |
| `"small"` | for all text, where the strings take 10% less, and with a slower and better level of zstd | [[ sizes["barrow small"].bytes | mb ]] | [[ sizes["barrow small"].seconds["1"] | round(1) ]] s |
| Parquet with zstd, from pyarrow | for all columns | [[ sizes["parquet zstd"].bytes | mb ]] | [[ sizes["parquet zstd"].seconds["1"] | round(1) ]] s |
| Parquet with zstd, from DuckDB | for all columns | [[ sizes["parquet zstd duckdb"].bytes | mb ]] | [[ sizes["parquet zstd duckdb"].seconds["1"] | round(1) ]] s |

The times are for one thread. The writer decides again in each column and row group, from a sample. Numbers are stored in the same way with all three settings, and so is most text with few different short values.

**With its default settings, barrow's file is [[ sizes.against["parquet zstd"] | pct ]] larger than Parquet from pyarrow, and [[ sizes.against["parquet zstd duckdb"] | pct ]] larger than Parquet from DuckDB.** With `"small"` it is smaller than both. Why is the larger file the default? The figure shows the other side.

<figure class="widget">
<div data-widget="textcost" data-query="cb20"></div>
<figcaption>Size and time with each setting, for ClickBench on an Apple M1 Pro. Q20 looks for a word in all addresses: the smaller the file, the longer the first query takes, but the second one is the fastest with “small”. Then choose Q38, which decided about the default, and Q12, which reads only short texts: there “auto” changes nothing.</figcaption>
</figure>

These times come from a run of their own, in which barrow did not compare [checksums](/report/trust/). Today it does by default, which adds a little to a first query. [Chapter 12](/report/results/) has all queries with checksums.

**The first query pays.** It opens the dictionaries, so it decompresses all of their entries. With zstd that takes longer.

**A second query on the open file does not pay again.** The entries are plain text in memory by then. With `"small"` it can even be faster than with `"fast"`, because of the row groups without a dictionary. FSST text in rows is decompressed again for each query. A zstd frame stays in memory once it is open, up to 256 MB for each file ([decision 44](/decisions/#n44)).

[% set cold = namespace(low=9, high=0) %]
[% for r in data.text if r.data == "cold" %]
[% set cold.low = [cold.low, r.auto / r.fast] | min %]
[% set cold.high = [cold.high, r.auto / r.fast] | max %]
[% endfor %]
So each setting has its use:

- `"fast"` is for files that are queried from memory. The first query does not wait for zstd, and single rows are cheap. Besides the larger file, it costs memory: an open dictionary with FSST gets room for 8 times its compressed size, and much of that is never filled ([decision 79](/decisions/#n79)).
- `"auto"` is for files that mostly come from the disk. There it costs next to nothing, because there is less to read: on 8 threads, queries on text took [[ cold.low | x(2) ]] to [[ cold.high | x(2) ]] as long as with `"fast"`.
- `"small"` is for files that you keep, send, or read as a whole. Its worst case is a few random rows of very long text. For 100 random documents of 6 kB, barrow had to open 100 frames. That took 31 ms on one thread, and 2.3 ms with FSST. But the file had 193 MB, and 394 MB with FSST ([decision 41](/decisions/#n41)).

## A setting for each column

One setting for the whole file is a compromise. Most queries read only a few of the text columns. So the option also takes a dict, with a setting for each column by its name:

```python
bw.write_table(visits, "visits.brw", text={"Referer": "small", "OriginalURL": "small"})
bw.write_table(visits, "visits.brw", text={"URL": "fast", "*": "small"})     # "*": all that are not named
```

[% set tc = data.text_columns %]
Take the first line. None of the 33 regular queries of the [benchmark](/report/results/) reads `Referer` or `OriginalURL`. Yet these two columns are more than a third of the file. With zstd for them, and only for them:

| ClickBench | Stored order | Random order |
|---|---|---|
| `"fast"` for all, the default | [[ tc.size.stored.fast | mb ]] | [[ tc.size.random.fast | mb ]] |
| `"small"` for the two columns | **[[ tc.size.stored.mixed | mb ]]** | **[[ tc.size.random.mixed | mb ]]** |
| `"small"` for all | [[ tc.size.stored.small | mb ]] | [[ tc.size.random.small | mb ]] |
| Parquet with zstd, from pyarrow | [[ tc.size.stored["parquet pyarrow"] | mb ]] | [[ tc.size.random["parquet pyarrow"] | mb ]] |
| Parquet with zstd, from DuckDB | [[ tc.size.stored["parquet duckdb"] | mb ]] | [[ tc.size.random["parquet duckdb"] | mb ]] |

The 33 queries do not notice it. The writer decides for each column on its own, so all other columns have the same bytes as before. A query that does read one of the two waits longer the first time. A search in `OriginalURL` takes [[ tc.queries.adv7["1"].mixed | ms ]] on one thread, and [[ tc.queries.adv7["1"].fast | ms ]] with `"fast"`. DuckDB takes [[ tc.queries.adv7["1"].native | ms ]].

In random order, the price is mostly higher. An example is Q39, which groups by `Referer` and other columns. On one thread it goes from [[ tc.random["Q39 as SQL"]["1"].fast | ms ]] to [[ tc.random["Q39 as SQL"]["1"].mixed | ms ]], and a clear win over DuckDB becomes a tie. No clear win becomes a clear loss. With `"small"` for all columns, two do ([report](repo:docs/REPORT.md)).

The file also stays larger than Parquet there, because of `URL`. No row group has a dictionary for it, and with FSST it takes 101 MB. Parquet with zstd needs about 50. `URL` could be `"small"` too, but Q38 needs a few addresses from many places. The next part shows what that costs.

**Why does the writer not choose this by itself?** It sees the data, but it does not see your queries. A good first guess: `"small"` for long text that you only keep, such as notes, raw messages or JSON, and `"fast"` for text that you filter, group by, or fetch in single rows. `f.sizes()` shows where the bytes are ([decision 81](/decisions/#n81)).

## How the default was chosen, and why it changed

The default was `"auto"` at first. The story is worth telling, because the mistake in it is easy to make.

**A rule, written down before the measurement.** zstd makes the file smaller and the first query slower. With numbers on the table, any choice can be defended. So the rule came first. zstd may be in the default only if no ClickBench query turns from a clear win over DuckDB's own file into a clear loss. Clear means more than 10%, with a file that was just opened, on 1 thread and on 8.

**A good result.** At that time, `"auto"` used zstd for rows as well. The file had 165 MB, less than Parquet. The rule seemed to hold.

**The mistake.** All of this was measured with the rows in their stored order. You have seen what that means: most addresses are in dictionaries, where zstd costs little. In random order, no full row group has a dictionary for `URL`. The addresses are then rows in zstd frames, and a query that needs rows from many places decompresses nearly all of them. A later run with mixed rows showed it. Q38 takes some rows of one website and groups them by address:

| Q38 on 1 thread, file just opened | no zstd | zstd in dictionaries | zstd in rows as well |
|---|---|---|---|
| Stored order | 17.9 ms, 1.07x | 26.7 ms, 0.72x | 27.7 ms, 0.69x |
| Random order | 17.0 ms, 4.91x | 16.9 ms, 4.92x | **140.0 ms, 0.60x** |

The second number compares with DuckDB. Above 1x barrow is faster, below 1x DuckDB is ([decision 51](/decisions/#n51)). In random order, a query that was almost five times as fast as DuckDB became slower than DuckDB. Most tables are not stored as kindly as ClickBench. The test had measured this one order of rows, and nothing else.

**The first correction.** `"auto"` now uses zstd only for dictionaries, and in random order no win is lost. But look at the first line of the table. In the stored order, Q38 gets slower than DuckDB with zstd in dictionaries, too. That run was made on a busy computer, where the win without zstd was only 1.07x. Less than 10% is a tie, so it did not count. On a quiet computer it was 1.12x, a clear win, and with zstd 0.75x, a clear loss. Taken strictly, the rule said no. `"auto"` stayed the default all the same, because it saved 28 MB. The exception was written down next to it.

**The second correction.** A rule that gives way when it says no is not a rule. The owner of the project decided to follow it. Since then the default is `"fast"`, and the larger file is the price ([decision 79](/decisions/#n79)). If you want the smaller one, the option `text` brings it back.

::: takeaway What to remember
Text shrinks because it repeats: whole strings, their starts, and pieces of them. A sorted dictionary, front coding and FSST use these repeats, and a query can still compare strings and find single rows without opening everything. A general compressor makes the file smaller, but opens text only in large pieces. And whoever tests such a choice must test it with rows in more than one order.
:::

Text must also leave barrow at some point, to Python, DuckDB or polars. A copy of every string would cost more than much of the work before it. [Chapter 10](/report/sql/) shows how barrow hands over strings and dictionaries without one. The next chapter stays with the writer. With so many encodings, [how does it choose](/report/choosing/)?

[^1]: Peter Boncz, Thomas Neumann and Viktor Leis, “FSST: Fast Random Access String Compression”, VLDB 2020. barrow has its own implementation in [`src/fsst.c`](repo:src/fsst.c).

[^2]: Greedy is not always the shortest. With the symbols `ab`, `abc` and `cdefgh`, the text `abcdefgh` becomes `abc` and then five single bytes. `ab` and `cdefgh` would be only two symbols. But greedy is fast, and it cuts the same text always in the same way.
