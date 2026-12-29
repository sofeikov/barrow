// Which encoding fits which numbers: the real size of twelve columns of 131,072 rows, with each encoding alone and with
// the writer's choice. The dots show the first 1,024 values, so that the eye finds the pattern before the bars name it.
//
// docsite/record.py wrote each column with one encoding at a time (bit-packing stays allowed beside it, for the numbers
// inside), and took the size of the column from the footer. An encoding has no bar when it does not apply, or when the
// writer took bit-packing or whole bytes instead because they were smaller. The dots come from docsite/record_numbers.py.
//
// Attributes:
//   data-shape  the name of the column that the figure opens with

import { h, s, stat, loadData, fmtBytes, fmtN } from "./util.js";
import { hbars, table } from "./charts.js";

const DOTS = 60;            // the recorded dots lie between 0 and this
const TILE = { w: 120, h: 44, pad: 4 };
const TICKS = [0, 16, 32, 48, 64];
const FIRST = "Times on full seconds";
// The recorded name says "sorted", but the values are in random order; only equal ones stand together.
const NAMES = { "Sorted keys that repeat": "Keys that repeat" };
const LARGEST_EXACT = 2 ** 53;

// In the order of the page. `needs` says when an encoding can have a bar at all.
const ENCODINGS = [
  { id: "raw", name: "Whole bytes", sub: "RAW", needs: "" },
  { id: "bitpack", name: "Bit-packing", sub: "BITPACK: FOR or DELTA", needs: "whole numbers" },
  { id: "scale", name: "Common divisor", sub: "SCALE", needs: "whole numbers with a common divisor of at least 2" },
  { id: "decimal", name: "Decimals", sub: "DECIMAL", needs: "64-bit floats that have few decimals" },
  { id: "rle", name: "Runs", sub: "RLE", needs: "equal values next to each other" },
  { id: "sparse", name: "One frequent value", sub: "SPARSE", needs: "one value in at least half of the rows" },
  { id: "const", name: "One value", sub: "CONST", needs: "the same value in all rows" },
  { id: "dict", name: "Dictionary", sub: "DICT", needs: "few different values, and codes that are smaller than the packed numbers" },
];

export const css = `
.shp-tiles { display: grid; grid-template-columns: repeat(6, minmax(0, 1fr)); gap: 7px; }
.shp-tile { font: inherit; color: var(--muted); text-align: left; padding: .45rem .5rem .5rem; border: 1px solid var(--rule-strong); border-radius: 9px; background: var(--bg-raised); cursor: pointer; min-width: 0; display: flex; flex-direction: column; gap: .35rem; }
.shp-tile svg { display: block; width: 100%; height: auto; min-width: 0; }
.shp-tile path { stroke: var(--muted); stroke-width: 1.7; stroke-linecap: round; fill: none; opacity: .75; }
.shp-tile span { font-size: .74rem; line-height: 1.25; }
.shp-tile:hover { border-color: var(--hot); }
.shp-tile[aria-pressed="true"] { border-color: var(--ink); box-shadow: 0 0 0 1px var(--ink); color: var(--ink); font-weight: 650; }
.shp-tile[aria-pressed="true"] path { stroke: var(--hot); opacity: 1; }
.w p.shp-what { margin: 1.1rem 0 .2rem; font-size: .95rem; line-height: 1.45; }
.w p.shp-first { margin: 0 0 1rem; font-family: var(--mono); font-size: .78rem; color: var(--muted); line-height: 1.6; overflow-wrap: anywhere; }
${ENCODINGS.map(({ id }) => `.shp .hb-bar.shp-${id} { background: var(--e-${id}); }`).join("\n")}
.w p.shp-h { font-size: .84rem; font-weight: 650; margin: 1.3rem 0 .4rem; line-height: 1.4; }
.shp ul.shp-tree { list-style: none; margin: 0; padding: 0; font-size: .87rem; line-height: 1.5; }
.shp ul.shp-tree ul { list-style: none; margin: .35rem 0 0 .55rem; padding: 0 0 0 .9rem; border-left: 2px solid var(--rule-strong); }
.shp ul.shp-tree li { margin: 0 0 .35rem; padding: 0; }
.shp ul.shp-tree li::before, .shp ul.shp-tree li::marker { content: none; }
.shp-tree i { display: inline-block; width: .7rem; height: .7rem; border-radius: 3px; margin-right: .45rem; vertical-align: -.03rem; }
.shp-tree em { font-style: normal; color: var(--muted); }
.shp-code { font-size: .78rem; color: var(--muted); }
.shp .shp-code code { white-space: normal; overflow-wrap: anywhere; }
.w p.shp-none { font-size: .8rem; color: var(--muted); margin: .7rem 0 0; line-height: 1.5; }
@media (max-width: 40rem) { .shp-tiles { grid-template-columns: repeat(3, minmax(0, 1fr)); gap: 5px; } .shp-tile { padding: .35rem .35rem .4rem; } .shp-tile span { font-size: .7rem; }
  .shp .w-readout { grid-template-columns: 1fr 1fr; } .shp .w-readout > :last-child { grid-column: 1 / -1; } }
`;

