// The 130 columns of the three data sets: how the writer stored each one, and what that takes next to Parquet with zstd.
//
// The list can be filtered and sorted. In each row, two bars compare barrow with Parquet, and nested boxes show the
// encoding tree of the first row group. Choosing a row draws its tree larger and says it in sentences, in the panel below the
// list: the panel has another height for each column, and above the list it would move the rows away from the pointer.
// The figure teaches to read the output of File.describe(), and which kind of data ends in which encoding.
//
// The bytes are those of the whole file. The tree is only the one of the first row group, because each row group chooses
// for itself. The panel says how many row groups have the same tree.
//
// Data: data/columns.json (docsite/record.py) and `shapes` in data/choosing.json (docsite/record_choosing.py).
//
// Attributes:
//   data-column="hits.URL"   the column that is explained at the start

import { h, fmtBytes, fmtN, loadData, seg, stat } from "./util.js";

const DATA = { hits: "ClickBench", taxi: "Taxi", sensors: "Sensors" };
// name in the tree: the kind of colour, the word in the box, the word in the filter
const KINDS = {
  dict: ["dict", "dictionary"], rle: ["rle", "runs"], sparse: ["sparse", "exceptions"], bitpack: ["bitpack", "bit-packed"], scale: ["scale", "divisor"],
  decimal: ["decimal", "decimals"], const: ["const", "one value"], fsst: ["text", "FSST text"], zstd: ["text", "zstd text"], str: ["text", "plain text"], raw: ["raw", "bytes"], null: ["const", "all null"],
};
const ROLES = { dict: ["codes", "entries"], rle: ["ends", "values"], sparse: ["places", "values"], scale: ["quotients"], fsst: ["starts"], str: ["starts"], zstd: ["starts"] };
const SORTS = {
  bytes: ["Largest first", (a, b) => b.bytes - a.bytes],
  worse: ["Worst against Parquet", (a, b) => b.ratio - a.ratio],
  better: ["Best against Parquet", (a, b) => a.ratio - b.ratio],
  file: ["Order in the file", (a, b) => a.at - b.at],
  name: ["Name", (a, b) => a.name.localeCompare(b.name)],
};

