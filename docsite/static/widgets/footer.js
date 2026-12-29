// How a reader finds the record of a column chunk: by arithmetic, because all records have the same size.
//
// The upper part has the real bytes of the footer of the file in the figure `anatomy`, recorded by docsite/record_footer.py.
// The reader picks a row group and a column. The figure computes the place of the record, takes its 64 bytes, and decodes
// them here in the browser, field by field, as rec_chunk in src/format.h lists them.
//
// The lower part is a model with real sizes. The footers are those of one table with 10,000 columns, once as a barrow file and
// once as a Parquet file (bench/wide.py). It counts the bytes that a reader must interpret to find one column, and no time.
// A Parquet footer has entries of different lengths. So each one must be read to find the next, and the recorded ends of
// every 500th entry say how far a reader has to go; between them the figure draws a straight line. barrow's part follows
// check_ends() and brw_col_index() in src/file.c: the checksum covers the whole footer, and a name is compared with
// the names of the columns before it.
//
// Attributes:
//   data-group, data-column   what is selected at first (default 1 and 2)

import { h, seg, range, stat, loadData, fmtBytes, fmtN } from "./util.js";

const HEAD = 40, COLUMN = 16, CHUNK = 64, TAIL = 32;
const FLAGS = [[1, "bounds are known"], [2, "has NaN"], [4, "sorted"]];

export const css = `
.ft-sum { display: flex; flex-wrap: wrap; align-items: flex-start; gap: .3rem .55rem; font-family: var(--mono); font-size: 1rem; font-variant-numeric: tabular-nums; margin-bottom: 1.1rem; }
.ft-sum > div { text-align: center; }
.ft-sum small { display: block; font-family: var(--sans); font-size: .72rem; color: var(--muted); line-height: 1.3; }
.ft-sum .op { color: var(--muted); }
.ft-sum .is { font-weight: 700; color: var(--hot); }
.ft-grid { display: grid; grid-template-columns: auto repeat(var(--n), minmax(0, 1fr)); gap: 3px; align-items: center; }
.ft-grid .name { font-size: .72rem; color: var(--muted); text-align: center; line-height: 1.3; overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
.ft-grid .name b { display: block; color: var(--ink); font-family: var(--mono); font-weight: 650; }
.ft-grid .side { font-size: .78rem; padding-right: .6rem; white-space: nowrap; }
.ft-rec { font: inherit; font-family: var(--mono); font-size: .74rem; font-variant-numeric: tabular-nums; border: 1px solid var(--rule-strong); border-radius: 5px; background: var(--bg-raised); color: var(--muted); padding: .34rem .1rem; cursor: pointer; min-width: 0; overflow: hidden; }
.ft-rec:hover { border-color: var(--hot); }
.ft-rec.before { background: color-mix(in srgb, var(--ink) 9%, var(--bg-raised)); }
.ft-rec.on { background: var(--hot-soft); border-color: var(--hot); color: var(--hot); font-weight: 700; }
.ft-h { font-size: .84rem; font-weight: 650; margin: 1.3rem 0 .5rem; }
.ft-h span { font-weight: 400; color: var(--muted); }
.ft-fields { display: grid; grid-template-columns: max-content max-content minmax(8rem, max-content) 1fr; column-gap: 1.3rem; font-size: .82rem; }
.ft-fields > div { display: grid; grid-template-columns: subgrid; grid-column: 1 / -1; padding: .28rem .2rem; border-top: 1px solid var(--rule); align-items: baseline; }
.ft-fields .at, .ft-fields .for { color: var(--muted); font-size: .78rem; }
.ft-fields .hex { font-family: var(--mono); font-size: .76rem; white-space: nowrap; }
.ft-fields .val { font-family: var(--mono); font-size: .8rem; font-weight: 650; overflow-wrap: anywhere; }
.ft-wide { border-top: 1px solid var(--rule); margin-top: 1.5rem; padding-top: 1.1rem; }
.ft-wide h4 { margin: 0 0 .7rem; font-size: 1rem; }
.ft-foot { margin-bottom: .8rem; font-size: .82rem; }
.ft-foot > span { color: var(--muted); }
.ft-bar { position: relative; height: 1.5rem; margin-top: .25rem; border: 1px solid var(--rule-strong); border-radius: 4px; background: var(--bg-raised); overflow: hidden; }
.ft-bar i { position: absolute; top: 0; bottom: 0; min-width: 3px; background: var(--hot); }
.ft-bar.hashed, .ft-key i.hashed { background: repeating-linear-gradient(135deg, transparent 0 5px, var(--rule-strong) 5px 6px); }
.ft-key i { border: 1px solid var(--rule-strong); background: transparent; } .ft-key i.now { background: var(--hot); border-color: var(--hot); }
@media (max-width: 40rem) {
  .ft-fields { grid-template-columns: max-content minmax(0, 1fr); column-gap: .9rem; }
  .ft-fields .hex { grid-column: 1 / -1; order: 3; } .ft-fields .for { grid-column: 1 / -1; order: 4; }
  .ft-grid .name span { display: none; }                          /* six names do not fit: the heading of the table below has the one that is selected */
  .ft-sum { font-size: .88rem; }
}
`;

