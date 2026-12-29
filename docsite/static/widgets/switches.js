// What each idea of the engine is worth: how many times longer each query takes when one idea is switched off.
//
// `File.query` has a switch for each of four ideas (see BRW_Q_NO_* in include/barrow.h). bench/ablation.py runs every query
// with all of them on, and then with one off: one thread, and a file that stays open. A bar is the ratio of the two times.
// Queries within 10% are not drawn, because runs differ by that much. The scale is logarithmic and the same for all
// four ideas, so the pictures can be compared. Data: data/switches.json, and data/queries.json for the SQL.
//
// Attributes:
//   data-idea  "dict_group" (default), "pushdown", "late" or "zonemap": the idea that is shown first

import { h, loadData, seg, button, stat, fmtX, fmtMs } from "./util.js";
import { hbars, table } from "./charts.js";

const NOISE = 1.1;
const TICKS = [1, 2, 4, 8, 16, 32, 64, 128, 256];
const IDEAS = {
  pushdown: { label: "Filters on encoded data", off: "The switch <code>pushdown=False</code> decodes a column and then compares plain values." },
  dict_group: { label: "Groups on codes", off: "The switch <code>dict_group=False</code> turns every key back into its value and uses the hash table. It also turns off groups over runs, and small numbers as places in an array. Keys of a joined table do not change." },
  late: { label: "Read values late", off: "The switch <code>late=False</code> decodes the columns that are needed after the filter before it runs, with all of their rows, and not only those that pass. It changes nothing in a query without a filter." },
  zonemap: { label: "Zone maps", off: "The switch <code>zonemap=False</code> ignores the bounds in the footer, so it reads all row groups, also for a smallest or largest value. The bounds of the blocks inside of a row group are still used." },
};

export const css = `
.swt-tip-sql { font-family: var(--mono); font-size: .72rem; opacity: .8; margin: .35rem 0 0 !important; overflow-wrap: anywhere; }
.swt-axis { font-size: .8rem; font-weight: 650; text-wrap: balance; margin: 0 0 .3rem !important; }
@media (min-width: 46.01rem) { .swt .hb { grid-template-columns: 17rem minmax(8rem, 1fr) max-content; } }
@media (max-width: 46rem) {
  .swt .w-seg { display: grid; grid-template-columns: 1fr 1fr; width: 100%; }
  .swt .w-seg button:nth-child(2) { border-right: 0; }
  .swt .w-seg button:nth-child(-n+2) { border-bottom: 1px solid var(--rule-strong); }
}
`;

const shorten = (sql) => (sql.length > 260 ? `${sql.slice(0, 250)} …` : sql).replaceAll("&", "&amp;").replaceAll("<", "&lt;");

export default async function mount(el) {
  const [times, queries] = await Promise.all([loadData("switches"), loadData("queries")]);
  const about = new Map(queries.map((q) => [q.name, q]));
  const state = { idea: IDEAS[el.dataset.idea] ? el.dataset.idea : "dict_group", all: false };
  const stage = h("div", { class: "w-stage" }), numbers = h("div", {});
  const words = h("p", { class: "w-note", "aria-live": "polite" });
  const slower = stat("get more than 10% slower", "hot"), most = stat("the largest effect"), which = stat("the query with that effect"), whole = stat("longer, all queries together");
  const longest = Math.max(...times.flatMap((r) => Object.keys(IDEAS).map((i) => r[i])));
  const ticks = TICKS.slice(0, TICKS.findIndex((t) => t >= longest) + 1);

  function draw() {
    const idea = IDEAS[state.idea];
    const sorted = [...times].sort((a, b) => b[state.idea] - a[state.idea]);
    const changed = sorted.filter((r) => r[state.idea] > NOISE);
    const rows = (state.all ? sorted : changed).map((r) => {
      const q = about.get(r.query), x = r[state.idea];
      return { label: q.label, sub: q.what, values: [{ value: x, tone: x > NOISE ? "barrow" : "other", text: fmtX(x) }],
        tip: `<p><b>${q.label}</b>: ${q.what}</p><div>with all ideas <b>${fmtMs(r.ms)}</b></div><div>without this one <b>${fmtMs(r.ms * x)}</b></div><p class="swt-tip-sql">${shorten(q.sql)}</p>` };
    });
    stage.replaceChildren(hbars({ rows, base: 1, log: true, ticks, format: (t) => `${t}x`, label: `How many times longer each query takes without: ${idea.label}` }));
    const same = times.length - changed.length, faster = times.filter((r) => r[state.idea] < 1 / NOISE).length;
    toggle.textContent = state.all ? "Hide those that do not change" : `Show the other ${same} queries too`;
    words.innerHTML = `${idea.off} ${changed.length} of ${times.length} queries then take more than 10% longer. `
      + (faster ? `${faster} ${faster === 1 ? "takes" : "take"} more than 10% less time.` : "None gets more than 10% faster.");
    slower.set(`${changed.length} of ${times.length}`);
    most.set(fmtX(sorted[0][state.idea]));
    whole.set(fmtX(times.reduce((sum, r) => sum + r.ms * r[state.idea], 0) / times.reduce((sum, r) => sum + r.ms, 0)));
    which.set(about.get(sorted[0].query).label);
  }

  const toggle = button("", () => { state.all = !state.all; draw(); });
  const axis = h("p", { class: "swt-axis" }, "How many times longer a query takes without this idea");
  el.append(h("div", { class: "swt" },
    h("div", { class: "w-controls" }, h("span", { class: "w-label" }, "Switch off"),
      seg(Object.entries(IDEAS).map(([value, { label }]) => ({ value, label })), state.idea, (v) => { state.idea = v; draw(); }), toggle),
    h("div", { class: "w-readout", style: "margin:0 0 1rem" }, slower, most, which, whole),
    axis, stage, words, numbers));
  numbers.append(table(["Query", "What it does", "All on", ...Object.values(IDEAS).map((i) => `Without: ${i.label.toLowerCase()}`)],
    times.map((r) => [about.get(r.query).label, about.get(r.query).what, fmtMs(r.ms), ...Object.keys(IDEAS).map((i) => fmtX(r[i]))])));
  draw();
}
