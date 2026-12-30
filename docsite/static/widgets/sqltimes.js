// The 43 queries of ClickBench as SQL on a barrow file, with bw.sql or with DuckDB alone over bw.dataset, against DuckDB on
// its own file, or on Parquet.
//
// A column starts at 1x. It rises where the query is faster on the barrow file, and falls where it is slower. The scale is
// logarithmic, so 2x and 0.5x are equally long. A click, or the arrow keys, choose a query: its text and all its times are
// below the chart.
//
// Data: data/sql.json, made by sql() in docsite/data.py from bench/results/sql.json, and data/clickbench.json with the text of
// the queries, made by docsite/record_clickbench.py. Where barrow's own query has a simpler form than the SQL, a line below
// the bars says so: the forms are those of bench/queries.py. Attribute: data-query, the query that is chosen first (Q23).

import { h, s, loadData, seg, stat, fmtX, fmtMs, scale } from "./util.js";
import { hbars, legend, table, tooltip } from "./charts.js";

const TICKS = [0.05, 0.1, 0.2, 0.5, 1, 2, 5, 10, 20];
const TIE = 1.1; // within 10% counts as a tie, as in the text
const OTHER = { native: { tone: "duckdb", name: "DuckDB's own file" }, parquet: { tone: "parquet", name: "zstd Parquet" } };
const OURS = { sql: "bw.sql", barrow: "DuckDB alone on the barrow file" };
const SIMPLER = { Q35: "without the keys ClientIP - 1, - 2 and - 3", Q38: "without LIMIT and OFFSET", Q40: "without LIMIT and OFFSET", Q41: "without LIMIT and OFFSET" };
const WAY = { "barrow answers it": "barrow", "barrow makes the groups": "barrow, then DuckDB", "DuckDB answers it": "DuckDB" };
const HEIGHT = 300, TOP = 24, BOTTOM = 30, LEFT = 40, RIGHT = 6;

export const css = `
.st-chart { display: block; width: 100%; height: ${HEIGHT}px; max-width: none !important; border-radius: 6px; }
.st-chart:focus-visible { outline: 2px solid var(--hot); outline-offset: 3px; }
.st-chart text { font-size: 11px; font-variant-numeric: tabular-nums; }
.st-chart .bar { transition: y .3s, height .3s; }
.st-chart .bar.barrow { fill: var(--c-barrow); } .st-chart .bar.duckdb { fill: var(--c-duckdb); } .st-chart .bar.parquet { fill: var(--c-parquet); }
.st-chart .hit { fill: transparent; cursor: pointer; } .st-chart .hit:hover { fill: color-mix(in srgb, var(--panel) 75%, transparent); }
.st-chart .chosen { fill: color-mix(in srgb, var(--rule-strong) 40%, transparent); }
.st-chart .base { stroke: var(--muted); } .st-chart .rule { stroke: var(--rule); }
.st-chart .mean { stroke: var(--ink); stroke-dasharray: 4 3; }
.st-chart .strong { font-weight: 700; }
.st-more { border-top: 1px solid var(--rule); margin-top: .9rem; padding-top: .9rem; }
.st-more .hb { margin-top: .7rem; }
.w .st-sql { font-family: var(--mono); font-size: .78rem; line-height: 1.55; overflow-wrap: anywhere; min-height: 2.4em; }
`;

const geomean = (list) => Math.exp(list.reduce((sum, x) => sum + Math.log(x), 0) / list.length);
const html = (text) => text.replaceAll("&", "&amp;").replaceAll("<", "&lt;");

