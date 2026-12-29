// What the checksums cost: the time with the check, divided by the time without it.
//
// It teaches that the cost is small for most queries, large for calls that need few bytes of large chunks, and zero when
// the same open file reads a chunk again. The bars show chosen cases, and always the worst one. The row of numbers and the
// table count all cases that were measured.
//
// Data: data/verify.json, which is bench/results/verify.json, measured by bench/verify.py on an Apple M1 Pro. The names of
// the queries come from data/queries.json. A bar starts at 1x: no difference.

import { h, loadData, seg, stat, fmtX, fmtMs } from "./util.js";
import { hbars, table } from "./charts.js";

const FILES = [
  { value: "new", label: "In memory, just opened", data: ["few", "memory", "wide"], words: "The file is in memory and was just opened" },
  { value: "cold", label: "Not in memory", data: ["cold"], words: "The file comes from the SSD" },
  { value: "again", label: "Read a second time", data: ["again"], words: "The same open file reads the same chunks a second time" },
];
const NAMES = {
  "take 1 noise": ["1 row by number", "8 million random floats"],
  "take 100 noise": ["100 rows by number", "8 million random floats"],
  "take 1, groups of 1M": ["1 row by number", "random floats, 1 million rows in a row group"],
  "scan 1 row, groups of 1M": ["1 row with a filter", "random floats, 1 million rows in a row group"],
  "query count of null floats": ["Count of the nulls", "4 million random floats"],
  "scan noise": ["Read a whole column", "8 million random floats"],
  "scan noise, and add it up": ["Read a column and add it up", "8 million random floats"],
  "scan noise, first batch": ["First batch of a column", "8 million random floats"],
  "scan noise, 1 row": ["1 row with a filter", "8 million random floats"],
  "scan two ids of hits": ["Read two columns of ids", "ClickBench"],
  "scan hits": ["Read all columns", "ClickBench"], "scan taxi": ["Read all columns", "taxi"],
  "scan sensors": ["Read all columns", "sensors"], "scan zones": ["Read all columns", "265 taxi zones"],
  "take 1 hits": ["1 row by number", "4 columns of ClickBench"], "take 100 hits": ["100 rows by number", "4 columns of ClickBench"], "take 10000 hits": ["10,000 rows by number", "4 columns of ClickBench"],
  "take 1 taxi": ["1 row by number", "4 columns of taxi"], "take 100 taxi": ["100 rows by number", "4 columns of taxi"], "take 10000 taxi": ["10,000 rows by number", "4 columns of taxi"],
  "open": ["Open the file", "10,000 columns"], "open hits": ["Open the file", "ClickBench"], "open zones": ["Open the file", "265 taxi zones"],
  "scan 1 column": ["Read 1 column", "of 10,000"], "scan 100 columns": ["Read 100 columns", "of 10,000"], "scan all": ["Read all columns", "10,000 columns"],
  "take 1, 4 columns": ["1 row by number", "4 columns of 10,000"], "take 1, all columns": ["1 row by number", "all of 10,000 columns"],
  "scan 1 column of wide": ["Read 1 column", "of 10,000"], "take 1 wide, 4 columns": ["1 row by number", "4 columns of 10,000"], "take 1 wide, all columns": ["1 row by number", "all of 10,000 columns"],
};
// The bars. Cases that a setting did not measure are left out, and its worst case is added when it is not here.
const GROUPS = {
  new: [
    ["Few bytes of large chunks, or the bytes as they are", ["scan noise", "take 100 noise", "query count of null floats", "take 1, groups of 1M", "take 1, all columns"]],
    ["Queries", ["query sens4", "query sens2", "query taxi4", "query taxi1", "query cb03", "query cb33", "query cb20", "query cb15"]],
    ["Rows by number, and whole tables", ["take 100 taxi", "take 1 hits", "take 100 hits", "scan sensors", "scan taxi", "scan hits"]],
  ],
  cold: [
    ["Queries", ["query sens4", "query sens2", "query taxi4", "query taxi1", "query cb33", "query cb20", "query cb15"]],
    ["Rows by number, and whole tables", ["scan noise", "take 100 taxi", "take 1 hits", "take 100 hits", "scan sensors", "scan taxi", "scan hits", "scan 1 column of wide", "take 1 wide, all columns"]],
  ],
  again: [["", ["scan noise", "scan noise, and add it up", "scan noise, 1 row", "scan noise, first batch", "scan two ids of hits", "scan sensors", "scan taxi", "scan hits"]]],
};

export const css = `
.vc-axis { font-size: .8rem; font-weight: 650; text-wrap: balance; margin: 0 0 .3rem !important; }
@media (min-width: 46.01rem) { .vc .hb { grid-template-columns: 16rem minmax(8rem, 1fr) max-content; } }      /* the bars start at one place in all states */
@media (max-width: 40rem) { .vc-three > :last-child { grid-column: 1 / -1; } }
`;

