// How FSST cuts a string into symbols: one byte for a piece of up to 8 bytes.
//
// The table is real. barrow trained it on 131,072 made-up web addresses (data/symbols.json). The slider goes back in the
// training: it shows the table after each round (data/strings.json), from no table at all to the last one. The cutting
// follows brw_fsst_encode_one() in src/fsst.c: at each place the longest symbol that matches wins, and a byte that no
// symbol starts with is stored after the escape code 255. The faster code of the writer finds the same symbols.
//
// A piece can be selected: the line below it lists all symbols that match at its place. "Step" cuts one piece at a time.
//
// Attributes:
//   data-example  0 to 3: the text to start with

import { h, loadData, seg, range, button, stat, fmtN } from "./util.js";

const ESCAPE = 255;
const STEP_MS = 700;
const LONGEST = 160;        // characters that the reader may type
const EXAMPLES = [
  { label: "An address", text: "https://shop.example.org/football/library-football?id=265523" },
  { label: "Other words", text: "https://example.com/privacy-policy" },
  { label: "A sentence", text: "Most of these letters have a symbol." },
  { label: "Other letters", text: "Grüße aus Köln" },
];

export const css = `
.fs-input { font-family: var(--mono); font-size: .84rem; width: 100%; padding: .5rem .65rem; border: 1px solid var(--rule-strong); border-radius: 8px; background: var(--bg); color: var(--ink); margin-bottom: 1rem; }
.fs-cut { display: flex; flex-wrap: wrap; gap: 6px 4px; align-items: flex-end; min-height: 3.1rem; }
.fs-piece { font: inherit; color: inherit; display: grid; justify-items: stretch; padding: 0; border: 1px solid var(--e-text); border-radius: 6px; overflow: hidden; background: var(--e-text-soft); cursor: pointer; }
.fs-piece b { font-family: var(--mono); font-size: .86rem; font-weight: 650; line-height: 1.55rem; padding: 0 .35rem; white-space: pre; text-align: center; }
.fs-piece span { font-family: var(--mono); font-size: .7rem; line-height: 1.25rem; padding: 0 .3rem; text-align: center; background: var(--bg-raised); border-top: 1px solid var(--e-text); font-variant-numeric: tabular-nums; white-space: nowrap; }
.fs-piece.esc { border-color: var(--bad); background: var(--bad-soft); } .fs-piece.esc span { border-color: var(--bad); }
.fs-piece.on { border-color: var(--hot); background: var(--hot-soft); box-shadow: 0 0 0 2px var(--hot); } .fs-piece.on span { border-color: var(--hot); }
.fs-left { font-family: var(--mono); font-size: .86rem; color: var(--muted); line-height: 1.55rem; padding: 0 .2rem 1.3rem; white-space: pre-wrap; overflow-wrap: anywhere; }
.fs-found { display: flex; flex-wrap: wrap; gap: .35rem; align-items: center; margin-top: .9rem; font-size: .82rem; min-height: 1.75rem; }
.fs-sym { display: inline-flex; align-items: center; gap: .3rem; border: 1px solid var(--rule-strong); border-radius: 5px; padding: 0 .35rem; font-family: var(--mono); font-size: .76rem; line-height: 1.45rem; white-space: pre; background: var(--bg-raised); color: var(--ink); }
.fs-sym i { font-style: normal; font-size: .69rem; color: var(--muted); font-variant-numeric: tabular-nums; }
.fs-sym.used { background: var(--e-text-soft); border-color: var(--e-text); font-weight: 650; }
.fs-sym.on { background: var(--hot-soft); border-color: var(--hot); box-shadow: 0 0 0 1px var(--hot); font-weight: 650; }
.fs-sym.short { opacity: .6; text-decoration: line-through; text-decoration-color: var(--muted); }
.fs-bar { display: flex; flex-wrap: wrap; gap: .5rem 1.2rem; align-items: center; margin: 1.2rem 0 .6rem; }
.fs-table { position: relative; display: flex; flex-wrap: wrap; gap: 4px; align-content: flex-start; max-height: 14.6rem; overflow-y: auto; border: 1px solid var(--rule); border-radius: 10px; padding: .6rem; background: var(--bg); }
.fs-table .fs-sym:not(.used):not(.on) { color: var(--ink-soft); }
`;

