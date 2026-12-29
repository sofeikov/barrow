// Who tests which part of a WHERE when DuckDB reads a barrow file: barrow on the encoded data, pyarrow on the rows that are
// left, or DuckDB on the decoded columns.
//
// The reader picks a condition. The figure shows the way of the rows through the three programs, what each of them tests,
// how many rows go on, and why the work is divided like this. Nothing is computed here: docsite/record_pushdown.py ran every
// condition on a table of made-up trips, and read the division from `last_scan` and from DuckDB's EXPLAIN.
//
// Data: data/pushdown.json. Attribute: data-start, the number of the condition that is shown first (0).

import { h, loadData, stat, fmtN } from "./util.js";
import { table } from "./charts.js";

const STAGES = [
  { key: "barrow", name: "barrow", place: "on the encoded data", idle: "Nothing to test: it decodes the columns and hands out every row." },
  { key: "pyarrow", name: "pyarrow", place: "on the rows that are left", idle: "Not needed." },
  { key: "duckdb", name: "DuckDB", place: "on decoded columns", idle: "Nothing left to test." },
];

export const css = `
.pd-controls { display: grid; grid-template-columns: auto minmax(0, 1fr); gap: .5rem .8rem; align-items: center; margin-bottom: 1rem; }
.pd-controls select { width: 100%; font-family: var(--mono); font-size: .82rem; text-overflow: ellipsis; }
.pd-sql { background: var(--code-bg); border: 1px solid var(--rule); border-radius: 10px; padding: .8rem 1rem; font-family: var(--mono); font-size: .84rem; line-height: 2; overflow-wrap: anywhere; }
.pd-sql span { display: inline; padding-bottom: .16rem; border-bottom: 3px solid var(--rule-strong); }
.pd-sql .barrow { border-color: var(--c-barrow); } .pd-sql .pyarrow { border-color: var(--c-other); } .pd-sql .duckdb { border-color: var(--c-duckdb); }
.pd-sql .both { border-image: linear-gradient(90deg, var(--c-barrow) 50%, var(--c-other) 50%) 1; }
.pd-stage { display: grid; grid-template-columns: 11rem minmax(0, 1fr); gap: .3rem 1.1rem; align-items: center; border: 1px solid var(--rule-strong); border-left-width: 4px; border-radius: 10px; padding: .7rem .9rem; background: var(--bg-raised); }
.pd-stage.barrow { border-left-color: var(--c-barrow); } .pd-stage.pyarrow { border-left-color: var(--c-other); } .pd-stage.duckdb { border-left-color: var(--c-duckdb); }
.pd-stage b { display: block; font-size: .95rem; font-weight: 680; }
.pd-stage small { display: block; font-size: .78rem; color: var(--muted); }
.pd-stage.idle { border-style: dashed; border-left-style: solid; border-left-color: var(--rule-strong); background: transparent; }
.pd-stage.idle b, .pd-idle { color: var(--muted); }
.pd-idle { font-size: .84rem; }
.pd-tests { display: grid; gap: .25rem; font-family: var(--mono); font-size: .82rem; line-height: 1.5; overflow-wrap: anywhere; }
.pd-flow { display: grid; grid-template-columns: 11rem minmax(0, 1fr); gap: 0 1.1rem; align-items: center; padding: .5rem .9rem .5rem calc(.9rem + 4px); }
.pd-flow span { font-size: .82rem; color: var(--muted); font-variant-numeric: tabular-nums; } .pd-flow span strong { color: var(--ink); font-weight: 680; }
.pd-bar { height: .5rem; border-radius: 0 3px 3px 0; background: var(--panel); }
.pd-bar i { display: block; height: 100%; min-width: 2px; border-radius: 0 3px 3px 0; background: var(--muted); transition: width .35s; }
@media (max-width: 40rem) {
  .pd-controls { grid-template-columns: minmax(0, 1fr); }
  .pd-stage, .pd-flow { grid-template-columns: minmax(0, 1fr); }
  .pd-flow { gap: .25rem; }
}
`;

