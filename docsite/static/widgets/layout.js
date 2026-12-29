// The same table as a file of rows and as a file of columns, and the bytes that a question has to read in each.
//
// The upper part is a table of 8 trips and 6 columns. Each value takes 8 bytes, so the file is a strip of 48 equal blocks.
// The blocks move when the order changes, and they light up when the question needs them. A "place" is a run of lit
// blocks that follow one another: the reader of the file has to go somewhere once for each.
//
// The lower part asks the same question to the real table of 14.7 million taxi trips. Its numbers are:
//   row by row          the bytes of all columns in memory (Arrow), because a disk cannot skip gaps of a few bytes
//   column by column    the same bytes, but only of the columns that the question needs
//   barrow              the bytes of these columns in the barrow file
// For a single trip a disk still delivers whole pages, here 4,096 bytes, and barrow reads the whole chunk of each column
// at its first use, because the checksum covers the whole chunk. Data: data/columns.json.

import { h, loadData, seg, stat, fmtBytes, fmtN } from "./util.js";
import { hbars, table, tooltip } from "./charts.js";

const NAMES = ["time", "city", "distance", "people", "paid by", "fare"];
const TRIPS = [
  ["08:05", "Leeds", 1.5, 1, "Cash", 5],
  ["08:11", "York", 12, 2, "Card", 25],
  ["08:14", "Leeds", 30.5, 1, "Card", 60],
  ["08:20", "Hull", 4, 4, "Cash", 9],
  ["08:26", "York", 18, 1, "Card", 41],
  ["08:31", "Hull", 2.2, 3, "Card", 7],
  ["08:40", "Leeds", 10.4, 2, "Cash", 22],
  ["08:52", "York", 6.3, 1, "Card", 14],
];
const ROWS = TRIPS.length, COLS = NAMES.length, WIDTH = 8;
const DISTANCE = 2, PAID = 4, FARE = 5, ONE = 4; // ONE: the row of the question about a single trip
const PAGE = 4096; // the least that a file system usually delivers
const BY_ROW = "rows", BY_COLUMN = "columns";

const show = (value, col) => (col === DISTANCE ? value.toFixed(1) : String(value));

const QUESTIONS = [
  {
    key: "long", text: "What is the average fare of trips above 10 km?", real: "The average fare of the long trips",
    needs: (r, c) => c === DISTANCE || c === FARE, columns: ["trip_distance", "fare_amount"],
    answer() {
      const long = TRIPS.filter((t) => t[DISTANCE] > 10).map((t) => t[FARE]);
      return `a fare of ${(long.reduce((a, b) => a + b, 0) / long.length).toFixed(2)} on average, from ${long.length} trips`;
    },
  },
  {
    key: "paid", text: "How many trips were paid in cash?", real: "The number of trips that were paid in cash",
    needs: (r, c) => c === PAID, columns: ["payment_type"],
    answer: () => `${TRIPS.filter((t) => t[PAID] === "Cash").length} trips`,
  },
  {
    key: "one", text: `Show me all of trip\u00a0${ONE + 1}`, real: "All columns of a single trip",
    needs: (r) => r === ONE, columns: null, single: true,
    answer: () => TRIPS[ONE].map(show).join(", "),
  },
  {
    key: "all", text: "Copy the whole table", real: "All columns of all trips",
    needs: () => true, columns: null,
    answer: () => `${ROWS} trips`,
  },
];

