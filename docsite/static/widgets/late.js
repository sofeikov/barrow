// Late materialization: how much of a second column has to be decoded when only some rows passed the filter.
//
// The 128 cells are the blocks of one row group of 131,072 rows. The reader sets how many rows pass and how close together
// they lie. A block without such a row is not touched. The two bars compare the values that are decoded with those of a
// reader that decodes the column first and filters then.
//
// The model follows brw_x_filter(), brw_x_start() and brw_x_num() in src/exec_scan.c, and gather_packed() in
// src/node_num.c, for a column of packed numbers of 12 bits. No row left: the column is not opened. Fewer than one row in
// ten left: single values are read, but in a block with 64 of them or more the groups of 256 up to the last one are
// unpacked. This goes by vectors of 1,024 rows that passed, so a block that lies in two vectors is treated twice.
// Otherwise each block with a row that passed is decoded whole. It leaves out blocks of differences, which can
// only be decoded from their start, and other encodings, which have other limits. The rows are random with a fixed seed.
//
// Attributes:
//   data-share="0.1"    percent of the rows that pass at the start: one of SHARES
//   data-together="1"   rows that lie together at the start: one of TOGETHER

import { h, button, fmtN, range, rng, seg, stat } from "./util.js";
import { tooltip } from "./charts.js";

const BLOCK = 1024, BLOCKS = 128, ROWS = BLOCK * BLOCKS, GROUP = 256;
const FEW = 10;                 // SPARSE_SHARE: single values are read when fewer than one row in ten is left
const VECTOR = 1024;            // VEC: so many of the rows that passed are read in one step
const WIDTH = 12, MANY = 40 + 2 * WIDTH;        // many_fields(): from so many rows on, a block is unpacked
const SHARES = [0, 0.001, 0.003, 0.01, 0.03, 0.1, 0.3, 1, 3, 10, 30, 100];
const TOGETHER = [[1, "Alone"], [30, "By 30"], [1000, "By 1,000"], [ROWS, "In one piece"]];

export const css = `
.lt-pick { display: inline-flex; flex-wrap: wrap; gap: .5rem; align-items: center; }
.lt-blocks { display: grid; grid-template-columns: repeat(32, minmax(0, 1fr)); gap: 3px; }
.lt-block { aspect-ratio: 1; border: 1px dashed var(--rule-strong); border-radius: 4px; background: transparent; transition: background .18s; }
.lt-block.some { background: var(--hot-soft); border: 1px solid var(--hot); }
.lt-block.whole { background: var(--hot); border: 1px solid var(--hot); }
.lt-legend i { border: 1px solid var(--hot); box-sizing: border-box; } .lt-legend i.no { background: transparent; border: 1px dashed var(--rule-strong); } .lt-legend i.some { background: var(--hot-soft); } .lt-legend i.whole { background: var(--hot); }
.lt-bars { display: grid; grid-template-columns: max-content minmax(0, 1fr) max-content; gap: .45rem .9rem; align-items: center; font-size: .84rem; }
.lt-track { height: .85rem; position: relative; background: color-mix(in srgb, var(--rule) 45%, transparent); border-radius: 0 4px 4px 0; }
.lt-fill { position: absolute; inset: 0 auto 0 0; min-width: 2px; border-radius: 0 4px 4px 0; background: var(--c-other); transition: width .3s; } .lt-fill.hot { background: var(--c-barrow); }
.lt-title { font-size: .8rem; font-weight: 650; margin: 0 0 .5rem !important; } .lt-title.second { margin-top: 1.2rem !important; }
.lt-note { min-height: 3em; }
.lt .w-range output { min-width: 3.4rem; }
.lt-num { text-align: right; font-variant-numeric: tabular-nums; font-weight: 650; }
@media (max-width: 40rem) { .lt-blocks { grid-template-columns: repeat(16, minmax(0, 1fr)); } .lt-bars { grid-template-columns: minmax(0, 1fr) max-content; } .lt-track { grid-column: 1 / -1; grid-row: auto; } .lt-num { grid-column: 2; } .lt-bars .lt-name { grid-column: 1; } .lt-note { min-height: 7.5em; } }
`;

// The rows that pass, as a mask: pieces of `together` neighbours at random places, `wanted` rows in all.
function draw_rows(wanted, together, seed) {
  const random = rng(seed), mask = new Uint8Array(ROWS), piece = Math.min(together, wanted);
  if (wanted >= ROWS) return mask.fill(1);
  for (let left = wanted; left > 0;) {
    let at = Math.floor(random() * (ROWS - Math.min(piece, left) + 1));
    for (let k = Math.min(piece, left); k > 0 && at < ROWS; at++) if (!mask[at]) { mask[at] = 1; k--; left--; }
  }
  return mask;
}

// For each block: the rows that pass, whether it is unpacked and how often, and the values that are decoded.
function plan(mask) {
  const left = mask.reduce((a, b) => a + b, 0), single = left > 0 && left < Math.floor(ROWS / FEW);
  const blocks = Array.from({ length: BLOCKS }, () => ({ rows: 0, times: 0, values: 0 }));
  let before = 0;                                               // rows that passed in the blocks before
  blocks.forEach((block, b) => {
    const parts = new Map();                                    // for each vector: its rows in this block, and the last one
    for (let i = 0; i < BLOCK; i++) if (mask[b * BLOCK + i]) {
      const vector = single ? Math.floor((before + block.rows) / VECTOR) : 0;
      parts.set(vector, { rows: (parts.get(vector)?.rows ?? 0) + 1, last: i });
      block.rows++;
    }
    for (const { rows, last } of parts.values()) {
      const unpack = !single || rows >= MANY;
      block.times += unpack ? 1 : 0;
      block.values += !single ? BLOCK : unpack ? (Math.floor(last / GROUP) + 1) * GROUP : rows;
    }
    before += block.rows;
  });
  return { left, single, blocks, values: blocks.reduce((a, b) => a + b.values, 0) };
}