export const css = `
.cl-panel { border: 1px solid var(--rule); border-radius: 10px; margin-top: 1rem; padding: .9rem 1rem 1rem; background: color-mix(in srgb, var(--panel) 45%, transparent); }
.cl-name { font-size: 1.05rem; font-weight: 700; overflow-wrap: anywhere; } .cl-name span { font-weight: 400; font-size: .82rem; color: var(--muted); margin-left: .5rem; }
.cl-facts { font-size: .86rem; margin: .15rem 0 .8rem !important; }
.cl-tree { overflow-x: auto; padding-bottom: .2rem; }
.cl-code { font-family: var(--mono); font-size: .76rem; color: var(--muted); margin: .6rem 0 0 !important; overflow-wrap: anywhere; }
.cl-box { --k: var(--e-raw); --f: var(--e-raw-soft); display: inline-flex; gap: .35rem; align-items: stretch; border: 1px solid var(--k); background: var(--f); border-radius: 6px; padding: .16rem .38rem; font-size: .72rem; line-height: 1.35; vertical-align: top; color: var(--ink); }
.cl-box > .cl-word { align-self: center; white-space: nowrap; } .cl-small .cl-box { gap: .25rem; padding: .12rem .28rem; } .cl-box .cl-word small { font-size: .69rem; color: var(--ink-soft); margin-left: .25rem; font-variant-numeric: tabular-nums; }
.cl-tree .cl-box { padding: .4rem .55rem .45rem; font-size: .8rem; gap: .6rem; border-radius: 8px; }
.cl-tree .cl-word { font-weight: 650; } .cl-tree .cl-word small { display: block; margin: 0; font-weight: 400; font-size: .74rem; }
.cl-kid { display: flex; flex-direction: column; gap: .15rem; } .cl-kid > em { font-style: normal; font-size: .7rem; color: var(--ink-soft); } .cl-kid > .cl-box { flex: 1; }
${["const", "bitpack", "dict", "rle", "sparse", "decimal", "scale", "text", "raw"].map((k) => `.cl-box.${k} { --k: var(--e-${k}); --f: var(--e-${k}-soft); }`).join("\n")}
.cl-say { margin: .8rem 0 0 !important; padding: 0 !important; list-style: none; font-size: .86rem; line-height: 1.5; }
.cl-say ul { list-style: none; margin: 0 !important; padding: 0 0 0 1.1rem !important; }
.cl-say li { margin: .22rem 0 !important; padding-left: .7rem; border-left: 3px solid var(--k); }
.cl-say b { font-weight: 650; }
${["const", "bitpack", "dict", "rle", "sparse", "decimal", "scale", "text", "raw"].map((k) => `.cl-say li.${k} { --k: var(--e-${k}); }`).join("\n")}
.cl-find { font: inherit; font-size: .86rem; padding: .36rem .6rem; border-radius: 8px; border: 1px solid var(--rule-strong); background: var(--bg-raised); color: var(--ink); width: 9.5rem; }
.cl-list { max-height: 21rem; overflow-y: auto; border: 1px solid var(--rule); border-radius: 10px; }
.cl-row { font: inherit; width: 100%; text-align: left; background: none; border: 0; border-bottom: 1px solid var(--rule); color: var(--ink); cursor: pointer; padding: .45rem .7rem; display: grid; grid-template-columns: 10.5rem 7rem 8.5rem minmax(0, 1fr); gap: .3rem 1rem; align-items: center; }
.cl-row:last-child { border-bottom: 0; } .cl-row:hover { background: color-mix(in srgb, var(--panel) 60%, transparent); }
.cl-row.on { background: var(--hot-soft); box-shadow: inset 3px 0 0 var(--hot); }
.cl-row:focus-visible { outline: 2px solid var(--hot); outline-offset: -2px; }
.cl-id { font-size: .82rem; font-weight: 600; overflow-wrap: anywhere; line-height: 1.25; } .cl-id span { display: block; font-weight: 400; font-size: .72rem; color: var(--muted); }
.cl-bars { display: grid; gap: 2px; } .cl-bars i { display: block; height: .5rem; border-radius: 0 3px 3px 0; min-width: 2px; background: var(--c-barrow); } .cl-bars i.parquet { background: var(--c-parquet); }
.cl-num { font-size: .78rem; line-height: 1.35; font-variant-numeric: tabular-nums; } .cl-num span { display: block; font-size: .72rem; color: var(--muted); white-space: nowrap; }
.cl-row .cl-small { overflow: hidden; -webkit-mask-image: linear-gradient(90deg, #000 calc(100% - 1.4rem), transparent); mask-image: linear-gradient(90deg, #000 calc(100% - 1.4rem), transparent); }
@media (max-width: 78rem) { .cl-row { grid-template-columns: 8.6rem 4.6rem 6.4rem minmax(0, 1fr); gap: .3rem .8rem; } }
.cl-empty { padding: 1.4rem; text-align: center; color: var(--muted); }
@media (max-width: 40rem) {
  .cl-row { grid-template-columns: minmax(0, 1fr) 7.7rem; } .cl-row .cl-bars { grid-column: 1; grid-row: 2; } .cl-row .cl-num { grid-column: 2; grid-row: 1 / 3; text-align: right; } .cl-row .cl-small { grid-column: 1 / -1; }
  .cl-panel { padding: .8rem; } .cl-name span { display: block; margin: 0; } .cl-find { width: 100%; }
  .cl-say ul { padding-left: .5rem !important; }
}
`;

// "dict[5](sparse[2](bitpack<for:1.0>, const), front str(raw8))" as { name, count, arg, front, kids }.
function parse(text) {
  let at = 0;
  const node = () => {
    const front = text.startsWith("front ", at);
    if (front) at += 6;
    const [all, name, bits, count, arg] = text.slice(at).match(/^([a-z]+)(\d*)(?:\[(\d+)\])?(?:<([^>]*)>)?/);
    at += all.length;
    const out = { name, bits: bits === "" ? null : Number(bits), count: count ? Number(count) : null, arg: arg ?? null, front, kids: [] };
    if (text[at] === "(") {
      do { at += text[at] === "," ? 2 : 1; out.kids.push(node()); } while (text[at] === ",");
      at++;
    }
    return out;
  };
  return node();
}

const names = (node) => [node.name, ...node.kids.flatMap(names)];
const shape = (tree) => tree.replace(/<[^>]*>|\[\d+\]/g, "");
const width = (node) => { const m = node.arg.match(/^(\w+):([\d.]+)(\+patches)?$/); return { mode: m[1], bits: Number(m[2]), patches: Boolean(m[3]) }; };
const plural = (n, one, many) => `${fmtN(n)} ${n === 1 ? one : many}`;

function detail(node) {
  if (node.name === "raw") return `${node.bits} bits`;
  if (node.name === "bitpack") { const w = width(node); return `${w.mode === "delta" ? "differences, " : ""}${w.bits.toFixed(1)} bits`; }
  if (node.name === "scale") return `÷ ${fmtN(node.count)}`;
  if (node.front) return "without shared beginnings";
  return node.count === null ? "" : fmtN(node.count);
}