export default async function mount(el) {
  const [{ rows }, texts] = await Promise.all([loadData("sql"), loadData("clickbench")]);
  const sqlOf = new Map(texts.map((q) => [q.query, q.sql]));
  const state = { ours: "sql", theirs: "native", threads: 1, order: "size", query: el.dataset.query || "Q23" };
  const stage = h("div", { class: "w-stage" });
  const words = h("p", { class: "w-note", "aria-live": "polite" });
  const more = h("div", { class: "st-more", "aria-live": "polite" });
  const key = h("div");
  const numbers = h("div");
  const won = stat("faster on the barrow file", "hot"), tied = stat("within 10%"), lost = stat("slower on the barrow file"), mean = stat("geometric mean");

  const ratio = (r) => r[state.theirs] / r[state.ours];
  // One scale for all states, so that a switch moves the columns and not the axis.
  const every = rows.filter((r) => sqlOf.has(r.query)).flatMap((r) => [r.native, r.parquet].flatMap((ms) => [ms / r.sql, ms / r.barrow]));
  const low = TICKS.findLast((t) => t <= Math.min(...every)) ?? TICKS[0], high = TICKS.find((t) => t >= Math.max(...every)) ?? TICKS.at(-1);
  const shown = () => {
    const list = rows.filter((r) => r.threads === state.threads && sqlOf.has(r.query));
    return state.order === "size" ? list.sort((a, b) => ratio(a) - ratio(b)) : list;
  };

  function chart() {
    const list = shown(), ratios = list.map(ratio);
    const width = Math.max(300, stage.clientWidth || 860), step = (width - LEFT - RIGHT) / list.length, thick = Math.min(14, step - 2);
    const y = scale([low, high], [HEIGHT - BOTTOM, TOP], true);
    const nth = Math.ceil(17 / step); // so that the numbers of the queries do not touch
    const svg = s("svg", { class: "st-chart", viewBox: `0 0 ${width} ${HEIGHT}`, tabindex: 0, role: "group", "aria-label": "How many times faster each query is on the barrow file. The arrow keys choose a query." });
    for (const t of TICKS.filter((v) => v >= low && v <= high)) {
      svg.append(s("line", { class: t === 1 ? "base" : "rule", x1: LEFT, x2: width, y1: y(t), y2: y(t) }), s("text", { class: "muted", x: LEFT - 8, y: y(t) + 4, "text-anchor": "end" }, `${t}x`));
    }
    list.forEach((r, i) => {
      const x = LEFT + i * step, v = ratio(r), top = Math.min(y(v), y(1));
      const chosen = r.query === state.query;
      if (chosen) svg.append(s("rect", { class: "chosen", x, y: TOP - 6, width: step, height: HEIGHT - TOP + 2, rx: 4 }));
      svg.append(s("rect", { class: `bar ${v >= 1 ? "barrow" : OTHER[state.theirs].tone}`, x: x + (step - thick) / 2, y: top, width: thick, height: Math.max(2, Math.abs(y(v) - y(1))), rx: Math.min(3, thick / 3) }));
      if (i % nth === 0 || chosen) {
        const near = !chosen && list.findIndex((q) => q.query === state.query);
        if (chosen || near === false || Math.abs(near - i) >= nth) svg.append(s("text", { class: chosen ? "strong" : "muted", x: x + step / 2, y: HEIGHT - 9, "text-anchor": "middle" }, r.query.slice(1)));
      }
      const hit = s("rect", { class: "hit", x, y: TOP - 6, width: step, height: HEIGHT - TOP + 2, rx: 4, onclick: () => { hit.dispatchEvent(new Event("pointerleave")); choose(r.query); } });
      tooltip(hit, `<p><b>${r.query}</b>: ${fmtX(v)}</p><div>bw.sql <b>${fmtMs(r.sql)}</b></div><div>DuckDB alone on the barrow file <b>${fmtMs(r.barrow)}</b></div><div>on DuckDB's own file <b>${fmtMs(r.native)}</b></div><div>on zstd Parquet <b>${fmtMs(r.parquet)}</b></div><p style="margin:.35rem 0 0;font-family:var(--mono);font-size:.72rem;overflow-wrap:anywhere">${html(sqlOf.get(r.query))}</p>`);
      svg.append(hit);
    });
    const m = geomean(ratios);
    svg.append(s("line", { class: "mean", x1: LEFT, x2: width, y1: y(m), y2: y(m), "pointer-events": "none" }));
    svg.addEventListener("keydown", (e) => {
      const move = { ArrowRight: 1, ArrowLeft: -1 }[e.key];
      if (!move) return;
      e.preventDefault();
      const at = list.findIndex((r) => r.query === state.query) + move;
      if (list[at]) { choose(list[at].query); stage.querySelector("svg").focus(); }
    });
    stage.replaceChildren(svg);

    const wins = ratios.filter((v) => v > TIE).length, losses = ratios.filter((v) => v < 1 / TIE).length;
    won.set(`${wins} of ${ratios.length}`); lost.set(String(losses)); tied.set(String(ratios.length - wins - losses)); mean.set(fmtX(m));
    const name = OTHER[state.theirs].name;
    words.textContent = `The same SQL ${state.ours === "sql" ? "through bw.sql" : "and the same DuckDB"}, on ${state.threads === 1 ? "one thread" : `${state.threads} threads`}. Compared with ${name}, ${wins} of the ${ratios.length} queries ${wins === 1 ? "is" : "are"} faster on the barrow file, ${losses} ${losses === 1 ? "is" : "are"} slower, and ${ratios.length - wins - losses} ${ratios.length - wins - losses === 1 ? "is" : "are"} within 10%. The dashed line is the geometric mean, ${fmtX(m)}.`;
    key.replaceChildren(legend([["barrow", "faster on the barrow file"], [OTHER[state.theirs].tone, `faster on ${name}`]]));
    numbers.replaceChildren(table(["Query", "Who answers in bw.sql", "bw.sql", "DuckDB alone on barrow", "On DuckDB's file", "On Parquet"],
      list.map((r) => [r.query, WAY[r.way], fmtMs(r.sql), fmtMs(r.barrow), fmtMs(r.native), fmtMs(r.parquet)])));
  }

  function detail() {
    const r = rows.find((q) => q.threads === state.threads && q.query === state.query);
    const bars = [["bw.sql", r.sql, "barrow"], ["DuckDB on the barrow file", r.barrow, "barrow"], ["on DuckDB's own file", r.native, "duckdb"], ["on zstd Parquet", r.parquet, "parquet"]];
    if (r.call) bars.splice(1, 0, ["f.query, no SQL", r.call, "barrow"]);
    const top = Math.max(...bars.map(([, ms]) => ms));
    const unit = 10 ** Math.floor(Math.log10(top)), end = [1, 2, 5, 10].map((k) => k * unit).find((v) => v >= top);
    more.replaceChildren(
      h("p", { class: "st-sql" }, h("strong", {}, `${r.query}  `), sqlOf.get(r.query)),
      hbars({ rows: bars.map(([label, ms, tone]) => ({ label, values: [{ value: ms, tone, text: fmtMs(ms) }] })), ticks: [0, end / 2, end], format: (t) => `${Number(t.toPrecision(3)).toLocaleString("en-US")} ms`, label: `Times of ${r.query}` }),
      h("p", { class: "w-note" }, `In bw.sql, ${{ barrow: "barrow's own engine answers this query", "barrow, then DuckDB": "barrow makes the groups of this query, and DuckDB does the rest", DuckDB: "DuckDB answers this query over the barrow file" }[WAY[r.way]]}.${r.call && SIMPLER[r.query] ? ` f.query ran a simpler form, ${SIMPLER[r.query]}.` : ""}`));
  }

  function choose(query) { state.query = query; chart(); detail(); }
  function draw() { chart(); detail(); }

  const control = (label, name, options) => h("span", {}, h("span", { class: "w-label" }, label), " ", seg(options, state[name], (v) => { state[name] = v; draw(); }));
  el.append(
    h("div", { class: "w-controls" },
      control("With", "ours", Object.entries(OURS).map(([value, label]) => ({ value, label }))),
      control("Against", "theirs", [{ value: "native", label: "DuckDB's own file" }, { value: "parquet", label: "zstd Parquet" }]),
      control("Threads", "threads", [{ value: 1, label: "1" }, { value: 8, label: "8" }]),
      control("Order", "order", [{ value: "size", label: "By result" }, { value: "number", label: "By number" }])),
    h("div", { class: "w-readout", style: "margin:0 0 1rem" }, won, tied, lost, mean),
    stage, key, words, more, numbers);
  draw();
  let before = stage.clientWidth;
  new ResizeObserver(() => { if (Math.abs(stage.clientWidth - before) > 2) { before = stage.clientWidth; chart(); } }).observe(stage);
}
