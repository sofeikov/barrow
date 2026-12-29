// A small file whose bits the reader can flip, and a program that reads it.
//
// It teaches three rules. A checksum changes completely when one bit changes. A chunk is checked when a program reads it, so
// damage in a chunk that nobody needs is not noticed. And without the check, a damaged file gives a wrong answer that looks
// like any other answer.
//
// The model: 4 row groups with the columns fare and tip, so 8 chunks of 8 values, one byte each. The rules are those of the
// library:
//   - brw_open in src/file.c compares the footer with its checksum, also with verify=False
//   - choose_rgs in src/exec.c leaves out a row group when the smallest and largest value say that no row passes, and
//     order_preds in src/exec_scan.c does not read the filtered column when they say that every row passes
//   - open_chunk in src/file.c computes the XXH64 of a whole chunk before the first use, unless verify=False
//   - brw_verify checks the footer and all chunks, also with verify=False, and names the first damaged chunk
// The checksums are real XXH64 values. What the model leaves out: a real chunk starts with a head and holds packed values, so
// a flip there can also break its structure, which is an error of its own. With several threads and several damaged chunks,
// the error may name any one of them. The model names the first, as one thread does.

import { h, button, seg, stat, rng } from "./util.js";

const FARE = [[5, 12, 8, 18, 7, 14, 10, 17], [16, 27, 21, 19, 25, 23, 18, 29], [24, 38, 31, 27, 41, 35, 22, 33], [45, 62, 52, 88, 57, 49, 71, 66]];
const TIP = [[1, 2, 0, 3, 1, 2, 2, 3], [3, 5, 4, 0, 5, 4, 3, 6], [4, 8, 6, 5, 0, 7, 4, 6], [9, 12, 10, 18, 0, 10, 14, 13]];
const COLUMNS = ["fare", "tip"];
const GROUPS = FARE.length, LIMIT = 30;

const PROGRAMS = [
  { id: "fare", code: 'f.query(bw.sum("fare"))', name: "sum_fare" },
  { id: "tip", code: 'f.query(bw.sum("tip"))', name: "sum_tip" },
  { id: "where", code: `f.query(bw.sum("tip"), col("fare") > ${LIMIT})`, name: "sum_tip" },
  { id: "verify", code: "f.verify()" },
];

export const css = `
.dmg-programs { display: flex; flex-wrap: wrap; gap: .4rem; }
.dmg-programs button { font-family: var(--mono); font-size: .76rem; font-weight: 500; overflow-wrap: anywhere; text-align: left; }
.dmg-programs button[aria-pressed="true"] { background: var(--ink); color: var(--bg); border-color: var(--ink); }
.dmg-grid { display: grid; grid-template-columns: 1fr 1fr; gap: .6rem; }
.dmg-chunk { border: 1px solid var(--rule); border-radius: 10px; padding: .55rem .65rem .6rem; min-width: 0; }
.dmg-chunk.read { border-color: var(--rule-strong); background: var(--panel); }
.dmg-chunk.damaged { border-color: var(--bad); }
.dmg-head { display: flex; justify-content: space-between; gap: .6rem; font-size: .8rem; font-weight: 650; margin-bottom: .4rem; }
.dmg-head span { font-weight: 500; color: var(--muted); font-size: .76rem; }
.dmg-head span.bad { color: var(--bad); font-weight: 650; }
.dmg-bytes { display: grid; grid-template-columns: repeat(8, minmax(0, 2.1rem)); gap: 3px; }
.dmg-bytes .cell { width: auto; height: 1.75rem; }
.dmg-foot .dmg-bytes { grid-template-columns: repeat(auto-fill, minmax(4.4rem, 1fr)); gap: .4rem; }
.dmg-pair { display: grid; grid-template-columns: 1fr 1fr; gap: 3px; font-size: .72rem; color: var(--muted); }
.dmg-pair span { grid-column: 1 / -1; }
.dmg-sums { display: grid; grid-template-columns: max-content 1fr; gap: 0 .6rem; margin-top: .45rem; font-size: .74rem; color: var(--muted); line-height: 1.5; }
.dmg-sums code { font-family: var(--mono); font-size: .74rem; color: var(--ink); background: none; border: 0; padding: 0; overflow-wrap: anywhere; }
.dmg-sums code b { color: var(--bad); }
.dmg-foot { margin-top: .6rem; }
.dmg-bits { display: flex; flex-wrap: wrap; align-items: end; gap: .5rem 1rem; margin-top: .9rem; font-size: .84rem; }
.dmg-bits .cells { gap: 3px; }
.dmg-bit { display: grid; justify-items: center; font-size: .7rem; color: var(--muted); font-variant-numeric: tabular-nums; }
.dmg-out { font-family: var(--mono); font-size: .78rem; line-height: 1.55; background: var(--code-bg); border: 1px solid var(--rule); border-radius: 8px; padding: .6rem .8rem; margin-top: .9rem; overflow-wrap: anywhere; white-space: pre-wrap; min-height: calc(4.65em + 1.2rem + 2px); }
.dmg-verdict { display: grid; align-content: center; }              /* with the height above: the bytes stay below the pointer when a click changes the words */
.dmg-title { font-size: .8rem; font-weight: 650; margin: 0 0 .5rem !important; } .dmg-title span { font-weight: 400; color: var(--muted); }
.dmg-out .muted { color: var(--muted); }
@media (max-width: 40rem) { .dmg-grid { grid-template-columns: minmax(0, 1fr); } .dmg-out { min-height: calc(9.3em + 1.2rem + 2px); } .dmg-verdict { min-height: 6.6rem; } .dmg-wrap .w-spacer { display: none; } }
`;

