// One value out of 131,072: which bytes does a reader touch to get it?
//
// Six made-up columns, one for each way in which barrow stores values, written by docsite/record_onerow.py as a barrow file
// and as a Parquet file. The reader picks a column and drags a row number. The figure goes through the steps of brw_take():
// the row group and the place in it by division, then what the encoding asks for. Two bars at the end show, to one scale, the
// bytes of both files that are read.
//
// The figure makes the values with the formulas of the script. The sizes, and what the writer chose for each block, are
// recorded. model() follows the C code: gather_packed(), decode_until() and gather_runs() in src/node_num.c, gather_text()
// in src/node_str.c, bp256_field() in src/kernels/_bp256.h, brw_fsst_encode_one() in src/fsst.c.
//
// Parquet's part is the best case: a reader that knows in which page the row is, so that it reads one page and the
// dictionary page. Many readers read the whole column chunk.
//
// Attributes:
//   data-column  price (default), time, city, user, url or note
//   data-state   "open" (default) or "new"

import { h, s, seg, range, button, stat, loadData, fmtBytes, fmtN } from "./util.js";

const GROUP_ROWS = 131072, BLOCK = 1024, GROUP = 256, HEADER = 50;
const CITIES = ("Amsterdam Athens Berlin Bogota Boston Cairo Chicago Dakar Delhi Dublin Geneva Hamburg Hanoi Helsinki Istanbul Jakarta Kyoto Lagos Lima Lisbon "
  + "London Madrid Manila Milan Mumbai Nairobi Oslo Paris Prague Quito Rome Santiago Seoul Sydney Taipei Tokyo Toronto Vienna Warsaw Zurich").split(" ");
const WORDS = "garden kitchen bicycle holiday weather football station library camera winter summer museum".split(" ");
const PLACES = ["The room was", "The street was", "The view was", "The kitchen was", "The garden was", "The stairs were", "The windows were", "The station was"];
const LOOKS = "quiet large old bright small cold warm narrow".split(" ");
const ENDS = ["we would come back", "the children liked it", "it took a while to find", "nobody was there in the morning", "the bus stops in front of it",
  "breakfast was late on Sunday", "the lights went out twice", "we paid less than last year"];
export const COLUMNS = [
  { name: "price", label: "Bit-packed numbers", tone: "bitpack" }, { name: "time", label: "Differences", tone: "bitpack" }, { name: "city", label: "Dictionary", tone: "dict" },
  { name: "user", label: "Runs", tone: "rle" }, { name: "url", label: "Text with FSST", tone: "text" }, { name: "note", label: "Text with zstd", tone: "text" }];

// ---- the values, as in docsite/record_onerow.py ----

function mix(x) {
  x >>>= 0;
  for (let i = 0; i < 2; i++) x = Math.imul(x ^ (x >>> 16), 0x45d9f3b) >>> 0;
  return (x ^ (x >>> 16)) >>> 0;
}
const div = (a, b) => Math.floor(a / b);
const MAKE = {
  price: (i) => 100 + (mix(i) % 4000),
  time: (i) => 1.7e12 + 10 * i + (mix(i + 1e7) % 5),
  city: (i) => mix(i + 2e7) % 40,
  url: (i) => { const a = mix(i + 6e7), b = mix(i + 7e7); return `https://www.example.com/${WORDS[a % 12]}/${WORDS[div(a, 12) % 12]}-${WORDS[div(a, 144) % 12]}?id=${b % 1e6}`; },
  note: (i) => {
    const a = mix(i + 8e7), b = mix(i + 9e7);
    return `${PLACES[a % 8]} ${LOOKS[div(a, 8) % 8]} and ${LOOKS[div(a, 64) % 8]}, and ${ENDS[div(a, 512) % 8]}. ${PLACES[div(a, 4096) % 8]} ${LOOKS[div(a, 32768) % 8]}, `
      + `but ${ENDS[div(a, 262144) % 8]}. Stay ${b % 1e6} of ${1 + (div(b, 1e6) % 31)} May.`;
  },
};

