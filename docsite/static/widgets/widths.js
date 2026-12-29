// Why each block has a width of its own: the bits for each value in the 128 blocks of one real row group, against the one
// width that all of them would need together. Three columns show the three cases: blocks that help much, blocks that
// cannot help because the rows are in random order, and a column where the patches do nearly all of the work.
//
// The bars are the header of the packed node in the file. The numbers for one common width are computed from the values:
// without patches, and with the best base, width and patches for the row group as a whole. docsite/record_numbers.py
// records both.

import { h, s, seg, stat, loadData, fmtBytes, fmtN } from "./util.js";
import { table, tooltip } from "./charts.js";

const BLOCK = 1024, TICK = 8;
const W = 760, H = 222, LEFT = 30, TOP = 12, BOTTOM = 26;

export const css = `
.wdt-stage svg { width: 100%; min-width: 0; }
.wdt-bar { fill: var(--e-bitpack); }
.wdt-hit { fill: transparent; } .wdt-hit:hover { fill: color-mix(in srgb, var(--ink) 10%, transparent); }
.wdt-one { stroke: var(--ink); stroke-width: 1.4; stroke-dasharray: 5 4; }
.w svg text.wdt-t { font-size: 11.5px; } .w svg text.wdt-label { font-size: 12.5px; font-weight: 650; paint-order: stroke; stroke: var(--bg-raised); stroke-width: 6px; stroke-linejoin: round; }
@media (max-width: 40rem) { .w svg text.wdt-t { font-size: 28px; } .w svg text.wdt-label { font-size: 28px; }
  .wdt .w-readout { grid-template-columns: 1fr 1fr; } .wdt .w-readout > :last-child { grid-column: 1 / -1; } }
`;

export default async function mount(el) {
  const { widths: columns } = await loadData("numbers");
  const stage = h("div", { class: "w-stage wdt-stage" }), note = h("p", { class: "w-note", "aria-live": "polite" }), numbers = h("div", {});
  const one = stat("one width for all blocks"), patched = stat("one width, and patches"), own = stat("a width for each block, and patches", "hot");

  function draw(column) {
    const { widths, patches } = column, top = column.one.clean.width, most = Math.ceil(Math.max(top, ...widths) / TICK) * TICK;
    const small = el.clientWidth < 560, height = small ? 424 : H, left = small ? 50 : LEFT, bottom = small ? 48 : BOTTOM, high = small ? 78 : TOP + 22;
    const y = (bits) => high + (1 - bits / most) * (height - high - bottom), step = (W - left) / widths.length;
    const svg = s("svg", { viewBox: `0 0 ${W} ${height}`, role: "img", "aria-label": `Bits for each value in ${widths.length} blocks, from ${Math.min(...widths)} to ${Math.max(...widths)}. One width for all would be ${top}.` });
    const grid = s("g", { class: "grid axis" });
    for (let t = 0; t <= most; t += TICK) grid.append(s("line", { x1: left, x2: W, y1: y(t), y2: y(t) }), s("text", { class: "wdt-t", x: left - 7, y: y(t) + (small ? 10 : 4), "text-anchor": "end" }, t));
    grid.append(s("text", { class: "wdt-t", x: 0, y: small ? 26 : 11 }, "bits for each value"), s("text", { class: "wdt-t", x: left, y: height - 6 }, "block 1"), s("text", { class: "wdt-t", x: W, y: height - 6, "text-anchor": "end" }, `block ${widths.length}`));
    svg.append(grid);
    widths.forEach((bits, b) => {
      svg.append(s("rect", { class: "wdt-bar", x: left + b * step + .6, width: step - 1.2, y: y(bits), height: y(0) - y(bits) }));
      const hit = s("rect", { class: "wdt-hit", x: left + b * step, width: step, y: high, height: y(0) - high });
      tooltip(hit, `<b>Block ${b + 1}</b><div><span>rows</span><span>${fmtN(b * BLOCK + 1)} to ${fmtN((b + 1) * BLOCK)}</span></div><div><span>bits for each value</span><span>${bits}</span></div><div><span>patches</span><span>${patches[b]}</span></div>`);
      svg.append(hit);
    });
    svg.append(s("line", { class: "wdt-one", x1: left, x2: W, y1: y(top), y2: y(top) }),
      s("text", { class: "wdt-label", x: left + 6, y: y(top) - 6 }, `one width for all: ${top} bits`));
    stage.replaceChildren(svg);
  }

  function show(column) {
    const { widths, patches, one: common, bytes } = column, mean = widths.reduce((a, b) => a + b) / widths.length, count = patches.reduce((a, b) => a + b);
    draw(column);
    one.set(fmtBytes(common.clean.bytes));
    patched.set(fmtBytes(common.patched.bytes));
    own.set(fmtBytes(bytes));
    const low = Math.min(...widths), high = Math.max(...widths), gain = 1 - bytes / common.patched.bytes;
    const range = low === high ? `Every block needs ${low} bits.` : `The blocks need ${low} to ${high} bits, ${mean.toFixed(1)} on average, with ${fmtN(count)} patches among ${fmtN(column.rows)} values.`;
    note.textContent = `Shown: ${column.what}. ${range} `
      + (low === high ? "Each block of 1,024 random rows covers the whole range, so its own width is no smaller than the common one."
        : gain > .1 ? `All together they would need ${common.clean.width}, and patches change little: the values drift, and a block sees only a part of the range.`
          : `All together they would need ${common.clean.width}. But that is the work of a few values that are far off. With ${fmtN(common.patched.patches)} patches, one width of ${common.patched.width} bits would do nearly as well as widths for each block.`);
    numbers.replaceChildren(table(["Block", "Bits for each value", "Patches"], widths.map((w, b) => [b + 1, w, patches[b]])));
  }

  let shown = columns[0];
  el.classList.add("wdt");
  el.append(
    h("div", { class: "w-controls" }, seg(columns.map((c, i) => ({ value: i, label: c.name })), 0, (i) => { shown = columns[i]; show(shown); })),
    stage, note, h("div", { class: "w-readout" }, one, patched, own), numbers);
  show(shown);
  let width = el.clientWidth;
  new ResizeObserver(() => { if (width !== el.clientWidth) { width = el.clientWidth; draw(shown); } }).observe(el);
}
