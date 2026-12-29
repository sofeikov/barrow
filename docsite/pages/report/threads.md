[# Chapter 8. Numbers: data.queries, data.engine (docsite/record_engine.py), and the tables of decision 70. #]
[% set q = {} %][% for x in data.queries %][% set _ = q.update({x.name: x}) %][% endfor %]
[% macro total(threads, how) %][[ data.queries | map(attribute=threads ~ '.' ~ how) | sum | ms ]][% endmacro %]
[% macro gain(how) %][[ ((data.queries | map(attribute='t1.' ~ how) | sum) / (data.queries | map(attribute='t8.' ~ how) | sum)) | x ]][% endmacro %]
<p class="lede">Many laptops have eight cores or more, and each one can work on its own. So a query should take an eighth of the time. It does not. This chapter shows how barrow shares the work, what stops it from being eight times as fast, and why the answer is still the same to the last digit.</p>

## Cores and threads

A **core** is a part of a processor that runs a program on its own. The Apple M1 Pro of most measurements here has ten: eight fast ones, which Apple calls performance cores, and two slow ones that save power.

A **thread** is one line of work inside of a program. The operating system puts threads on cores. With one thread, a program uses one core, and all others have nothing to do. To use eight cores, the program must cut its work into parts and give them to eight threads.

Two questions decide if this goes well. Are the parts about the same size? And how much work cannot be cut at all?

## Row groups are the units of work

A barrow file is already cut into parts: [row groups](/report/file/) of up to 131,072 rows. Each one can be read without the others. So a query makes a list of the row groups that it needs, and each thread takes the next one from the list. When it is done, it takes another one. No thread gets a fixed share, so a slow one simply takes fewer.

The order of the list matters. Take five row groups that need 1, 1, 1, 1 and 4 ms, and two threads:

- In this order, both threads first do the small ones. After 2 ms, only the large one is left. One thread works on it for 4 ms, and the other one waits. The query takes 6 ms.
- With the large one first, one thread works on it for 4 ms. In this time, the other one does the four small ones. The query takes 4 ms.

So barrow begins with the largest row group ([decision 25](/decisions/#n25)). It cannot know the time in advance. But it knows how many bytes the needed columns have in each row group, and takes the one with the most bytes first.

## One large row group

Order alone does not solve the problem. If one row group is a third of all work, then the query needs at least a third of the time of one thread, with any number of threads. This is not rare. The ClickBench file has 16 row groups, and all but the last one have the same number of rows. Still, the page addresses take [[ data.engine.row_groups.url_bytes[:-1] | min | mb ]] in one of these and [[ data.engine.row_groups.url_bytes | max | mb ]] in another. A filter can make it worse. Q36 leaves rows in only [[ data.engine.row_groups.cb36_rows | select | list | length ]] of the 16.

So a thread without a row group helps with the row group of another one:

1. The thread that took the row group is its **owner**. It opens the columns, checks them, and runs the filter. It does this alone, but others help with two slow things: a search in texts ([decision 72](/decisions/#n72)), and the unpacking of texts that are stored with zstd ([decision 43](/decisions/#n43)).
2. The rows that are left are cut into **pieces** of 16 blocks. A full row group of 128 blocks has 8 of them. If the filter leaves less than a tenth of the rows, a piece is 2,048 of these rows.
3. The owner works on the first piece and measures the time. If the rest would take less than 0.1 ms, it does it alone. To wake another thread for very little work costs more than it brings. The exact limit matters little: with all limits from 0.03 to 0.4 ms, the queries took about the same time ([decision 73](/decisions/#n73)).
4. If more is left, other threads may take pieces, but only those that find no whole row group any more. Whole row groups go first, because help costs extra work.

<figure class="widget">
<div data-widget="schedule"></div>
<figcaption>Each lane is a thread, and each block is a piece of work. A number says which row group it belongs to. Switch the helpers on, and see how the long lane is cut into pieces for all. Then try “Alike” with 24 row groups: there, helpers bring nothing. The rules are those of barrow, but the times are a model. All work together is 16 ms. That a quarter of each row group belongs to its owner alone is an assumption: in a real query, this share depends on the columns and the filter. The first sizes are those of the column with the page addresses in the ClickBench file.</figcaption>
</figure>

This is what the helpers, and a few smaller changes made with them, brought in real queries. All times are for 8 threads and a file that stays open. They are from an earlier run than the numbers below, and the names with "adv" are harder queries made for this project ([decision 70](/decisions/#n70)):

| Query | Before | After |
|---|---:|---:|
| Q20, search for a word in addresses | 7.6 ms | 2.6 ms |
| Q38, addresses of one site | 4.0 ms | 2.0 ms |
| adv7, search in long texts | 9.2 ms | 2.9 ms |
| adv8, smallest and largest texts | 13.7 ms | 4.0 ms |
| all 42 queries | 179 ms | 136 ms |

The gain is not everywhere. The queries on the taxi and sensor files take as long as before: they have many row groups of the same size, so the threads hardly waited. If the rows of all files are in random order, their row groups are alike too, and the 42 queries gain only 2%. And Q32, where nearly every row is a group of its own, takes about 2% longer.

## Each thread has its own groups

Suppose eight threads count trips for each city, and all write into one [hash table](/report/engine/#groups-for-someone-who-has-never-seen-a-hash-table). Two threads could change the same number at the same time, and one of the changes would be lost. A **lock** prevents this: only the thread that holds it may write. But then the threads wait for each other at each row.

So in barrow each thread has a table and sums of its own. No thread looks at the table of another one while rows are read. At the end the tables are put together, which is called a **merge**. "Lima: 3 trips" and "Lima: 5 trips" become "Lima: 8 trips".

With few groups, this is quick. With many groups, it is real work, because each group may be in up to eight tables. Then the merge itself is shared. The groups are sorted into 256 parts by the first bits of their hash. The same key is in the same part in each table. So different threads can merge different parts, and they never meet.

Many groups also make help more expensive. A thread that joins late has an empty table. It must look up all keys that the owner knows already. How much does that cost? For a query with groups, the owner does two pieces alone. In the first one, it has to look up every key that appears. In the second one, most are known, so it takes less time. The difference is the price that each new helper has to pay. A thread may join only if the work left for each thread is more than four times this price ([decision 77](/decisions/#n77)).

## Why a sum of floats needs an order

One thing must not happen: that the answer depends on the number of threads. For whole numbers this is easy. 3 + 5 + 2 is 10 in any order. For floats it is not true:

```python
print(0.1 + 0.2 + 0.3)
print(0.1 + (0.2 + 0.3))
```

```text
0.6000000000000001
0.6
```

A float has room for about 16 digits. After each addition, the result is rounded to the nearest number that fits. Another order means other results on the way, other roundings, and sometimes another last digit. Threads are exactly this: each one adds up a part, and then the parts are added.

<figure class="widget">
<div data-widget="floats"></div>
<figcaption>Six fares in a row. A click on a plus sign cuts the row there, as if each part were added up by another thread. The marked digits are those that the cut has changed. Try to find all different sums.</figcaption>
</figure>

If each thread adds the rows that it happens to get, the cuts are at another place in each run. barrow avoids this with two rules ([decision 71](/decisions/#n71)):

- One thread adds a whole row group, always in the same pattern. Helpers may not take part.
- Each row group keeps a sum of its own. At the end these sums are added in the order of the file, no matter who was ready first.

So the cuts are always at the borders of the row groups. Here is the total price of [[ data.engine.sums.rows | n ]] taxi trips, added up with different numbers of threads. The exact sum is [[ data.engine.sums.exact ]].

| Threads | barrow | DuckDB |
|---|---|---|
| 1 | `[[ (data.engine.sums.barrow | selectattr('threads', 'equalto', 1) | first).sum ]]` | `[[ (data.engine.sums.duckdb | selectattr('threads', 'equalto', 1) | first).sum ]]` |
| 2 | `[[ (data.engine.sums.barrow | selectattr('threads', 'equalto', 2) | first).sum ]]` | `[[ (data.engine.sums.duckdb | selectattr('threads', 'equalto', 2) | first).sum ]]` |
| 8 | `[[ (data.engine.sums.barrow | selectattr('threads', 'equalto', 8) | first).sum ]]` | `[[ (data.engine.sums.duckdb | selectattr('threads', 'equalto', 8) | first).sum ]]` |

None of these sums is wrong. Each is the exact value with an error of less than one part in a billion. DuckDB takes the freedom to add in any order, and with several threads the last digits can change from run to run. barrow gives the same digits each time. That makes it easy to compare two runs and to find a real mistake.

The rule has a price. A query that sums floats works as in the figure above with helpers off. So does a sum like `sum(n + 1)`, because barrow does all arithmetic between columns and numbers in floats, even if they are whole. In a file with few and uneven row groups, threads wait. One more kind of work is not cut into pieces: groups that are found [by runs](/report/engine/#runs-of-the-same-key). That was tried, and it brought nothing ([decision 71](/decisions/#n71)).

## Waking a thread costs time

barrow makes its threads once and keeps them. Between two queries they sleep. To wake one takes a moment, and at the end the query must wait until all of them are done. For a query of 50 ms this is nothing. For a query of 0.1 ms it is a lot.

So a query wakes only as many threads as it has row groups to share ([decision 43](/decisions/#n43)). But it counts row groups, and not the work in them. Q6 needs only the footer, and there is nothing to share. It takes [[ q.cb06.t1.new | ms ]] with one thread and [[ q.cb06.t8.new | ms ]] with eight. If you run many tiny queries, ask for one thread: `f.query(..., threads=1)`.

### Fast and slow cores

Without `threads`, barrow takes one thread for each performance core on a Mac, so 8 on the M1 Pro and not 10. With 10, two threads would run on slow cores. If one of them took a large row group near the end, the others would wait for the part that only its owner does. Whether 10 threads are slower was not measured. On other systems barrow takes all processors that the system reports, up to 64. Some of them can be slow cores too, or the second half of a core that runs two threads.

### A copy of a program

Python can start more processes with `fork`: the system copies the running program. The copy has all of its memory, but only one of its threads. If another thread was holding a lock at that moment, the lock stays closed in the copy for ever. A test with an early version showed it: 8 of 9 copies hung. Now a copy starts with open locks and without threads, and makes its own when it needs them ([decision 48](/decisions/#n48)).

## How far it scales

All of this together, for the 42 queries of the benchmark, on [[ data.run.machine.cpu ]]. (The files were written with `text="[[ data.run.text ]]"`, and barrow compares checksums.)

| All queries, one after the other | 1 thread | 8 threads | Gain |
|---|---:|---:|---:|
| barrow, file opened for each query | [[ total('t1', 'new') ]] | [[ total('t8', 'new') ]] | [[ gain('new') ]] |
| barrow, file stays open | [[ total('t1', 'open') ]] | [[ total('t8', 'open') ]] | [[ gain('open') ]] |
| DuckDB, own file | [[ total('t1', 'native') ]] | [[ total('t8', 'native') ]] | [[ gain('native') ]] |
| DuckDB, Parquet | [[ total('t1', 'parquet') ]] | [[ total('t8', 'parquet') ]] | [[ gain('parquet') ]] |

<figure class="widget">
<div data-widget="scaling"></div>
<figcaption>Each dot is a query. To the right: its time on one thread. Up: how many times faster it is with eight. Long queries mostly gain more than short ones, and the shortest gain nothing. Point at a dot to see the same query in both engines, or use the arrow keys.</figcaption>
</figure>

Why not eight times? Take a query of which 5% cannot be shared. With eight threads, the other 95% take an eighth of their time. The query then takes 0.05 + 0.95 / 8 = 0.17 of the time, so it is 5.9 times as fast. A small part that is done alone costs a lot. The 5% stay, even with a thousand threads, so this query can never be more than 20 times as fast. This rule is known as **Amdahl's law**.

In barrow, these parts are done alone, or not shared well:

- The start: to open the file, to read the footer, and to make a plan for the query.
- The part of each row group that only its owner does. The last row groups to finish leave threads without work.
- With many groups: the merge, and the first look at each key, which every thread has to do for its own table.
- With a join: to build the table in memory that finds the rows of the second one. Threads share the reading of the second table, but one of them builds this table.
- The end: to put the result together. Only large results are written by several threads.

One more limit is not in the program. All cores read from the same memory, and it can deliver only so many bytes in a second. When eight cores read at once, each may get less than one core alone. This is a known limit of such computers. Its share in these numbers was not measured.

::: takeaway What to remember
- A thread takes one row group after another, the largest first. When none is left, it helps with pieces of the row groups of others.
- Each thread has its own groups and sums. They are put together at the end, in parts that several threads can merge at once.
- Sums of floats depend on the order of the additions. barrow fixes the order, so the result is the same to the last digit for any number of threads.
- Eight threads make long queries several times as fast, but not eight times. The shortest queries are better off with one.
:::

So far, every query has read many rows and returned few. The next chapter does the opposite: [One row out of millions](/report/rows/).
