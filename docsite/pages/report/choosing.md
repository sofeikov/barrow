[% set hits, taxi = data.encodings.hits_0, data.encodings.taxi_1 %]
[% macro growth(rows, variant) -%]
[%- set base = (rows | selectattr("variant", "equalto", "default") | first).bytes -%]
[%- for r in rows if r.variant == variant -%]
[%- set g = 100 * (r.bytes / base - 1) -%]
[[ "0" if g | abs < 0.05 else ("+" if g > 0 else "−") ~ (("%.1f" if g | abs < 10 else "%.0f") | format(g | abs)) ]]%
[%- endfor -%]
[%- endmacro %]
[% set col = {} %]
[% for name, d in data.columns.items() %][% for c in d.columns %][% set _ = col.update({name ~ "." ~ c.name: c}) %][% endfor %][% endfor %]
[% set url = col["hits.URL"].encoding %]
[% set entries, runs = url.split("dict[")[1].split("]")[0] | int, url.split("rle[")[1].split("]")[0] | int %]
[% set constant = [] %]
[% for name, found in data.choosing.shapes.hits.items() if found | length == 1 and found[0][0] == "const" %][% set _ = constant.append(col["hits." ~ name].bytes) %][% endfor %]
[% set all = data.choosing.others %]
[% set t = namespace(better=0, five=0, bytes=0, best=0, worst=all[0], most=all[0]) %]
[% for o in all %]
[% set t.bytes = t.bytes + o.bytes %][% set t.best = t.best + o.best %]
[% if o.best < o.bytes %][% set t.better = t.better + 1 %][% endif %]
[% if o.bytes > 1.05 * o.best %][% set t.five = t.five + 1 %][% endif %]
[% if o.bytes / o.best > t.worst.bytes / t.worst.best %][% set t.worst = o %][% endif %]
[% if o.bytes - o.best > t.most.bytes - t.most.best %][% set t.most = o %][% endif %]
[% endfor %]
<p class="lede">The last two chapters had about ten ways to store a column. The web data has [[ data.columns.hits.columns | length ]] columns in [[ data.columns.hits.row_groups ]] row groups. So for this one file, somebody has to choose [[ (data.columns.hits.columns | length * data.columns.hits.row_groups) | n ]] times. The writer does that, without asking you. This chapter shows how it decides, how one encoding ends up inside of another, and how often the choice is a bad one.</p>

## One column, four candidates

Take the shop number of each sale, for 131,072 sales. There are 1,000 shops. Their numbers lie between 2,056 and 999,025, and the sales are in random order. How much space would each encoding take? You can work it out without writing anything:

| Encoding | What it has to store | By hand | In a real file |
|---|---|---|---|
| Whole bytes | 4 bytes for each row | 524,288 | 524,336 |
| Bit-packed | 20 bits for each row, because the numbers span fewer than 2<sup>20</sup> | 327,680 | 328,384 |
| Dictionary | 10 bits for each code, and 1,000 entries of 13 bits | 165,465 | 166,056 |
| Runs | One value for each run, but equal neighbours are rare here | – | – |

The dictionary wins. A size that is worked out, and not measured, is an **estimate**. The writer does the same sums as this table. It only adds the small lists at the side, such as the smallest value of each block.

This works because an estimate needs few facts: the smallest and the largest value, and how many different ones there are. So the writer first collects facts about the column. It does so anew for each row group.

## Some facts are counted, others are sampled

A pass over 131,072 numbers takes little time. So whatever a pass or two can find is counted exactly:

| Fact | What it decides |
|---|---|
| Smallest and largest value | How many whole bytes a number needs |
| Number of runs | Whether runs are worth a try: at most one for every two rows |
| Rows that differ from the most frequent value | Whether a list of exceptions is worth a try: at most half of the rows. Only which value is the most frequent is a guess, from 64 rows |
| Largest number that divides all distances to the smallest value | Whether to divide, as for times in full seconds |
| Different values | The size of a dictionary. The count stops when there are too many for one that could win |