// ---- XXH64: https://xxhash.com, the same as brw_xxh64 in src/util.c

const MASK = (1n << 64n) - 1n;
const P1 = 0x9E3779B185EBCA87n, P2 = 0xC2B2AE3D27D4EB4Fn, P3 = 0x165667B19E3779F9n, P4 = 0x85EBCA77C2B2AE63n, P5 = 0x27D4EB2F165667C5n;
const rotl = (x, r) => ((x << r) | (x >> (64n - r))) & MASK;
const round = (acc, input) => (rotl((acc + input * P2) & MASK, 31n) * P1) & MASK;
const read = (bytes, at, size) => { let v = 0n; for (let i = size - 1; i >= 0; i--) v = (v << 8n) | BigInt(bytes[at + i]); return v; };

export function xxh64(bytes, seed = 0n) {
  const n = bytes.length;
  let at = 0, x;
  if (n >= 32) {
    const acc = [seed + P1 + P2, seed + P2, seed, seed - P1].map((v) => v & MASK);
    for (; at + 32 <= n; at += 32) for (let i = 0; i < 4; i++) acc[i] = round(acc[i], read(bytes, at + 8 * i, 8));
    x = (rotl(acc[0], 1n) + rotl(acc[1], 7n) + rotl(acc[2], 12n) + rotl(acc[3], 18n)) & MASK;
    for (const a of acc) x = ((x ^ round(0n, a)) * P1 + P4) & MASK;
  } else x = (seed + P5) & MASK;
  x = (x + BigInt(n)) & MASK;
  for (; at + 8 <= n; at += 8) x = (rotl(x ^ round(0n, read(bytes, at, 8)), 27n) * P1 + P4) & MASK;
  if (at + 4 <= n) { x = (rotl(x ^ ((read(bytes, at, 4) * P1) & MASK), 23n) * P2 + P3) & MASK; at += 4; }
  for (; at < n; at++) x = (rotl(x ^ ((BigInt(bytes[at]) * P5) & MASK), 11n) * P1) & MASK;
  x = ((x ^ (x >> 33n)) * P2) & MASK;
  x = ((x ^ (x >> 29n)) * P3) & MASK;
  return x ^ (x >> 32n);
}

const hex = (x) => x.toString(16).padStart(16, "0");
const bitsApart = (a, b) => { let n = 0; for (let d = a ^ b; d; d &= d - 1n) n++; return n; };

// ---- the file and the program

// chunks[group * 2 + column], in the order of the file. `zones` are the smallest and the largest value of each chunk, in
// the footer, together with the checksums of the chunks.
export function makeFile() {
  const chunks = FARE.flatMap((fare, g) => [[...fare], [...TIP[g]]]);
  const zones = chunks.flatMap((c) => [Math.min(...c), Math.max(...c)]);
  const sums = chunks.map((c) => xxh64(c));
  return { chunks, zones, sums, footerSum: footerSum(zones, sums) };
}
function footerSum(zones, sums) {
  return xxh64([...zones, ...sums.flatMap((x) => Array.from({ length: 8 }, (_, i) => Number((x >> BigInt(8 * i)) & 255n)))]);
}

