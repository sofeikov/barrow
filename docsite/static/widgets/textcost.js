// What the option `text=` costs and saves: the size of the ClickBench file with each setting, and the time of one query,
// once with a file that has just been opened and once with a file that was open before. Next to them zstd Parquet and
// DuckDB's own file. All of it is measured: data/sizes.json, and data/text.json, which bench/text.py makes. The queries
// are those that read a text column.
//
// Attributes:
//   data-query  the query to start with, by its name in data/queries.json (default "cb20")

import { h, loadData, seg, fmtMs, fmtBytes, fmtX } from "./util.js";
import { table, tooltip } from "./charts.js";

const SETTINGS = ["fast", "auto", "small"];
const ROWS = [
  { key: "fast", size: "barrow fast", tone: "barrow", label: 'text="fast"', sub: "no zstd: the default" },
  { key: "auto", size: "barrow auto", tone: "barrow", label: 'text="auto"', sub: "zstd in dictionaries" },
  { key: "small", size: "barrow small", tone: "barrow", label: 'text="small"', sub: "zstd wherever it helps" },
  { key: "parquet", size: "parquet zstd duckdb", tone: "parquet", label: "Parquet, zstd", sub: "read by DuckDB" },
  { key: "native", size: "duckdb", tone: "duckdb", label: "DuckDB's own file", sub: "read by DuckDB" },
];
const TIE = 1.1;            // within 10% counts as a tie, as everywhere on this site
const LONG = /\b(URL|Referer|OriginalURL|Title)\b|SELECT \*/;

export const css = `
.tc { display: grid; grid-template-columns: max-content repeat(3, minmax(0, 1fr)); column-gap: 1.4rem; align-items: center; }
.tc-head { font-size: .8rem; font-weight: 650; line-height: 1.3; padding-bottom: .45rem; align-self: end; }
.tc-head span { display: block; font-weight: 400; color: var(--muted); font-size: .76rem; }
.tc-label { font-size: .84rem; line-height: 1.3; padding: .32rem 0; } .tc-label.mono { font-family: var(--mono); font-size: .79rem; }
.tc-label span { display: block; font-family: var(--sans); font-size: .76rem; color: var(--muted); }
.tc-cell { display: grid; grid-template-columns: minmax(0, 1fr) 4.4rem; align-items: center; gap: .5rem; align-self: stretch; border-left: 1px solid var(--rule-strong); border-radius: 0 6px 6px 0; }
.tc-cell:hover, .tc-cell:focus-visible { background: color-mix(in srgb, var(--panel) 70%, transparent); }
.tc-cell .hb-line { width: 100%; }
.tc-value { font-size: .82rem; font-variant-numeric: tabular-nums; white-space: nowrap; }
.tc-sql { font-family: var(--mono); font-size: .76rem; line-height: 1.5; color: var(--ink-soft); background: var(--code-bg); border: 1px solid var(--rule); border-radius: 8px; padding: .5rem .7rem; margin: 0 0 1.1rem !important; overflow-wrap: anywhere; }
.tc-pick { display: flex; align-items: center; gap: .4rem; min-width: 0; max-width: 100%; } .tc-pick .w-select { flex: 0 1 auto; min-width: 0; }
@media (max-width: 40rem) {
  .tc { grid-template-columns: minmax(0, 1fr); }
  .tc-corner, .tc-label { display: none; }
  .tc-head { padding: .9rem 0 .4rem; } .tc-head span { display: inline; margin-left: .3rem; }
  .tc-cell { border-left: 0; grid-template-columns: 7.6rem minmax(0, 1fr) 4.2rem; min-height: 1.65rem; }
  .tc-panel { display: grid; }
}
.tc-name { display: none; font-size: .76rem; } .tc-name.mono { font-family: var(--mono); font-size: .72rem; }
@media (max-width: 40rem) { .tc-name { display: block; } }
`;

const plain = (sql) => sql.replaceAll("&", "&amp;").replaceAll("<", "&lt;");

