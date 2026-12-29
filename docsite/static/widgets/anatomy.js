// A real barrow file as a map: 300,000 taxi trips with 6 columns, recorded by anatomy() in docsite/record.py.
//
// The upper part has one line for each row group. All pieces are to scale there, and each shows as much text as it has room for:
// column number, size, name. The footer and the tail are less than a
// thousandth of the file, so the strip below shows both ends of the file under a magnifying glass, again to scale.
//
// "Explore": a click on a piece shows what the footer says about it. The switch decides what lights up with it: the piece
// alone, all chunks of its column, or all chunks of its row group. The arrow keys go from piece to piece.
//
// "Ask a query": the reader picks columns and a condition, and sees which chunks barrow opens. plan() has the rules of
// brw_zone_test() in src/node_num.c for conditions with one side: a row group whose bounds rule out every row is skipped,
// and where the bounds say that every row passes, the column of the condition is not opened either. Left out: blocks of 1,024
// rows have bounds of their own (see the chapter about filters), and they decide what is read inside of a chunk.
//
// Attributes:
//   data-mode  "explore" (default) or "query"

import { h, seg, range, stat, loadData, fmtBytes, fmtN } from "./util.js";

const HEAD = 40, COLUMN = 16, CHUNK = 64, TAIL = 32, FILE_HEAD = 64;
const KINDS = { scale: "scale", bitpack: "bitpack", decimal: "decimal", dict: "dict", rle: "rle", sparse: "sparse", const: "const" };
const WORDS = {
  scale: "scale: the numbers have a common divisor", bitpack: "bitpack: numbers with few bits", decimal: "decimal: 12.34 as the integer 1234",
  dict: "dict: codes into a list of distinct values",
};
const WHAT = {
  pickup_datetime: "when the trip began", passenger_count: "how many people were in the car", trip_distance: "how far it went, in miles",
  pickup_location_id: "the number of the zone where it began", payment_type: "how it was paid", total_amount: "what it cost, in dollars",
};
// What the slider of a condition offers: its place -> the constant.
const CONDITIONS = {
  trip_distance: { min: 0, max: 135, start: 60, of: (v) => v, text: (v) => `${v} miles`, code: (v) => String(v) },
  pickup_datetime: {
    min: 0, max: 70, start: 48, of: (v) => Date.UTC(2019, 0, 1, v), text: (v) => `${stamp(v)}`,
    code: (v) => `datetime(2019, 1, ${1 + Math.floor(v / 24)}, ${v % 24})`,
  },
};

const stamp = (hour) => new Date(Date.UTC(2019, 0, 1, hour)).toISOString().slice(0, 16).replace("T", " ");
const kindOf = (encoding) => KINDS[encoding.match(/^[a-z]+/)[0]] || "raw";
const number = (text) => (/^\d{4}-/.test(text) ? Date.parse(`${text.replace(" ", "T")}Z`) : Number(text));
const plural = (n, word) => `${fmtN(n)} ${word}${n === 1 ? "" : "s"}`;
const percent = (part, all) => { const p = (100 * part) / all; return `${p === 0 ? 0 : p < 0.1 ? p.toFixed(2) : p < 10 ? p.toFixed(1) : Math.round(p)}%`; };

// What a query does with each chunk. columns: numbers of the wanted columns; condition: { column, op: ">=" or "<", value } or null.
// Returns { groups: ["none" | "some" | "all"], chunks: ["read" | "bounds" | "decided" | "unasked"], read, bytes }.
export function plan(file, columns, condition) {
  const groups = [], chunks = [];
  let bytes = 0;
  for (let g = 0; g < file.row_groups; g++) {
    let passes = "all";
    if (condition) {
      const { min, max } = file.chunks[g * file.columns.length + condition.column];
      const [low, high] = [number(min), number(max)];
      if (condition.op === ">=") passes = high < condition.value ? "none" : low >= condition.value ? "all" : "some";
      else passes = low >= condition.value ? "none" : high < condition.value ? "all" : "some";
    }
    groups.push(passes);
    file.columns.forEach((_, c) => {
      const wanted = columns.includes(c), tested = condition?.column === c;
      let state = "unasked";
      if (passes === "none") state = wanted || tested ? "bounds" : "unasked";
      else if (wanted || (tested && passes === "some")) state = "read";
      else if (tested) state = "decided";
      chunks.push(state);
      if (state === "read") bytes += file.chunks[g * file.columns.length + c].length;
    });
  }
  return { groups, chunks, bytes, read: chunks.filter((s) => s === "read").length };
}

