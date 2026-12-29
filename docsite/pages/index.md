<section class="hero">
<div class="hero-grid">
<div class="hero-copy">
<p class="eyebrow">A columnar file format and query engine, explained</p>
<h1>Ask the file.<br><em>Do not decode it first.</em></h1>
<p class="lede">barrow stores a table column by column, in encodings that a processor can search as they are. Filters run on packed integers, groups run on dictionary codes, and most values are never turned back into values. It is small enough to read, and every idea in it is explained and measured on this site.</p>
<div class="cta">
<a class="btn primary" href="[[ root ]]start/">Get started</a>
<a class="btn" href="[[ root ]]report/">Read how it works</a>
<a class="btn ghost" href="#how-fast">See benchmarks ↓</a>
</div>
</div>
<div class="hero-card">
<div class="hero-install"><span class="prompt" aria-hidden="true">$</span><code>git clone [[ site.repo ]]<br>make -C barrow -j8</code><button class="copy-cmd" type="button" data-copy="git clone [[ site.repo ]] && make -C barrow -j8" aria-label="Copy the build commands">Copy</button></div>
<pre class="code"><code><span class="kn">import</span> barrow <span class="k">as</span> bw
<span class="kn">from</span> barrow <span class="kn">import</span> col
<span></span>
bw.write_table(trips, <span class="s">"trips.brw"</span>)
f = bw.open(<span class="s">"trips.brw"</span>)
<span></span>
f.query(
    select=[bw.count(), bw.avg(<span class="s">"fare"</span>)],
    where=col(<span class="s">"distance"</span>) > <span class="m">10</span>,  <span class="c"># packed bits</span>
    group_by=[<span class="s">"city"</span>],       <span class="c"># small codes</span>
)</code></pre>
</div>
</div>
</section>

<div class="stats">
<div><b>[[ data.summary.t1.native.won ]] / [[ data.summary.t1.native.of ]]</b><span>queries faster than DuckDB on its own file, on one thread. [[ data.summary.t1.native.lost ]] are slower</span></div>
<div><b>[[ data.summary.t1.parquet.mean | x ]]</b><span>the speed of DuckDB on zstd Parquet, as a mean over the same queries</span></div>
<div><b>[[ data.takes.taxi["barrow warm"]["1"] | ms ]]</b><span>for one random row out of 14.7 million, from an open file</span></div>
<div><b>~13,000</b><span>lines of C, a thin Python layer, and [[ data.decisions | length ]] written decisions</span></div>
</div>

## The idea in one example

A column of 14.7 million payment types is text: `Credit card`, `Cash`, `No charge`, `Dispute`. Most systems store it compressed. To count the cash trips they decompress it, rebuild an array of values, and compare each one.

[% set payment = (data.columns.taxi.columns | selectattr("name", "equalto", "payment_type") | first) %]
barrow stores the distinct texts once, in sorted order, and gives each row a small code. Here a row takes [[ "%.1f" | format(payment.bytes * 8 / data.columns.taxi.rows) ]] bits on average. The question "is it `Cash`?" becomes "is the code 0?". The processor answers that for many packed codes at once, without unpacking a single word. Only the answer leaves the file.

The same holds for prices, times and ids. Each kind of data has an encoding that makes it small, and each encoding keeps it searchable. [Chapter 1]([[ root ]]report/columns/) starts from there.

## How fast

Each bar is one query, in barrow and in DuckDB, with the files in memory. A bar to the right means that barrow needs less time. Try "zstd Parquet" to compare with the format that most people use, and "By result" to see the losses together.

<figure class="widget">
<div data-widget="queries"></div>
<figcaption>[[ data.summary.t1.native.of ]] queries on three data sets, on an [[ data.run.machine.cpu ]]: 22 from ClickBench, 7 on taxi data and 4 on synthetic sensor data. barrow compares the checksums of what it reads. DuckDB's times include planning its SQL, and barrow has no SQL to plan. The <a href="[[ root ]]report/results/">results chapter</a> has the method, more queries written to hurt barrow, and an x86-64 computer.</figcaption>
</figure>

## What stands behind the numbers

- **Compared with DuckDB, query by query.** The tests run the benchmark queries and more than 1,200 random ones in both systems, and compare the results. They also compare one thread with eight, and each idea switched on with the same idea switched off.
- **A damaged file gives an error, not a wrong answer.** Each piece of a file has a checksum, and barrow compares it before it uses the piece. See [what that costs and what it does not catch]([[ root ]]report/trust/).
- **The losses are in the tables.** ClickBench Q29 is several times slower than in DuckDB. ClickBench files are larger than zstd Parquet with the default settings. barrow's own query function cannot express 17 of the 43 ClickBench queries at all. See [what the numbers do not say]([[ root ]]report/results/).
- **Every choice is written down.** The [decision log]([[ root ]]decisions/) has [[ data.decisions | length ]] entries with the reason, the measurement and the price of each, also of those that were later taken back.

::: warning What it is not
barrow is a proof of concept, written by AI agents in a few days to find out what these ideas are worth. Do not keep your only copy of any data in it. It has no SQL of its own, one join in a query, and no decimal, list or struct columns.
:::

## Read it from the ground up

The report explains the whole system in order: what a file is, how numbers and text become small, how a filter runs on them, how groups and threads work, and how to know that the answers are right. It assumes some Python or SQL and nothing else.

<div class="cards">
<a class="card" href="[[ root ]]report/columns/"><h3>Why columns</h3><p>How a table lies on a disk, which bytes a question needs, and which work a reader of Parquet does for nothing.</p><span class="more">Chapter 1 →</span></a>
<a class="card" href="[[ root ]]report/file/"><h3>Anatomy of a file</h3><p>One real file, byte by byte, and a footer that is found by arithmetic instead of parsing.</p><span class="more">Chapter 2 →</span></a>
<a class="card" href="[[ root ]]report/numbers/"><h3>Small numbers, small text</h3><p>Seven ways to make numbers fit, and how a table of 255 symbols shrinks text without locking it up.</p><span class="more">Chapters 3 to 5 →</span></a>
<a class="card" href="[[ root ]]report/filters/"><h3>Filtering without decoding</h3><p>The idea that helps most. A condition is translated into the language of the encoding.</p><span class="more">Chapter 6 →</span></a>
<a class="card" href="[[ root ]]report/engine/"><h3>Groups, joins and threads</h3><p>Codes as array positions, sums over whole runs, and eight cores that give the same answer as one.</p><span class="more">Chapters 7 and 8 →</span></a>
<a class="card" href="[[ root ]]report/rows/"><h3>One row out of millions</h3><p>Why columnar files are bad at single rows, and what changes when nothing needs decompressing.</p><span class="more">Chapter 9 →</span></a>
<a class="card" href="[[ root ]]report/sql/"><h3>SQL through DuckDB</h3><p>Any SQL over a barrow file, with the filters handed over to the encoded data. Where it is fast and where it is not.</p><span class="more">Chapter 10 →</span></a>
<a class="card" href="[[ root ]]report/trust/"><h3>Why believe any of this</h3><p>Checksums, an oracle, flipped bits in every region, and the bugs that reviews found.</p><span class="more">Chapter 11 →</span></a>
<a class="card" href="[[ root ]]report/story/"><h3>How it was built</h3><p>The plan, the claims that turned out wrong, and the code as a course for you.</p><span class="more">Chapter 13 →</span></a>
</div>