const hex = (byte) => byte.toString(16).toUpperCase().padStart(2, "0");
// Symbols and text are kept with one character for each byte. A byte that is no visible ASCII sign is shown as its number.
const visible = (bytes) => [...bytes].map((c) => (c === " " ? "\u2423" : c > " " && c < "\x7f" ? c : hex(c.charCodeAt(0)))).join("");
const toBytes = (text) => [...new TextEncoder().encode(text)].map((b) => String.fromCharCode(b)).join("");
const quote = (bytes) => `<code>${visible(bytes).replaceAll("&", "&amp;").replaceAll("<", "&lt;")}</code>`;

// The table as the encoder sees it: the codes by their first byte, the longest symbol first.
export function byFirstByte(symbols) {
  const first = new Map();
  symbols.forEach((s, code) => { if (!first.has(s[0])) first.set(s[0], []); first.get(s[0]).push(code); });
  for (const codes of first.values()) codes.sort((a, b) => symbols[b].length - symbols[a].length || a - b);
  return first;
}

// Pieces of a string: {at, bytes, code} where a symbol matches, and code 255 for a byte that is stored as it is.
export function cut(symbols, first, text) {
  const out = [];
  for (let at = 0; at < text.length;) {
    const code = (first.get(text[at]) ?? []).find((c) => text.startsWith(symbols[c], at));
    const bytes = code === undefined ? text[at] : symbols[code];
    out.push({ at, bytes, code: code ?? ESCAPE });
    at += bytes.length;
  }
  return out;
}