export const css = `
.an-line { display: grid; grid-template-columns: 6.6rem minmax(0, 1fr); gap: .8rem; align-items: center; margin-bottom: .55rem; }
.an-side { font-size: .82rem; line-height: 1.3; font-weight: 650; }
.an-side span { display: block; font-weight: 400; font-size: .74rem; color: var(--muted); }
.an-bar { display: flex; gap: 1px; }
.an-piece { font: inherit; color: var(--ink); text-align: left; min-width: 0; padding: 0; margin: 0; border: 1px solid var(--line, var(--rule-strong)); background: var(--fill, var(--panel)); border-radius: 3px; cursor: pointer; overflow: hidden; position: relative; transition: opacity .18s, box-shadow .18s; }
.an-piece:hover { box-shadow: inset 0 0 0 1px var(--hot); border-color: var(--hot); }
.an-piece:focus-visible { outline: 2px solid var(--hot); outline-offset: 2px; z-index: 2; overflow: visible; }
.an-piece.on { border-color: var(--hot); box-shadow: inset 0 0 0 2px var(--hot); }
.an-piece.off { opacity: .35; }
.an-chunk { container-type: inline-size; height: 3.5rem; padding: 0; font-size: .76rem; line-height: 1.3; white-space: nowrap; }
.an-chunk b { font-family: var(--mono); font-weight: 650; font-size: .78rem; }
.an-chunk > span { display: block; padding-left: .3rem; overflow: hidden; }
.an-chunk small { display: block; padding-left: .3rem; font-size: .7rem; color: var(--muted); font-variant-numeric: tabular-nums; }
@container (max-width: 8.2rem) { .an-name { display: none; } }
@container (max-width: 3.1rem) { .an-chunk small { display: none; } .an-chunk > span { padding: 0; text-align: center; } }
@container (max-width: .55rem) { .an-chunk > span { visibility: hidden; } }
.an-end { height: 3.5rem; flex: none; width: 3px; border: 0; border-radius: 1px; background: var(--ink); cursor: pointer; padding: 0; }
.an-rest { font-size: .74rem; color: var(--muted); padding-left: .6rem; align-self: center; line-height: 1.35; }
.an-why { grid-column: 2; font-size: .8rem; color: var(--muted); margin-top: -.45rem; min-height: 1.3em; }
.an-why b { color: var(--ink); font-weight: 650; }
.an-zoom { margin-top: 1.1rem; min-width: 42rem; }
.an-strip { height: 2.7rem; }
.an-strip .an-piece { height: 100%; }
.an-gap { flex: 0 0 5.4rem; align-self: center; text-align: center; font-size: .7rem; line-height: 1.2; color: var(--muted); }
.an-parts { display: flex; gap: 1px; font-size: .7rem; line-height: 1.25; color: var(--muted); margin-top: .25rem; }
.an-parts > div { min-width: 0; }
.an-parts > div > span { display: block; border-top: 1px solid var(--rule-strong); padding-top: .2rem; }
.an-names { display: flex; flex-wrap: wrap; gap: .3rem 1.1rem; margin: 1rem 0 0; font-size: .8rem; color: var(--ink); }
.an-names b { font-family: var(--mono); font-size: .78rem; margin-right: .3rem; }
.an-legend i { border: 1px solid; }
.an-card { margin-top: 1rem; border-top: 1px solid var(--rule); padding-top: .9rem; min-height: 13.4rem; }
.an-card h4 { margin: 0 0 .25rem; font-size: 1rem; }
.an-card p { font-size: .86rem; color: var(--ink); line-height: 1.5; max-width: 46rem; overflow-wrap: anywhere; }
.an-facts { display: grid; grid-template-columns: repeat(auto-fill, minmax(min(12.5rem, 45%), 1fr)); gap: .5rem 1.2rem; margin: .8rem 0 0; }
.an-facts div { min-width: 0; }
.an-facts dt { font-size: .74rem; color: var(--muted); font-weight: 400; margin: 0; }
.an-facts dd { margin: 0; font-family: var(--mono); font-size: .8rem; overflow-wrap: anywhere; }
.an-cols { display: flex; flex-wrap: wrap; gap: .4rem; }
.an-cols button { font: inherit; font-size: .8rem; padding: .3rem .6rem; border-radius: 8px; border: 1px solid var(--rule-strong); background: transparent; color: var(--muted); cursor: pointer; }
.an-cols button:hover { border-color: var(--hot); }
.an-cols button[aria-pressed="true"] { background: var(--ink); color: var(--bg); border-color: var(--ink); }
.an-query .an-rest { visibility: hidden; }
.an-query .an-piece { cursor: default; }
.an-query .an-piece:hover { box-shadow: none; }
.an-query .an-chunk { background: transparent; border: 1px dashed var(--rule-strong); color: var(--muted); }
.an-query .an-chunk.read { background: var(--hot-soft); border: 1px solid var(--hot); color: var(--ink); box-shadow: inset 0 0 0 1px var(--hot); }
.an-query .an-chunk.bounds, .an-key i.bounds { background: repeating-linear-gradient(135deg, transparent 0 5px, var(--rule-strong) 5px 6px); }
.an-query .an-chunk.decided, .an-key i.decided { background: var(--good-soft); border: 1px solid var(--good); }
.an-query .an-chunk.unasked { opacity: .65; }
.an-key i { border: 1px dashed var(--rule-strong); background: transparent; }
.an-key i.read { border: 1px solid var(--hot); background: var(--hot-soft); }
.an-code { font-family: var(--mono); font-size: .78rem; background: var(--panel); border-radius: 8px; padding: .5rem .75rem; margin: 0 0 1rem; white-space: pre-wrap; overflow-wrap: anywhere; }
@media (max-width: 40rem) {
  .an-line { grid-template-columns: minmax(0, 1fr); gap: .25rem; margin-bottom: .8rem; }
  .an-side span { display: inline; margin-left: .4rem; }
  .an-why { grid-column: 1; margin: 0; }
  .an-zoom .an-side { position: sticky; left: 0; justify-self: start; }          /* the strip scrolls, and its title stays */
  .an-card { min-height: 18.5rem; }
}
`;