export const css = `
.lay-qs { display: grid; grid-template-columns: repeat(4, minmax(0, 1fr)); gap: .5rem; margin-bottom: .9rem; }
.lay-q { font: inherit; font-size: .84rem; font-weight: 600; line-height: 1.35; text-align: left; padding: .55rem .7rem; border-radius: 8px; border: 1px solid var(--rule-strong); background: var(--bg-raised); color: var(--muted); cursor: pointer; }
.lay-q:hover { color: var(--ink); border-color: var(--hot); }
.lay-q[aria-pressed="true"] { background: var(--ink); border-color: var(--ink); color: var(--bg); }
.lay-table { display: grid; grid-template-columns: 1.6rem repeat(6, minmax(0, 1fr)); gap: 3px; font-variant-numeric: tabular-nums; }
.lay-head { font-size: .72rem; font-weight: 650; color: var(--muted); padding: 0 .1rem .1rem; text-align: center; white-space: nowrap; }
.lay-no { font-size: .72rem; color: var(--muted); align-self: center; }
.lay-cell { font-family: var(--mono); font-size: .74rem; line-height: 1.5rem; height: 1.5rem; text-align: center; border: 1px solid var(--rule); border-radius: 4px; background: var(--panel); color: var(--muted); overflow: hidden; white-space: nowrap; transition: background .25s, border-color .25s, color .25s; }
.lay-cell.lit { background: var(--hot-soft); border-color: var(--hot); color: var(--ink); font-weight: 600; }
.lay-cell.at, .lay-block.at { outline: 2px solid var(--ink); outline-offset: 1px; z-index: 2; }
.lay-title { font-size: .84rem; font-weight: 650; margin: 1.1rem 0 .5rem; }
.lay-title span { font-weight: 400; color: var(--muted); }
.lay-strip { position: relative; height: 2.1rem; }
.lay-block { position: absolute; top: 0; height: 1.7rem; border-radius: 2px; background: var(--panel); border: 1px solid var(--rule-strong); transition: left .7s cubic-bezier(.4, 0, .2, 1), width .7s, background .25s, border-color .25s; }
.lay-block.lit { background: var(--hot); border-color: var(--hot); }
.lay-place { position: absolute; bottom: 0; height: 3px; border-radius: 2px; background: var(--hot); }
.lay-groups { position: relative; height: 1.2rem; font-size: .72rem; color: var(--muted); }
.lay-groups span { position: absolute; text-align: center; white-space: nowrap; }
.lay-real { border-top: 1px solid var(--rule); margin-top: 1.4rem; padding-top: .2rem; }
.lay-record { display: flex; gap: 1px; height: 1.3rem; margin-bottom: 1rem; }
.lay-field { background: var(--panel); border: 1px solid var(--rule-strong); border-radius: 2px; min-width: 2px; }
.lay-field.lit { background: var(--hot); border-color: var(--hot); }
@media (max-width: 40rem) {
  .lay-qs { grid-template-columns: repeat(2, minmax(0, 1fr)); }
  .lay-table { grid-template-columns: 1rem repeat(6, minmax(0, 1fr)); gap: 2px; }
  .lay-cell { font-size: .69rem; }
  .lay-head { font-size: .69rem; letter-spacing: -.02em; }
  .lay-groups { font-size: .69rem; letter-spacing: -.02em; }
  .lay-stats > :last-child { grid-column: 1 / -1; }
}
`;

// Where the value of row r and column c lies in the file, counted in values, and the group around it.
const place = (order, r, c) => (order === BY_ROW ? { at: r * COLS + c, group: r } : { at: c * ROWS + r, group: c });

const megabytes = (n) => (n >= 1e7 ? `${fmtN(Math.round(n / 1e6))} MB` : fmtBytes(n));
const seconds = (s) => (s >= 1 ? `${s.toFixed(1)} s` : s >= 0.1 ? `${s.toFixed(2)} s` : `${(s * 1e3).toFixed(s < 0.01 ? 1 : 0)} ms`);
const plural = (n, word) => `${fmtN(n)} ${word}${n === 1 ? "" : "s"}`;

// 1, 2 or 5 times a power of ten, so that the axis has 3 to 6 round ticks.
function ticksTo(top) {
  const power = 10 ** Math.floor(Math.log10(top));
  const step = [0.2, 0.5, 1, 2, 5].map((s) => s * power).find((s) => top / s <= 5);
  return Array.from({ length: Math.ceil(top / step - 1e-9) + 1 }, (_, i) => i * step);
}

const narrow = matchMedia("(max-width: 40rem)");

