// What the size of a file becomes when the writer may not use one of its encodings, or gets another option.
//
// Two files, ClickBench and taxi, were written once for each variant. A bar is the growth of the file over the default.
//
// Data: data/encodings.json, made by encodings() in docsite/data.py from the results of bench/ablation.py.
//
// Attributes:
//   data-part="encodings"   what is shown at the start: "encodings", "depth" or "rows"

import { h, fmtBytes, loadData, seg } from "./util.js";
import { hbars, table } from "./charts.js";

const NAMES = {
  dict: ["Dictionaries", "distinct values once, and a code for each row"],
  bitpack: ["Bit-packing", "offsets and differences in few bits"],
  rle: ["Runs", "repeated neighbours once"],
  zstd: ["zstd", "general compression, here for the entries of text dictionaries"],
  front: ["Shared prefixes", "sorted text without the part that the text before has"],
  sparse: ["Exceptions", "one frequent value, and the others with their places"],
  scale: ["Common divisor", "numbers in steps, such as times in whole seconds"],
  decimal: ["Decimals", "floats such as 12.35 as whole numbers"],
  const: ["One value", "a column chunk where all rows are equal"],
  fsst: ["FSST", "short codes for frequent pieces of text"],
};
const DEPTH = { 0: "no dictionaries, runs or exceptions at all", 1: "these three, but not inside of each other", 3: "one level more than the default" };
const PARTS = {
  encodings: { label: "Without one encoding", left: "Left out", none: "nothing", match: /^no (\w+)$/, base: "The file with all encodings", row: (m) => NAMES[m[1]] ?? [m[1], ""] },
  depth: { label: "Other depth", left: "Depth", none: "2, the default", match: /^max_depth (\d+)$/, base: "The default of two levels", row: (m) => [`Depth ${m[1]}`, DEPTH[m[1]] ?? ""] },
  rows: { label: "Other row groups", left: "Rows in a row group", none: "131,072, the default", match: /^rows ([\d,]+)$/, base: "The default of 131,072 rows", row: (m) => [`${m[1]} rows`, "in a row group"] },
};
const SCALES = [[0, 10, 20], [0, 25, 50], [0, 50, 100], [0, 100, 200], [0, 100, 200, 300], [0, 200, 400], [0, 500, 1000]];    // in percent

export const css = `
.lo .hb-bar.other { background: color-mix(in srgb, var(--c-barrow) 38%, var(--bg-raised)); box-shadow: inset 0 0 0 1px var(--c-barrow); }
.lo-axis { font-size: .8rem; font-weight: 650; text-wrap: balance; margin: 0 0 .3rem !important; }
.lo-legend i.first { background: var(--c-barrow); } .lo-legend i.second { background: color-mix(in srgb, var(--c-barrow) 38%, var(--bg-raised)); box-shadow: inset 0 0 0 1px var(--c-barrow); }
`;

const signed = (x) => (Math.abs(x) < 0.05 ? "0%" : `${x > 0 ? "+" : "−"}${Math.abs(x).toFixed(Math.abs(x) < 10 ? 1 : 0)}%`);

export default async function mount(el) {
  const data = await loadData("encodings");
  el.classList.add("lo");
  const files = [["hits_0", "ClickBench, the first million rows", "barrow"], ["taxi_1", "Taxi, January 2019", "other"]];
  const base = Object.fromEntries(files.map(([name]) => [name, data[name].find((r) => r.variant === "default").bytes]));
  const growth = (name, variant) => { const r = data[name].find((v) => v.variant === variant); return r ? 100 * (r.bytes / base[name] - 1) : null; };
  const bytes = (name, variant) => fmtBytes(data[name].find((r) => r.variant === variant)?.bytes ?? 0);
  const stage = h("div", { class: "w-stage" }), words = h("p", { class: "w-note", "aria-live": "polite" }), numbers = h("div");
  const state = { part: el.dataset.part in PARTS ? el.dataset.part : "encodings" };

  function draw() {
    const part = PARTS[state.part];
    const shown = data.hits_0.map((r) => ({ variant: r.variant, match: r.variant.match(part.match) })).filter((r) => r.match)
      .map((r) => ({ ...r, name: part.row(r.match), values: files.map(([name]) => growth(name, r.variant) ?? 0) }));
    if (state.part === "encodings") shown.sort((a, b) => Math.max(...b.values) - Math.max(...a.values));
    const most = Math.max(...shown.flatMap((r) => r.values)), ticks = SCALES.find((s) => s.at(-1) >= most) ?? SCALES.at(-1);
    stage.replaceChildren(
      h("p", { class: "lo-axis" }, "How the size of the file changes"),
      hbars({
        rows: shown.map((r) => ({
          label: r.name[0], sub: r.name[1], values: files.map(([, , tone], k) => ({ value: Math.max(0, r.values[k]), tone, text: signed(r.values[k]) })),
          tip: `<p><b>${r.name[0]}</b></p>` + files.map(([name, title], k) => `<div>${title} <b>${bytes(name, r.variant)}, ${signed(r.values[k])}</b></div>`).join(""),
        })),
        ticks, format: (t) => (t ? `+${t}%` : "0"), label: "Growth of the file",
      }),
      h("div", { class: "w-legend lo-legend" }, files.map(([name, title], k) => h("span", {}, h("i", { class: k ? "second" : "first" }), `${title}: ${bytes(name, "default")} with the defaults`))));
    const left = (r) => (state.part === "encodings" ? r.name[0] : r.match[1]);
    numbers.replaceChildren(table([part.left, ...files.flatMap(([, title]) => [title, "Change"])], [[part.none, ...files.flatMap(([name]) => [bytes(name, "default"), ""])],
      ...shown.map((r) => [left(r), ...files.flatMap(([name], k) => [bytes(name, r.variant), signed(r.values[k])])])]));
    const top = [0, 1].map((k) => shown.reduce((a, b) => (b.values[k] > a.values[k] ? b : a)));
    const what = (r) => (state.part === "encodings" ? `leaving out ${r.name[0] === "FSST" || r.name[0] === "zstd" ? r.name[0] : r.name[0].toLowerCase()}` : `“${r.name[0]}”`);
    words.textContent = `${part.base} is the zero line. ${top[0] === top[1]
      ? `In both files ${what(top[0])} costs most: ${signed(top[0].values[0])} and ${signed(top[0].values[1])}.`
      : `For ClickBench ${what(top[0])} costs most, ${signed(top[0].values[0])}. For taxi it is ${what(top[1])}, ${signed(top[1].values[1])}.`}`;
  }

  el.append(h("div", { class: "w-controls" }, seg(Object.entries(PARTS).map(([value, p]) => ({ value, label: p.label })), state.part, (v) => { state.part = v; draw(); })), stage, words, numbers);
  draw();
}