// The chunks that a program reads, in the order of one thread. When no fare of a row group passes, its tips are not read.
export function chunksRead(program, zones, chunks) {
  const all = Array.from({ length: GROUPS }, (_, g) => g);
  if (program === "fare") return all.map((g) => 2 * g);
  if (program === "tip") return all.map((g) => 2 * g + 1);
  if (program === "verify") return all.flatMap((g) => [2 * g, 2 * g + 1]);
  return all.flatMap((g) => {
    const low = zones[4 * g], high = zones[4 * g + 1];
    if (high <= LIMIT) return [];
    if (low > LIMIT) return [2 * g + 1];
    return chunks[2 * g].some((fare) => fare > LIMIT) ? [2 * g, 2 * g + 1] : [2 * g];
  });
}

function answer(program, chunks, zones) {
  const sum = (list) => list.reduce((a, b) => a + b, 0);
  const read = chunksRead(program, zones, chunks);
  if (program !== "where") return sum(read.flatMap((c) => chunks[c]));
  return sum(read.filter((c) => c % 2 === 1).flatMap((c) => (read.includes(c - 1) ? chunks[c].filter((_, i) => chunks[c - 1][i] > LIMIT) : chunks[c])));
}

// What the program does with this file: { kind: "open" | "error" | "fine" | "value", message, value, read, damaged }
export function runProgram(file, program, verify) {
  const damaged = file.chunks.map((c, i) => i).filter((i) => xxh64(file.chunks[i]) !== file.sums[i]);
  if (footerSum(file.zones, file.sums) !== file.footerSum) return { kind: "open", read: [], damaged, message: "trips.brw: the footer does not match its checksum" };
  const read = chunksRead(program, file.zones, file.chunks);
  const checked = verify || program === "verify" ? read : [];
  const bad = checked.filter((c) => damaged.includes(c));
  if (bad.length) {
    const [first] = bad;
    const count = program === "verify" && bad.length > 1 ? ` (${bad.length} of ${file.chunks.length} chunks are damaged)` : "";
    return { kind: "error", read, checked, damaged, message: `trips.brw: column ${first % 2} '${COLUMNS[first % 2]}', row group ${first >> 1}: the bytes do not match their checksum${count}` };
  }
  return program === "verify" ? { kind: "fine", read, checked, damaged } : { kind: "value", read, checked, damaged, value: answer(program, file.chunks, file.zones) };
}

// ---- the figure

const good = makeFile();
const place = (c) => `${COLUMNS[c % 2]} in row group ${c >> 1}`;
const list = (words) => (words.length < 2 ? words.join("") : `${words.slice(0, -1).join(", ")} and ${words.at(-1)}`);
const two = (v) => v.toString(16).padStart(2, "0");

