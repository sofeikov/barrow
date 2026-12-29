// One thread against eight, for every benchmark query, in barrow and in DuckDB.
//
// Each dot is a query. To the right: how long it takes on one thread, on a logarithmic scale. Up: how many times faster it
// is with eight threads. Short queries lie low, because there is little to share and waking a thread costs time. Data:
// data/queries.json. The time of all queries together is the sum of their times, so long queries count most in it.
//
// Attributes:
//   data-handle  "new" (default): the file is opened for each query. "open": it stays open

import { h, s, loadData, seg, stat, scale, fmtX, fmtMs } from "./util.js";
import { legend, table, tooltip } from "./charts.js";

const THREADS = 8;
const X_TICKS = [0.01, 0.1, 1, 10, 100, 1000];
const Y_TICKS = [0, 1, 2, 4, 6, 8];
const HEIGHT = 380, LEFT = 38, RIGHT = 14, TOP = 26, BOTTOM = 46;
const NAMES = { barrow: "barrow", duckdb: "DuckDB, own file" };

export const css = `
.scl-stage svg { max-width: none; }
.scl-grid { stroke: var(--rule); stroke-width: 1; }
.scl-ideal { stroke: var(--rule-strong); stroke-width: 1.2; stroke-dasharray: 4 4; }
.scl-dot { stroke: var(--bg-raised); stroke-width: 1.2; }
.scl-dot.barrow { fill: var(--c-barrow); } .scl-dot.duckdb { fill: var(--c-duckdb); }
.scl-pair { stroke: var(--ink); stroke-width: 1.2; opacity: 0; }
.scl-hit { fill: transparent; cursor: default; }
.scl-q.on .scl-pair { opacity: .7; } .scl-q.on .scl-dot { stroke: var(--ink); stroke-width: 1.8; }
.scl-q:focus { outline: none; } .scl-q:focus-visible .scl-dot { stroke: var(--ink); stroke-width: 2.4; }
.scl-all line { stroke-width: 2; } .scl-all.barrow line { stroke: var(--c-barrow); } .scl-all.duckdb line { stroke: var(--c-duckdb); }
.scl-halo { paint-order: stroke; stroke: var(--bg-raised); stroke-width: 4px; stroke-linejoin: round; }
.scl-tip-sql { font-family: var(--mono); font-size: .72rem; opacity: .8; margin: .35rem 0 0 !important; overflow-wrap: anywhere; }
`;

const shorten = (sql) => (sql.length > 200 ? `${sql.slice(0, 190)} …` : sql).replaceAll("&", "&amp;").replaceAll("<", "&lt;");
const sum = (list) => list.reduce((a, b) => a + b, 0);