Other facts cost more. In bit-packing, each block of 1,024 values has its own width. It may store [differences](/report/numbers/#differences-numbers-that-rise) or [patches](/report/numbers/#patches-when-one-number-does-not-fit). How many bits will the average value take? To know that, the writer would have to plan all 128 blocks.

So it takes a **sample**: a small part that stands for the whole. It plans 8 blocks, spread evenly from the first to the last. The average of these is the estimate for the column. For decimals, it takes 6 blocks.

Why whole blocks, and not 8,192 rows from random places? Because the width of a block depends on neighbours. Take the numbers 1, 2, 3 and so on. Neighbours differ by 1, and need next to nothing as differences. Rows from random places would look like numbers without any order.

### A sample can be wrong

The expensive blocks may be just those that the sample did not see. So an estimate has no last word. The writer builds the best candidate for real and looks at its true size:

```mermaid Write, then check. An estimate chooses what to try first, and real sizes decide.
flowchart LR
  facts["<b>Facts</b><br/>counted<br/>and sampled"] --> est["<b>Estimates</b><br/>one for each<br/>encoding"]
  est --> write["<b>Write</b><br/>the most<br/>promising one"]
  write --> check{"Could another<br/>one still<br/>be better?"}
  check -- yes --> write
  check -- no --> keep["<b>Keep</b><br/>the best that<br/>was written"]
  class write,check hot
  class keep good
```

Often the first candidate is confirmed at once. If it turns out larger than promised, the next one is written too, and the better one stays. What was built for nothing is thrown away. That costs time for writing, but none for reading. For a list of up to 2,048 values, every candidate is written, because an estimate says little about so few.

### For text, the dictionary comes first

With text, more is at stake, and samples are less reliable. An earlier version estimated the dictionary of a text column from a sample. Some columns became a third larger than without a dictionary. So the order is different now ([decision 34](/decisions/#n34)):

1. The different strings are counted exactly, up to the limit of [65,536 entries](/report/strings/#when-nearly-every-string-is-different).
2. If a dictionary looks good, it is built completely, and its **real** size is compared.
3. [FSST](/report/strings/#the-same-pieces-fsst) learns its symbols from a sample of 32 KB. It is used only if the text gets at least 15% smaller.
4. If you allow zstd, a sample of 280,000 bytes in 4 pieces decides between it and FSST. The size is checked after writing ([decision 37](/decisions/#n37)).

## An encoding inside an encoding

Now put the same sales into the order in which they happened. Each shop now has about ten sales in a row. There are 13,023 runs, so the writer stores a list of where they end and a list of their shop numbers.

But both lists are columns of numbers again. The ends rise, so they can be packed as differences. The shop numbers repeat, so they can have a dictionary. The codes of this dictionary can be bit-packed. Such encodings inside encodings are called a **cascade**. The **depth** says how many of them may lie inside each other. It counts dictionaries, runs and exceptions. Packing and dividing are allowed at any depth. You can set the depth yourself:

```python
import barrow as bw
import numpy as np
import pyarrow as pa

n = 131_072                                      # one row group
rng = np.random.default_rng(1)
shops = rng.integers(0, 1_000_000, 1_000)        # 1,000 shops with a number each
stay = rng.integers(1, 20, n)                    # sales in a row in the same shop
sales = pa.table({"shop": np.repeat(rng.choice(shops, n), stay)[:n]})

for depth in range(4):
    bw.write_table(sales, "sales.brw", max_depth=depth)
    with bw.open("sales.brw") as f:
        print(f"depth {depth}: {f.sizes()['shop']:,} bytes")
        print("   ", f.describe("shop")[0])
```

```text
depth 0: 137,912 bytes
    bitpack<mixed:4.7+patches>
depth 1: 41,208 bytes
    rle[13023](bitpack<delta:5.0+patches>, bitpack<for:20.0>)
depth 2: 26,624 bytes
    rle[13023](bitpack<delta:5.0+patches>, dict[1000](bitpack<for:10.0>, bitpack<delta:13.0>))
depth 3: 26,624 bytes
    rle[13023](bitpack<delta:5.0+patches>, dict[1000](bitpack<for:10.0>, bitpack<delta:13.0>))
```

With depth 0, only packing is left. With depth 1, there are runs, but each of the 13,023 shop numbers takes 20 bits. With depth 2, a dictionary inside of the runs brings that down to 10 bits. Depth 3 finds nothing more. If you mix the rows first, with `sales.take(rng.permutation(n))`, you get the dictionary of the first section.

**Two levels are the default**, because real files look like this example. For the web data and the taxi data, these are the sizes compared with depth 2:

| Depth | ClickBench | Taxi |
|---|---|---|
| 0 | [[ growth(hits, "max_depth 0") ]] | [[ growth(taxi, "max_depth 0") ]] |
| 1 | [[ growth(hits, "max_depth 1") ]] | [[ growth(taxi, "max_depth 1") ]] |
| 3 | [[ "%+.2f" | format(100 * ((hits | selectattr("variant", "equalto", "max_depth 3") | first).bytes / (hits | selectattr("variant", "equalto", "default") | first).bytes - 1)) | replace("-0.00", "0.00") | replace("-", "−") ]]% | [[ "%+.2f" | format(100 * ((taxi | selectattr("variant", "equalto", "max_depth 3") | first).bytes / (taxi | selectattr("variant", "equalto", "default") | first).bytes - 1)) | replace("-0.00", "0.00") | replace("-", "−") ]]% |

The first level does nearly all of the work, and the second adds a little. For a third one, there is next to nothing left.

## Read a tree aloud

`describe` gives one line for each row group. This is `URL`, the addresses in the web data, in its first row group:

<p style="font-family: var(--mono); font-size: .92em; overflow-wrap: anywhere">[[ url | e ]]</p>

It looks like a formula, but you can read it from left to right. A bracket opens the lists that lie inside:

| Part | Aloud |
|---|---|
| `dict[ [[- entries -]] ]` | There are [[ entries | n ]] different addresses. Each is stored once. In brackets come the codes of the rows, and then the addresses |
| `rle[ [[- runs -]] ]` | The codes come in [[ runs | n ]] runs, because the next row often has the same address. In brackets come the ends of the runs, and then their codes |
| `bitpack<delta:2.6+patches>` | The ends are bit-packed. They rise, so differences are stored, with 2.6 bits on average. A few large ones are kept apart, as patches |
| `raw16` | The code of each run is stored in 16 bits, as it is. 15 bits would be enough, but the next section says why that is not worth it |
| `front` | The addresses are sorted. Each one leaves out the start that it shares with the address before |
| `fsst(…)` | What is left of the text is compressed with FSST. In brackets is the list that says where each address starts |

You will meet these words as well: `for` when blocks store distances from their smallest value and `mixed` when a column has both kinds of blocks, `decimal`, `scale[1000]` with the divisor, `sparse[87]` with the number of exceptions, `const`, `null`, `str` for text as it is, and `zstd`.

In the figure are all [[ (data.columns.hits.columns | length) + (data.columns.taxi.columns | length) + (data.columns.sensors.columns | length) ]] columns of the three data sets.

<figure class="widget">
<div data-widget="columnlist" data-column="hits.URL"></div>
<figcaption>Choose a column to see its tree, and to read it as sentences. Then sort by “Worst against Parquet”: long text is near the top, because Parquet compresses it with zstd and barrow does not by default. At the other end are columns that rise or repeat. The trees are those of the first row group, and the sizes are those of the whole file.</figcaption>
</figure>

**Each row group has its own tree.** `congestion_surcharge` shows why. In January, this column of the taxi data is empty or 0 in almost every trip. In February, most trips pay 2.50 dollars. So the file has row groups with `null`, with `const`, and with `sparse` for the trips that do not pay the usual amount. One choice for the whole column would be wrong for one of the two months.

## The smallest is not always taken

A file is written once and read many times. So the writer does not only ask how small a form is, but also how quickly it can be read. It multiplies each size with a weight and takes the smallest product. This is the first example again, with the estimates of the writer:

| Encoding | Estimate | Weight | Product |
|---|---|---|---|
| Whole bytes | 524,320 | 1.10 | 576,752 |
| Bit-packed | 328,632 | 1.17 | 384,499 |
| Dictionary | 166,097 | 1.24 | **205,960** |

The weights come from the time that it takes to decode, compare and add up a row group. Decimals and divisors have 1.20. Blocks of differences have 1.35, because they must be added up before a comparison. For runs and exceptions, the weight depends on how many there are. With few, it is 1.10, as for whole bytes. With a run for every second row, it is close to 2.

In other words, a slower form needs a **margin**: it must be smaller by some amount before it is taken. Bit-packing must save 6% over whole bytes, and a dictionary must save 6% over bit-packing. That is why the tree above has `raw16`. Packed with 15 bits, this list would take 117,440 bytes and not 124,512. That is 5.7% less, and so just not enough.

For text, the margin goes the other way. A dictionary of text may be up to **10% larger** than the best other form, and it is still taken. Conditions and groups can then work on codes, as the [next chapter](/report/filters/) shows, and that is worth more than a few bytes.

::: aside Tell the writer what you want
`write_table` has four options for this. `disable=["dict"]` forbids an encoding by its name, `max_depth` sets the depth, `rg_rows` the size of a row group, and `text` whether [zstd is allowed](/report/strings/#three-settings-and-their-price). You need none of them for a correct file. They help to find out what an idea is worth, and that is how the numbers below were made.
:::

## When all rows are equal

The cheapest column has the same value in every row. The writer looks for this case first:

```python
n = 131_072
table = pa.table({
    "currency": ["USD"] * n,
    "paid": pa.array([None if row % 3 == 0 else 1 for row in range(n)]),
    "comment": pa.nulls(n, pa.string()),
    "one_other": [7] * (n - 1) + [8],
})
bw.write_table(table, "equal.brw")
with bw.open("equal.brw") as f:
    for name, size in f.sizes().items():
        print(f"{name:10} {size:6,} bytes  {f.describe(name)[0]}")
```

```text
currency       48 bytes  const
paid       16,552 bytes  const
comment        16 bytes  null
one_other     120 bytes  rle[2](raw8, raw8)
```

- **All equal:** the value is stored once, and no estimate is needed.
- **One value or null:** the value is still stored once, because the place of a null [repeats the value before it](/report/numbers/#nulls-keep-their-place). What takes space is one bit for each row, which says whether it is null.
- **Only nulls:** there is no value to store at all.
- **One row is different:** then it is a normal column again, here with two runs.

This is not a rare case. [[ constant | length ]] of the [[ data.columns.hits.columns | length ]] columns in the web data have one value in each of their row groups. Together they take [[ constant | sum | n ]] bytes for [[ data.columns.hits.rows | n ]] rows.

## What each encoding is worth

To measure an encoding, write the file once more without it. The figure shows how much two files grow. One has the first million rows of ClickBench, and the other has one month of taxi trips.

<figure class="widget">
<div data-widget="leaveout" data-part="encodings"></div>
<figcaption>Growth of the file when the writer may not use one encoding. Compare the two files: only dictionaries and bit-packing matter much in both. The other two views show the depth, and the number of rows in a row group. The ClickBench file was written with <code>text="[[ data.run.text ]]"</code>.</figcaption>
</figure>

- **Dictionaries do most.** Without them, the web data grows by [[ growth(hits, "no dict") | replace("+", "") ]], and the taxi data by [[ growth(taxi, "no dict") | replace("+", "") ]].
- **An encoding can be worth nothing in one file, and a lot in another.** Without the divisor, ClickBench stays as it is ([[ growth(hits, "no scale") ]]). The taxi file changes by [[ growth(taxi, "no scale") ]], because its times are milliseconds that fall on full seconds.
- **Storing one value once saves almost nothing** ([[ growth(hits, "no const") ]]). Without it, such a column becomes `raw0`: whole bytes, but none for each row. That is nearly as small.

Be careful with a small number in this figure. It does not say that an encoding is useless. It says that **the others can replace it**. Decimals are an example ([[ growth(taxi, "no decimal") ]] for taxi). A price such as 12.35 fits them well. But a row group of the taxi data has only a few thousand different prices, so a dictionary is there to take over.

[% if hits | selectattr("variant", "equalto", "no zstd") | list %]
FSST and zstd are the best example. Without FSST, the web file changes by [[ growth(hits, "no fsst") ]]. That looks as if FSST did nothing. But this file was written with `text="[[ data.run.text ]]"`, where both were allowed. If FSST is missing, zstd compresses the text. With the present default, `text="fast"`, there is no zstd to step in, and leaving out FSST makes the file 31% larger ([report](repo:docs/REPORT.md)).
[% else %]
FSST and zstd are the best example. With `text="[[ data.run.text ]]"`, the web file changes by [[ growth(hits, "no fsst") ]] without FSST. If zstd is allowed as well, it takes over, and leaving out FSST changes almost nothing.
[% endif %]

### The size of a row group

The writer chooses for one row group at a time, so its size matters too. The last view of the figure shows it. ClickBench changes by [[ growth(hits, "rows 65,536") ]] with 65,536 rows in a row group, by [[ growth(hits, "rows 262,144") ]] with 262,144, and by [[ growth(hits, "rows 1,048,576") ]] with 1,048,576. The reason is the limit of 65,536 entries. In a large row group, the addresses have more different values than that, and the dictionary is lost. For the taxi data, the same three sizes give [[ growth(taxi, "rows 65,536") ]], [[ growth(taxi, "rows 262,144") ]] and [[ growth(taxi, "rows 1,048,576") ]]. [Chapter 2](/report/file/#why-131072-rows) explains why the default is 131,072.

## How good is the choice?

Nobody knows the smallest possible file. But you can compare the choice with other choices. For this chapter, the first four row groups of all columns of the three data sets were written again in 11 other ways: without one of the encodings, or with depth 3.

- **[[ all | length ]] choices were checked.** For [[ t.better ]] of them, one of the other ways was smaller. For [[ t.five ]], it was more than 5% smaller.
- **All together, the best of these ways would save [[ "%.2f" | format(100 * (1 - t.best / t.bytes)) ]]%.**
- **The worst case by share** is `[[ t.worst.column ]]`, with [[ t.worst.bytes | n ]] bytes and not [[ t.worst.best | n ]].
- **The worst case by size** is `[[ t.most.column ]]`: [[ t.most.bytes | n ]] bytes as `[[ t.most.tree.split("(")[0].split("[")[0].split("<")[0] ]]`, and [[ t.most.best | n ]] as `[[ t.most.best_tree.split("(")[0] ]]`.

[% if t.most.column == "tip_amount" %]
The last one shows how a wrong choice comes about. For the codes of a dictionary, the writer does not take a sample. It counts whole bits: [[ t.most.best_tree.split("[")[1].split("]")[0] | int | n ]] entries need 11. But with patches, the file needs only [[ t.most.best_tree.split("for:")[1].split("+")[0] ]]. So the estimate was too high, and the dictionary was never written.
[% endif %]

This is a mild test, because all three data sets were used while the writer was built. A test with 4,500 random columns found one that was 50% larger than the best way that was tried ([decision 34](/decisions/#n34)). And some things the writer does not do at all:

- **It does not sort.** The order of the rows often decides more than any encoding. The shop numbers took 166,056 bytes in random order, and 26,624 in the order of the sales.
- **It does not know your queries.** The weights are the same for every column, whether you filter by it or never read it. If a file is only kept, `text="small"` is the better choice.
- **It looks at each column alone.** If one column follows from another, such as a city from a postal code, both are stored.

::: takeaway In short
The writer counts what is cheap to count, samples the rest, and estimates the size of each encoding. Then it writes the best one and checks the real size. It chooses for each column in each row group, and it goes up to two levels deep. A form that is slower to read has to be clearly smaller.
:::

Every choice in this chapter had a second goal beside size: a query should be able to work on the stored form. The [next chapter](/report/filters/) is about that.