export default async function mount(el) {
  const [sizes, text, queries] = await Promise.all([loadData("sizes"), loadData("text"), loadData("queries")]);
  const times = text.filter((r) => r.query && r["new fast"] !== undefined);
  const about = Object.fromEntries(queries.map((q) => [q.name, q]));
  const names = [...new Set(times.map((r) => r.query))];
  const state = { query: names.includes(el.dataset.query) ? el.dataset.query : "cb20", threads: 1 };
  const narrow = window.matchMedia("(max-width: 40rem)");

  const size = (key) => sizes.hits[ROWS.find((r) => r.key === key).size].bytes;
  const row = (query, threads) => times.find((r) => r.query === query && r.threads === threads);
  // DuckDB has one time: its files stay open in all rounds.
  const PANELS = [
    { title: "Size of the file", sub: "ClickBench, 2 million rows", value: (key) => size(key), format: fmtBytes },
    { title: "First query", sub: "the file was just opened", value: (key, r) => r[`new ${key}`] ?? r[key], format: fmtMs, time: true },
    { title: "Same query again", sub: "the file stayed open", value: (key, r) => r[`open ${key}`] ?? r[key], format: fmtMs, time: true },
  ];

  const stage = h("div", { class: "w-stage" });
  const sql = h("p", { class: "tc-sql" });
  const words = h("p", { class: "w-note", "aria-live": "polite" });
  const verdict = h("p", { class: "w-verdict", "aria-live": "polite" });
  const numbers = h("div");

  function cell(panel, item, r, most) {
    const value = panel.value(item.key, r);
    const node = h("div", { class: "tc-cell", tabindex: 0, "aria-label": `${item.label}, ${panel.title}: ${panel.format(value)}` },
      h("div", { class: `tc-name ${item.key in { fast: 1, auto: 1, small: 1 } ? "mono" : ""}`.trim() }, item.label),
      h("div", { class: "hb-line" }, h("div", { class: `hb-bar right ${item.tone}`, style: `left:0;width:${(value / most) * 100}%` })),
      h("div", { class: "tc-value" }, panel.format(value)));
    const ratio = value / panel.value("fast", r);
    tooltip(node, `<p><b>${item.label}</b></p><div>${panel.title} <b>${panel.format(value)}</b></div>`
      + (item.key === "fast" ? "" : `<div>against text="fast" <b>${fmtX(ratio)}</b></div>`));
    return node;
  }

  function draw() {
    const r = row(state.query, state.threads);
    // Both times share one scale, so that a bar of the last column can be compared with one of the column before.
    const slowest = Math.max(...PANELS.filter((p) => p.time).flatMap((p) => ROWS.map((x) => p.value(x.key, r))));
    const biggest = Math.max(...ROWS.map((x) => size(x.key)));
    const head = (p) => h("div", { class: "tc-head" }, p.title, h("span", {}, p.sub));
    const chart = h("div", { class: "tc", role: "group", "aria-label": "Size and time with each setting" });
    if (narrow.matches) {
      for (const p of PANELS) chart.append(h("div", { class: "tc-panel" }, head(p), ROWS.map((x) => cell(p, x, r, p.time ? slowest : biggest))));
    } else {
      chart.append(h("div", { class: "tc-corner" }), ...PANELS.map(head));
      for (const x of ROWS) {
        chart.append(h("div", { class: `tc-label ${SETTINGS.includes(x.key) ? "mono" : ""}`.trim() }, x.label, h("span", {}, x.sub)),
          ...PANELS.map((p) => cell(p, x, r, p.time ? slowest : biggest)));
      }
    }
    stage.replaceChildren(chart);
    sql.innerHTML = plain(about[state.query].sql);

    const smaller = (s) => `the file is ${Math.round((1 - size(s) / size("fast")) * 100)}% smaller`;
    const takes = (a, b) => (Math.abs(a / b - 1) < 0.03 ? "takes the same time" : `takes ${(a / b).toFixed(2)}x as long`);
    words.innerHTML = `Compared with <code>"fast"</code>: with <code>"small"</code> ${smaller("small")}, the first query ${takes(r["new small"], r["new fast"])}, and the same query again ${takes(r["open small"], r["open fast"])}. `
      + `With <code>"auto"</code> ${smaller("auto")}, and the first query ${takes(r["new auto"], r["new fast"])}.`;
    const lost = SETTINGS.filter((s) => r[`new ${s}`] > TIE * r.native), won = SETTINGS.filter((s) => r[`new ${s}`] * TIE < r.native), quoted = (l) => l.map((s) => `"${s}"`).join(" and ");
    verdict.className = `w-verdict ${lost.length ? "bad" : ""}`.trim();
    verdict.textContent = lost.length ? `First query against DuckDB's own file: barrow is slower with ${quoted(lost)}${won.length ? `, and faster with ${quoted(won)}` : ""}.`
      : won.length === 3 ? "First query against DuckDB's own file: barrow is faster with all three settings."
        : `First query against DuckDB's own file: ${won.length ? `barrow is faster with ${quoted(won)}, and ` : ""}within 10% with ${quoted(SETTINGS.filter((s) => !won.includes(s)))}.`;

    numbers.replaceChildren(table(["Query", "First, fast", "First, auto", "First, small", "Again, fast", "Again, auto", "Again, small", "DuckDB, own file", "DuckDB, zstd Parquet"],
      times.filter((t) => t.threads === state.threads).map((t) => [about[t.query].label, ...["new", "open"].flatMap((k) => SETTINGS.map((s) => fmtMs(t[`${k} ${s}`]))), fmtMs(t.native), fmtMs(t.parquet)]),
      `Show all queries on ${state.threads === 1 ? "1 thread" : "8 threads"} as a table`));
  }

  const option = (name) => h("option", { value: name, selected: name === state.query }, `${about[name].label}: ${about[name].what}`);
  const select = h("select", { class: "w-select", "aria-label": "Query", onchange: () => { state.query = select.value; draw(); } },
    h("optgroup", { label: "They read addresses or titles" }, names.filter((n) => LONG.test(about[n].sql)).map(option)),
    h("optgroup", { label: "They read short search phrases" }, names.filter((n) => !LONG.test(about[n].sql)).map(option)));
  el.append(
    h("div", { class: "w-controls" }, h("span", { class: "tc-pick" }, h("span", { class: "w-label" }, "Query"), select),
      h("span", {}, h("span", { class: "w-label" }, "Threads"), " ", seg([{ value: 1, label: "1" }, { value: 8, label: "8" }], 1, (v) => { state.threads = Number(v); draw(); }))),
    sql, stage, words, verdict,
    h("p", { class: "w-note" }, "The files are in memory, and each time is the fastest of several rounds. DuckDB keeps its files open in all of them, so it has one time, which stands in both columns."),
    numbers);
  narrow.addEventListener("change", draw);
  draw();
}