const words = (e) => (e.where ? `bw.dataset(…, ${e.where})` : e.sql.map(([text]) => text).join(""));
const plain = (text) => text.replace(/^\((.*)\)$/s, "$1").replaceAll(" 00:00:00.000000", "");
const tested = (e, key) => (key === "pyarrow" ? (e.pyarrow ? [plain(e.pyarrow)] : []) : e[key].map((t) => t.replaceAll(" 00:00:00'", "'")));

export default async function mount(el) {
  const { entries, columns } = await loadData("pushdown");
  const start = Number(el.dataset.start || 0);
  const groups = [...new Set(entries.map((e) => e.group))];
  const select = h("select", { class: "w-select", id: "pd-select", onchange: () => draw(entries[Number(select.value)]) },
    groups.map((group) => h("optgroup", { label: group }, entries.map((e, i) => (e.group === group ? h("option", { value: i, selected: i === start }, words(e)) : null)))));
  const sql = h("div", { class: "pd-sql" });
  const stage = h("div", { class: "w-stage", style: "margin-top:.3rem" });
  const why = h("p", { class: "w-note", "aria-live": "polite", style: "color:var(--ink);font-size:.9rem" });
  const skipped = stat("row groups ruled out by their bounds"), out = stat("rows that barrow hands out", "hot"), width = stat("columns that DuckDB gets"), answer = stat("rows in the answer");

  function flow(rows, text) {
    const total = entries[0].rows[0];
    return h("div", { class: "pd-flow" }, h("span", {}, h("strong", {}, fmtN(rows)), ` ${text}`), h("div", { class: "pd-bar", "aria-hidden": "true" }, h("i", { style: `width:${(100 * rows) / total}%` })));
  }

  function draw(e) {
    sql.replaceChildren(...(e.where
      ? ["trips = bw.dataset(\"trips.brw\", ", h("span", { class: "barrow" }, e.where), ")", h("br"), "SELECT count(*) FROM trips"]
      : ["SELECT count(*) FROM trips WHERE ", ...e.sql.map(([text, who]) => (who ? h("span", { class: who }, text) : text))]));
    const parts = [flow(e.rows[0], "rows in the file")];
    STAGES.forEach((s, i) => {
      const tests = tested(e, s.key);
      parts.push(h("div", { class: `pd-stage ${s.key} ${tests.length ? "" : "idle"}`.trim() },
        h("div", {}, h("b", {}, s.name), h("small", {}, s.place)),
        tests.length ? h("div", { class: "pd-tests" }, tests.map((t) => h("div", {}, t))) : h("div", { class: "pd-idle" }, s.idle)),
      flow(e.rows[i + 1], i === 2 ? "in the answer" : "rows go on"));
    });
    stage.replaceChildren(...parts);
    why.textContent = e.why;
    skipped.set(`${e.row_groups[0]} of ${e.row_groups[1]}`);
    out.set(fmtN(e.rows[1]));
    width.set(`${e.columns.length} of ${columns.length}`);
    answer.set(fmtN(e.rows[3]));
  }

  const cell = (e, key) => tested(e, key).join(" and ") || "–";
  el.append(
    h("div", { class: "pd-controls" }, h("label", { class: "w-label", for: "pd-select" }, "Condition"), select),
    sql, stage, why, h("div", { class: "w-readout" }, skipped, out, width, answer),
    table(["Condition", "barrow tests", "pyarrow tests", "DuckDB tests", "Rows from barrow", "Answer"],
      entries.map((e) => [words(e), cell(e, "barrow"), cell(e, "pyarrow"), cell(e, "duckdb"), fmtN(e.rows[1]), fmtN(e.rows[3])]), "Show all conditions as a table"));
  draw(entries[start]);
}
