// Every benchmark query: how many times faster or slower barrow is than DuckDB, on DuckDB's own file or on Parquet.
//
// A bar starts at 1x. It grows to the right where barrow needs less time, and to the left where DuckDB does. The scale is
// logarithmic, so 2x and 0.5x are equally long. Data: data/queries.json, made by queries() in docsite/data.py.
//
// Attributes:
//   data-hard="yes"   also show the 9 queries that were written to hurt barrow

import { h, loadData, seg, stat, fmtX, fmtMs } from "./util.js";
import { hbars, table, legend } from "./charts.js";

const TICKS = [0.05, 0.1, 0.2, 0.5, 1, 2, 5, 10, 20, 50, 100, 200];
const TIE = 1.1; // within 10% counts as a tie, as in the text
const DATA = { hits: "ClickBench: web analytics, 2 million rows, 105 columns", taxi: "Taxi: 14.7 million trips in New York", sensors: "Sensors: 8 million synthetic readings" };
const THEIRS = { native: "DuckDB, own file", parquet: "DuckDB, zstd Parquet" };

export const css = `
.q-tip { max-width: 20rem; }
.q-sql { font-family: var(--mono); font-size: .72rem; opacity: .8; margin: .35rem 0 0 !important; overflow-wrap: anywhere; }
`;

const geomean = (list) => Math.exp(list.reduce((sum, x) => sum + Math.log(x), 0) / list.length);
const shorten = (sql) => (sql.length > 230 ? `${sql.slice(0, 220)} …` : sql).replaceAll("&", "&amp;").replaceAll("<", "&lt;");

export default async function mount(el) {
  const all = await loadData("queries");
  const hard = el.dataset.hard === "yes";
  const state = { theirs: "native", threads: "t1", handle: "new", order: "data" };
  const stage = h("div", { class: "w-stage" });
  const words = h("p", { class: "w-note", "aria-live": "polite" });
  const won = stat("faster than DuckDB", "hot"), tied = stat("within 10%"), lost = stat("slower than DuckDB", "np"), mean = stat("geometric mean");

  function draw() {
    const ratio = (q) => q[state.threads][state.theirs] / q[state.threads][state.handle];
    const shown = all.filter((q) => hard || !q.hard);
    const regular = all.filter((q) => !q.hard);
    const ratios = shown.map(ratio);
    const low = TICKS.findLast((t) => t <= Math.min(0.5, ...ratios)) ?? TICKS[0];
    const high = TICKS.find((t) => t >= Math.max(...ratios)) ?? TICKS.at(-1);

    const groups = state.order === "size" ? [["", [...shown].sort((a, b) => ratio(b) - ratio(a))]]
      : [...Object.entries(DATA).map(([data, title]) => [title, regular.filter((q) => q.data === data)]),
        ...(hard ? [["Nine more, written to hurt barrow", all.filter((q) => q.hard)]] : [])];
    const rows = groups.flatMap(([title, list]) => list.map((q, i) => {
      const t = q[state.threads];
      return {
        head: i === 0 ? title : null, label: q.label, sub: q.what,
        values: [{ value: ratio(q), tone: ratio(q) >= 1 ? "barrow" : state.theirs === "native" ? "duckdb" : "parquet", text: fmtX(ratio(q)) }],
        tip: `<p><b>${q.label}</b>: ${q.what}</p><div>barrow, new file handle <b>${fmtMs(t.new)}</b></div><div>barrow, open file <b>${fmtMs(t.open)}</b></div>`
          + `<div>DuckDB, own file <b>${fmtMs(t.native)}</b></div><div>DuckDB, zstd Parquet <b>${fmtMs(t.parquet)}</b></div><p class="q-sql">${shorten(q.sql)}</p>`,
      };
    }));
    stage.replaceChildren(
      hbars({ rows, base: 1, log: true, ticks: TICKS.filter((t) => t >= low && t <= high), format: (t) => `${t}x`, label: "How many times faster barrow is, for each query" }),
      legend([["barrow", "barrow needs less time"], [state.theirs === "native" ? "duckdb" : "parquet", `${THEIRS[state.theirs]} needs less time`]]),
      table(["Query", "What it does", "barrow, new", "barrow, open", "DuckDB, own file", "DuckDB, Parquet"],
        shown.map((q) => { const t = q[state.threads]; return [q.label, q.what, fmtMs(t.new), fmtMs(t.open), fmtMs(t.native), fmtMs(t.parquet)]; })));

    // The counts are for the regular queries only, as everywhere in the text.
    const r = regular.map(ratio);
    const wins = r.filter((x) => x > TIE).length, losses = r.filter((x) => x < 1 / TIE).length;
    won.set(`${wins} of ${r.length}`); lost.set(String(losses)); tied.set(String(r.length - wins - losses)); mean.set(fmtX(geomean(r)));
    const threads = state.threads === "t1" ? "one thread" : "8 threads";
    const handle = state.handle === "new" ? "a new file handle for each query" : "a file that stays open, so its dictionaries are already in memory";
    words.textContent = `barrow with ${handle}, against ${THEIRS[state.theirs]}, on ${threads}: faster in ${wins} of the ${r.length} regular queries, slower in ${losses}.`
      + (hard ? " The row of numbers leaves out the nine hard queries." : "");
  }

  const control = (label, key, options) => h("span", {}, h("span", { class: "w-label" }, label), " ", seg(options, state[key], (v) => { state[key] = v; draw(); }));
  el.append(
    h("div", { class: "w-controls" },
      control("Against", "theirs", [{ value: "native", label: "DuckDB's own file" }, { value: "parquet", label: "zstd Parquet" }]),
      control("Threads", "threads", [{ value: "t1", label: "1" }, { value: "t8", label: "8" }]),
      control("File", "handle", [{ value: "new", label: "New handle" }, { value: "open", label: "Open" }]),
      control("Order", "order", [{ value: "data", label: "By data" }, { value: "size", label: "By result" }])),
    h("div", { class: "w-readout", style: "margin:0 0 1rem" }, won, tied, lost, mean),
    stage, words);
  draw();
}