// ---- finding one value ----

export function model(data) {
  const first = data.first;
  const runs = { end: [], value: [], first: [] };
  for (let at = 0; at < GROUP_ROWS;) {
    const r = runs.end.length;
    at = Math.min(at + 8 + (mix(r + 3e7) % 50), GROUP_ROWS);
    runs.end.push(at);
    runs.value.push((mix(r + 4e7) % 256) * 2 ** 32 + mix(r + 5e7));
  }
  for (let b = 0, r = 0; b < GROUP_ROWS / BLOCK; b++) {
    while (runs.end[r] <= b * BLOCK) r++;
    runs.first.push(r);
  }
  runs.first.push(runs.end.length - 1);

  // Codes and their symbols, longest first for each first letter.
  const symbols = data.columns.url.symbols, starts = new Map();
  symbols.forEach((sym, code) => starts.set(sym[0], [...(starts.get(sym[0]) || []), { sym, code }]));
  for (const list of starts.values()) list.sort((a, b) => b.sym.length - a.sym.length);
  const compress = (text) => {
    const out = [];
    for (let at = 0; at < text.length;) {
      const found = (starts.get(text[at]) || []).find((x) => text.startsWith(x.sym, at));
      out.push(found ? { code: found.code, sym: found.sym, bytes: 1 } : { code: 255, sym: text[at], bytes: 2 });
      at += out[out.length - 1].sym.length;
    }
    return out;
  };
  const sizeOf = { url: (i) => compress(MAKE.url(i)).reduce((sum, c) => sum + c.bytes, 0), note: (i) => MAKE.note(i).length };

  // Where block b of the packed numbers begins in the chunk.
  const places = {};
  for (const { name } of COLUMNS) {
    let at = data.columns[name].packed.payload;
    const n = GROUP_ROWS + (name === "url" || name === "note" ? 1 : 0);
    places[name] = data.columns[name].packed.widths.map((w, b) => { const here = at; at += 32 * w * Math.ceil(Math.min(BLOCK, n - b * BLOCK) / GROUP); return here; });
  }

  // Number `at` of a block of w bits: bp256_field(). valueOf(i) gives the packed number i of the block.
  function field(block, w, at, valueOf) {
    const bits = [8, 16, 32, 64].find((t) => w <= t), lanes = 256 / bits, group = div(at, GROUP), i = at % GROUP;
    const row = div(i, lanes), lane = i % lanes, bit = row * w, word = div(bit, bits), last = div(bit + w - 1, bits);
    let stream = 0n;
    for (let r = 0; r < GROUP / lanes; r++) stream |= BigInt(valueOf(group * GROUP + r * lanes + lane)) << BigInt(r * w);
    const words = (last > word ? [word, last] : [word]).map((k) => ({ at: block + group * 32 * w + 32 * k + (lane * bits) / 8, line: k, byte: (lane * bits) / 8,
      bits: ((stream >> BigInt(k * bits)) & ((1n << BigInt(bits)) - 1n)).toString(2).padStart(bits, "0") }));
    return { bits, lanes, group, row, lane, shift: bit % bits, words, bytes: (words.length * bits) / 8, value: Number((stream >> BigInt(bit)) & ((1n << BigInt(w)) - 1n)) };
  }

  // What decode_until() unpacks: the block from its start to the group of its last wanted number.
  const until = (name, b, last) => ({ at: places[name][b], bytes: 32 * data.columns[name].packed.widths[b] * (div(last, GROUP) + 1) });

  function offsets(name, rest) {
    const packed = data.columns[name].packed, i = first + rest;
    let from = data.columns[name].offsets[div(rest, BLOCK)];
    for (let k = rest - (rest % BLOCK); k < rest; k++) from += sizeOf[name](first + k);
    // Both offsets, of this row and of the next one, which may lie in the next block.
    const wanted = new Map();
    for (const k of [rest, rest + 1]) wanted.set(div(k, BLOCK), k % BLOCK);
    const touched = [...wanted].map(([b, last]) => {
      if (packed.modes[b]) return until(name, b, last);
      const w = packed.widths[b], here = [rest, rest + 1].filter((k) => div(k, BLOCK) === b);
      return { at: places[name][b], bytes: w ? here.reduce((sum, k) => sum + field(0, w, k % BLOCK, () => 0).bytes, 0) : 0 };
    });
    return { from, to: from + sizeOf[name](i), touched };
  }

  return function lookup(name, row) {
    const rest = row - first, block = div(rest, BLOCK), at = rest % BLOCK, c = data.columns[name];
    const w = c.packed.widths[block], found = { row, rest, block, at, w };
    if (name === "price") {
      const base = c.packed.bases[block], f = field(places.price[block], w, at, (k) => MAKE.price(first + block * BLOCK + k) - base);
      return { ...found, base, field: f, value: base + f.value, touched: f.words.map((x) => ({ at: x.at, bytes: f.bits / 8 })), memory: HEADER };
    }
    if (name === "city") {
      const f = field(places.city[block], w, at, (k) => MAKE.city(first + block * BLOCK + k));
      return { ...found, base: 0, field: f, value: CITIES[f.value], touched: f.words.map((x) => ({ at: x.at, bytes: f.bits / 8 })), memory: HEADER + 16 };
    }
    if (name === "time") {
      const groups = div(at, GROUP) + 1;
      return { ...found, base: c.packed.bases[block], step: c.packed.steps[block], groups, value: MAKE.time(row), touched: [until("time", block, at)], memory: HEADER };
    }
    if (name === "user") {
      const [low, high] = [runs.first[block], runs.first[block + 1]], probes = [];
      const below = (r) => { probes.push(r); return runs.end[r] < rest + 1; };
      let run = 0;           // the first look is at run 0, or at the run of the row before
      if (runs.end[0] <= rest) {          // seek() with growing steps, then halving
        let lo = Math.max(1, low), hi = high, step = 1;
        for (; lo + step <= hi && below(lo + step - 1); step *= 2) lo += step;
        hi = Math.min(hi, lo + step - 1);
        while (lo < hi) { const mid = div(lo + hi, 2); if (below(mid)) lo = mid + 1; else hi = mid; }
        run = lo;
      } else probes.push(0);
      return { ...found, low, high, probes, run, runs, value: runs.value[run], touched: [], memory: 8 + 4 * (probes.length + 1) + 8 };
    }
    const o = offsets(name, rest), text = MAKE[name](row);
    if (name === "url") return { ...found, ...o, codes: compress(text), value: text, touched: [...o.touched, { at: c.text + o.from, bytes: o.to - o.from }], memory: HEADER };
    // For each frame, `rows` and `ends` say where it ends: the first row and the first byte behind it.
    const frame = c.rows.findIndex((end) => end > rest);
    const begin = frame ? c.ends[frame - 1] : 0;
    const [rowsFrom, rowsTo] = [frame ? c.rows[frame - 1] : 0, c.rows[frame]];
    return { ...found, ...o, frame, rowsFrom, rowsTo, text: c.offsets[rowsTo / BLOCK] - c.offsets[rowsFrom / BLOCK], value: text,
      touched: [...o.touched, { at: c.text + begin, bytes: c.ends[frame] - begin }], memory: HEADER };
  };
}