// "rle[491](bitpack<delta:12.0>, raw8)" from File.describe() as { name, size, detail, kids }.
export function parseTree(text) {
  let at = 0;
  const node = () => {
    const [all, name, size, detail] = text.slice(at).match(/^([a-z_]+\d*)(?:\[(\d+)\])?(?:<([^>]*)>)?/);
    at += all.length;
    const kids = [];
    if (text[at] === "(") {
      do { at++; while (text[at] === " ") at++; kids.push(node()); } while (text[at] === ",");
      at++;
    }
    return { name, size: Number(size), detail, kids };
  };
  return node();
}

// What a node does in words, and what each of its kids is for.
function inWords({ name, size, detail }) {
  if (name.startsWith("raw")) {
    const bytes = Number(name.slice(3)) / 8;
    return { id: "raw", text: bytes ? `Whole bytes, ${bytes} for each number.` : "Whole bytes, and the numbers need none.", kids: [] };
  }
  if (name === "bitpack") {
    const [, mode, bits, patches] = detail.match(/^(\w+):([\d.]+)(\+patches)?/);
    const form = { for: "Each number minus the minimum of its block (FOR)", delta: "Differences from one number to the next (DELTA)", mixed: "FOR in some blocks, DELTA in others" }[mode];
    return { id: "bitpack", text: `${form}: ${bits} bits for each number on average${patches ? ", and patches" : ""}.`, kids: [] };
  }
  return {
    const: { id: "const", text: "One value, stored once.", kids: [] },
    decimal: { id: "decimal", text: "Each float as a whole number with a scale, and the whole numbers packed.", kids: [] },
    scale: { id: "scale", text: `The minimum subtracted, and the rest divided by ${fmtN(size)}.`, kids: ["what is left"] },
    dict: { id: "dict", text: `A dictionary of ${fmtN(size)} values.`, kids: ["a code for each row", "the values"] },
    rle: { id: "rle", text: `${fmtN(size)} runs of equal values.`, kids: ["where each run ends", "the value of each run"] },
    sparse: { id: "sparse", text: `One frequent value, and a list of ${fmtN(size)} others.`, kids: ["the positions of the others", "their values"] },
  }[name];
}

function drawTree(node, role) {
  const { id, text, kids } = inWords(node);
  return h("li", {}, h("i", { style: `background:var(--e-${id})` }), role ? h("em", {}, `${role}: `) : null, text,
    node.kids.length ? h("ul", {}, node.kids.map((kid, i) => drawTree(kid, kids[i]))) : null);
}

const bitsText = (bits) => `${bits >= 9.95 ? bits.toFixed(0) : bits >= .095 ? bits.toFixed(1) : bits.toPrecision(1)} bits`;
// JSON numbers above 2^53 lose their last digits, so only the first ones are shown.
const valueText = (v) => (Math.abs(v) > LARGEST_EXACT ? `${fmtN(Math.trunc(v / 1e12))},…` : Number.isInteger(v) ? fmtN(v) : String(v).replace("-", "−"));

