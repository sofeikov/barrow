// One query on 14.7 million taxi trips, done in two ways, with the bytes of each step.
//
//   Decode, then compute     read the pages, decompress them, decode every value to an array, compare, keep what passes
//   Compute while encoded    read the chunks, set up their small tables, compare the packed codes, decode what passes
//
// The left way is a reader of Parquet that decodes all values of the columns that the query needs. Good readers save a
// part of that. The right way is barrow, with its own rules: it decodes single values where fewer than 1 row in 10 of a
// row group passes, and whole blocks of 1,024 values elsewhere (SPARSE_SHARE in src/exec_scan.c).
//
// Measured: bytes in both files, bytes of the Parquet pages after decompression (from its footer), rows that pass, rows
// that barrow decodes, memory that barrow keeps for opened chunks, and all times. Computed: arrays = rows x 8 bytes,
// bitmap = 1 bit for each row. Data: journey.json from docsite/record_journey.py, memory.json, queries.json, switches.json.
//
// Attributes:
//   data-query   "taxi1" (default) or "taxi6"

import { h, loadData, seg, button, stat, fmtBytes, fmtMs, fmtN, fmtX } from "./util.js";
import { table } from "./charts.js";

const OPTIONS = [{ value: "taxi1", label: "Few rows pass" }, { value: "taxi6", label: "Most rows pass" }];

export const css = `
.jo-sql { font-family: var(--mono); font-size: .76rem; line-height: 1.5; color: var(--ink-soft); background: var(--code-bg); border: 1px solid var(--rule); border-radius: 8px; padding: .5rem .7rem; margin-bottom: 1rem; overflow-wrap: anywhere; }
.jo-lanes { display: grid; grid-template-columns: repeat(2, minmax(0, 1fr)); column-gap: 1.6rem; }
.jo-lane { font-weight: 700; font-size: .92rem; padding: 0 .6rem .35rem; }
.jo-lane span { display: block; font-weight: 400; font-size: .78rem; color: var(--muted); }
.jo-step { display: grid; grid-template-columns: subgrid; grid-column: 1 / -1; font: inherit; color: inherit; text-align: left; border: 1px solid transparent; border-top-color: var(--rule); background: transparent; padding: .55rem 0 .6rem; cursor: pointer; width: 100%; }
.jo-step:hover { background: color-mix(in srgb, var(--panel) 45%, transparent); }
.jo-step[aria-pressed="true"] { background: var(--panel); border-color: var(--rule-strong); border-radius: 8px; }
.jo-side { padding: 0 .6rem; min-width: 0; }
.jo-what { display: flex; justify-content: space-between; gap: .6rem; align-items: baseline; font-size: .84rem; line-height: 1.35; min-height: 1.35em; }
.jo-what b { font-weight: 650; } .jo-no { color: var(--muted); font-weight: 400; margin-right: .5rem; } .jo-what output { font-variant-numeric: tabular-nums; font-weight: 650; white-space: nowrap; }
.jo-bar { position: relative; display: flex; height: .95rem; margin-top: .35rem; background: linear-gradient(var(--rule), var(--rule)) left bottom / 100% 1px no-repeat; }
.jo-bar i { display: block; height: 100%; transition: width .5s; min-width: 0; }
.jo-bar i:last-child { border-radius: 0 4px 4px 0; }
.jo-bar .parquet { background: var(--c-parquet); } .jo-bar .barrow { background: var(--c-barrow); }
.jo-bar .parquet.lost, .w-legend i.jo-lost-p { background: color-mix(in srgb, var(--c-parquet) 28%, var(--bg-raised)); }
.jo-bar .barrow.lost, .w-legend i.jo-lost-b { background: color-mix(in srgb, var(--c-barrow) 28%, var(--bg-raised)); }
.jo-note { min-height: 4.5em; }
@media (max-width: 40rem) {
  .jo-lanes { grid-template-columns: minmax(0, 1fr); }
  .jo-lane { padding-left: 0; } .jo-head { display: none; }
  .jo-step { display: block; padding: .6rem 0; }
  .jo-side + .jo-side { margin-top: .6rem; }
  .jo-side::before { display: block; font-size: .72rem; color: var(--muted); }
  .jo-side.p::before { content: "Decode, then compute"; } .jo-side.b::before { content: "barrow"; }
  .jo-note { min-height: 0; }
}
`;