export default async function mount(el) {
  const data = await loadData("queries");
  const state = { handle: el.dataset.handle === "open" ? "open" : "new" };
  const stage = h("div", { class: "w-stage scl-stage" }), numbers = h("div", {});
  const words = h("p", { class: "w-note", "aria-live": "polite" });
  const ours = stat("barrow, all queries together", "hot"), theirs = stat("DuckDB, all queries together", "np"), top = stat("the most, in barrow"), low = stat("barrow queries below 2x");

  const points = () => data.map((q) => {
    const barrow = { one: q.t1[state.handle], eight: q.t8[state.handle] }, duckdb = { one: q.t1.native, eight: q.t8.native };
    return { q, barrow: { ...barrow, x: barrow.one / barrow.eight }, duckdb: { ...duckdb, x: duckdb.one / duckdb.eight } };
  }).sort((a, b) => a.barrow.one - b.barrow.one);
  const total = (list, who) => sum(list.map((p) => p[who].one)) / sum(list.map((p) => p[who].eight));

  function draw() {
    const list = points(), W = Math.max(280, stage.clientWidth || 700);
    const ones = list.flatMap((p) => [p.barrow.one, p.duckdb.one]);
    const from = Math.min(...ones) / 1.4, to = Math.max(...ones) * 1.4;
    const xs = X_TICKS.filter((t) => t >= from && t <= to);
    const x = scale([from, to], [LEFT, W - RIGHT], true);
    const y = scale([0, THREADS + 0.2], [HEIGHT - BOTTOM, TOP]);
    const svg = s("svg", { width: W, height: HEIGHT, viewBox: `0 0 ${W} ${HEIGHT}`, role: "group", "aria-label": "How many times faster each query is with 8 threads, by its time on one thread" });
    for (const t of Y_TICKS) {
      svg.append(s("line", { class: t === THREADS ? "scl-ideal" : "scl-grid", x1: LEFT, x2: W - RIGHT, y1: y(t), y2: y(t) }),
        s("text", { class: "muted", x: LEFT - 8, y: y(t) + 4, "text-anchor": "end", "font-size": 11.5 }, t === 0 ? "0" : `${t}x`));
    }
    for (const t of xs) {
      svg.append(s("line", { class: "scl-grid", x1: x(t), x2: x(t), y1: TOP, y2: HEIGHT - BOTTOM }),
        s("text", { class: "muted", x: x(t), y: HEIGHT - BOTTOM + 17, "text-anchor": "middle", "font-size": 11.5 }, `${t} ms`));
    }
    svg.append(s("text", { class: "muted", x: (LEFT + W - RIGHT) / 2, y: HEIGHT - 8, "text-anchor": "middle", "font-size": 12 }, "time on one thread"),
      s("text", { class: "muted", x: LEFT + 6, y: y(THREADS) - 7, "font-size": 11.5 }, "8 threads, 8 times as fast"),
      s("text", { class: "muted scl-halo", x: W - RIGHT - 4, y: y(1) + 14, "text-anchor": "end", "font-size": 11.5 }, "no gain"));

    // The two totals. The larger one has its words above its line, and the other below, so that they never meet.
    const all = { barrow: total(list, "barrow"), duckdb: total(list, "duckdb") };
    for (const who of ["barrow", "duckdb"]) {
      const above = all[who] >= all[who === "barrow" ? "duckdb" : "barrow"], end = LEFT + Math.min(190, W * 0.42);
      svg.append(s("g", { class: `scl-all ${who}` }, s("line", { x1: LEFT, x2: end, y1: y(all[who]), y2: y(all[who]) }),
        s("text", { class: "scl-halo", x: LEFT + 6, y: y(all[who]) + (above ? -7 : 16), "font-size": 12 }, `${who === "barrow" ? "barrow" : "DuckDB"}, all: ${fmtX(all[who])}`)));
    }

    const groups = list.map((p, i) => {
      const at = (who) => ({ cx: x(p[who].one), cy: y(Math.min(p[who].x, THREADS + 0.15)) });
      const b = at("barrow"), d = at("duckdb");
      const row = (who) => `<div>${NAMES[who]} <b>${fmtMs(p[who].one)} to ${fmtMs(p[who].eight)}: ${fmtX(p[who].x)}</b></div>`;
      const g = s("g", { class: "scl-q", tabindex: i === 0 ? 0 : -1, role: "img",
        "aria-label": `${p.q.label}, ${p.q.what}: barrow ${fmtX(p.barrow.x)}, DuckDB ${fmtX(p.duckdb.x)}` },
      s("line", { class: "scl-pair", x1: b.cx, y1: b.cy, x2: d.cx, y2: d.cy }),
      s("circle", { class: "scl-dot duckdb", ...d, r: 4.6 }), s("circle", { class: "scl-dot barrow", ...b, r: 5 }),
      s("circle", { class: "scl-hit", ...d, r: 10 }), s("circle", { class: "scl-hit", ...b, r: 10 }));
      tooltip(g, `<p><b>${p.q.label}</b>: ${p.q.what}</p>${row("barrow")}${row("duckdb")}<p class="scl-tip-sql">${shorten(p.q.sql)}</p>`);
      const light = (on) => { g.classList.toggle("on", on); if (on && !g.matches(":focus")) svg.append(g); };
      g.addEventListener("pointerenter", () => light(true));
      g.addEventListener("pointerleave", () => light(false));
      g.addEventListener("focus", () => light(true));
      g.addEventListener("blur", () => light(false));
      return g;
    });
    svg.append(...groups);
    // One stop for the Tab key, and the arrow keys go from query to query.
    svg.addEventListener("keydown", (e) => {
      const from = groups.indexOf(document.activeElement), to = from + ({ ArrowRight: 1, ArrowUp: 1, ArrowLeft: -1, ArrowDown: -1 }[e.key] ?? 0);
      if (from < 0 || to === from || !groups[to]) return;
      e.preventDefault();
      groups[from].setAttribute("tabindex", -1);
      groups[to].setAttribute("tabindex", 0);
      groups[to].focus();
    });
    stage.replaceChildren(svg);

    const most = list.reduce((a, b) => (b.barrow.x > a.barrow.x ? b : a)), poor = list.filter((p) => p.barrow.x < 2);
    ours.set(fmtX(all.barrow)); theirs.set(fmtX(all.duckdb)); top.set(`${fmtX(most.barrow.x)} (${most.q.label})`); low.set(`${poor.length} of ${list.length}`);
    const slowest = Math.max(...poor.map((p) => p.barrow.one)), slower = list.filter((p) => p.barrow.x < 1);
    words.textContent = `${state.handle === "new" ? "The file is opened anew for each query." : "The file stays open, so its dictionaries are already in memory."} `
      + (poor.length ? `${poor.length === 1 ? "The one query that gains less than 2x in barrow takes" : `The ${poor.length} queries that gain less than 2x in barrow take at most`} ${fmtMs(slowest)} on one thread. ` : "")
      + (slower.length ? `${slower.length === 1 ? "One takes" : `${slower.length} take`} longer with 8 threads than with one: ${slower.map((p) => p.q.label).join(", ")}.` : "");
    numbers.replaceChildren(table(["Query", "What it does", "barrow, 1 thread", "8 threads", "Gain", "DuckDB, 1 thread", "8 threads", "Gain"],
      list.map((p) => [p.q.label, p.q.what, ...["barrow", "duckdb"].flatMap((who) => [fmtMs(p[who].one), fmtMs(p[who].eight), fmtX(p[who].x)])])));
  }

  el.append(
    h("div", { class: "w-controls" }, h("span", {}, h("span", { class: "w-label" }, "File in barrow"), " ",
      seg([{ value: "new", label: "Opened for each query" }, { value: "open", label: "Stays open" }], state.handle, (v) => { state.handle = v; draw(); }))),
    h("div", { class: "w-readout", style: "margin:0 0 1rem" }, ours, theirs, top, low),
    stage, legend([["barrow", "barrow"], ["duckdb", "DuckDB, own file"]]), words, numbers);
  draw();
  let width = stage.clientWidth;
  new ResizeObserver(() => { if (Math.abs(stage.clientWidth - width) > 4) { width = stage.clientWidth; draw(); } }).observe(stage);
}
