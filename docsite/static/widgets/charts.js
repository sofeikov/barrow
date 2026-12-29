// Horizontal bars, a tooltip and a table, shared by the figures that show measurements.
//
//   hbars({
//     rows: [{ label, sub, head, values: [{ value, tone, text }], tip }],
//     base: 0,               where the bars start: 0 for sizes and times, 1 for ratios
//     log: false,            a ratio needs a logarithmic scale, or 0.5x looks smaller than 2x
//     ticks: [0, 50, 100],   the first and the last tick are the ends of the scale
//     format: fmtMs,         for the ticks, and for values without a text of their own
//   })
//
// A row is a label, one bar for each value, and the values at the right. `tone` is barrow, duckdb, parquet or other: a
// program has the same colour in every figure. `head` starts a group with a title. `tip` is the HTML of a tooltip, and
// it may only repeat or explain what the figure or its table says as well.

import { h } from "./util.js";

let box = null;

// Shows `html` beside the pointer, or beside the element when the keyboard brought the focus there.
export function tooltip(el, html) {
  const show = (x, y) => {
    box ??= document.body.appendChild(h("div", { class: "w-tip", role: "tooltip" }));
    box.innerHTML = html;
    box.style.display = "";
    const { width, height } = box.getBoundingClientRect();
    box.style.left = `${Math.max(8, Math.min(x + 14, window.innerWidth - width - 8))}px`;
    box.style.top = `${y + 16 + height > window.innerHeight ? y - height - 12 : y + 16}px`;
  };
  const hide = () => { if (box) box.style.display = "none"; };
  el.addEventListener("pointermove", (e) => show(e.clientX, e.clientY));
  el.addEventListener("pointerleave", hide);
  el.addEventListener("focus", () => { const r = el.getBoundingClientRect(); show(r.left + r.width / 3, r.bottom - 12); });
  el.addEventListener("blur", hide);
}

export function hbars({ rows, base = 0, log = false, ticks, format = String, label = "" }) {
  const f = log ? Math.log : (v) => v;
  const low = f(ticks[0]), high = f(ticks[ticks.length - 1]);
  const at = (v) => Math.max(0, Math.min(100, ((f(v) - low) / (high - low)) * 100));
  // On a narrow screen only every second label of the axis has room, counted from the base (or the start), which stays.
  const anchor = Math.max(0, ticks.indexOf(base));
  const grid = () => ticks.map((t) => h("div", { class: `hb-tick ${t === base ? "base" : ""}`.trim(), style: `left:${at(t)}%` }));
  const chart = h("div", { class: "hb", role: "group", "aria-label": label },
    h("div", { class: "hb-row hb-axis", "aria-hidden": "true" }, h("div", { class: "hb-label" }),
      h("div", { class: "hb-track" }, ticks.map((t, i) => h("span", { class: ticks.length > 4 && (i - anchor) % 2 ? "extra" : null, style: `left:${at(t)}%` }, format(t)))), h("div", { class: "hb-value" })));
  for (const row of rows) {
    if (row.head) chart.append(h("div", { class: "hb-head" }, row.head));
    const el = h("div", { class: `hb-row ${row.tip ? "can" : ""}`.trim(), tabindex: row.tip ? 0 : null },
      h("div", { class: "hb-label" }, row.label, row.sub ? h("span", {}, row.sub) : null),
      h("div", { class: "hb-track" }, grid(), row.values.map((v) => {
        const from = at(base), to = at(v.value);
        return h("div", { class: "hb-line" }, h("div", { class: `hb-bar ${to >= from ? "right" : "left"} ${v.tone || ""}`.trim(), style: `left:${Math.min(from, to)}%;width:${Math.abs(to - from)}%` }));
      })),
      h("div", { class: `hb-value ${row.values.length === 1 ? "one" : ""}`.trim() }, row.values.map((v) => h("div", {}, v.text ?? format(v.value)))));
    if (row.tip) tooltip(el, row.tip);
    chart.append(el);
  }
  return chart;
}

// The numbers of a figure as a table that opens on a click. columns: ["Query", ...], rows: [[cell, ...], ...].
// A short cell such as "93 MB" stays on one line: a narrow screen scrolls the table instead. A column of numbers is aligned at the right, but not the first one: it names the rows.
const NUMBER = /^(–?|[<>]?\s?[-−+]?\d[\d.,]*\s?(x|%|ns|µs|ms|s|bytes?|kB|MB|GB)?)$/;
export function table(columns, rows, title = "Show the numbers as a table") {
  const num = columns.map((_, i) => i > 0 && rows.length > 0 && rows.every((r) => NUMBER.test(String(r[i]))) && "num");
  return h("details", { class: "w-table" }, h("summary", {}, title), h("div", { class: "table-wrap" }, h("table", {},
    h("thead", {}, h("tr", {}, columns.map((c, i) => h("th", { class: num[i] || null }, c)))),
    h("tbody", {}, rows.map((r) => h("tr", {}, r.map((c, i) => h("td", { class: `${String(c).length < 15 ? "short" : ""} ${num[i] || ""}`.trim() || null }, c))))))));
}

// legend([["barrow", "barrow"], ["duckdb", "DuckDB, own file"]])
export function legend(items) {
  return h("div", { class: "w-legend" }, items.map(([tone, text]) => h("span", {}, h("i", { class: tone }), text)));
}