const hexOf = (bytes) => Array.from(bytes, (b) => b.toString(16).padStart(2, "0")).join(" ");

// Eight bytes of a bound as the type of the column writes them.
function bound(view, at, type) {
  if (type.startsWith("timestamp")) return new Date(Number(view.getBigInt64(at, true))).toISOString().slice(0, 19).replace("T", " ");
  if (type === "double") return String(view.getFloat64(at, true));
  // The first 8 bytes of a text as one number, the first letter as its highest byte. So numbers compare as the texts do.
  if (type === "string") return `"${new TextDecoder().decode(Uint8Array.from(new Uint8Array(view.buffer, at, 8)).reverse()).replace(/\0+$/, "")}"`;
  return view.getBigInt64(at, true).toString();
}

export default async function mount(el) {
  const [file, { small, wide }] = await Promise.all([loadData("anatomy"), loadData("footer")]);
  const n = file.columns.length, groups = file.row_groups;
  const raw = Uint8Array.from(small.bytes.match(/../g), (x) => parseInt(x, 16));
  const view = new DataView(raw.buffer);
  let g = Number(el.dataset.group ?? 1), c = Number(el.dataset.column ?? 2);

  // ---- one record ----
  const sum = h("div", { class: "ft-sum", "aria-live": "polite" });
  const cells = file.chunks.map((chunk, i) => h("button", { type: "button", class: "ft-rec", "aria-label": `record ${i}: row group ${chunk.row_group}, ${file.columns[chunk.column].name}`,
    onclick: () => { g = chunk.row_group; c = chunk.column; rows.set(g); cols.set(c); show(); } }, String(i)));
  const grid = h("div", { class: "ft-grid", style: `--n:${n}` }, h("span", { class: "side" }, "Column"), file.columns.map((x, k) => h("span", { class: "name", title: x.name }, h("b", {}, k), h("span", {}, x.name))),
    Array.from({ length: groups }, (_, k) => [h("span", { class: "side" }, h("span", {}, `Row group ${k}`)), cells.slice(k * n, (k + 1) * n)]));
  const rows = range({ label: "Row group", min: 0, max: groups - 1, value: g, onInput: (v) => { g = v; show(); } });
  const cols = range({ label: "Column", min: 0, max: n - 1, value: c, onInput: (v) => { c = v; show(); } });
  const title = h("div", { class: "ft-h" });
  const fields = h("div", { class: "ft-fields" });

  function show() {
    const i = g * n + c, place = small.at + HEAD + COLUMN * n + CHUNK * i, rel = place - small.at;
    const term = (text, words, cls = "") => h("div", { class: cls }, text, h("small", {}, words));
    const op = (text) => h("div", { class: "op" }, text);
    sum.replaceChildren(term(fmtN(small.at), "footer begins"), op("+"), term(HEAD, "its head"), op("+"), term(`${COLUMN} × ${n}`, "column records"), op("+"),
      term(`${CHUNK} × (${g} × ${n} + ${c})`, `the ${i} chunk records before it`), op("="), term(fmtN(place), "the record begins at this byte", "is"));
    title.replaceChildren(`The 64 bytes of record ${i}: `, h("span", {}, `row group ${g}, ${file.columns[c].name}`));
    cells.forEach((cell, k) => { cell.className = `ft-rec ${k === i ? "on" : k < i ? "before" : ""}`.trim(); cell.setAttribute("aria-pressed", k === i); });
    const u64 = (at) => fmtN(Number(view.getBigUint64(rel + at, true)));
    const type = file.columns[c].type, flags = view.getUint32(rel + 44, true);
    const list = [
      ["Place", 0, 8, u64(0), "the byte of the file where the chunk begins"],
      ["Length", 8, 8, u64(8), "its bytes, without the zeros up to the next multiple of 64"],
      ["Checksum", 16, 8, view.getBigUint64(rel + 16, true).toString(16).padStart(16, "0"), "computed again before a value is used"],
      ["Smallest", 24, 8, bound(view, rel + 24, type), type === "string" ? "the first 8 letters as one number, so they stand backwards" : "no value of the chunk is below it"],
      ["Largest", 32, 8, bound(view, rel + 32, type), type === "string" ? "the first 8 letters as one number, so they stand backwards" : "no value of the chunk is above it"],
      ["Nulls", 40, 4, fmtN(view.getUint32(rel + 40, true)), "rows without a value"],
      ["Flags", 44, 4, String(flags), FLAGS.filter(([bit]) => flags & bit).map(([, words]) => words).join(", ") || "nothing special"],
      ["Free", 48, 16, "0", "zeros, for later versions"],
    ];
    fields.replaceChildren(...list.map(([name, at, len, value, words]) => h("div", {}, h("span", {}, name, h("span", { class: "at" }, `  ${at}–${at + len - 1}`)),
      h("span", { class: "hex" }, len > 8 ? `${hexOf(raw.slice(rel + at, rel + at + 6))} …` : hexOf(raw.slice(rel + at, rel + at + len))), h("span", { class: "val" }, value), h("span", { class: "for" }, words))));
  }

  // ---- 10,000 columns ----
  const all = wide.parquet.footer, own = wide.barrow.footer, many = wide.columns, step = 500;
  const letters = 1 + String(many - 1).length + 1;          // c00000 to c09999
  let want = 7300, by = "number";
  const endOf = (k) => {      // where the entry of column k ends in the footer of the Parquet file
    const a = Math.floor(k / step) * step, b = Math.min(a + step, many - 1);
    const from = wide.parquet.ends[a], to = b % step ? wide.parquet.last_end : wide.parquet.ends[b];
    return b === a ? from : Math.round(from + ((to - from) * (k - a)) / (b - a));
  };
  const barrowBar = h("div", { class: "ft-bar hashed" }), parquetBar = h("div", { class: "ft-bar" });
  const note = h("p", { class: "w-note", "aria-live": "polite" });
  const mine = stat("barrow must interpret", "hot"), theirs = stat("a Parquet reader must, at least"), hashed = stat("barrow reads for the checksum"), whole = stat("usual Parquet readers interpret");
  const mark = (from, bytes) => h("i", { style: `left:${(100 * from) / all}%;width:${(100 * bytes) / all}%` });

  function showWide() {
    const columnsAt = HEAD, recordsAt = HEAD + COLUMN * many, namesAt = own - wide.barrow.strings, each = wide.barrow.strings / many;
    const marks = [mark(0, HEAD), mark(recordsAt + CHUNK * want, CHUNK), mark(own, TAIL)];
    let bytes = TAIL + HEAD + CHUNK;
    if (by === "number") { marks.push(mark(columnsAt + COLUMN * want, COLUMN)); bytes += COLUMN; }
    else { marks.push(mark(columnsAt, COLUMN * (want + 1)), mark(namesAt, each * (want + 1))); bytes += (COLUMN + letters) * (want + 1); }
    barrowBar.style.width = `${(100 * (own + TAIL)) / all}%`;
    marks.forEach((m) => { m.style.left = `${(parseFloat(m.style.left) * all) / (own + TAIL)}%`; m.style.width = `${(parseFloat(m.style.width) * all) / (own + TAIL)}%`; });
    barrowBar.replaceChildren(...marks);
    parquetBar.replaceChildren(mark(0, endOf(want)));
    mine.set(fmtBytes(bytes));
    theirs.set(fmtBytes(endOf(want)));
    hashed.set(fmtBytes(own));
    whole.set(fmtBytes(all));
    note.replaceChildren(by === "number"
      ? `barrow computes the place of the record: ${HEAD} + ${COLUMN} × ${fmtN(many)} + ${CHUNK} × ${fmtN(want)} = ${fmtN(recordsAt + CHUNK * want)} bytes after the start of the footer. `
      : `A name has no place that can be computed. barrow compares it with ${want ? `the ${fmtN(want + 1)} names up to this one` : "the first name, and this is the one"}. After that, it computes the place of the record. `,
    `In Parquet, a reader goes through the list of all ${fmtN(many)} columns${want ? `, and then through ${want === 1 ? "the entry" : `the ${fmtN(want)} entries`} before this one, because only the end of one entry tells where the next begins` : ". The entry of the first column stands right after it"}. Usual readers go on to the end of the footer, ${fmtBytes(all)}, before they do anything else.`);
  }

  const lower = h("div", { class: "ft-wide" }, h("h4", {}, `The same question with ${fmtN(many)} columns`),
    h("div", { class: "w-controls" },
      range({ label: "Column", min: 0, max: many - 1, value: want, format: fmtN, onInput: (v) => { want = v; showWide(); } }),
      h("span", {}, h("span", { class: "w-label" }, "Asked for by "), seg([{ value: "number", label: "its number" }, { value: "name", label: "its name" }], by, (v) => { by = v; showWide(); }))),
    h("div", { class: "ft-foot" }, h("b", {}, "barrow"), h("span", {}, ` · footer of ${fmtN(own)} bytes`), barrowBar),
    h("div", { class: "ft-foot" }, h("b", {}, "Parquet"), h("span", {}, ` · footer of ${fmtN(all)} bytes`), parquetBar),
    h("div", { class: "w-legend ft-key" }, h("span", {}, h("i", { class: "now" }), "must be interpreted (drawn at least 3 pixels wide)"), h("span", {}, h("i", { class: "hashed" }), "read only for the checksum")),
    note, h("div", { class: "w-readout" }, mine, theirs, hashed, whole));

  el.append(h("div", { class: "w-controls" }, rows, cols), sum, grid, title, fields, lower);
  show();
  showWide();
}
