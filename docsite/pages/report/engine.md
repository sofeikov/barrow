[# Chapter 7. Numbers: data.queries, data.switches (bench/ablation.py), data.engine (docsite/record_engine.py). #]
[% set q = {} %][% for x in data.queries %][% set _ = q.update({x.name: x}) %][% endfor %]
<p class="lede">How many taxi trips were paid by card, and what was the average tip? <a href="[[ root ]]report/filters/">A filter</a> says which rows count. Now their values must be put into groups and added up. The simple way unpacks every value and looks at every text. This chapter shows how much of that work a query can leave out.</p>

## What is left after a filter

A filter ends with a **bitmap**: one bit for each row of a [row group](/report/file/), 1 if the row passes. The next part of the query reads this bitmap and nothing else of the filter.

Some questions are answered by the bitmap alone. `count(*)` is the number of ones in it. A processor counts the ones of 64 rows with a few instructions.

For all other questions, barrow needs values. It takes them in portions of up to 1,024 rows, as many as a block has. [Chapter 6](/report/filters/#decode-late) showed how it reads them: whole blocks if many rows are left, and single values if fewer than 1 row in 10 is.

Then the query updates its results: first the count for all rows of the portion, then the sum for all of them, then the next result. One kind of work at a time suits a processor better than many kinds for each row.

A function that makes one value from many rows, such as `count`, `sum`, `avg`, `min` or `max`, is an **aggregate**. The average needs no work of its own, because it is a sum divided by a count. A query that asks for `sum(tip)` and `avg(tip)` adds the tips up once.

## Sums without unpacking

Take these eight numbers:

`1013 1007 1010 1001 1015 1004 1008 1012`

A file does not store them like this. [Chapter 3](/report/numbers/) shows the usual form: the smallest value once, and for each row the small distance to it, here in 4 bits:

`1001` and `12 6 9 0 14 3 7 11`

To add the numbers up, you do not have to build them again. The smallest value is in every row, so it counts 8 times: 8 × 1001 = 8008. The distances add up to 62. The sum is 8070, and no number of the first list was ever made.

The same trick works for other forms:

| How the column is stored | How barrow finds the sum |
|---|---|
| one value for all rows | value × number of rows |
| smallest value and distances | smallest value × number of rows, plus the sum of the distances |
| runs, such as 4 times 5, 3 times 0, 2 times 7 | value × length for each run: 5×4 + 0×3 + 7×2 = 34 |
| one frequent value and a few others | frequent value × its rows, plus the others |
| values with a common divisor | divisor × the sum of the small numbers, plus the smallest value × number of rows |

The [bounds in the footer](/report/file/) help here too. Before the sum begins, they say how large the values can be. If no trip has more than 9 passengers, then 15 million trips have at most 135 million. Such a sum always fits into 64 bits, and barrow adds with 64 bits. If the bounds allow a sum that does not fit, it uses 128 bits, which are slower.

**The smallest and largest value** are even cheaper. The footer has both for each row group. Here is an example from ClickBench, a public benchmark with 43 queries on the log of a website. This site calls them Q0 to Q42. Q6 asks for the first and last date of [[ q.cb06.stats.rows_scanned | n ]] rows. barrow reads [[ q.cb06.stats.bytes_touched ]] bytes of column data for it. For texts with a [dictionary](/report/strings/), the smallest and largest code are enough, because the dictionary is sorted.

These short ways have limits. They need a row group in which **all** rows pass the filter, and a query without groups and without a join. If the filter leaves only some rows, the values must be read. If a column has nulls, its sum is made the long way. And columns of floats are always added number by number. [Chapter 8](/report/threads/#why-a-sum-of-floats-needs-an-order) shows why.

## Groups, for someone who has never seen a hash table

Now a query with groups: the number of trips and the sum of fares for each city. In Python you could write this:

```python
rows = [("San Francisco", 14.50), ("Rio de Janeiro", 8.20),
        ("San Francisco", 31.00)]
trips, fares = {}, {}
for city, fare in rows:
    trips[city] = trips.get(city, 0) + 1
    fares[city] = fares.get(city, 0) + fare
print(trips)
```

```text
{'San Francisco': 2, 'Rio de Janeiro': 1}
```

The question is how `trips[city]` finds its place. To compare the city with all cities seen so far would take very long when there are many. So Python and most databases use a **hash table**. It works in three steps:

1. A **hash function** makes a number from the text, its **hash**. The same text always gives the same number. Different texts nearly always give different ones.
2. The table is a row of numbered boxes. The hash says in which box to look. With 8 boxes, divide the hash by 8 and take the remainder.
3. If the box is free, this is a new group, and its number goes into the box. If the box is taken, compare. The same text means the group is found. Another text means that two texts want the same box, a **collision**. Then look into the next box.

The method is fast while many boxes are free. So barrow makes the table larger before more than half of the boxes are taken. Each box also keeps a part of the hash. If this part differs, the texts differ, and barrow does not need to compare them.

Still, each row costs one hash of a whole text, a jump to some place in memory, and one comparison of two texts. With 14 million rows, that is 14 million times. The next section leaves nearly all of it out.

## Groups on codes

[Chapter 4](/report/strings/) showed how barrow stores a column with repeated texts: a **dictionary** with each different text once, and for each row a small number, the **code**. In a file, the column of cities can look like this:

```text
dictionary   0 Rio de Janeiro
             1 Salt Lake City
             2 San Francisco
rows         2 0 2 1 2 0 0 2
```

A code is a small number that starts at 0. So it needs no hash table. It can be the position in an array: place 2 of the array says which group the rows with code 2 belong to. To find the group of a row is then one read from a small array.

There is one difficulty. Each row group has a dictionary of its own, with only its own texts. Code 1 means Salt Lake City in one row group, and Rio de Janeiro in the next one. So the array is good for one row group only. At the next one it starts empty. When a code appears for the first time, barrow looks its text up in the hash table, once, and writes the group into the array.

<figure class="widget">
<div data-widget="groupcodes"></div>
<figcaption>The same query done twice: with the text of each row, and with codes. Go through the rows one by one, and watch what is counted in the table. Row 9 begins a new row group: the codes change their meaning, and the array starts again. The hash here only adds up the letters, so that you can follow it, and the table has 8 boxes. The table for texts in barrow begins with 2,048.</figcaption>
</figure>

The work with text is now done once for each entry of a dictionary, and no longer once for each row. A row group has up to 131,072 rows. The column `payment_type` of the taxi data has [[ data.engine.groups.taxi2.groups ]] different values. So in each row group barrow looks up at most [[ data.engine.groups.taxi2.groups ]] texts, and all other rows need only their codes.

The gain shrinks when a dictionary has nearly as many entries as there are rows. Then most codes are new, and most texts must be looked up after all.

### Runs of the same key

If a table is sorted, the same key stands in many rows one after another. [Runs](/report/numbers/) store it once, with its length. barrow then finds the group once for each run. If the query only counts, the length of the run is the answer, and no row is touched.

ClickBench has a good example. Its rows lie sorted by a few columns, and the visits of one user stand together. One row group of the column `[[ data.engine.runs.column ]]` has [[ data.engine.runs.rows | n ]] rows, but only [[ data.engine.runs.runs | n ]] runs.

### Two keys

`GROUP BY engine, phrase` makes one group for each pair. barrow turns every key into a small number first. A number is stored as its distance to the smallest one, and a text gets the number that was found through its code. If both keys are numbers and fit into 16 bits together, the pair is a position in an array again. Example: a weekday needs 3 bits and an hour needs 5, so together they are one of 256 places. Otherwise the small numbers go into the hash table. No text is read there either: to hash two small numbers is much cheaper than to hash a text.

## When nearly every row is its own group

Sometimes there is nothing to group. Q32 of ClickBench groups by the number of a page view and the address of the visitor. That pair is different in nearly every row. The query makes [[ data.engine.groups.cb32.groups | n ]] groups from [[ data.engine.groups.cb32.rows | n ]] rows.

Such a query is hard for every engine, and the usual reason is memory. The processor has a small and very fast memory of its own, the cache. [Chapter 1](/report/columns/#how-far-away-a-byte-is) has typical times: about 1 ns for a value in the cache, and about 100 ns for one in main memory. A hash table for 2,000,000 groups has 4,194,304 boxes of 8 bytes, which is 34 MB. Each row jumps to a random place in it, and most of these places are not in the cache.

So barrow does not let a table grow that large, when it sees that the groups do not repeat:

- A thread, which is one of the workers that share a query, looks back when it has 32,768 groups. If a group has fewer than four rows on average, the table saves little work. The thread puts it aside and starts with an empty one. A table with 32,768 groups needs 0.5 MB for its boxes.
- If there were hardly any repeated keys at all, the thread stops looking for a while. It takes about 100,000 further rows of the row group as groups of their own, and then it looks again.
- Now one key can be in several of the tables that were put aside, and these groups must be joined at the end. So each table is sorted into 256 parts by the first bits of the hash. The same key always has the same hash, so it is always in the same part. At the end each part is put together alone. Of 2,000,000 groups, a part has about 8,000, and they fit into the cache.

This makes such a query bearable, not fast. On one thread Q32 takes [[ q.cb32.t1.new | ms ]] in barrow and [[ q.cb32.t1.native | ms ]] in DuckDB from its own file. Compare this with a query that has few groups. `taxi2` has [[ data.engine.groups.taxi2.rows | n ]] rows, seven times as many. It puts them into [[ data.engine.groups.taxi2.groups ]] groups, and takes only [[ q.taxi2.t1.new | ms ]] in barrow. (These files were written with `text="[[ data.run.text ]]"`, and barrow compares the checksum of all data that it reads.)

### The first ten

Most of these queries end with `ORDER BY c DESC LIMIT 10`. Nobody reads two million groups. To sort all of them for ten would be a waste. The groups are put together in parts, as above. In each part, barrow keeps the ten best groups seen so far. It compares each new group with the worst of the ten. Nearly all groups lose this one comparison and are gone. At the end, the best ten of all parts are the result.

A query of barrow can sort groups only by a result or a key. Without `order_by` and `limit`, up to 16,384 groups come out sorted by their keys, and the order of more groups is not defined.

## The first rows in an order

"Which three trips were the dearest?" There are no groups here. The question asks for rows, but only for three of them. To sort a million trips by their fare for that would again be a waste. The trick with the worst of the best helps here too, and barrow can do more with it, because it knows the smallest and the largest value of each row group.

Take three row groups, whose largest fares are 52, 310 and 95:

| Step | What barrow does | The best three so far |
|---|---|---|
| 1 | It begins where the largest fare is, in the second row group. There it takes the blocks with the largest fares first | 310, 120, **88** |
| 2 | The worst of the three is 88. So from now on, a trip must cost more than 88 to matter. The third row group may have such trips, because its largest fare is 95. barrow asks for `fare > 88` there, and finds one | 310, 120, **95** |
| 3 | Now a trip must cost 95 or more. A fare of exactly 95 would do here, because this row group comes earlier in the file, and of two equal fares the earlier one wins. But the largest fare of the first row group is 52, so barrow does not read it | 310, 120, **95** |

The last of the best rows is the **bound**. Look at step 2: the bound has become a condition like any other. So everything from [chapter 6](/report/filters/) works for it. Blocks of 1,024 rows are skipped by their own smallest and largest value, and the others are compared while they are packed. If the query has a `where` too, barrow now tests that only for the rows that are better than the bound. A long search in text then runs over a few rows and not over a million.

<figure class="widget">
<div data-widget="toprows"></div>
<figcaption>The dearest trips of a small file, one row group after the other. Each bar goes from the smallest to the largest fare of a block, and the dashed line is the bound. Click “Next row group”, and see how much is never read. Then try a larger limit, and fares that lie in the file in another order. The fares are made up, and a block has 32 rows here.</figcaption>
</figure>

At the end, barrow knows the numbers of three rows, and nothing else about them. Only now it reads the other columns, and only for these three rows ([chapter 9](/report/rows/)).

```python
import barrow as bw
import numpy as np
import pyarrow as pa
from barrow import col

rng = np.random.default_rng(4)
n = 1_000_000
trips = pa.table({
    "fare": np.round(rng.gamma(2, 6, n) + 3, 2),
    "city": rng.choice(["Lima", "Oslo", "Rome"], n),
})
bw.write_table(trips, "trips.brw")
with bw.open("trips.brw") as f:
    dear = f.top(3, col("fare").desc(), ["fare", "city"],
                 col("city") != "Rome")
for row in dear.to_pylist():
    print(row)
```

```text
{'fare': 97.29, 'city': 'Oslo'}
{'fare': 93.74, 'city': 'Oslo'}
{'fare': 91.91, 'city': 'Oslo'}
```

What about several threads? Each one looks at a row group of its own and has its own best three. When it is done with the row group, it puts them to those of the others, and takes the best bound of all for the next one. Why does the earlier one of two equal fares win? Without such a rule, the result would depend on which thread is faster ([decision 111](/decisions/#n111)).

This has a limit. Text that is not in a dictionary must be decompressed before it can be compared. A sort by such a column reads the text of all rows that pass the filter, unless the bounds of a row group rule it out.

## How many different ones?

"How many different users came from each region?" In SQL this is `count(distinct user)`. A count of rows needs one number for each group. This one needs a memory: a user who comes back must not be counted again.

So beside its groups, barrow keeps a set of pairs. A pair is the number of a group, and a value. Take these five rows, grouped by the city:

| Row | City | Group | User | Pair | New? |
|---|---|---:|---|---|---|
| 1 | Lima | 0 | ann | (0, ann) | yes |
| 2 | Oslo | 1 | bob | (1, bob) | yes |
| 3 | Lima | 0 | ann | (0, ann) | no |
| 4 | Lima | 0 | bob | (0, bob) | yes |
| 5 | Oslo | 1 | bob | (1, bob) | no |

Three pairs are left. Two of them have group 0, so Lima had two different users, and Oslo had one. The set is a hash table of its own, and a pair has 16 bytes in it. A text is a number there too, as in a key.

A hash table puts each pair at a place that is computed from its bits. That has a trap. The floats 1.0, 2.0 and 3.0 differ only in their first bits, and the last bits are all zero. A simple formula sends thousands of such numbers to the same few places, and then each search is long. It took 100 times longer in the first version. Now the formula multiplies to 128 bits and folds the two halves together, so that every bit of the value changes the place.

```python
import barrow as bw
import pyarrow as pa

visits = pa.table({
    "city": ["Lima", "Oslo", "Lima", "Lima", "Oslo"],
    "user": ["ann", "bob", "ann", "bob", "bob"],
})
bw.write_table(visits, "visits.brw")
with bw.open("visits.brw") as f:
    result = f.query([bw.count(), bw.count_distinct("user")],
                     group_by="city")
for row in result.to_pylist():
    print(row)
```

```text
{'city': 'Lima', 'count': 3, 'count_distinct_user': 2}
{'city': 'Oslo', 'count': 2, 'count_distinct_user': 1}
```

Could the counts of two threads be added at the end? No. If one thread saw ann in Lima and another one did too, 1 + 1 would be wrong. So the threads must bring their pairs together, and not their counts. There can be millions of pairs, and the same trick as above keeps them in the cache. A thread puts a large set aside, sorted into 256 parts by a hash of the city and the user. The same pair is in the same part for every thread. So each part is put together alone, and each pair that is left adds one to its group.

The pairs lie beside the groups, and not in them. The other results of the query, such as a sum of floats, are the same with and without the count. And a query may count several columns, each with a set of its own ([decision 105](/decisions/#n105)).

## Values that are not in the file

"How many trips start in each hour of the day?" The file has the start of each trip, but no column with the hour. So the hour must be calculated for each row, and then the rows are grouped by it.

barrow turns such a value into a list of small steps. A time is stored as the number of milliseconds since 1970. For the hour, two steps are enough:

| Step | 7 January 2019, 08:59 | 12 January 2019, 23:40 |
|---|---:|---:|
| take the stored number | 1,546,851,540,000 | 1,547,336,400,000 |
| divide by 3,600,000 and round down: whole hours since 1970 | 429,680 | 429,815 |
| divide by 24 and keep the rest: the hour of the day | 8 | 23 |

The steps run on 1,024 rows at a time, and each step goes through all of them before the next one begins. The result is a list of 1,024 numbers in memory. From there on, it is a column like any other: a key, or something to add up.

```python
from datetime import datetime

import barrow as bw
import pyarrow as pa
from barrow import col, when

rides = pa.table({
    "start": [datetime(2019, 1, 7, 8, 59), datetime(2019, 1, 7, 8, 5),
              datetime(2019, 1, 12, 23, 40), datetime(2019, 1, 13, 8, 30),
              datetime(2019, 1, 14, 23, 1)],
    "riders": [1, 3, 2, 6, 1],
})
bw.write_table(rides, "rides.brw")

hour = col("start").hour().alias("hour")
size = (when(col("riders") == 1, "alone").when(col("riders") <= 4, "some")
        .otherwise("many").alias("size"))
with bw.open("rides.brw") as f:
    print(f.query([bw.count(), bw.max(col("riders") * 10)], group_by=hour).to_pylist())
    print(f.query(bw.count(), group_by=size).to_pylist())
```

```text
[{'hour': 8, 'count': 3, 'max_expr': 60}, {'hour': 23, 'count': 2, 'max_expr': 20}]
[{'size': 'alone', 'count': 2}, {'size': 'many', 'count': 1}, {'size': 'some', 'count': 2}]
```

Three ideas make this fast.

**Know the result before you calculate it.** The zone maps hold the smallest and the largest value of each column. From these, barrow finds the smallest and the largest result of every step. An hour is never below 0 or above 23, so it needs 5 bits as a key, and its group is found by its number, without a hash table. The same trick saves tests. A sum of two numbers can be too large for 64 bits, and then the answer would be wrong without a word. But if both are below a million, that cannot happen, and barrow does not look for it ([decision 119](/decisions/#n119)).

**Do not divide.** A processor needs several times longer for a division than for a multiplication. But when the divisor is the same for all rows, one multiplication by a large fixed number and a shift to the right give the same result, to the last digit. Compilers do this for numbers in a program. barrow does it for the numbers in your query.

**Do not calculate what follows from something else.** `sum(x + 1)` is `sum(x)` plus the number of rows. So `x + 1` is never calculated for any row. ClickBench has a query with 90 sums of this kind: `sum(width)`, `sum(width + 1)`, and so on up to 89. barrow adds the column up once ([decision 120](/decisions/#n120)).

What about dates? A year has 365 or 366 days, and a month 28 to 31. There is a formula for it that needs no table. It lets the year begin in March, so that the odd day, 29 February, comes last and disturbs nobody. The calendar repeats after 400 years, or 146,097 days. So a test compares all of these days with the calendar of the operating system.

And errors? If one row needs a number that does not fit into 64 bits, the query stops with an error. But this holds only for rows that count. In `when(x < 100, x * x).otherwise(0)`, the product of a huge `x` is too large, and nobody asked for it. So a value that does not fit is only marked at first. `when` drops the marks of the values that it does not take ([decision 122](/decisions/#n122)).

### A comparison of two columns

Which rides had more bags than riders? The filters of [chapter 6](/report/filters/) cannot tell. They translate a constant into the encoding once, and compare it with all packed numbers. Here both sides change from row to row, and each column is packed in its own way.

But a list of small steps can do it. The last step compares two numbers, and its result is 1 or 0:

```python
taxis = pa.table({"riders": [1, 3, 2, 6, 1], "bags": [2, 3, 0, 9, None]})
bw.write_table(taxis, "taxis.brw")

with bw.open("taxis.brw") as f:
    print(f.query(bw.count(), where=col("bags") > col("riders")).to_pylist())
    print(f.scan(where=col("bags") + col("riders") >= 6).to_arrow().to_pylist())
```

```text
[{'count': 2}]
[{'riders': 3, 'bags': 3}, {'riders': 6, 'bags': 9}]
```

The fifth ride has no number of bags, so nobody knows the answer, and the row goes. From the list of ones and zeros, barrow makes a bitmap, as every other condition does. So the rest of the engine sees no difference ([decision 151](/decisions/#n151)).

Such a condition costs more than one with a constant. Both columns are unpacked, and no block falls away by its bounds. So barrow tests the conditions with constants first, and compares only in the rows that they leave.

## A join in small steps

The taxi file has only a number for the place where a trip began. The names are in a second, small table: `4 Manhattan`, `7 Queens`, `9 Queens`, and so on.

A **join** puts the two together: for each trip, find the row of the second table with the same number. The simple way searches through the second table for each trip. A join in barrow does the work in three steps:

1. Read the second table, and make a table in memory that finds a row by its key. If the keys are whole numbers close together, an array is enough: place 7 − 4 = 3 says "row 2". If not, it is a hash table.
2. Go through the trips. For each trip, take the key and look it up. A trip whose zone is not in the table is dropped.
3. If you group by the borough, the row number of the second table works like a code. The text "Queens" is looked up once for each row of the small table, not for each trip.

```python
import barrow as bw
import pyarrow as pa

trips = pa.table({
    "zone": [4, 7, 4, 9, 7, 4, 12],
    "fare": [14.5, 8.2, 31.0, 12.75, 9.4, 22.1, 6.9],
})
zones = pa.table({
    "zone_id": [4, 7, 9],
    "borough": ["Manhattan", "Queens", "Queens"],
})
bw.write_table(trips, "trips.brw")
bw.write_table(zones, "zones.brw")

with bw.open("trips.brw") as t, bw.open("zones.brw") as z:
    result = t.query([bw.count(), bw.sum("fare")],
                     group_by=[bw.dim("borough")],
                     join=bw.Join(z, on=("zone", "zone_id")))
for row in result.to_pylist():
    print(row)
```

```text
{'borough': 'Manhattan', 'count': 3, 'sum_fare': 67.6}
{'borough': 'Queens', 'count': 3, 'sum_fare': 30.35}
```

The trip from zone 12 is gone, because no zone has this number.

### A large second table

This order is bad if the second table is large too. Suppose a filter leaves 5,000 trips, and the second table has 2,000,000 rows. Then barrow would build a table for all 2,000,000 rows, only to look up 5,000.

So for a second table with at least 16,384 rows, and a filter on the first one, barrow changes the order. It runs the filter first. If the rows that are left are at most a quarter as many as the second table has, it goes through them once, and marks the hash of each key in a bitmap. Then it reads the second table, and leaves out each row whose bit is not set.

```mermaid A join with a large second table. The bitmap is small, and it keeps nearly all rows of the second table out of memory.
flowchart TB
    K["keys of the rows<br>that the filter leaves"] --> B["bitmap: one bit<br>for each hash"]
    B --> D["second table:<br>is my bit set?"]
    D -- "yes" --> T["table in memory"]
    D -- "no" --> X["left out"]
    class B hot
    class X np
    class T good
```

Two keys can have the same bit. Then a row stays that nobody needs. This costs a little time, but the result is right, because step 2 still compares the keys. The opposite never happens: a key that is needed always finds its bit set. For a join of 2,000,000 rows with 2,000,000 rows and a filter that leaves few, the time went from 32 to 8 ms ([decision 29](/decisions/#n29)).

The joined table is always the one that is kept in memory. `f.query` does not choose between the two tables, so give it the smaller one. `bw.sql` knows how many rows both have, and chooses by itself.

### More than two tables

Real data often has more than one small table. There are two shapes, and barrow treats them in different ways.

**A chain.** A trip has a zone, the zone has a borough, and a third table tells how many people live in a borough. It would be a waste to look up two tables for each trip. The borough of a zone is always the same one. So barrow joins the two small tables first. The result is a list of zones that know the people of their borough, and the trips have only one table to look at:

```python
boroughs = pa.table({
    "name": ["Manhattan", "Queens"],
    "people": [1_600_000, 2_300_000],
})
bw.write_table(boroughs, "boroughs.brw")

with bw.open("trips.brw") as t, bw.open("zones.brw") as z, bw.open("boroughs.brw") as b:
    borough = bw.Join(b, on=("borough", "name"))
    zone = bw.Join(z, on=("zone", "zone_id"), join=borough)
    print(t.query(bw.count(), group_by=borough["people"], join=zone).to_pylist())
```

```text
[{'people': 1600000, 'count': 3}, {'people': 2300000, 'count': 3}]
```

**A star.** A shop has a table of order lines, and each line has the number of a part, a supplier, a customer and a day. A typical question is: how much of the parts in category 12 did suppliers in America sell in each year? Three tables are joined, and most of their work is to say *no*. Of 1,000 order lines, 40 have a part in this category, and 8 of these come from America.

So barrow does not see such a table as something to look up, but as a **filter**, like `quantity < 25`. It makes one bit for each key: 1 for a part in category 12, and 0 for the others. The bits of 200,000 parts have 25 KB, and this fits into the fastest memory of the processor. For a key that is a text, the test is a look into the hash table. The table that leaves the fewest rows goes first. Only for the 8 lines that are left does barrow read the price and look up the year.

```mermaid A star of tables. Each filter reads only the blocks in which the one before has left something.
flowchart LR
    A["1,000<br>order lines"] --> P["parts:<br>is my bit set?"]
    P -- "40" --> S["suppliers:<br>is my bit set?"]
    S -- "8" --> D["days:<br>look up the year"]
    D --> G["add up<br>by year"]
    class P hot
    class S hot
    class G good
```

This idea made the 13 queries of a well-known test for such tables 1.7 times as fast as before ([decision 141](/decisions/#n141)). [Chapter 12](/report/results/#joins-of-several-tables) has the times.

**The groups of another query.** A joined table does not need a file. `bw.in_memory` makes one from the result of a query, so the next query can join with the groups of the last one. SQL does this [for queries inside of queries](/report/sql/#queries-inside-of-queries).

**A condition inside of a sum.** How much of the fares comes from Queens? `sum(case when borough = 'Queens' then fare end)` gives the answer, and here the condition is about a zone and not about a trip. The answer is the same for all trips of one zone. So barrow tests each of the 265 zones once, when it reads them, and writes a 1 or a 0 beside it. For the 15 million trips, this number is one more column of the zones ([decision 149](/decisions/#n149)).

### A join on several columns

A price list has one price for each part *and* each supplier. To find the price of an order line, two columns must be equal. Looking for the part first would give several rows, one for each of its suppliers.

barrow makes one number out of both. Say that the parts are numbered from 1 to 200,000, and the suppliers from 1 to 10,000. Then the key is

```text
(part - 1) * 10,000 + (supplier - 1)
```

Two rows have the same key only when the part and the supplier are the same. The smallest and the largest number of each column are in the footer, so barrow knows in advance that the largest key is below 2,000,000,000. There is room for keys of up to 62 bits. From here on, it is a join like any other ([decision 153](/decisions/#n153)).

A text has no such number. Take a year and a name, with 50,000 names in ten years. The first version of barrow joined on the year, and compared the name for each match. So each row met the 5,000 names of its year. For a million rows, this took 2.7 seconds.

Now barrow makes a **hash** of both: a number of 64 bits that is calculated from the year and the name, and that looks random. The same year and name always give the same hash. Two different pairs almost never do. So each row meets only the rows that it is looking for, and the same query takes 4 milliseconds ([decision 155](/decisions/#n155)). "Almost never" is not enough for a right answer, though. So barrow still compares the year and the name of each match ([decision 154](/decisions/#n154)).

The `where` of a query may use columns of all tables, such as `fare > limit_of_zone`. It is cut into parts at each "and", and every part runs as early as possible. What one table can decide alone, it decides before the join. Only what needs two tables waits until the rows are together ([decision 152](/decisions/#n152)).

### Rows without a match

What happens to a trip whose zone is not in the list? There are several good answers, and each one is a kind of join:

| `how` | A trip with a match | A trip without one | Example of a question |
|---|---|---|---|
| `"inner"` | stays, once for each match | goes | trips for each borough |
| `"left"` | stays, once for each match | stays, with nulls for the columns of the zone | the same, and how many trips have no borough? |
| `"semi"` | stays, once | goes | trips that begin in one of these zones |
| `"anti"` | goes | stays | trips whose zone nobody knows |

There is a fifth kind, `"not in"`. It is `anti` with the strange rule of SQL for nulls. In SQL, `5 not in (1, 2, null)` is not true, because the null stands for an unknown number, and that might be 5. So a single null in the second table removes every row. barrow has both kinds, because you probably want `anti`, and SQL asks for the other one ([decision 143](/decisions/#n143)).

What a join cannot do: at least one pair of columns must be equal, so there is no join on `a.x < b.y` alone. There is no full join, which would also keep the zones without a trip. And a left join on several columns takes no text. DuckDB does all of these [in SQL](/report/sql/).

## The same answer as a database

A fast answer that differs from other engines is worth little. Most differences hide in the small print: empty values, numbers that are not numbers, and sums that are too large. These rules hold in barrow:

| Case | What barrow does |
|---|---|
| an empty value (null) | `count(*)` counts the row. All other aggregates skip it. As a key, null is one group. No comparison is true for it |
| no row at all | `count` is 0, and `sum`, `avg`, `min` and `max` are null |
| NaN, the float for "not a number" | in groups, `max` and sorting: one group, larger than all numbers. In a filter: only `!=` is true for it ([16](/decisions/#n16), [17](/decisions/#n17)) |
| 0.0 and −0.0 | the same number, so one group |
| a sum of whole numbers above $2^{63} - 1$ | an error, and not a wrong number ([19](/decisions/#n19)) |
| groups with the same result | they go by their keys, and null is last ([18](/decisions/#n18)) |
| `n > 2.5` for whole numbers | means `n >= 3` ([20](/decisions/#n20)) |

You can try most of them on five rows:

```python
import math
import barrow as bw
import pyarrow as pa
from barrow import col

table = pa.table({
    "city": ["Lima", "Oslo", None, "Oslo", "Lima"],
    "x": [1.0, math.nan, -0.0, 0.0, None],
    "n": [2**62, 2**62, 1, None, 5],
})
bw.write_table(table, "small.brw")

with bw.open("small.brw") as f:
    counts = [bw.count(), bw.count("x"), bw.max("x"), bw.avg("n")]
    print(f.query(counts).to_pylist())
    print(f.query(bw.count(), group_by="x")["x"].to_pylist())
    for row in f.query(bw.count(), group_by="city", order_by=0).to_pylist():
        print(row)
    print(f.query(bw.count(), col("x") > 0.5).to_pylist())
    try:
        f.query(bw.sum("n"))
    except bw.BarrowError as error:
        print(error)
```

```text
[{'count': 5, 'count_x': 4, 'max_x': nan, 'avg_n': 2.305843009213694e+18}]
[0.0, 1.0, nan, None]
{'city': None, 'count': 1}
{'city': 'Lima', 'count': 2}
{'city': 'Oslo', 'count': 2}
[{'count': 1}]
the sum of column 'n' does not fit into int64
```

DuckDB agrees with most of this, but not with all. For the last filter it counts 2 rows, because there NaN is larger than 0.5. For the last sum it returns a number with 128 bits. barrow does that too, but only for decimals. Both choices can be defended. They are written down, and tests compare the results of barrow with those of DuckDB.

## What a query cannot say

The query language of barrow is small. It has filters with "and", "or" and "not", the aggregates, values that are calculated for each row, joins, and an order of the groups with a limit. For rows, there is `f.top`. There is no `HAVING`, no `OFFSET` for groups, no join with the groups of another query, and no regular expression.

For all of these, there is [SQL](/report/sql/). `bw.sql` lets barrow do what it can of a query, and DuckDB does the rest.

## What each idea is worth

Four ideas of this chapter and the last one can be switched off, one by one, in a query. So you can measure how much longer the query takes without each of them. For the groups on codes, this is the switch `dict_group=False`:

<figure class="widget">
<div data-widget="switches" data-idea="dict_group"></div>
<figcaption>Each bar shows how many times longer a query takes when one idea is off, and all others stay on. Choose the idea at the top. The scale is the same for all four. Point at a bar to see the query in SQL. Measured on an [[ data.run.machine.cpu ]] with one thread, a file that stays open, and no comparison of checksums.</figcaption>
</figure>

Without groups on codes, [[ data.switches | selectattr('dict_group', 'gt', 1.1) | list | length ]] of [[ data.switches | length ]] queries take more than 10% longer. There are four reasons why the others do not. Some have no groups. Some have large numbers as keys, and these go into the hash table in any case (Q30 to Q32). Some take their key from a joined table, where the row number is used with the switch off as well (taxi7). And in some, the filter leaves so few rows that there is little to group (Q7 and Q21). The other three ideas look alike: **no idea helps all queries. Each one helps some, and a few of them very much.**

Two more things to know when you read the figure. **Zone maps** are the bounds in the footer. With them, Q6 reads no data at all, so any reading takes many times as long, and Q6 has the largest bar. And a switch does not remove all traces of an idea: without zone maps, the bounds of the blocks inside of a row group are still used ([decision 26](/decisions/#n26)).

::: takeaway What to remember
- A sum can be made from the packed form: smallest value times rows, or value times length of a run.
- A dictionary code is a position in an array. Text is looked up once for each entry of a dictionary, not for each row.
- Many different groups are slow, because their table does not fit into the cache. barrow then works in small parts.
- A join looks up each row of the large table in a small one that is kept in memory. A small table that few rows match works as a filter.
- Null, NaN, −0.0 and overflow have written rules. What the language cannot say, DuckDB can.
:::

All of this was the work of one thread. The next chapter shares it between eight: [Eight cores, one answer](/report/threads/).