const MB = (n) => (n >= 1e7 ? `${fmtN(Math.round(n / 1e6))} MB` : fmtBytes(n));

// "1 trip in 83", or "7 trips in 10" where most pass.
function shareOf(passed, rows) {
  const share = passed / rows;
  return share < 0.2 ? `1 trip in ${Math.round(1 / share)}` : `${Math.round(share * 10)} trips in 10`;
}

function steps(q, memory) {
  const sum = (list, key) => list.reduce((total, c) => total + c[key], 0);
  const filter = q.columns.filter((c) => c.use === "filter"), result = q.columns.filter((c) => c.use === "result");
  const names = (list) => list.map((c) => c.name).join(" and ");
  const plain = (rows, list) => rows * sum(list, "width");
  const n = { columns: q.columns.length, filter: filter.length, result: result.length };
  const kept = plain(q.passed, result), arrays = plain(q.rows, q.columns), values = plain(q.decoded, result);
  const inBlocks = q.decoded > q.passed;
  const files = sum(q.columns, "barrow") / sum(q.columns, "compressed");
  return [
    {
      p: { what: "Read the pages", bytes: sum(q.columns, "compressed") },
      b: { what: "Read the chunks", bytes: sum(q.columns, "barrow") },
      note: `Both ways read ${n.columns} of the 18 columns, and leave the rest of the file alone. ${files > 1 ? `barrow even reads ${fmtX(files)} as many bytes, because Parquet has compressed its pages with zstd as well` : "Both read about the same number of bytes"}. `
        + "So the file is not where barrow saves anything. The difference comes after this step.",
    },
    {
      p: { what: "Decompress them", bytes: sum(q.columns, "pages") },
      b: { what: "Set up small tables", bytes: memory, most: true },
      note: `Parquet has compressed each page with zstd, so a reader has to undo that before it sees anything. barrow has nothing to decompress here. It compares the bytes with their checksum, and sets up the entries of dictionaries and the bounds of blocks. `
        + "The bar is an upper limit: it is the memory that the file keeps after the query, and a part of that is reserved and never filled.",
    },
    {
      p: { what: "Decode all values", bytes: arrays, useful: kept },
      b: { what: "Compare the packed numbers", bytes: q.rows / 8 * n.filter },
      note: `Here the ways part. The plain reader turns ${n.columns} columns into arrays: ${fmtN(q.rows)} rows × ${n.columns} columns × 8 bytes. The answer will use only the part in full colour. `
        + `In barrow, the ${n.filter > 1 ? "conditions" : "condition"} on ${names(filter)} ${n.filter > 1 ? "run" : "runs"} on the packed numbers. The result is one bit for each row${n.filter > 1 ? " and condition" : ""}: does it pass?`,
    },
    {
      p: { what: "Compare, keep what passes", bytes: kept },
      b: { what: inBlocks ? "Decode blocks with hits, keep what passes" : "Decode what passed", bytes: values, useful: kept },
      note: `${fmtN(q.passed)} trips pass. Both ways now hold the same values of ${result.length === 1 ? result[0].name : `${n.result} columns`}, and add them up. `
        + (inBlocks ? "So many rows pass that every block of 1,024 rows has some. barrow then decodes a block as a whole, so it decodes every value of these columns too, and drops the faint part."
          : "In barrow, these are the only rows whose values were ever decoded."),
    },
  ];
}

