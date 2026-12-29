// The time to fetch random rows, for barrow and five other ways: median in ms, on a logarithmic scale.
//
// The upper group keeps one file open for all calls, and the lower one opens it again for each. The times differ by a factor
// of ten thousand, so the scale is logarithmic. The length of a bar means nothing on such a scale, so each time is a dot.
// Data: data/takes.json, made by takes() in docsite/data.py from bench/takes.py.
//
// Attributes:
//   data-set    "hits" (default) or "taxi"
//   data-rows   "1" (default), "100" or "10000"

import { h, loadData, seg, stat, fmtMs, fmtN } from "./util.js";
import { hbars, table, legend } from "./charts.js";

const SETS = {
  hits: { label: "ClickBench", words: "2 million page views; three numbers and one long text, the address" },
  taxi: { label: "Taxi", words: "14.7 million trips; a time, an amount, a zone, and one short text" },
};
const COUNTS = ["1", "100", "10000"];
const OPEN = [["barrow warm", "barrow", "", "barrow"], ["vortex", "Vortex", "", "other"], ["lance", "Lance", "", "other"], ["duckdb", "DuckDB", "its own file", "duckdb"],
  ["duckdb parquet", "DuckDB", "Parquet file", "parquet"], ["parquet pyarrow", "pyarrow", "Parquet file", "parquet"]];
const NEW = [["barrow fresh", "barrow", "", "barrow"], ["vortex fresh", "Vortex", "", "other"], ["lance fresh", "Lance", "", "other"]];

export const css = `
.tk .hb-bar { background: linear-gradient(var(--rule-strong), var(--rule-strong)) center / 100% 1px no-repeat; }
.tk .hb-bar::after { content: ""; position: absolute; right: -.35rem; top: 50%; width: .7rem; height: .7rem; margin-top: -.35rem; border-radius: 50%; background: var(--c-other); }
.tk .hb-bar.barrow::after { background: var(--c-barrow); } .tk .hb-bar.duckdb::after { background: var(--c-duckdb); } .tk .hb-bar.parquet::after { background: var(--c-parquet); }
.tk .hb-label { min-width: 11rem; } .tk .hb-label span { display: inline; margin-left: .4rem; }
.tk-legend i { border-radius: 50% !important; }
@media (max-width: 40rem) { .tk .hb-label { min-width: 0; } }
`;

export default async function mount(el) {
  const data = await loadData("takes");
  const state = { set: SETS[el.dataset.set] ? el.dataset.set : "hits", rows: COUNTS.includes(el.dataset.rows) ? el.dataset.rows : "1" };
  const stage = h("div", { class: "w-stage tk" }), words = h("p", { class: "w-note", "aria-live": "polite" });
  const numbers = [stat("barrow, open file", "hot"), stat("fastest other, open file"), stat("barrow, new handle", "hot"), stat("fastest other, new handle")];

  // One scale for all states, so that a dot moves only when the time changes.
  const times = Object.values(data).flatMap((engines) => Object.values(engines).flatMap((e) => Object.values(e)));
  const low = 10 ** Math.floor(Math.log10(Math.min(...times))), high = Math.max(...times) * 1.4;
  const ticks = [];
  for (let t = low; t < high; t *= 10) ticks.push(Number(t.toPrecision(1)));
  ticks.push(high);

  const name = ([, label, sub]) => (sub ? `${label}, ${sub}` : label);
  const count = (n) => (n === "1" ? "one row" : `${fmtN(Number(n))} rows`);

  function draw() {
    const engines = data[state.set], time = ([key]) => engines[key][state.rows];
    const sorted = [OPEN, NEW].map((list) => [...list].sort((a, b) => time(a) - time(b)));
    const titles = ["One file stays open for all calls", "The file is opened for each call"];
    stage.replaceChildren(hbars({
      rows: sorted.flatMap((list, g) => list.map((e, i) => ({
        head: i ? null : titles[g], label: e[1], sub: e[2], values: [{ value: time(e), tone: e[3], text: fmtMs(time(e)) }],
        tip: `<p><b>${name(e)}</b></p>${COUNTS.map((n) => `<div>${count(n)} <b>${fmtMs(engines[e[0]][n])}</b></div>`).join("")}`,
      }))),
      base: ticks[0], log: true, ticks, format: (t) => (t === high ? "" : t === 1 || t === 100 ? `${t} ms` : String(t)), label: `Median time to fetch ${count(state.rows)}`,
    }), h("div", { class: "tk-legend" }, legend([["barrow", "barrow"], ["duckdb", "DuckDB, own file"], ["parquet", "a Parquet file"], ["other", "Vortex and Lance"]])),
    table(["Dataset", "File", "Reader", ...COUNTS.map(count)], Object.entries(SETS).flatMap(([set, { label }]) => [["open", OPEN], ["new", NEW]]
      .flatMap(([kind, list]) => list.map((e) => [label, kind, name(e), ...COUNTS.map((n) => fmtMs(data[set][e[0]][n]))])))));

    const isBarrow = (e) => e[1] === "barrow", best = sorted.map((list) => list.find((e) => !isBarrow(e)));
    [OPEN[0], best[0], NEW[0], best[1]].forEach((e, i) => numbers[i].set(fmtMs(time(e))));
    const say = (own, other, where) => {
      const ratio = time(other) / time(own);
      if (ratio > 1.1) return `${where}, barrow is the fastest, before ${name(other)}. `;
      if (ratio < 1 / 1.1) return `${where}, ${name(other)} is faster than barrow. `;
      return `${where}, barrow and ${name(other)} take about the same time. `;
    };
    words.textContent = `${count(state.rows)[0].toUpperCase()}${count(state.rows).slice(1)} from ${SETS[state.set].label} (${SETS[state.set].words}). `
      + say(OPEN[0], best[0], "With an open file") + say(NEW[0], best[1], "With a new handle for each call") + "Each step of the scale is ten times the one before.";
  }

  const control = (label, key, options) => h("span", {}, h("span", { class: "w-label" }, label), " ", seg(options, state[key], (v) => { state[key] = v; draw(); }));
  el.append(h("div", { class: "w-controls" }, control("Data", "set", Object.entries(SETS).map(([value, { label }]) => ({ value, label }))),
    control("Rows", "rows", COUNTS.map((n) => ({ value: n, label: fmtN(Number(n)) })))),
  stage, words, h("div", { class: "w-readout" }, numbers));
  draw();
}