export default async function mount(el) {
  const [file, { small }] = await Promise.all([loadData("anatomy"), loadData("footer")]);
  const n = file.columns.length;
  const raw = Uint8Array.from(small.bytes.match(/../g), (x) => parseInt(x, 16));
  const u32 = (at) => new DataView(raw.buffer).getUint32(at, true);
  const text = (at, len) => new TextDecoder().decode(raw.slice(at, at + len));
  const footer = file.footer;

  // ---- the pieces, in the order in which they lie in the file ----
  const rowsOf = (g) => Math.min(file.row_group_rows, file.rows - g * file.row_group_rows);
  const pieces = [
    { type: "head", offset: 0, length: FILE_HEAD },
    ...file.chunks.map((c) => ({ type: "chunk", ...c })),
    { type: "footer-head", offset: footer.offset, length: HEAD },
    ...file.columns.map((_, c) => ({ type: "column", column: c, offset: footer.offset + HEAD + COLUMN * c, length: COLUMN })),
    ...file.chunks.map((c) => ({ type: "record", row_group: c.row_group, column: c.column, offset: c.record, length: CHUNK })),
    { type: "strings", offset: footer.strings_at, length: footer.strings },
    { type: "tail", offset: file.tail.offset, length: TAIL },
  ];
  const find = (type, g, c) => pieces.findIndex((p) => p.type === type && p.row_group === g && p.column === c);

  let mode = el.dataset.mode === "query" ? "query" : "explore";
  let spread = "piece", at = find("chunk", 1, 2);
  let columns = [5], tested = 2, op = ">=", places = Object.fromEntries(Object.entries(CONDITIONS).map(([k, v]) => [k, v.start]));

  // ---- drawing ----
  const buttons = pieces.map((p, i) => {
    const names = { head: "the first 64 bytes", "footer-head": "head of the footer", strings: "names and types", tail: "tail" };
    const name = p.type === "chunk" ? `chunk of ${file.columns[p.column].name}, row group ${p.row_group}`
      : p.type === "column" ? `record of the column ${file.columns[p.column].name}`
        : p.type === "record" ? `record of the chunk ${file.columns[p.column].name}, row group ${p.row_group}` : names[p.type];
    const kind = p.type === "chunk" || p.type === "record" ? kindOf(file.chunks[p.row_group * n + p.column].encoding) : null;
    return h("button", {
      type: "button", class: `an-piece ${p.type === "chunk" ? "an-chunk" : ""}`.trim(), "aria-label": `${name}, ${plural(p.length, "byte")}`,
      style: `flex:${p.length} 1 0;${kind ? `--fill:var(--e-${kind}-soft);--line:var(--e-${kind})` : ""}`,
      onclick: () => mode === "explore" && pick(i), onkeydown: (e) => move(e, i),
    }, p.type === "chunk" ? [h("span", {}, h("b", {}, p.column), h("span", { class: "an-name" }, ` ${file.columns[p.column].name}`)), h("small", {}, fmtBytes(p.length))] : null);
  });
  const pick = (i, focus) => { at = i; show(); if (focus) buttons[i].focus(); };
  function move(e, i) {
    if (mode !== "explore") return;
    const p = pieces[i];
    let to = { ArrowRight: i + 1, ArrowLeft: i - 1, Home: 0, End: pieces.length - 1 }[e.key];
    if (e.key === "ArrowDown") to = p.type === "chunk" ? (p.row_group + 1 < file.row_groups ? i + n : find("record", p.row_group, p.column)) : i;
    if (e.key === "ArrowUp") to = p.type === "chunk" ? (p.row_group ? i - n : i) : p.type === "record" ? find("chunk", p.row_group, p.column) : i;
    if (to === undefined || to < 0 || to >= pieces.length) return;
    e.preventDefault();
    pick(to, true);
  }

  const groupBytes = Array.from({ length: file.row_groups }, (_, g) => file.chunks.filter((c) => c.row_group === g).reduce((sum, c) => sum + c.length, 0));
  const widest = Math.max(...groupBytes);
  const whys = groupBytes.map(() => h("div", { class: "an-why" }));
  const lines = groupBytes.map((bytes, g) => {
    const last = g === file.row_groups - 1;
    const bar = h("div", { class: "an-bar" }, buttons.filter((_, i) => pieces[i].type === "chunk" && pieces[i].row_group === g),
      last ? h("div", { class: "an-end", title: "footer and tail" }) : null,
      widest > bytes * 1.02 ? h("div", { class: "an-rest", style: `flex:${widest - bytes} 1 0` }, last ? ["← the thin line is the footer with the tail:", h("br"), `${fmtN(footer.length + TAIL)} bytes, enlarged below`] : null) : null);
    return h("div", { class: "an-line" }, h("div", { class: "an-side" }, `Row group ${g}`, h("span", {}, plural(rowsOf(g), "row"))), bar, whys[g]);
  });

  const of = (type) => buttons.filter((_, i) => pieces[i].type === type);
  const part = (bytes, name) => h("div", { style: `flex:${bytes} 1 0` }, h("span", {}, name));
  const zoom = h("div", { class: "an-zoom an-line" },
    h("div", { class: "an-side" }, "Both ends", h("span", {}, "about 500 times larger")),
    h("div", {},
      h("div", { class: "an-bar an-strip" }, of("head"), h("div", { class: "an-gap" }, "··· the chunks ···"), of("footer-head"), of("column"), of("record"), of("strings"), of("tail")),
      h("div", { class: "an-parts" }, part(FILE_HEAD, "start"), h("div", { style: "flex:0 0 5.4rem" }), part(HEAD + COLUMN * n, `head, ${n} columns`),
        part(CHUNK * file.chunks.length, `${file.chunks.length} records, one for each chunk`), part(footer.strings + TAIL, "names, tail"))));

  const names = h("div", { class: "an-names" }, file.columns.map((c, i) => h("span", {}, h("b", {}, i), c.name)));
  const kinds = [...new Set(file.chunks.map((c) => kindOf(c.encoding)))];
  const legend = h("div", { class: "w-legend an-legend" }, kinds.map((k) => h("span", {}, h("i", { style: `background:var(--e-${k}-soft);border-color:var(--e-${k})` }), WORDS[k] || k)));
  const key = h("div", { class: "w-legend an-key" }, [["read", "read"], ["bounds", "ruled out by its bounds, not read"], ["decided", "every row passes, not read"], ["unasked", "not asked for"]]
    .map(([cls, words]) => h("span", {}, h("i", { class: cls }), words)));

  const stage = h("div", {}, lines, h("div", { class: "w-stage" }, zoom));      // only the strip needs to scroll on a narrow screen
  const card = h("div", { class: "an-card", "aria-live": "polite" });

  // ---- the controls ----
  const explore = h("div", { class: "w-controls" }, h("span", {}, h("span", { class: "w-label" }, "A click selects "),
    seg([{ value: "piece", label: "one piece" }, { value: "column", label: "its column" }, { value: "group", label: "its row group" }], spread, (v) => { spread = v; show(); })));
  const chips = h("div", { class: "an-cols", role: "group", "aria-label": "columns" }, file.columns.map((c, i) => h("button", {
    type: "button", "aria-pressed": "false", onclick: () => { columns = columns.includes(i) ? columns.filter((x) => x !== i) : [...columns, i].sort(); show(); } }, c.name)));
  const slider = h("span");
  const ops = seg([{ value: ">=", label: "≥" }, { value: "<", label: "<" }], op, (v) => { op = v; show(); });
  const names2 = [...Object.keys(CONDITIONS), ""];
  const which = h("select", { class: "w-select", "aria-label": "column of the condition", onchange: () => { tested = which.value ? file.columns.findIndex((c) => c.name === which.value) : -1; slide(); show(); } },
    names2.map((c) => h("option", { value: c }, c || "no condition")));
  function slide() {
    const c = CONDITIONS[which.value];
    ops.style.display = c ? "" : "none";
    slider.replaceChildren(...(c ? [range({ label: "constant of the condition", min: c.min, max: c.max, value: places[which.value], format: c.text, onInput: (v) => { places[which.value] = v; show(); } })] : []));
    slider.querySelector(".w-label")?.remove();                                  // the row says "Where" already
  }
  const query = h("div", {}, h("div", { class: "w-controls" }, h("span", { class: "w-label" }, "Columns"), chips),
    h("div", { class: "w-controls" }, h("span", { class: "w-label" }, "Where"), which, ops, slider));
  slide();

  const code = h("div", { class: "an-code" });
  const read = stat("chunks read", "hot"), bytes = stat("bytes in them"), share = stat("of the file"), out = stat("row groups ruled out");
  const numbers = h("div", {}, h("p", { class: "w-note", "aria-live": "polite" }), h("div", { class: "w-readout" }, read, bytes, share, out));

  // ---- what each state shows ----
  function facts(p) {
    const rec = (i) => [["Begins at byte", fmtN(p.offset)], ["Length", plural(p.length, "byte")], ...i];
    if (p.type === "head") return ["The first 64 bytes", `The letters ${file.magic} say that this is a barrow file, and the number after them which version of the format it has. Zeros fill the rest, so that the first chunk begins at a multiple of 64.`,
      rec([["Letters", file.magic], ["Version", file.version]])];
    if (p.type === "footer-head") return ["Head of the footer", "How many rows, columns and row groups there are. With these numbers, the place of every other record can be computed.",
      rec([["Rows", fmtN(file.rows)], ["Columns", n], ["Row groups", file.row_groups], ["Rows in each full row group", fmtN(file.row_group_rows)], ["Bytes of names", footer.strings]])];
    if (p.type === "column") {
      const rel = HEAD + COLUMN * p.column, base = footer.strings_at - footer.offset;
      const [name, len, format, flen] = [0, 4, 8, 12].map((k) => u32(rel + k));
      return [`Column ${p.column}: ${file.columns[p.column].name}`, `Four numbers say where the name and the type of the column are. The text itself has no fixed size, so it lies behind the records.`,
        rec([["Name", `${plural(len, "letter")} from place ${name}: ${text(base + name, len)}`], ["Type", `${plural(flen, "letter")} from place ${format}: ${text(base + format, flen)}, which is ${file.columns[p.column].type}`]])];
    }
    if (p.type === "strings") return ["Names and types", `All names and types in one string: “${text(footer.strings_at - footer.offset, footer.strings)}”. The records of the columns point into it.`, rec([])];
    if (p.type === "tail") return ["The tail", "The reader starts here, because the tail is always the last 32 bytes. It says where the footer is, and has its checksum.",
      rec([["The footer begins at byte", fmtN(footer.offset)], ["Length of the footer", plural(footer.length, "byte")], ["Checksum of the footer", footer.checksum], ["Version and letters", `${file.version}, ${file.magic}`]])];
    const c = file.chunks[p.row_group * n + p.column], col = file.columns[p.column];
    if (p.type === "record") return [`Record of ${col.name}, row group ${p.row_group}`, `64 bytes with all that a reader must know before it opens this chunk. This is the record number ${p.row_group * n + p.column}, counted from 0.`,
      rec([["The chunk begins at byte", fmtN(c.offset)], ["Length of the chunk", plural(c.length, "byte")], ["Checksum of the chunk", c.checksum], ["Smallest value", c.min], ["Largest value", c.max + (col.type === "string" ? " (first 8 bytes)" : "")], ["Nulls", c.nulls]])];
    return [`${col.name}, row group ${p.row_group}`, `${plural(rowsOf(p.row_group), "value")}: ${WHAT[col.name]}. They take ${(c.length * 8 / rowsOf(p.row_group)).toFixed(1)} bits each.`,
      rec([["That is 64 times", fmtN(c.offset / 64)], ["Checksum", c.checksum], ["Smallest value", c.min], ["Largest value", c.max + (col.type === "string" ? " (first 8 bytes)" : "")], ["Nulls", c.nulls], ["Encoding", c.encoding]])];
  }

  function lit(p) {
    const here = pieces[at];
    if (spread === "column" && here.column !== undefined) return p.column === here.column;
    if (spread === "group" && here.row_group !== undefined) return p.row_group === here.row_group;
    if (p === here) return true;
    return ["chunk", "record"].includes(p.type) && ["chunk", "record"].includes(here.type) && p.column === here.column && p.row_group === here.row_group;
  }

  function showExplore() {
    const here = pieces[at];
    const wide = spread !== "piece" && (spread === "column" ? here.column : here.row_group) !== undefined;
    buttons.forEach((b, i) => {
      b.classList.remove("read", "bounds", "decided", "unasked");
      b.classList.toggle("on", lit(pieces[i]));
      b.classList.toggle("off", wide && !lit(pieces[i]));
      b.tabIndex = i === at ? 0 : -1;
      b.setAttribute("aria-pressed", i === at);
    });
    whys.forEach((w) => { w.style.display = "none"; });
    let [title, words, list] = facts(here);
    if (wide) {
      const mine = file.chunks.filter((c) => (spread === "column" ? c.column === here.column : c.row_group === here.row_group));
      const sum = mine.reduce((total, c) => total + c.length, 0);
      const col = file.columns[here.column];
      const values = col && mine.map((c) => c.encoding.match(/^[a-z]+/)[0]);
      [title, words, list] = spread === "column"
        ? [`All of ${col.name}`, `One chunk in each row group. A query that needs only this column reads these ${mine.length} pieces and skips everything between them.${new Set(values).size > 1 ? ` The writer chooses again in each row group: here ${values.join(", ")}.` : ""}`,
          [["Together", `${fmtN(sum)} bytes`], ["Share of the file", percent(sum, file.bytes)], ...mine.map((c) => [`Row group ${c.row_group}: from, to`, `${c.min} … ${c.max}`])]]
        : [`All of row group ${here.row_group}`, `${plural(rowsOf(here.row_group), "row")} with all ${n} columns. The ${mine.length} chunks lie next to each other, and a thread can work on them without looking at the other row groups.`,
          [["Rows", `${fmtN(here.row_group * file.row_group_rows)} to ${fmtN(here.row_group * file.row_group_rows + rowsOf(here.row_group) - 1)}`], ["Together", `${fmtN(sum)} bytes`], ["Share of the file", percent(sum, file.bytes)], ["Begins at byte", fmtN(mine[0].offset)]]];
    }
    card.replaceChildren(h("h4", {}, title), h("p", {}, words), h("dl", { class: "an-facts" }, list.map(([k, v]) => h("div", {}, h("dt", {}, k), h("dd", {}, v)))));
  }

  function showQuery() {
    const c = tested >= 0 ? CONDITIONS[which.value] : null, place = c && places[which.value];
    const condition = c && { column: tested, op, value: c.of(place) };
    const p = plan(file, columns, condition);
    [...chips.children].forEach((b, i) => b.setAttribute("aria-pressed", columns.includes(i)));
    let k = 0;
    buttons.forEach((b, i) => {
      b.classList.remove("on", "off", "read", "bounds", "decided", "unasked");
      b.tabIndex = -1;
      if (pieces[i].type === "chunk") b.classList.add(p.chunks[k++]);
    });
    whys.forEach((w, g) => {
      const chunk = file.chunks[g * n + Math.max(tested, 0)];
      w.style.display = "";
      w.replaceChildren(...(c ? [h("b", {}, { none: "No row can pass", some: "Some rows may pass", all: "Every row passes" }[p.groups[g]]),
        `: ${which.value} is ${chunk.min} to ${chunk.max} here`] : []));
    });
    const list = `[${columns.map((i) => `"${file.columns[i].name}"`).join(", ")}]`;
    code.textContent = `f.scan(${list}${c ? `, where=col("${which.value}") ${op} ${c.code(place)}` : ""})`;
    const gone = p.groups.filter((g) => g === "none").length;
    read.set(`${p.read} of ${file.chunks.length}`);
    bytes.set(fmtBytes(p.bytes));
    share.set(percent(p.bytes, file.bytes));
    out.set(`${gone} of ${file.row_groups}`);
    const words = [];
    if (!columns.length) words.push("Without a column there is nothing to hand out. Pick at least one.");
    else if (gone === file.row_groups) words.push("The bounds in the footer answer this query: no row group can have a matching row. Not one chunk is opened.");
    else {
      words.push(gone ? `${gone === 1 ? "One row group is" : `${gone} row groups are`} ruled out by the bounds alone. ` : c ? "No row group can be ruled out by its bounds. " : "Without a condition, all rows are wanted. ");
      if (p.chunks.includes("decided")) words.push(`Where the bounds say that every row passes, ${which.value} itself is not opened. `);
      const idle = file.chunks.length - p.read;
      words.push(`${idle} of ${file.chunks.length} chunks stay closed.`);
      if (which.value === "pickup_datetime" && p.groups[0] === "some" && p.groups[2] !== "none" && p.groups[1] === "none") words.push(" Row group 0 must be read because of a single trip with a late date: bounds are as wide as the most unusual row makes them.");
    }
    numbers.querySelector(".w-note").textContent = words.join("");
  }

  function show() {
    const asks = mode === "query";
    stage.classList.toggle("an-query", asks);
    explore.style.display = asks ? "none" : "";
    query.style.display = asks ? "" : "none";
    legend.style.display = card.style.display = asks ? "none" : "";
    key.style.display = code.style.display = numbers.style.display = asks ? "" : "none";
    zoom.style.display = asks ? "none" : "";
    (asks ? showQuery : showExplore)();
  }

  el.append(
    h("div", { class: "w-controls" }, seg([{ value: "explore", label: "Explore the file" }, { value: "query", label: "Ask a query" }], mode, (v) => { mode = v; show(); })),
    explore, query, code, stage, names, legend, key, card, numbers);
  show();
}