export const css = `
.or-kinds { display: flex; flex-wrap: wrap; gap: .4rem; }
.or-kinds button { font: inherit; font-size: .82rem; font-weight: 600; padding: .34rem .7rem; border-radius: 8px; border: 1px solid var(--rule-strong); background: transparent; color: var(--muted); cursor: pointer; }
.or-kinds button:hover { border-color: var(--hot); color: var(--ink); }
.or-kinds button[aria-pressed="true"] { background: var(--ink); color: var(--bg); border-color: var(--ink); }
.w-range.or-row { width: 100%; max-width: 33rem; } .w-range.or-row input[type="range"] { flex: 1; min-width: 0; width: auto; }
.or-ask { display: grid; gap: .15rem; background: var(--panel); border-radius: 8px; padding: .6rem .8rem; margin-bottom: 1.1rem; min-height: 4.4rem; align-content: center; }
.or-ask code { font-family: var(--mono); font-size: .8rem; background: none; border: 0; padding: 0; color: var(--muted); white-space: normal; overflow-wrap: anywhere; }
.or-ask code.is { color: var(--ink); font-weight: 650; font-size: .88rem; }
.w ol.or-steps { list-style: none; margin: 0; padding: 0; display: grid; gap: .95rem; }
.w ol.or-steps > li { display: grid; grid-template-columns: 1.6rem minmax(0, 1fr); gap: .7rem; margin: 0; padding: 0; }
.w ol.or-steps > li::before { content: none; }
.or-no { width: 1.5rem; height: 1.5rem; border-radius: 50%; border: 1px solid var(--rule-strong); display: grid; place-items: center; font-size: .76rem; font-weight: 700; }
.or-steps p { font-size: .87rem; line-height: 1.5; color: var(--ink); max-width: 48rem; }
.or-steps p b { font-weight: 680; } .or-steps p code { font-family: var(--mono); font-size: .8rem; background: none; border: 0; padding: 0; }
.or-block { display: grid; grid-template-columns: repeat(4, minmax(0, 1fr)); gap: .5rem .8rem; margin-top: .55rem; }
.or-block figure, .or-block div { margin: 0; font-size: .72rem; color: var(--muted); }
.or-block svg { display: block; width: 100%; border: 1px solid var(--rule-strong); border-radius: 3px; margin-bottom: .2rem; }
.or-block .base { fill: var(--panel); } .or-block .lines { stroke: var(--bg-raised); stroke-width: .12; fill: none; } .or-block .hit { fill: var(--hot); }
.or-bits { display: flex; gap: 2px; margin-top: .55rem; max-width: 40rem; }
.or-bits span { flex: 1 1 0; max-width: 1.35rem; text-align: center; font-family: var(--mono); font-size: .74rem; line-height: 1.5rem; border: 1px solid var(--rule); border-radius: 3px; color: var(--muted); min-width: 0; overflow: hidden; }
.or-bits span.on { background: var(--hot-soft); border-color: var(--hot); color: var(--ink); font-weight: 700; }
.or-dict { display: flex; flex-wrap: wrap; gap: 3px; margin-top: .55rem; }
.or-dict span { font-size: .72rem; border: 1px solid var(--rule); border-radius: 4px; padding: .1rem .35rem; color: var(--muted); }
.or-dict span.on { background: var(--e-dict-soft); border-color: var(--e-dict); color: var(--ink); font-weight: 700; }
.or-runs { position: relative; margin-top: .6rem; padding-bottom: 1.2rem; }
.or-runs > div { display: flex; gap: 1px; }
.or-runs i { display: grid; place-items: center; height: 1.7rem; background: var(--e-rle-soft); border: 1px solid var(--e-rle); border-radius: 2px; font-style: normal; font-size: .72rem; font-weight: 700; color: var(--ink); min-width: 0; }
.or-runs i.asked, .or-runs i.on { min-width: .95rem; }             /* room for its number */
.or-runs i.asked { background: var(--bg-raised); } .or-runs i.on { position: relative; background: var(--hot-soft); border-color: var(--hot); box-shadow: inset 0 0 0 1px var(--hot); }
.or-runs em { position: absolute; top: calc(100% + 3px); font-style: normal; font-size: .72rem; font-weight: 400; line-height: 1rem; color: var(--ink); white-space: nowrap; }
.or-runs em.after { transform: translateX(-.36rem); } .or-runs em.before { transform: translateX(.36rem); }
.or-codes { display: flex; flex-wrap: wrap; gap: 3px; margin-top: .55rem; }
.or-codes span { display: grid; text-align: center; font-family: var(--mono); font-size: .76rem; border: 1px solid var(--e-text); background: var(--e-text-soft); border-radius: 4px; padding: .1rem .3rem; white-space: pre; }
.or-codes small { font-size: .7rem; color: var(--muted); }
.or-frames { display: flex; gap: 1px; margin-top: .55rem; height: 1.7rem; }
.or-frames i { background: var(--e-text-soft); border: 1px solid var(--e-text); border-radius: 2px; min-width: 0; } .or-frames i.on { background: var(--hot); border-color: var(--hot); }
.or-both { border-top: 1px solid var(--rule); margin-top: 1.4rem; padding-top: 1rem; display: grid; gap: .8rem; }
.or-lane { font-size: .82rem; } .or-lane > span { color: var(--muted); }
.or-bar { position: relative; height: 1.5rem; margin-top: .25rem; border: 1px solid var(--rule-strong); border-radius: 4px; background: var(--bg-raised); overflow: hidden; min-width: 4px; }
.or-bar i { position: absolute; top: 0; bottom: 0; min-width: 3px; background: var(--hot); } .or-bar u { position: absolute; top: 0; bottom: 0; width: 1px; background: var(--rule-strong); }
.or-bar.check, .or-key i.check { background: repeating-linear-gradient(135deg, transparent 0 5px, var(--rule-strong) 5px 6px); }
.or-key { margin-top: 0; } .or-key i { border: 1px solid var(--rule-strong); background: transparent; } .or-key i.now { background: var(--hot); border-color: var(--hot); }
@media (max-width: 40rem) { .or-block { grid-template-columns: repeat(2, minmax(0, 1fr)); } .or-ask { min-height: 7rem; } .w ol.or-steps > li { gap: .45rem; } }
`;