export default async function mount(el) {
  const taxi = (await loadData("columns")).taxi;
  const state = { question: QUESTIONS[0], order: BY_ROW };

  // ---- the small table and its file ----

  const cells = TRIPS.map((trip, r) => trip.map((value, c) => h("div", { class: "lay-cell" }, show(value, c))));
  const blocks = TRIPS.map((trip) => trip.map(() => h("div", { class: "lay-block" })));
  const strip = h("div", { class: "lay-strip", role: "img" }, blocks);
  const groups = h("div", { class: "lay-groups", "aria-hidden": "true" });
  const stripTitle = h("div", { class: "lay-title" });
  const words = h("p", { class: "w-note", "aria-live": "polite" });
  const bytes = stat("bytes the question needs", "hot"), share = stat("of the file"), places = stat("separate places in the file");

  // A cell and its block point at each other.
  TRIPS.forEach((trip, r) => trip.forEach((_, c) => {
    const both = [cells[r][c], blocks[r][c]];
    for (const one of both) {
      one.addEventListener("pointerenter", () => both.forEach((x) => x.classList.add("at")));
      one.addEventListener("pointerleave", () => both.forEach((x) => x.classList.remove("at")));
    }
  }));

  function drawFile() {
    const { question, order } = state;
    const many = order === BY_ROW ? ROWS : COLS, size = (ROWS * COLS) / many;
    const gap = 1.1, width = (100 - gap * (many - 1)) / (ROWS * COLS);
    const left = (at) => at * width + Math.floor(at / size) * gap;
    const lit = new Array(ROWS * COLS).fill(false);
    for (let r = 0; r < ROWS; r++) {
      for (let c = 0; c < COLS; c++) {
        const { at } = place(order, r, c);
        lit[at] = question.needs(r, c);
        cells[r][c].classList.toggle("lit", lit[at]);
        blocks[r][c].classList.toggle("lit", lit[at]);
        blocks[r][c].style.left = `${left(at)}%`;
        blocks[r][c].style.width = `calc(${width}% - 1px)`;
      }
    }
    const runs = [];
    lit.forEach((on, at) => { if (on && !lit[at - 1]) runs.push([at, at]); else if (on) runs.at(-1)[1] = at; });
    strip.querySelectorAll(".lay-place").forEach((x) => x.remove());
    strip.append(...runs.map(([a, b]) => h("div", { class: "lay-place", style: `left:${left(a)}%;width:calc(${left(b) + width - left(a)}% - 1px)` })));
    groups.replaceChildren(...Array.from({ length: many }, (_, g) => h("span", { style: `left:${left(g * size)}%;width:${size * width}%` },
      order === BY_ROW ? `trip ${g + 1}` : NAMES[g])));
    stripTitle.replaceChildren("The file ", h("span", {}, `from its first byte to its last: ${ROWS * COLS} values of ${WIDTH} bytes, ${order === BY_ROW ? "one trip after another" : "one column after another"}`));

    const needed = lit.filter(Boolean).length, total = ROWS * COLS;
    bytes.set(`${needed * WIDTH} of ${total * WIDTH}`);
    share.set(`${Math.round((needed / total) * 100)}%`);
    places.set(String(runs.length));
    strip.setAttribute("aria-label", `${plural(needed, "value")} of ${total} are needed, in ${plural(runs.length, "separate place")}`);

    let what;
    if (question.key === "all") what = "Every byte is needed, from the first to the last. The order makes no difference.";
    else if (question.single) {
      what = order === BY_ROW ? "The six values lie side by side. The reader goes to one place and has the whole trip. This is what a file of rows is made for."
        : "The six values lie in six different columns, so the reader has to go to six places for one trip.";
    } else if (order === BY_ROW) {
      what = "The values that the question needs are scattered over all rows. A disk cannot skip gaps this small. It delivers thousands of bytes at a time, so the other values come along and are thrown away.";
    } else {
      what = `The values that the question needs lie ${runs.length === 1 ? "in one piece" : `in ${runs.length} pieces`}. The reader takes them and does not touch the rest of the file.`;
    }
    words.replaceChildren(h("b", {}, `Answer: ${question.answer()}. `), what);
  }

  // ---- the real table ----

  const real = h("div", { class: "lay-real" });
  const plain = taxi.columns.reduce((sum, c) => sum + c.arrow, 0);

  function drawReal() {
    const { question } = state;
    const used = (c) => !question.columns || question.columns.includes(c.name);
    const columns = taxi.columns.filter(used);
    const sum = (key) => columns.reduce((total, c) => total + c[key], 0);
    const perRow = (n) => n / taxi.rows;
    const chunk = sum("bytes") / taxi.row_groups;
    const read = question.single ? [PAGE, columns.length * PAGE, chunk] : [plain, sum("arrow"), sum("bytes")];

    const record = h("div", { class: "lay-record", role: "img", "aria-label": `${columns.length} of ${taxi.columns.length} columns are needed` },
      taxi.columns.map((c) => {
        const field = h("div", { class: `lay-field ${used(c) ? "lit" : ""}`.trim(), style: `flex: ${perRow(c.arrow)} 1 0` });
        tooltip(field, `<p><b>${c.name}</b></p><div>in plain form <b>${perRow(c.arrow).toFixed(1)} bytes</b></div><div>in the barrow file <b>${perRow(c.bytes).toFixed(2)} bytes</b></div>`);
        return field;
      }));
    const ticks = ticksTo(Math.max(...read));
    const bars = hbars({
      rows: [
        { label: "Row by row", sub: question.single ? "one page of the file" : "all columns come along", values: [{ value: read[0], tone: "other", text: megabytes(read[0]) }] },
        { label: "Column by column", sub: question.single ? "one page for each column" : "plain values", values: [{ value: read[1], tone: "other", text: megabytes(read[1]) }] },
        { label: "barrow", sub: question.single ? "one chunk for each column" : "columns, and encoded", values: [{ value: read[2], tone: "barrow", text: megabytes(read[2]) }] },
      ],
      // On a narrow screen there is room for the text of every second tick only.
      ticks, format: (t) => (t === 0 ? "0" : narrow.matches && ticks.indexOf(t) % 2 ? "" : megabytes(t)), label: "Bytes read from the file",
    });

    let what;
    if (question.single) {
      what = `The file of rows wins. A place far away in a file costs a disk about 0.1 ms, so one place takes 0.1 ms, and ${columns.length} places take ${(columns.length * 0.1).toFixed(1)} ms. `
        + "barrow reads the most: it compares a whole chunk with its checksum before it uses a value of it for the first time. An open file does that once.";
    } else {
      const times = read.map((n) => seconds(n / 1e9));
      what = `From a disk that delivers 1 GB in a second, that takes ${times[0]} for the rows, ${times[1]} for the plain columns, and ${times[2]} for the columns in barrow.`;
    }
    real.replaceChildren(
      h("div", { class: "lay-title" }, `${question.real}, out of ${fmtN(taxi.rows)} real ones`),
      h("p", { class: "w-note", style: "margin: 0 0 .45rem" }, `One taxi trip has ${taxi.columns.length} columns and takes ${Math.round(perRow(plain))} bytes. `
        + (columns.length === taxi.columns.length ? "The question needs all of them:" : `The question needs ${Math.round(perRow(sum("arrow")))} of these bytes:`)),
      record,
      h("div", { class: "lay-title", style: "margin-top: 0" }, "Read from the file"),
      bars,
      h("p", { class: "w-note", "aria-live": "polite" }, what),
      table(["Column", "Needed", "Plain bytes in a row", "Bytes in a row, barrow"],
        taxi.columns.map((c) => [c.name, used(c) ? "yes" : "", perRow(c.arrow).toFixed(1), perRow(c.bytes).toFixed(2)]), "Show the columns of the real table"));
  }

  // ---- controls ----

  const buttons = QUESTIONS.map((q) => h("button", { type: "button", class: "lay-q", "aria-pressed": String(q === state.question), onclick: () => choose(q) }, q.text));
  function choose(question) {
    state.question = question;
    buttons.forEach((b, i) => b.setAttribute("aria-pressed", String(QUESTIONS[i] === question)));
    drawFile();
    drawReal();
  }

  el.append(
    h("div", { class: "lay-qs", role: "group", "aria-label": "Question" }, buttons),
    h("div", { class: "w-controls" }, h("span", {}, h("span", { class: "w-label" }, "File"), " ",
      seg([{ value: BY_ROW, label: "Row by row" }, { value: BY_COLUMN, label: "Column by column" }], state.order, (v) => { state.order = v; drawFile(); }))),
    h("div", { class: "lay-table" },
      h("div", {}), NAMES.map((name) => h("div", { class: "lay-head" }, name)),
      cells.map((row, r) => [h("div", { class: "lay-no" }, r + 1), row])),
    stripTitle, strip, groups, words,
    h("div", { class: "w-readout lay-stats" }, bytes, share, places),
    real);
  choose(state.question);
  narrow.addEventListener("change", drawReal);
}