export default async function mount(el) {
  const [{ symbols }, { training }] = await Promise.all([loadData("symbols"), loadData("strings")]);
  // The table that the writer keeps is that of the best round. It is the same as the one in symbols.json.
  const tables = training.rounds.map((r, i) => (i === training.best ? symbols : r.symbols));
  const state = { round: training.best, order: "code", done: Infinity, on: 0 };
  let timer = null;

  const input = h("input", { class: "fs-input", type: "text", maxlength: LONGEST, spellcheck: "false", autocomplete: "off", "aria-label": "Text to compress", oninput: () => { examples.set(""); restart(Infinity); } });
  input.value = EXAMPLES[Number(el.dataset.example) || 0].text;
  const pieces = h("div", { class: "fs-cut" });
  const found = h("div", { class: "fs-found" });
  const words = h("p", { class: "w-note", "aria-live": "polite" });
  const grid = h("div", { class: "fs-table", tabindex: 0, role: "region", "aria-label": "The symbol table" });
  const about = h("p", { class: "w-note" });
  const before = stat("bytes of text"), after = stat("bytes stored", "hot"), ratio = stat("of the size of the text"), escapes = stat("escapes, 2 bytes each");

  function stop() {
    clearInterval(timer);
    timer = null;
    playButton.textContent = "Play";
  }
  function restart(done) {
    stop();
    state.done = done;
    state.on = 0;
    draw();
  }
  function step() {
    const total = compute().all.length;
    state.done = state.done >= total ? 1 : state.done + 1;
    state.on = state.done - 1;
    if (state.done >= total) stop();
    draw();
  }

  function compute() {
    const table = tables[state.round], text = toBytes(input.value), first = byFirstByte(table);
    return { table, text, first, all: cut(table, first, text) };
  }

  const chip = (table, code, cls = "") => h("span", { class: `fs-sym ${cls}`.trim(), "data-code": code }, h("i", {}, code), visible(table[code]));

  function draw() {
    const { table, text, first, all } = compute();
    const shown = all.slice(0, state.done);
    state.on = Math.max(0, Math.min(state.on, shown.length - 1));
    const on = shown[state.on];
    const rest = shown.length < all.length ? text.slice(all[shown.length].at) : "";
    pieces.replaceChildren(...shown.map((p, i) => h("button", {
      type: "button", class: `fs-piece ${i === state.on ? "on" : p.code === ESCAPE ? "esc" : ""}`.trim(), "aria-pressed": i === state.on ? "true" : "false", "data-piece": i,
      "aria-label": p.code === ESCAPE ? `${visible(p.bytes)}, an escape` : `${visible(p.bytes)}, code ${p.code}`,
      onclick: () => { stop(); state.on = i; draw(); pieces.querySelector(`[data-piece="${i}"]`)?.focus(); },
    }, h("b", {}, visible(p.bytes)), h("span", {}, p.code === ESCAPE ? `255 ${text.charCodeAt(p.at)}` : p.code))), ...(rest ? [h("span", { class: "fs-left" }, visible(rest))] : []));

    if (!on) {
      found.replaceChildren();
      words.textContent = "Write something above.";
    } else {
      const fits = (first.get(on.bytes[0]) ?? []).filter((c) => text.startsWith(table[c], on.at));
      found.replaceChildren(h("span", { class: "w-label" }, `Match at byte ${on.at}`), ...(fits.length ? fits.map((c) => chip(table, c, c === on.code ? "on" : "short")) : [h("span", {}, "no symbol")]));
      words.innerHTML = on.code === ESCAPE
        ? `No symbol matches here, and the single byte ${quote(on.bytes)} is not in the table either. So the writer stores the escape code 255 and then the byte itself, ${text.charCodeAt(on.at)}. One byte has become two.`
        : `${fits.length === 1 ? "One symbol matches" : `${fits.length} symbols match, and the longest one wins`}: ${quote(on.bytes)}. Its ${on.bytes.length} byte${on.bytes.length === 1 ? "" : "s"} become${on.bytes.length === 1 ? "s" : ""} one, the code ${on.code}.`;
    }

    const used = new Set(shown.map((p) => p.code));
    const codes = table.map((_, c) => c);
    if (state.order === "length") codes.sort((a, b) => table[b].length - table[a].length || a - b);
    if (state.order === "text") codes.sort((a, b) => (table[a] < table[b] ? -1 : 1));
    grid.replaceChildren(...(codes.length ? codes.map((c) => chip(table, c, on?.code === c ? "on" : used.has(c) ? "used" : "")) : [h("span", { class: "w-note", style: "margin:0" }, "The table is empty. Every byte is an escape.")]));
    // Only the box of the table scrolls, never the page.
    const lit = on && grid.querySelector(".on");
    if (lit) grid.scrollTop = Math.max(0, lit.offsetTop - grid.clientHeight / 2);

    const size = shown.reduce((sum, p) => sum + (p.code === ESCAPE ? 2 : 1), 0), read = shown.reduce((sum, p) => sum + p.bytes.length, 0);
    before.set(fmtN(read));
    after.set(fmtN(size));
    ratio.set(size ? `${Math.round((size / read) * 100)}%` : "–");
    escapes.set(String(shown.filter((p) => p.code === ESCAPE).length));
    const round = training.rounds[state.round], sample = fmtN(training.sample);
    about.innerHTML = state.round === 0
      ? `<b>Before the first round</b> there is no symbol. The sample of ${sample} bytes takes ${fmtN(round.size)}, twice as much.`
      : `<b>After round ${state.round}</b> the table has ${table.length} symbols, and the longest has ${Math.max(...table.map((x) => x.length))} bytes. The sample of ${sample} bytes takes ${fmtN(round.size)}.`
        + (state.round === training.best ? " No other round is better, so the writer keeps this table." : round.size > training.rounds[state.round - 1].size ? " That is worse than one round before." : "");
  }

  const examples = seg(EXAMPLES.map((e, i) => ({ value: String(i), label: e.label })), String(Number(el.dataset.example) || 0), (v) => { input.value = EXAMPLES[v].text; restart(Infinity); });
  const playButton = button("Play", () => {
    if (timer) return stop();
    if (state.done >= compute().all.length) state.done = 0;
    playButton.textContent = "Pause";
    timer = setInterval(step, STEP_MS);
    step();
  }, "primary");
  el.append(
    h("div", { class: "w-controls" }, h("span", {}, h("span", { class: "w-label" }, "Text"), " ", examples), h("span", { class: "w-spacer" }),
      button("Step", () => { stop(); step(); }), playButton, button("All", () => restart(Infinity))),
    input, pieces, found, words,
    h("div", { class: "w-readout" }, before, after, ratio, escapes),
    h("div", { class: "fs-bar" }, h("span", {}, h("span", { class: "w-label" }, "Table"), " ",
      seg([{ value: "code", label: "By code" }, { value: "length", label: "By length" }, { value: "text", label: "A to Z" }], state.order, (v) => { state.order = v; draw(); })),
    range({ label: "After round", min: 0, max: training.rounds.length - 1, value: state.round, onInput: (v) => { state.round = v; restart(Infinity); } })),
    grid, about);
  draw();
}