export default async function mount(el) {
  const [{ rows, shapes }, { dots }] = await Promise.all([loadData("shapes"), loadData("numbers")]);
  const bitsOf = (bytes) => (bytes * 8) / rows, nameOf = (shape) => NAMES[shape.name] ?? shape.name;
  const what = h("p", { class: "shp-what", "aria-live": "polite" }), first = h("p", { class: "shp-first" });
  const chart = h("div", {}), none = h("p", { class: "shp-none" }), tree = h("ul", { class: "shp-tree" }), code = h("p", { class: "shp-none shp-code" }), numbers = h("div", {});
  const plain = stat("with 8 bytes for each number"), taken = stat("in the file", "hot"), factor = stat("times smaller");

  const tiles = shapes.map((shape) => {
    const list = dots[shape.name], x = (i) => TILE.pad + (i / (list.length - 1)) * (TILE.w - 2 * TILE.pad), y = (v) => TILE.h - TILE.pad - (v / DOTS) * (TILE.h - 2 * TILE.pad);
    return h("button", { type: "button", class: "shp-tile", onclick: () => show(shape) },
      s("svg", { viewBox: `0 0 ${TILE.w} ${TILE.h}`, "aria-hidden": "true" }, s("path", { d: list.map((v, i) => `M${x(i).toFixed(1)} ${y(v).toFixed(1)}h0`).join("") })),
      h("span", {}, nameOf(shape)));
  });

  function show(shape) {
    tiles.forEach((tile, i) => tile.setAttribute("aria-pressed", shapes[i] === shape ? "true" : "false"));
    what.replaceChildren(h("b", {}, nameOf(shape)), `: ${shape.what}.`);
    first.textContent = `${shape.first.map(valueText).join("  ")}  …`;
    const there = ENCODINGS.filter(({ id }) => shape.alone[id]), missing = ENCODINGS.filter(({ id }) => !shape.alone[id]);
    const chosen = inWords(parseTree(shape.encoding)).id;
    const tip = ({ bytes, encoding }) => `<b>${encoding.replaceAll("<", "&lt;")}</b><div><span>in the file</span><span>${fmtN(bytes)} bytes</span></div><div><span>for each number</span><span>${bitsText(bitsOf(bytes))}</span></div>`;
    const bar = (label, sub, entry, tone, head) => ({ label, sub, head, tip: tip(entry), values: [{ value: bitsOf(entry.bytes), tone: `shp-${tone}`, text: bitsText(bitsOf(entry.bytes)) }] });
    chart.replaceChildren(hbars({
      rows: [...there.map(({ id, name, sub }, i) => bar(name, sub, shape.alone[id], id, i ? null : "Each encoding alone: bits for each number")),
        bar(ENCODINGS.find(({ id }) => id === chosen).name, null, shape, chosen, "What the writer takes")],
      ticks: TICKS, label: `Bits for each number of "${nameOf(shape)}"`,
    }));
    none.replaceChildren(h("b", {}, "No bar: "), shape.alone.const ? "all others. Equal numbers take 0 bytes for each row already, so there is nothing left to save."
      : `${missing.map(({ name, needs }) => `${name} (needs ${needs})`).join("; ")}.`);
    tree.replaceChildren(drawTree(parseTree(shape.encoding)));
    code.replaceChildren(h("code", {}, "describe()"), " calls this ", h("code", {}, shape.encoding), ".");
    plain.set(fmtBytes(shape.plain));
    taken.set(fmtBytes(shape.bytes));
    const times = shape.plain / shape.bytes;
    factor.set(times < 1.005 ? "1.0" : times < 10 ? times.toFixed(1) : fmtN(Math.round(times)));
    numbers.replaceChildren(table(["Encoding", "Bytes", "Bits for each number", "In the file"],
      [...there.map(({ id, name }) => [name, shape.alone[id]]), ["The writer's choice", shape]].map(([name, e]) => [name, fmtN(e.bytes), bitsText(bitsOf(e.bytes)).replace(" bits", ""), e.encoding])));
  }

  el.classList.add("shp");
  el.append(h("div", { class: "shp-tiles", role: "group", "aria-label": "Columns to choose from" }, tiles), what, first, chart, none,
    h("p", { class: "shp-h" }, "The writer's choice in words"), tree, code,
    h("div", { class: "w-readout" }, plain, taken, factor), numbers);
  show(shapes.find(({ name }) => name === (el.dataset.shape || FIRST)) ?? shapes[0]);
}
