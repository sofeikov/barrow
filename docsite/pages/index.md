<section class="hero">
<div class="hero-grid">
<div class="hero-copy">
<p class="eyebrow">A columnar file format and query engine, explained</p>
<h1>Ask the file.<br><em>Do not decode it first.</em></h1>
<p class="lede">barrow is a file format for tables, with a small query engine. It writes the values of each column in a short form, an <em>encoding</em>, and a query can usually search this form as it is. Values are turned back last, and only if the answer needs them. All of it is small enough to read. This site explains each idea in it, and measures what the main ones are worth.</p>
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
    where=col(<span class="s">"distance"</span>) > <span class="m">10</span>,  <span class="c"># on packed bits</span>
    group_by=[<span class="s">"city"</span>],           <span class="c"># on small codes</span>
)</code></pre>
</div>
</div>
</section>

<div class="stats">
<div><b>[[ data.summary.t1.native.won ]] / [[ data.summary.t1.native.of ]]</b><span>queries faster than DuckDB on its own file, on one thread. [% if data.summary.t1.native.tied %][[ data.summary.t1.native.tied ]] are within 10%, and [% endif %][[ data.summary.t1.native.lost ]] are slower</span></div>
<div><b>[[ data.summary.t1.parquet.mean | x ]]</b><span>the speed of DuckDB on zstd Parquet, as a mean over the same queries</span></div>
<div><b>[[ data.takes.taxi["barrow warm"]["1"] | ms ]]</b><span>for one random row out of 14.7 million, with 4 of its [[ data.columns.taxi.columns | length ]] columns, from an open file that was read before</span></div>
<div><b>[[ data.code.groups.core | n ]]</b><span>lines of C beside copied inner loops and zstd, a thin Python layer, and [[ data.decisions | length ]] written decisions</span></div>
</div>

## The idea in one example

The payment types of 14.7 million taxi trips are text: `Credit card`, `Cash`, `No charge`, `Dispute`. Tables like this one are often kept in Parquet files. To count the cash trips, a plain reader of Parquet decompresses all payment types, rebuilds an array of values, and compares each one.

[% set q29 = data.queries | selectattr("name", "equalto", "adv1") | first %]
[% set payment = (data.columns.taxi.columns | selectattr("name", "equalto", "payment_type") | first) %]
barrow stores the distinct texts once, in sorted order, and gives each row a small code. For most rows one bit is enough, because nearly all trips are paid with `Cash` or `Credit card`. The rare types go on a list. That makes [[ "%.1f" | format(payment.bytes * 8 / data.columns.taxi.rows) ]] bits for a row, on average. The question "is it `Cash`?" becomes "is the code 0?". The processor answers that for many packed codes at once, and no code is turned back into text.

The same idea works for prices, times and ids. Each kind of data has an encoding that makes it small, and a filter can search most of these encodings as they are. [Chapter 1]([[ root ]]report/columns/) starts from there.

## How fast

Each bar is one query, in barrow and in DuckDB, a fast database for such questions. All files are in memory. A bar to the right means that barrow needs less time. With "zstd Parquet", DuckDB reads a compressed Parquet file. "By result" puts the losses together.

<figure class="widget">
<div data-widget="queries"></div>
<figcaption>[[ data.summary.t1.native.of ]] queries on three data sets, on an [[ data.run.machine.cpu ]]: 22 from ClickBench, a public benchmark with page views of websites, 7 on taxi data and 4 on synthetic sensor data. barrow opens its file again for each query, and compares the checksums of what it reads. DuckDB's times include planning its SQL, and barrow has no SQL to plan. The <a href="[[ root ]]report/results/">results chapter</a> has the method, more queries written to hurt barrow, and an x86-64 computer.</figcaption>
</figure>

## What stands behind the numbers

- **Compared with DuckDB, query by query.** The tests run the benchmark queries and more than 1,200 random ones in both systems, and compare the results. They also compare one thread with eight, and four of the ideas switched on with the same ideas switched off.
- **A damaged file gives an error, not a wrong answer.** Each piece of a file has a checksum, a number computed from its bytes. barrow computes it again and compares before it uses the piece. See [what that costs and what it does not catch]([[ root ]]report/trust/).
- **The losses are in the tables.** On one thread, Q29 of ClickBench, which asks for 90 sums, takes barrow [[ (q29.t1.new / q29.t1.native) | x ]] as long as DuckDB. (That was before barrow learned to [calculate less]([[ root ]]report/engine/#values-that-are-not-in-the-file). Now it takes 2.5 ms.) ClickBench files are larger than zstd Parquet with the default settings. For 4 of the 43 ClickBench queries, barrow's engine needs DuckDB to finish the work. See [what the numbers do not say]([[ root ]]report/results/).
- **The choices are written down.** The [decision log]([[ root ]]decisions/) has [[ data.decisions | length ]] entries. They give the reason, and often a measurement and the price. Choices that were later taken back are still there.

::: warning What it is not
barrow is a proof of concept, written by AI agents in a few days to find out what these ideas are worth. Do not keep your only copy of any data in it. It needs DuckDB for SQL, cannot change or delete rows, and has no list or struct columns.
:::

## Read it from the ground up

The report explains the whole system in order: what a file is, how numbers and text become small, how a filter runs on them, how groups and threads work, and how to know that the answers are right. It assumes some Python or SQL and nothing else.

<div class="cards">
<a class="card" href="[[ root ]]report/columns/"><h3>Why columns</h3><p>How a table lies on a disk, which bytes a question needs, and which work a reader of Parquet does for nothing.</p><span class="more">Chapter 1 →</span></a>
<a class="card" href="[[ root ]]report/file/"><h3>Anatomy of a file</h3><p>One real file, byte by byte, and a table of contents in which any entry is found by arithmetic.</p><span class="more">Chapter 2 →</span></a>
<a class="card" href="[[ root ]]report/numbers/"><h3>Small numbers, small text</h3><p>Seven ways to make numbers fit, and how a table of 255 symbols shrinks text without locking it up.</p><span class="more">Chapters 3 to 5 →</span></a>
<a class="card" href="[[ root ]]report/filters/"><h3>Filtering without decoding</h3><p>The idea that helps most. A condition is translated into the language of the encoding.</p><span class="more">Chapter 6 →</span></a>
<a class="card" href="[[ root ]]report/engine/"><h3>Groups, joins and threads</h3><p>Codes as array positions, sums over whole runs, and eight cores that give the same answer as one.</p><span class="more">Chapters 7 and 8 →</span></a>
<a class="card" href="[[ root ]]report/rows/"><h3>One row out of millions</h3><p>Why columnar files are bad at single rows, and what changes when the place of a value can be computed.</p><span class="more">Chapter 9 →</span></a>
<a class="card" href="[[ root ]]report/sql/"><h3>SQL without a parser</h3><p>How barrow answers a query that it cannot read, and how it lends its rows to DuckDB for the others.</p><span class="more">Chapter 10 →</span></a>
<a class="card" href="[[ root ]]report/trust/"><h3>Why believe any of this</h3><p>Checksums, a second system that checks the answers, files damaged on purpose, and the bugs that reviews found.</p><span class="more">Chapter 11 →</span></a>
<a class="card" href="[[ root ]]report/story/"><h3>How it was built</h3><p>The plan, the claims that turned out wrong, and the code as a course for you.</p><span class="more">Chapter 13 →</span></a>
</div>