const show = {
  price: (v) => String(v), city: (v) => `"${v}"`, user: (v) => String(v), url: (v) => `"${v}"`, note: (v) => `"${v}"`,
  time: (v) => new Date(v).toISOString().replace("T", " ").replace("Z", ""),
};

// The four groups of a block, one small square for each byte. hits: rectangles { group, x, y, width, height } in bytes and lines.
function blockPicture(w, hits, words) {
  let lines = "";
  for (let x = 1; x < 32; x++) lines += `M${x} 0V${w}`;
  for (let y = 1; y < w; y++) lines += `M0 ${y}H32`;
  return h("div", { class: "or-block" }, [0, 1, 2, 3].map((g) => h("div", {},
    s("svg", { viewBox: `0 0 32 ${w}`, "aria-hidden": "true" }, s("rect", { class: "base", width: 32, height: w }),
      hits.filter((r) => r.group === g).map((r) => s("rect", { class: "hit", x: r.x, y: r.y, width: r.width, height: r.height })), s("path", { class: "lines", d: lines })),
    `${words[g]}`)));
}

const ORDER = ["first", "second", "third", "fourth"];

export default async function mount(el) {
  const data = await loadData("onerow");
  const lookup = model(data);
  let column = data.columns[el.dataset.column] ? el.dataset.column : "price", row = 1234567, state = el.dataset.state === "new" ? "new" : "open";

  const kinds = h("div", { class: "or-kinds", role: "group", "aria-label": "encoding" }, COLUMNS.map((c) => h("button", { type: "button", "data-column": c.name, onclick: () => { column = c.name; draw(); } }, c.label)));
  const slider = range({ label: "Row", min: data.first, max: data.first + data.rows - 1, value: row, format: fmtN, onInput: (v) => { row = v; draw(); } });
  slider.classList.add("or-row");
  const other = button("Another row", () => { row = data.first + Math.floor(Math.random() * data.rows); slider.set(row); draw(); });
  const files = seg([{ value: "open", label: "was used before" }, { value: "new", label: "was just opened" }], state, (v) => { state = v; draw(); });

  const ask = h("div", { class: "or-ask", "aria-live": "polite" }), steps = h("ol", { class: "or-steps" }), both = h("div", { class: "or-both" }), note = h("p", { class: "w-note", "aria-live": "polite" });
  const mine = stat("barrow reads", "hot"), theirs = stat("Parquet: read"), plain = stat("Parquet: after decompression"), values = stat("Parquet: values in the page");

  const b = (text) => h("b", {}, text);

  // The words and pictures between "which row group" and the value.
  function details(x) {
    const block = [`Which block? Blocks have ${fmtN(BLOCK)} values: ${fmtN(x.rest)} = ${x.block} × ${fmtN(BLOCK)} + ${fmtN(x.at)}. So it is number ${fmtN(x.at)} in `, b(`block ${x.block}`), "."];
    const header = (more) => ` The header of this block says: ${x.w} bits for each ${more}.`;
    if (column === "price" || column === "city") {
      const f = x.field, i = x.at % GROUP;
      const hits = f.words.map((k) => ({ group: f.group, x: k.byte, y: k.line, width: f.bits / 8, height: 1 }));
      const bits = f.words.map((k) => k.bits).reverse().join(""), from = bits.length - f.shift - x.w;
      const out = [
        [[...block, header(column === "city" ? "code" : `value, and the smallest one is ${x.base}`)]],
        [["Where are its bits? The block has four groups of 256 values. The place follows from the number alone: ", b(`${f.bytes === 1 ? "one byte" : `${f.bytes} bytes`} of ${fmtN(128 * x.w)}`), "."],
          blockPicture(x.w, hits, [0, 1, 2, 3].map((g) => (g === f.group ? `group ${g}: value ${i}` : `group ${g}`)))],
        [[column === "city" ? "Cut out the bits. They are the code " : "Cut out the bits, and add the smallest value: ", b(column === "city" ? f.value : `${fmtN(f.value)} + ${x.base} = ${fmtN(x.value)}`), "."],
          h("div", { class: "or-bits", role: "img", "aria-label": `the bits ${bits.slice(from, from + x.w)}` }, [...bits].map((bit, k) => h("span", { class: k >= from && k < from + x.w ? "on" : "" }, bit)))]];
      if (column === "city") out.push([[`Look up entry ${f.value} of the dictionary. It is in memory since the chunk was opened.`], h("div", { class: "or-dict" }, CITIES.map((c, k) => h("span", { class: k === f.value ? "on" : "" }, c)))]);
      return out;
    }
    if (column === "time") {
      const w = x.w, d = MAKE.time(x.row) - MAKE.time(x.row - 1);
      return [
        [[...block, header(`difference to the value before. It also has the first value, and a step of ${x.step} that is part of every difference`)]],
        [["No value can be computed alone, because each one needs the one before it. So barrow unpacks from the start of the block to the end of the group with this value: ", b(`${x.groups} of 4 groups`), `, ${fmtN(x.touched[0].bytes)} bytes.`],
          blockPicture(w, Array.from({ length: x.groups }, (_, g) => ({ group: g, x: 0, y: 0, width: 32, height: w })), [0, 1, 2, 3].map((g) => (g < x.groups ? (g === x.groups - 1 ? `group ${g}: value ${x.at % GROUP}` : `group ${g}: needed`) : `group ${g}: not read`)))],
        [[x.at ? `Add up ${fmtN(x.at)} ${x.at === 1 ? "difference" : "differences, one after the other"}. The last one is ${d} ms.` : "This is the first value of its block, so there is nothing to add."]]];
    }
    if (column === "user") {
      const from = x.block * BLOCK, parts = [];
      for (let r = x.low; r <= x.high; r++) {
        const begin = Math.max(from, r ? x.runs.end[r - 1] : 0), end = Math.min(from + BLOCK, x.runs.end[r]);
        if (end > begin) parts.push({ r, begin, end });
      }
      const begin = x.run ? x.runs.end[x.run - 1] : 0;
      return [
        [[`Which runs are near? A small index knows the run at the start of each block of ${fmtN(BLOCK)} rows. For block ${x.block}, only `, b(`runs ${fmtN(x.low)} to ${fmtN(x.high)}`), ` of ${fmtN(x.runs.end.length)} are possible.`]],
        [["Search there for the first run that ends behind this row. The numbers show the order in which barrow looks: ", b(`${x.probes.length} ${x.probes.length === 1 ? "look" : "looks"}`), "."],
          h("div", { class: "or-runs" }, h("div", {}, parts.map((p) => {
            const k = x.probes.indexOf(p.r);
            // The arrow stands at the row, inside of its run. Its words go to the side where there is room.
            const place = (100 * (x.at + from + 0.5 - p.begin)) / (p.end - p.begin);
            const arrow = p.r !== x.run ? null : x.at < BLOCK * 0.6 ? h("em", { class: "after", style: `left:${place}%` }, "▲ the row") : h("em", { class: "before", style: `right:${100 - place}%` }, "the row ▲");
            return h("i", { style: `flex:${p.end - p.begin} 1 0`, class: p.r === x.run ? "on" : k >= 0 ? "asked" : "" }, k >= 0 ? k + 1 : "", arrow);
          })))],
        [["Run ", b(fmtN(x.run)), ` has the rows ${fmtN(begin)} to ${fmtN(x.runs.end[x.run] - 1)} of the row group. Its value is stored once.`]]];
    }
    const length = x.to - x.from, packed = x.touched[0].bytes + (x.touched.length > 2 ? x.touched[1].bytes : 0);
    const where = [["Where is the text? A list of offsets says where each text begins and ends. It is packed like other numbers. barrow unpacks two of them, from ", b(`${fmtN(packed)} bytes`), `: this text goes from ${fmtN(x.from)} to ${fmtN(x.to)}.`]];
    if (column === "url") return [where,
      [[`Turn these ${length} bytes back into ${x.value.length} letters. Each byte is a code for up to 8 letters. `, b("No other text is touched"), "."],
        h("div", { class: "or-codes" }, x.codes.map((c) => h("span", {}, c.sym, h("small", {}, c.code === 255 ? "escape" : c.code))))]];
    const frames = data.columns.note.rows.length, read = x.touched[x.touched.length - 1].bytes;
    return [where,
      [["Find the frame. zstd compressed ", b(`${fmtN(x.rowsTo - x.rowsFrom)} texts together`), `. They can only be decompressed together. The text is in frame ${x.frame}, and the chunk has ${frames} of them.`],
        h("div", { class: "or-frames", role: "img", "aria-label": `frame ${x.frame} of ${frames}` }, data.columns.note.rows.map((_, k) => h("i", { class: k === x.frame ? "on" : "", style: `flex:${data.columns.note.ends[k] - (k ? data.columns.note.ends[k - 1] : 0)} 1 0` })))],
      [[`Decompress ${fmtBytes(read)} to ${fmtBytes(x.text)} of text, and keep `, b(`${length} bytes`), ". The open file keeps the frame in memory, so the next row from it costs very little."]]];
  }

  const OPENING = {
    price: "unpack the headers of the 128 blocks", time: "unpack the headers of the 128 blocks", city: "unpack the headers and all 40 entries of the dictionary",
    user: `unpack the ends and the values of all runs`, url: "unpack the headers of the offsets and the table of codes", note: "unpack the headers of the offsets and the list of frames",
  };

  function draw() {
    const x = lookup(column, row), c = data.columns[column], fresh = state === "new";
    [...kinds.children].forEach((k) => k.setAttribute("aria-pressed", k.dataset.column === column));
    ask.replaceChildren(h("code", {}, `f.take([${row}], ["${column}"])`), h("code", { class: "is" }, show[column](x.value)));

    const list = [[["Which row group? All have 131,072 rows, so a division tells: ", b(`${fmtN(row)} = ${data.first / GROUP_ROWS} × ${fmtN(GROUP_ROWS)} + ${fmtN(x.rest)}`), "."]]];
    if (fresh) list.push([["This chunk was not used before. So read ", b(`all ${fmtN(c.bytes)} bytes`), ` of it once, and compare the checksum. Then ${OPENING[column]}. All of this happens only once for an open file.`]]);
    list.push(...details(x));
    steps.replaceChildren(...list.map(([words, picture], k) => h("li", {}, h("span", { class: "or-no" }, k + 1), h("div", {}, h("p", {}, words), picture))));

    // Both files to one scale.
    const widest = Math.max(c.bytes, c.parquet.bytes), rest = x.rest;
    const page = c.parquet.pages.find((p) => !p.dictionary && p.first <= rest && rest < p.first + p.values);
    const dictionary = page.codes ? c.parquet.pages.find((p) => p.dictionary) : null;
    const read = [page, ...(dictionary ? [dictionary] : [])];
    const bar = (total, marks, cls = "", ends = []) => h("div", { class: `or-bar ${cls}`, style: `width:${(100 * total) / widest}%` },
      marks.map((m) => h("i", { style: `left:min(${(100 * m.at) / total}%, 100% - 3px);width:${(100 * m.bytes) / total}%` })), ends.map((e) => h("u", { style: `left:${(100 * e) / total}%` })));
    const touched = x.touched.reduce((sum, t) => sum + t.bytes, 0);
    both.replaceChildren(
      h("div", { class: "or-lane" }, h("b", {}, "barrow"), h("span", {}, ` · this chunk has ${fmtN(c.bytes)} bytes`), bar(c.bytes, x.touched.filter((t) => t.bytes), fresh ? "check" : "")),
      h("div", { class: "or-lane" }, h("b", {}, "Parquet with zstd"), h("span", {}, ` · ${fmtN(c.parquet.bytes)} bytes in ${c.parquet.pages.length} pages`), bar(c.parquet.bytes, read, "", c.parquet.pages.slice(1).map((p) => p.at))),
      h("div", { class: "w-legend or-key" }, h("span", {}, h("i", { class: "now" }), "read for this value (drawn at least 3 pixels wide)"), fresh ? h("span", {}, h("i", { class: "check" }), "read for the checksum") : null));

    mine.set(fresh ? fmtBytes(c.bytes) : fmtBytes(touched + x.memory));
    theirs.set(fmtBytes(read.reduce((sum, p) => sum + p.bytes, 0)));
    plain.set(fmtBytes(read.reduce((sum, p) => sum + p.plain, 0)));
    values.set(fmtN(page.values));
    const words = [];
    if (fresh) words.push(`barrow reads the whole chunk, because one checksum covers all of it. That is ${c.bytes > read.reduce((sum, p) => sum + p.bytes, 0) ? "more than the pages of the Parquet file, but it only runs the bytes through the checksum" : "less than the pages of the Parquet file"}. The next value from this chunk is as cheap as in the other state.`);
    else if (column === "user") words.push(`barrow reads ${touched + x.memory} bytes, all of them from memory: the ends and the values of the runs were unpacked when the chunk was opened.`);
    else words.push(`barrow reads ${fmtN(touched)} ${touched === 1 ? "byte" : "bytes"} of the file${column === "note" ? ", nearly all of them for the frame" : ""}, and about ${x.memory} bytes that it keeps in memory for this block.`);
    words.push(` A Parquet reader decompresses ${dictionary ? "the page with the row and the dictionary page" : "the page with the row"}, and throws away all values but one.`);
    note.textContent = words.join("");
  }

  el.append(h("div", { class: "w-controls" }, kinds), h("div", { class: "w-controls" }, slider, other), h("div", { class: "w-controls" }, h("span", { class: "w-label" }, "The file"), files),
    ask, steps, both, note, h("div", { class: "w-readout" }, mine, theirs, plain, values));
  draw();
}