export default async function mount(el) {
  // The figure opens with one flipped bit in a tip of row group 2, and a program that needs this chunk.
  const file = makeFile();
  const state = { program: "tip", verify: true, area: "chunks", chunk: 5, byte: 1 };
  file.chunks[5][1] ^= 8;
  let draws = 0;

  const bytesOf = (at = state) => (at.area === "zones" ? file.zones : file.chunks[at.chunk]);
  const goodBytes = (at = state) => (at.area === "zones" ? good.zones : good.chunks[at.chunk]);

  // Every cell is made once, so the keyboard focus stays where it is when the reader flips a bit.
  function cell(at, label) {
    const node = h("button", { type: "button", class: "cell", onclick: () => {
      const bytes = bytesOf(at), before = goodBytes(at);
      bytes[at.byte] = bytes[at.byte] === before[at.byte] ? before[at.byte] ^ 8 : before[at.byte];
      Object.assign(state, { chunk: undefined }, at);
      draw();
    } });
    node.draw = () => {
      const now = bytesOf(at)[at.byte], was = goodBytes(at)[at.byte];
      node.textContent = two(now);
      node.classList.toggle("bad", now !== was);
      node.style.outline = state.area === at.area && state.byte === at.byte && (at.area === "zones" || state.chunk === at.chunk) ? "2px solid var(--hot)" : "";
      const text = `${label}: ${now}${now === was ? "" : `, was ${was}`}`;
      node.title = text;
      node.setAttribute("aria-label", `${text}. ${now === was ? "Flip a bit" : "Repair it"}`);
    };
    return node;
  }

  const cells = [];
  const cards = good.chunks.map((bytes, c) => {
    const mine = bytes.map((_, byte) => cell({ area: "chunks", chunk: c, byte }, `${COLUMNS[c % 2]} ${byte + 1}, row group ${c >> 1}`));
    cells.push(...mine);
    const word = h("span"), now = h("code"), stored = h("code", {}, hex(good.sums[c]));
    const card = h("div", { class: "dmg-chunk" },
      h("div", { class: "dmg-head" }, `${COLUMNS[c % 2]}, row group ${c >> 1}`, word),
      h("div", { class: "dmg-bytes" }, mine),
      h("div", { class: "dmg-sums" }, h("span", {}, "stored"), stored, h("span", {}, "computed now"), now));
    card.draw = (result) => {
      const damaged = result.damaged.includes(c), reads = result.read.includes(c);
      card.classList.toggle("damaged", damaged);
      card.classList.toggle("read", reads);
      word.className = damaged ? "bad" : "";
      word.textContent = `${damaged ? "damaged, " : ""}${reads ? "read" : "not read"}`;
      showSum(now, xxh64(file.chunks[c]), good.sums[c]);
    };
    return card;
  });
  function showSum(node, sum, stored) {
    const a = hex(sum), b = hex(stored);
    node.replaceChildren(...[...a].map((digit, i) => (digit === b[i] ? digit : h("b", {}, digit))));
  }

  const zoneCells = good.zones.map((_, byte) => cell({ area: "zones", byte }, `${byte % 2 ? "largest" : "smallest"} ${place(byte >> 1)}`));
  cells.push(...zoneCells);
  const footWord = h("span"), footNow = h("code");
  const foot = h("div", { class: "dmg-chunk dmg-foot" },
    h("div", { class: "dmg-head" }, "Footer: smallest and largest value of each chunk", footWord),
    h("div", { class: "dmg-bytes" }, good.chunks.map((_, c) => h("div", { class: "dmg-pair" }, h("span", {}, `${COLUMNS[c % 2]} ${c >> 1}`), zoneCells[2 * c], zoneCells[2 * c + 1]))),
    h("div", { class: "dmg-sums" }, h("span", {}, "stored"), h("code", {}, hex(good.footerSum)), h("span", {}, "computed now"), footNow));

  const bitWords = h("span", { "aria-live": "polite" });
  const bits = Array.from({ length: 8 }, (_, i) => 7 - i).map((bit) => {
    const node = h("button", { type: "button", class: "cell small", onclick: () => { bytesOf()[state.byte] ^= 1 << bit; draw(); } });
    node.draw = () => {
      const on = (bytesOf()[state.byte] >> bit) & 1, was = (goodBytes()[state.byte] >> bit) & 1;
      node.textContent = on;
      node.classList.toggle("bad", on !== was);
      node.setAttribute("aria-label", `bit with the value ${1 << bit}: ${on}. Flip it`);
    };
    return { node, el: h("div", { class: "dmg-bit" }, node, String(1 << bit)) };
  });

  const programs = PROGRAMS.map((p) => h("button", { type: "button", class: "w-btn", onclick: () => { state.program = p.id; draw(); } }, p.code));
  const out = h("div", { class: "dmg-out" });
  const verdict = h("p", { class: "w-verdict dmg-verdict", "aria-live": "polite" });
  const reads = stat("chunks that the program reads"), checks = stat("chunks compared with their checksum"), flips = stat("flipped bits in the file"), apart = stat("bits that differ in the checksum");

  function words(result, right) {
    const { damaged } = result;
    const asleep = damaged.filter((c) => !result.read.includes(c));
    if (result.kind === "open") return ["hot", "An error: the file does not open. The footer is always checked, also with verify=False."];
    if (result.kind === "error") return ["hot", state.program === "verify" ? "An error: f.verify() reads every chunk, so it finds all damage." : "An error and no result: the damage was found. The program needs this chunk, and its bytes do not match the checksum."];
    if (result.kind === "fine") return ["good", "Right: every chunk matches its checksum."];
    if (result.value !== right) return ["bad", `Wrong, and nothing says so. The right sum is ${right}. Nobody compared the bytes with their checksum.`];
    if (!damaged.length) return ["good", state.verify ? "Right. No bit is flipped, and each chunk that the program reads matches its checksum." : "Right. No bit is flipped. But nothing was checked, so the program cannot know this."];
    if (damaged.length > asleep.length) return ["bad", "Right, but only by luck. A damaged chunk was read without a check, and the damage did not change this sum."];
    return ["", `Right, and the damage is not noticed: the program does not read ${list(asleep.map(place))}. f.verify() finds it.`];
  }

  function draw() {
    const result = runProgram(file, state.program, state.verify);
    const program = PROGRAMS.find((p) => p.id === state.program);
    const right = runProgram(good, state.program, state.verify).value;
    PROGRAMS.forEach((p, i) => programs[i].setAttribute("aria-pressed", p.id === state.program));
    for (const c of cells) c.draw();
    for (const card of cards) card.draw(result);
    for (const bit of bits) bit.node.draw();
    const footBad = result.kind === "open";
    foot.classList.toggle("damaged", footBad);
    footWord.className = footBad ? "bad" : "";
    footWord.textContent = footBad ? "damaged, always checked" : "always checked";
    const footSum = footerSum(file.zones, file.sums);
    showSum(footNow, footSum, good.footerSum);

    const now = bytesOf()[state.byte], was = goodBytes()[state.byte];
    const where = state.area === "zones" ? `The ${state.byte % 2 ? "largest" : "smallest"} ${place(state.byte >> 1)}, as the footer says,` : `Value ${state.byte + 1} of ${place(state.chunk)}`;
    bitWords.textContent = now === was ? `${where} is ${now}. Its bits:` : `${where} was ${was} and is now ${now}. Its bits:`;

    const opened = state.verify ? 'f = bw.open("trips.brw")' : 'f = bw.open("trips.brw", verify=False)';
    const said = result.kind === "value" ? `${program.name}: ${result.value}` : result.kind === "fine" ? "(no error)" : `BarrowError: ${result.message}`;
    out.replaceChildren(...(footBad ? [`>>> ${opened}\n`] : [`>>> ${opened}\n`, `>>> ${program.code}\n`]), h("b", {}, said));
    const [kind, text] = words(result, right);
    verdict.className = `w-verdict dmg-verdict ${kind}`.trim();
    verdict.textContent = text;

    const total = file.chunks.length;
    reads.set(`${result.read.length} of ${total}`);
    checks.set(`${(result.checked ?? []).length} of ${total}`);
    let flipped = 0;
    file.chunks.forEach((c, i) => c.forEach((v, j) => { flipped += bitsApart(BigInt(v), BigInt(good.chunks[i][j])); }));
    file.zones.forEach((v, j) => { flipped += bitsApart(BigInt(v), BigInt(good.zones[j])); });
    flips.set(String(flipped));
    const change = state.area === "zones" ? bitsApart(footSum, good.footerSum) : bitsApart(xxh64(file.chunks[state.chunk]), good.sums[state.chunk]);
    apart.set(`${change} of 64`);
  }

  function repair() {
    file.chunks = good.chunks.map((c) => [...c]);
    file.zones = [...good.zones];
  }
  const open = seg([{ value: "yes", label: "as usual" }, { value: "no", label: "with verify=False" }], "yes", (v) => { state.verify = v === "yes"; draw(); });
  el.classList.add("dmg-wrap");
  el.append(
    h("div", { class: "w-controls" },
      h("span", {}, h("span", { class: "w-label" }, "Open the file"), " ", open), h("span", { class: "w-spacer" }),
      button("Flip a random bit", () => {
        repair();
        const random = rng(100 + draws++);
        Object.assign(state, { area: "chunks", chunk: Math.floor(random() * file.chunks.length), byte: Math.floor(random() * 8) });
        file.chunks[state.chunk][state.byte] ^= 1 << Math.floor(random() * 8);
        draw();
      }),
      button("Repair the file", () => { repair(); draw(); })),
    h("div", { class: "w-controls" }, h("span", { class: "w-label" }, "Then run"), h("div", { class: "dmg-programs", role: "group", "aria-label": "The program" }, programs)),
    out, verdict,
    h("div", { class: "w-stage", style: "margin-top:1rem" }, h("p", { class: "dmg-title" }, "The file: eight chunks and the footer. ", h("span", {}, "Each box is one value in one byte, written in hexadecimal: 0c is 12.")), h("div", { class: "dmg-grid" }, cards), foot),
    h("div", { class: "dmg-bits" }, bitWords, h("div", { class: "cells nowrap" }, bits.map((b) => b.el))),
    h("div", { class: "w-readout" }, reads, checks, flips, apart));
  draw();
}