// `roles` is for the large tree: with the numbers of each node, and the part that each kid plays.
function box(node, roles) {
  const [kind, word] = KINDS[node.name] ?? ["raw", node.name], more = roles && detail(node);
  return h("span", { class: `cl-box ${kind}` }, h("span", { class: "cl-word" }, word, more ? h("small", {}, more) : null),
    node.kids.map((kid, i) => (roles ? h("span", { class: "cl-kid" }, h("em", {}, ROLES[node.name]?.[i] ?? ""), box(kid, true)) : box(kid, false))));
}

// One sentence or two for a node. Only the first node of a tree, the `root`, has rows, which may be null.
function sentence(node, type, root) {
  const n = node.count;
  switch (node.name) {
    case "null": return "Every row is null, so nothing is stored but this fact.";
    case "const": return root ? "Every row has the same value or is null, so one value is stored." : "All of them are equal, so one value is stored.";
    case "raw": return node.bits === 0 ? "All of them are equal, so only the first is stored." : node.bits === 64 ? "Stored as they are, 8 bytes each. Nothing made them smaller." : `Stored in ${plural(node.bits / 8, "byte", "bytes")} each, counted from the smallest one.`;
    case "bitpack": {
      const { mode, bits, patches } = width(node);
      const each = mode === "delta" ? "the difference to the one before" : mode === "for" ? "the distance from the smallest one of its block" : "the distance from the smallest one of its block, or the difference to the one before";
      const size = bits === 0 ? (mode === "delta" ? "in 0 bits: the differences are all equal" : "in 0 bits: a block has one value only") : `in ${bits.toFixed(1)} bits on average`;
      return `Bit-packed. Each is stored as ${each}, ${size}.${patches ? " A few that do not fit are kept apart." : ""}`;
    }
    case "decimal": return "Floats with few decimals, stored as whole numbers. For example, 12.35 becomes 1235. These are bit-packed.";
    case "scale": return `They are all a multiple of ${fmtN(n)} away from the smallest one${n === 1000 && type.startsWith("timestamp") ? ": milliseconds that are whole seconds" : ""}. So only the quotients are stored.`;
    case "dict": return `${plural(n, "distinct value is", "distinct values are")} stored once, in sorted order. Each value is replaced by a code, its position in that list.`;
    case "rle": return `Equal neighbours form ${plural(n, "run", "runs")}. A run is stored as its value and the row where it ends.`;
    case "sparse": return `One value is so frequent that only the ${fmtN(n)} others are stored, with their places.`;
    case "fsst": return `Text, packed with FSST: frequent pieces become codes of one byte.${node.front ? " Before that, each entry drops the beginning that it shares with the entry before." : ""}`;
    case "zstd": return `Text, compressed with zstd in large pieces.${node.front ? " Before that, each entry drops the beginning that it shares with the entry before." : ""}`;
    case "str": return `Text as it is, because packing would save too little.${node.front ? " Each entry drops the beginning that it shares with the entry before." : ""}`;
    default: return "";
  }
}

const ROOT = "The column";
const TITLES = { codes: "The codes", entries: "The entries", ends: "The ends of the runs", values: "The values", places: "The places", quotients: "The quotients", starts: "Where each text starts" };

function say(node, title, type) {
  const [kind] = KINDS[node.name] ?? ["raw"];
  return h("li", { class: kind }, h("b", {}, `${title}: `), sentence(node, type, title === ROOT),
    node.kids.length ? h("ul", {}, node.kids.map((kid, i) => say(kid, TITLES[ROLES[node.name]?.[i]] ?? "Inside", type))) : null);
}

const ratio = (x) => `${x < 0.095 ? x.toFixed(3) : x.toFixed(2)}x`;