export default async function mount(el) {
  const [journeys, memory, queries, switches] = await Promise.all(["journey", "memory", "queries", "switches"].map(loadData));
  const state = { name: el.dataset.query || "taxi1", step: 2 };
  const sql = h("div", { class: "jo-sql" });
  const lanes = h("div", { class: "jo-lanes" });
  const note = h("p", { class: "w-note jo-note", "aria-live": "polite" });
  const left = stat("written to memory by the plain reader"), right = stat("written to memory by barrow, at most", "hot"), ratio = stat("as much from the plain reader, at least");
  const slower = stat("as long takes barrow, if it must decode before it compares (file already open)");
  const numbers = h("div");

  const bar = (tone, part, most) => {
    const useful = part.useful ?? part.bytes;
    const width = (n) => `width:${(n / most) * 100}%`;
    return h("div", { class: "jo-bar", "aria-hidden": "true" },
      h("i", { class: tone, style: `${width(useful)};min-width:2px` }), part.bytes > useful ? h("i", { class: `${tone} lost`, style: width(part.bytes - useful) }) : null);
  };
  const side = (cls, tone, part, most, i) => h("div", { class: `jo-side ${cls}` },
    h("div", { class: "jo-what" }, h("b", {}, h("span", { class: "jo-no" }, i + 1), part.what), h("output", {}, `${part.most ? "at most " : ""}${MB(part.bytes)}`)), bar(tone, part, most));

  function draw() {
    const q = journeys.find((x) => x.name === state.name);
    const all = steps(q, memory[q.name].barrow_bytes);
    const most = Math.max(...all.flatMap((s) => [s.p.bytes, s.b.bytes]));
    const measured = queries.find((x) => x.name === q.name).t1;
    const off = switches.find((x) => x.query === q.name);
    sql.replaceChildren(q.sql, h("br"), h("span", { style: "color: var(--muted)" }, `-- ${shareOf(q.passed, q.rows)} passes the filter`.replace("trips in 10 passes", "trips in 10 pass")));
    lanes.replaceChildren(
      h("div", { class: "jo-lane jo-head" }, "Decode, then compute", h("span", {}, "a plain reader of Parquet with zstd")),
      h("div", { class: "jo-lane jo-head" }, "Compute on the encoded data", h("span", {}, "barrow")),
      ...all.map((s, i) => h("button", { type: "button", class: "jo-step", "aria-pressed": String(i === state.step), onclick: () => { state.step = i; draw(); lanes.querySelectorAll(".jo-step")[i].focus(); } },
        side("p", "parquet", s.p, most, i), side("b", "barrow", s.b, most, i))));
    note.replaceChildren(h("b", {}, `Step ${state.step + 1} of ${all.length}. `), all[state.step].note);

    const written = (way) => all.slice(1).reduce((sum, s) => sum + s[way].bytes, 0) + (way === "b" && all[3].b.useful < all[3].b.bytes ? all[3].b.useful : 0);
    left.set(MB(written("p")));
    right.set(MB(written("b")));
    ratio.set(fmtX(written("p") / written("b")));
    slower.set(`${off.pushdown.toFixed(1)}x`);
    back.disabled = state.step === 0;
    next.disabled = state.step === all.length - 1;
    if (numbers.dataset.query === q.name) return; // a step does not change the table, so an open table stays open
    numbers.dataset.query = q.name;
    const details = table(["Step", "Decode, then compute", "barrow"],
      [...all.map((s, i) => [String(i + 1), `${s.p.what}: ${MB(s.p.bytes)}`, `${s.b.what}: ${s.b.most ? "at most " : ""}${MB(s.b.bytes)}`]),
        ["Time", `${fmtMs(measured.parquet)}, DuckDB on this Parquet file`, fmtMs(measured.new)]]);
    details.append(h("p", { class: "w-note" }, "The times are for one thread, a new file handle, and files in memory."));
    numbers.replaceChildren(details);
  }

  const back = button("Back", () => go(-1)), next = button("Next", () => go(1));
  // At either end one button is switched off. The focus moves to the other one then, or a keyboard would lose its place.
  const go = (by) => {
    state.step = Math.max(0, Math.min(3, state.step + by));
    draw();
    if (back.disabled) next.focus(); else if (next.disabled) back.focus();
  };
  el.append(
    h("div", { class: "w-controls" },
      h("span", {}, h("span", { class: "w-label" }, "Query"), " ", seg(OPTIONS, state.name, (v) => { state.name = v; draw(); })),
      h("span", {}, h("span", { class: "w-label" }, "Step"), " ",
        back, " ", next)),
    sql, lanes,
    h("div", { class: "w-legend" }, h("span", {}, h("i", { class: "parquet" }), h("i", { class: "barrow" }), "bytes of this step"),
      h("span", {}, h("i", { class: "jo-lost-p" }), h("i", { class: "jo-lost-b" }), "decoded, and thrown away after the filter")),
    note,
    h("div", { class: "w-readout" }, left, right, ratio, slower),
    numbers);
  draw();
}