export default async function mount(el) {
  const at = (list, wanted, other) => { const i = list.indexOf(Number(wanted)); return wanted === undefined || i < 0 ? other : i; };
  const state = { share: at(SHARES, el.dataset.share, 5), together: TOGETHER[at(TOGETHER.map((t) => t[0]), el.dataset.together, 0)][0], seed: 11 };
  const grid = h("div", { class: "lt-blocks", role: "img" });
  const verdict = h("p", { class: "w-verdict", "aria-live": "polite" }), note = h("p", { class: "w-note lt-note" });
  const passed = stat(`of ${fmtN(ROWS)} rows pass`), touched = stat("of 128 blocks have such a row", "hot"), decoded = stat(`of ${fmtN(ROWS)} values decoded`, "hot"), saved = stat("saving against decoding first", "good");
  const fill = h("div", { class: "lt-fill hot" }), number = h("div", { class: "lt-num" });
  const words = (share) => (share === 0 ? "none" : `${share}%`);

  function draw() {
    const share = SHARES[state.share], p = plan(draw_rows(Math.round((ROWS * share) / 100), state.together, state.seed));
    const live = p.blocks.filter((b) => b.rows).length;
    grid.replaceChildren(...p.blocks.map((b, i) => {
      const cell = h("div", { class: `lt-block ${b.rows ? (b.times ? "whole" : "some") : ""}`.trim() });
      tooltip(cell, `<p>Block ${i}</p><div>rows that pass <b>${fmtN(b.rows)}</b></div><div>values decoded <b>${fmtN(b.values)}</b></div>`);
      return cell;
    }));
    grid.setAttribute("aria-label", `128 blocks. ${live} have a row that passes.`);
    fill.style.width = `${(100 * p.values) / ROWS}%`;
    fill.style.display = p.values ? "" : "none";
    number.textContent = fmtN(p.values);
    passed.set(fmtN(p.left)); touched.set(String(live)); decoded.set(fmtN(p.values));
    const times = p.values ? ROWS / p.values : 0;
    saved.set(p.values === 0 ? "all" : times >= 1.05 ? `${times >= 10 ? fmtN(Math.round(times)) : times.toFixed(1)}x` : "none");
    saved.classList.toggle("good", p.values === 0 || times >= 1.05);
    verdict.className = `w-verdict ${times >= 1.5 || !p.values ? "good" : "bad"}`;
    verdict.textContent = p.left === 0 ? "No row passes. The second column is not even opened."
      : `${fmtN(p.left)} of ${fmtN(ROWS)} rows ${p.left === 1 ? "passes" : "pass"}, in ${live} of 128 blocks. barrow decodes ${fmtN(p.values)} ${p.values === 1 ? "value" : "values"} of the second column${times >= 1.05 ? ` and not ${fmtN(ROWS)}` : ": all of them"}.`;
    note.textContent = p.left === 0 ? "The figure shows one row group. barrow decides anew in each one." : p.single
      ? `Less than a tenth of the rows is left, so barrow reads single values. In a block with ${MANY} or more of them it unpacks groups of 256 values, because that is quicker.${p.blocks.some((b) => b.times > 1) ? " It takes 1,024 of the rows at a time, so where one such part ends within a block, the block is unpacked twice." : ""}`
      : "A tenth of the rows or more is left, so barrow decodes each block that has one of them as a whole.";
  }

  el.append(
    h("div", { class: "w-controls" },
      range({ label: "Rows that pass", min: 0, max: SHARES.length - 1, value: state.share, format: (i) => words(SHARES[i]), onInput: (i) => { state.share = i; draw(); } }),
      h("span", { class: "lt-pick" }, h("span", { class: "w-label" }, "They lie"), seg(TOGETHER.map(([value, label]) => ({ value, label })), state.together, (v) => { state.together = v; draw(); })),
      button("Other rows", () => { state.seed++; draw(); })),
    h("p", { class: "lt-title" }, "The second column of one row group, in 128 blocks of 1,024 values"), grid,
    h("div", { class: "w-legend lt-legend" }, h("span", {}, h("i", { class: "no" }), "not touched"), h("span", {}, h("i", { class: "some" }), "single values read"), h("span", {}, h("i", { class: "whole" }), "unpacked in groups or whole")),
    h("p", { class: "lt-title second" }, "Values of the second column that are decoded"),
    h("div", { class: "lt-bars" },
      h("div", { class: "lt-name" }, "Decode first, then filter"), h("div", { class: "lt-track" }, h("div", { class: "lt-fill", style: "width:100%" })), h("div", { class: "lt-num" }, fmtN(ROWS)),
      h("div", { class: "lt-name" }, "Filter first"), h("div", { class: "lt-track" }, fill), number),
    verdict, h("div", { class: "w-readout" }, passed, touched, decoded, saved), note);
  el.classList.add("lt");
  draw();
}