export default async function mount(el) {
  const [columns, { shapes }] = await Promise.all([loadData("columns"), loadData("choosing")]);
  const all = Object.entries(columns).flatMap(([data, file]) => file.columns.map((c, i) => ({
    ...c, data, at: i + 1000 * Object.keys(columns).indexOf(data), key: `${data}.${c.name}`, rows: file.rows, groups: file.row_groups, file: file.bytes,
    ratio: c.bytes / c.parquet, tree: parse(c.encoding),
  })));
  const state = { data: "all", sort: "bytes", kind: "", find: "", key: all.some((c) => c.key === el.dataset.column) ? el.dataset.column : "hits.URL" };
  const panel = h("div", { class: "cl-panel", "aria-live": "polite" }), list = h("div", { class: "cl-list" });
  const count = stat("columns"), ours = stat("in barrow", "hot"), theirs = stat("in Parquet with zstd"), smaller = stat("are smaller in barrow");

  function explain() {
    const c = all.find((x) => x.key === state.key), seen = shapes[c.data][c.name], same = seen.find(([s]) => s === shape(c.encoding))?.[1] ?? 0;
    panel.replaceChildren(
      h("div", { class: "cl-name" }, c.name, h("span", {}, `${c.type}, ${DATA[c.data]}`)),
      h("p", { class: "cl-facts" }, `${fmtBytes(c.bytes)} in barrow and ${fmtBytes(c.parquet)} in Parquet with zstd, which is ${ratio(c.ratio)}. That is ${(c.bytes / c.rows).toPrecision(3)} bytes for each row, and ${(100 * c.bytes / c.file).toPrecision(2)}% of the file.`),
      h("div", { class: "cl-tree" }, box(c.tree, true)),
      h("p", { class: "cl-code" }, c.encoding),
      h("ul", { class: "cl-say" }, say(c.tree, ROOT, c.type)),
      h("p", { class: "w-note" }, `This is the first of ${c.groups} row groups. ${same === c.groups ? "All the others have the same tree with other numbers." : `${same === 1 ? "No other one has" : `${same} of them have`} this tree, and there are ${seen.length} different ones in the file.`}`));
  }

  function draw() {
    const shown = all.filter((c) => (state.data === "all" || c.data === state.data) && (!state.kind || names(c.tree).includes(state.kind)) && c.name.toLowerCase().includes(state.find.toLowerCase()))
      .sort(SORTS[state.sort][1]);
    list.replaceChildren(...(shown.length ? shown.map((c) => {
      const most = Math.max(c.bytes, c.parquet);
      return h("button", { type: "button", class: `cl-row ${c.key === state.key ? "on" : ""}`.trim(), "aria-pressed": String(c.key === state.key), onclick: (e) => {
        state.key = c.key;
        for (const row of list.children) { row.classList.toggle("on", row === e.currentTarget); row.setAttribute("aria-pressed", String(row === e.currentTarget)); }
        explain();
      } },
      h("span", { class: "cl-id" }, c.name, h("span", {}, `${c.type}, ${DATA[c.data]}`)),
      h("span", { class: "cl-bars" }, h("i", { style: `width:${(100 * c.bytes) / most}%` }), h("i", { class: "parquet", style: `width:${(100 * c.parquet) / most}%` })),
      h("span", { class: "cl-num" }, `${fmtBytes(c.bytes)}, ${ratio(c.ratio)}`, h("span", {}, `${(c.bytes / c.rows).toPrecision(3)} bytes a row`)),
      h("span", { class: "cl-small" }, box(c.tree, false)));
    }) : [h("p", { class: "cl-empty" }, "No column fits. Try another filter.")]));
    list.scrollTop = 0;
    const sum = (key) => shown.reduce((a, c) => a + c[key], 0);
    count.set(fmtN(shown.length)); ours.set(fmtBytes(sum("bytes"))); theirs.set(fmtBytes(sum("parquet"))); smaller.set(`${shown.filter((c) => c.bytes < c.parquet).length}`);
  }

  const pick = (label, options, key) => h("select", { class: "w-select", "aria-label": label, onchange: (e) => { state[key] = e.target.value; draw(); } }, options.map(([value, text]) => h("option", { value }, text)));
  el.append(
    h("div", { class: "w-controls" },
      seg([{ value: "all", label: "All" }, ...Object.entries(DATA).map(([value, label]) => ({ value, label }))], "all", (v) => { state.data = v; draw(); }),
      pick("Order", Object.entries(SORTS).map(([k, [text]]) => [k, text]), "sort"),
      pick("Encoding", [["", "Any encoding"], ...Object.entries(KINDS).filter(([k]) => all.some((c) => names(c.tree).includes(k))).map(([k, [, word]]) => [k, `With ${word}`])], "kind"),
      h("input", { class: "cl-find", type: "search", placeholder: "Find a column", "aria-label": "Find a column", oninput: (e) => { state.find = e.target.value.trim(); draw(); } })),
    list,
    h("div", { class: "w-legend" }, h("span", {}, h("i", { class: "barrow" }), "barrow"), h("span", {}, h("i", { class: "parquet" }), "Parquet with zstd"), h("span", {}, "The longer bar of each pair has the full width.")),
    panel,
    h("div", { class: "w-readout" }, count, ours, theirs, smaller));
  explain();
  draw();
}