const ratio = (r) => r.on_ms / r.off_ms;
const median = (list) => { const v = [...list].sort((a, b) => a - b), m = v.length >> 1; return v.length % 2 ? v[m] : (v[m - 1] + v[m]) / 2; };

export default async function mount(el) {
  const [all, queries] = await Promise.all([loadData("verify"), loadData("queries")]);
  const query = Object.fromEntries(queries.map((q) => [`query ${q.name}`, q]));
  const name = (r) => (query[r.what] ? [query[r.what].label, query[r.what].what] : NAMES[r.what] ?? [r.what, ""]);
  const state = { file: "new", threads: 1 };
  const stage = h("div", { class: "w-stage vc" });
  const words = h("p", { class: "w-note", "aria-live": "polite" });
  const middle = stat("the median of all cases"), more = stat("cases more than 10% slower"), worst = stat("the worst case");

  function draw() {
    const file = FILES.find((f) => f.value === state.file);
    const cases = all.filter((r) => file.data.includes(r.data) && r.threads === state.threads);
    const top = cases.reduce((a, b) => (ratio(b) > ratio(a) ? b : a));
    const groups = GROUPS[state.file].map(([title, names]) => [title, names.map((n) => cases.find((r) => r.what === n)).filter(Boolean).sort((a, b) => ratio(b) - ratio(a))]);
    if (!groups.some(([, list]) => list.includes(top))) groups[state.file === "new" ? 0 : groups.length - 1][1].unshift(top);
    const rows = groups.flatMap(([title, list]) => list.map((r, i) => {
      const [label, sub] = name(r);
      return {
        head: i === 0 && title ? title : null, label, sub,
        values: [{ value: ratio(r), tone: "barrow", text: fmtX(ratio(r)) }],
        tip: `<p><b>${label}</b>${sub ? `, ${sub}` : ""}</p><div>without the check <b>${fmtMs(r.off_ms)}</b></div><div>with the check <b>${fmtMs(r.on_ms)}</b></div><div>difference <b>${fmtMs(Math.max(0, r.on_ms - r.off_ms))}</b></div>`,
      };
    }));
    // The scale starts below 1x only when a case is clearly faster with the check, which is noise.
    const values = rows.map((r) => r.values[0].value), high = Math.max(...values), low = Math.min(...values);
    const step = high > 1.6 ? 0.5 : 0.1, from = low < 1 - step / 5 ? 1 - step * Math.ceil((1 - low) / step) : 1;
    const ticks = Array.from({ length: Math.ceil((Math.max(high, 1 + 3 * step) - from) / step - 1e-9) + 1 }, (_, i) => Math.round((from + i * step) * 10) / 10);
    stage.replaceChildren(
      h("p", { class: "vc-axis" }, "Time with the check, divided by the time without it"),
      hbars({ rows, base: 1, ticks, format: (t) => `${t}x`, label: "Time with the check, divided by the time without" }),
      table(["Case", "Data or query", "Without", "With", "With ÷ without"], [...cases].sort((a, b) => ratio(b) - ratio(a)).map((r) => [...name(r), fmtMs(r.off_ms), fmtMs(r.on_ms), fmtX(ratio(r))]), `Show all ${cases.length} cases as a table`));

    const slower = cases.filter((r) => ratio(r) > 1.1).length;
    middle.set(fmtX(median(cases.map(ratio)))); more.set(`${slower} of ${cases.length}`); worst.set(fmtX(ratio(top)));
    const [label, sub] = name(top), threads = state.threads === 1 ? "one thread" : "8 threads";
    words.textContent = `${file.words}, on ${threads}: ${slower ? `${slower} of ${cases.length} cases ${slower === 1 ? "takes" : "take"}` : `none of the ${cases.length} cases takes`} more than 10% longer with the check. `
      + (slower ? `The worst is “${label}” (${sub}): ${fmtMs(top.off_ms)} without the check and ${fmtMs(top.on_ms)} with it.` : "A chunk that was checked once is not checked again.");
  }

  el.append(
    h("div", { class: "w-controls" },
      h("span", {}, h("span", { class: "w-label" }, "Threads"), " ", seg([{ value: 1, label: "1" }, { value: 8, label: "8" }], 1, (v) => { state.threads = v; draw(); })),
      h("span", {}, h("span", { class: "w-label" }, "File"), " ", seg(FILES, "new", (v) => { state.file = v; draw(); }))),
    stage, h("div", { class: "w-readout vc-three" }, middle, more, worst), words);
  draw();
}
