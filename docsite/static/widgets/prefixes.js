// Shared prefixes in a dictionary: each entry leaves out the bytes that it has in common with the entry before.
//
// The list shows the entries of a dictionary. The part in grey is the same as at the start of the entry above, so the file
// holds only a number for it. A click on an entry shows from which entries its bytes come, and how far a reader would
// have to go back to read this one entry alone. That is why barrow puts all entries together in one pass, when it opens
// the column chunk.
//
// The rules are those of cut_shared() and open_front() in src/node_str.c: entries are sorted by their bytes, at most 255
// bytes are left out of each, the number takes one byte for each entry, and the writer does this only where the entries
// share 4 bytes or more on average. Left out: the offsets, which both forms need, and FSST, which runs afterwards.
//
// Attributes:
//   data-list  "addresses" (default), "names" or "codes": the list to start with

import { h, seg, stat, rng } from "./util.js";

const MOST = 255;           // the number is one byte
const LEAST = 4;            // FRONT_LEAST: shared bytes for each entry from which on it is worth it
const OWN_ENTRIES = 16, OWN_LENGTH = 120;
const LISTS = {
  addresses: ["https://example.com/", "https://example.com/garden", "https://example.com/garden/rake", "https://example.com/garden/spade", "https://example.com/pans",
    "https://example.com/pans/iron-24", "https://example.com/pans/iron-28", "https://example.com/pans/steel-28", "https://example.com/pots", "https://example.org/",
    "https://example.org/pans", "https://shop.example.com/pans"],
  names: ["Ada", "Anna", "Anne", "Anton", "Ben", "Carla", "Carlos", "Dana", "Edith", "Eva", "Felix", "Finn"],
  codes: ["EU-2026-000117", "EU-2026-000118", "EU-2026-000131", "EU-2026-000982", "EU-2026-001004", "EU-2026-001005", "UK-2025-000009", "UK-2025-000010",
    "UK-2026-000003", "US-2026-000001", "US-2026-000002", "US-2026-010500"],
};
const OWN = "apple\napple pie\napple tree\nbanana\nbanana bread";
const START = { addresses: 7, names: 3, codes: 5, own: 2 };        // the entry that is open at first

export const css = `
.px-list { min-width: max-content; border: 1px solid var(--rule); border-radius: 10px; overflow: hidden; }
.px-row { display: grid; grid-template-columns: 2.2rem 3.4rem minmax(max-content, 1fr); align-items: center; width: 100%; font: inherit; text-align: left; color: inherit;
  background: transparent; border: 0; border-top: 1px solid var(--rule); padding: .22rem .7rem .22rem .5rem; }
button.px-row { cursor: pointer; }
button.px-row:hover { background: color-mix(in srgb, var(--panel) 60%, transparent); }
button.px-row:focus-visible { outline-offset: -2px; }
.px-head { border-top: 0; background: var(--panel); font-size: .72rem; font-weight: 650; color: var(--muted); }
.px-code, .px-n, .px-text { font-family: var(--mono); font-size: .8rem; font-variant-numeric: tabular-nums; }
.px-code { color: var(--muted); }
.px-n { justify-self: start; min-width: 1.9rem; text-align: center; border: 1px solid var(--rule-strong); border-radius: 4px; font-size: .74rem; line-height: 1.35rem; padding: 0 .25rem; }
.px-text { white-space: pre; line-height: 1.5rem; }
.px-same { color: var(--muted); opacity: .85; }
.px-rest { color: var(--ink); font-weight: 650; }
.px-row.walk { box-shadow: inset 3px 0 0 var(--np); }
.px-row.on { background: var(--hot-soft) !important; box-shadow: inset 3px 0 0 var(--hot); }
.px-row.on .px-code { color: var(--ink); }
.px-gives { background: var(--np-soft); box-shadow: 0 0 0 1px var(--np); border-radius: 3px; }
.px-build { display: flex; flex-wrap: wrap; gap: .5rem .7rem; margin-top: 1rem; align-items: flex-start; }
.px-part { display: grid; justify-items: start; min-width: 0; max-width: 100%; }
.px-part b { font-family: var(--mono); font-size: .84rem; font-weight: 650; white-space: pre-wrap; overflow-wrap: anywhere; background: var(--np-soft); border: 1px solid var(--np); border-radius: 5px; padding: .1rem .35rem; }
.px-part.own b { background: var(--hot-soft); border-color: var(--hot); }
.px-part span { font-size: .74rem; color: var(--muted); margin-top: .15rem; }
.px-own { font-family: var(--mono); font-size: .82rem; width: 100%; min-height: 7.5rem; padding: .5rem .6rem; border: 1px solid var(--rule-strong); border-radius: 8px; background: var(--bg); color: var(--ink); resize: vertical; }
.w p.px-limits { margin: .3rem 0 .9rem; font-size: .78rem; }
@media (max-width: 40rem) { .px-code, .px-text { font-size: .69rem; } .px-row { grid-template-columns: 2.1rem 2.75rem minmax(max-content, 1fr); padding: .22rem .3rem .22rem .4rem; } }
`;

const encoder = new TextEncoder(), decoder = new TextDecoder("utf-8", { fatal: true });

function compare(a, b) {
  for (let i = 0; i < Math.min(a.length, b.length); i++) if (a[i] !== b[i]) return a[i] - b[i];
  return a.length - b.length;
}

function sharedBytes(a, b) {
  const n = Math.min(a.length, b.length, MOST);
  let i = 0;
  while (i < n && a[i] === b[i]) i++;
  return i;
}

// Bytes as text. A cut may fall into the middle of a letter that takes several bytes; its parts are shown as numbers.
function show(bytes, from, to) {
  let text = "";
  for (let i = from; i < to;) {
    const size = bytes[i] < 0x80 ? 1 : bytes[i] >= 0xf0 ? 4 : bytes[i] >= 0xe0 ? 3 : 2;
    let letter = null;
    if (i + size <= to) try { letter = decoder.decode(bytes.subarray(i, i + size)); } catch { /* a part of a letter */ }
    text += letter ?? `\\x${bytes[i].toString(16)}`;
    i += letter === null ? 1 : size;
  }
  return text;
}

// Where the bytes of entry i come from: [{entry, from, to}], and the first entry that a reader has to look at.
function origins(shared, entries, i) {
  const parts = [{ entry: i, from: shared[i], to: entries[i].length }];
  let need = shared[i], first = i;
  for (let j = i - 1; need > 0; j--) {
    first = j;
    if (shared[j] < need) {
      parts.unshift({ entry: j, from: shared[j], to: need });
      need = shared[j];
    }
  }
  return { parts: parts.filter((p) => p.to > p.from), first };
}

const plural = (n, word) => `${n} ${word}${n === 1 ? "" : "s"}`;
const list = (names) => (names.length < 2 ? names.join("") : `${names.slice(0, -1).join(", ")} and ${names.at(-1)}`);

export default async function mount(el) {
  const state = { list: LISTS[el.dataset.list] ? el.dataset.list : "addresses", order: "sorted", view: "whole", at: 0 };
  state.at = START[state.list];

  const own = h("textarea", { class: "px-own", "aria-label": "Your own strings, one on each line", spellcheck: "false", oninput: () => { state.at = 0; draw(); } });
  own.value = OWN;
  const limits = h("p", { class: "w-note px-limits" }, `One string on each line. The figure takes the first ${OWN_ENTRIES} lines, and ${OWN_LENGTH} letters of each. A string that comes twice is one entry.`);
  const stage = h("div", { class: "w-stage" });
  const build = h("div", { class: "px-build" });
  const words = h("p", { class: "w-note", "aria-live": "polite" });
  const verdict = h("p", { class: "w-verdict", "aria-live": "polite" });
  const before = stat("text of all entries"), after = stat("with front coding", "hot"), saved = stat("saved"), average = stat("shared with the entry before, on average");
  const readout = h("div", { class: "w-readout" }, before, after, saved, average);

  function entries() {
    const texts = state.list === "own" ? own.value.split("\n").filter(Boolean).slice(0, OWN_ENTRIES).map((t) => t.slice(0, OWN_LENGTH)) : LISTS[state.list];
    const bytes = [...new Set(texts)].map((t) => encoder.encode(t)).sort(compare);
    if (state.order === "sorted") return bytes;
    const random = rng(11);
    return bytes.map((b) => [random(), b]).sort((a, b) => a[0] - b[0]).map(([, b]) => b);
  }

  function select(i, focus) {
    state.at = i;
    draw();
    if (focus) stage.querySelector(`[data-entry="${i}"]`)?.focus();
  }

  function draw() {
    own.style.display = limits.style.display = state.list === "own" ? "" : "none";
    const all = entries(), n = all.length;
    if (!n) { stage.replaceChildren(h("p", { class: "w-note" }, "Write some strings above, one on each line.")); build.replaceChildren(); words.textContent = ""; readout.style.display = verdict.style.display = "none"; return; }
    readout.style.display = verdict.style.display = "";
    state.at = Math.min(state.at, n - 1);
    const shared = all.map((b, i) => (i ? sharedBytes(all[i - 1], b) : 0));
    const { parts, first } = origins(shared, all, state.at);
    const file = state.view === "file";
    const total = all.reduce((sum, b) => sum + b.length, 0), left = shared.reduce((sum, x) => sum + x, 0), stored = total - left + n, mean = left / n;
    const yes = mean >= LEAST, real = yes && state.order === "sorted";       // otherwise barrow does not do this

    const rows = all.map((bytes, i) => {
      const text = h("span", { class: "px-text" });
      if (!file && shared[i]) text.append(h("span", { class: "px-same" }, show(bytes, 0, shared[i])));
      // The part of this entry that the open one is made of.
      const gives = i === state.at ? null : parts.find((p) => p.entry === i);
      const cut = gives ? gives.to : shared[i];
      if (gives) text.append(h("span", { class: "px-rest px-gives" }, show(bytes, gives.from, cut)));
      text.append(h("span", { class: "px-rest" }, show(bytes, cut, bytes.length)));
      return h("button", {
        type: "button", class: `px-row ${i === state.at ? "on" : i >= first && i < state.at ? "walk" : ""}`.trim(), "data-entry": i, "aria-pressed": i === state.at ? "true" : "false",
        "aria-label": `Entry ${i}: ${show(bytes, 0, bytes.length)}, ${i ? `shares ${plural(shared[i], "byte")} with entry ${i - 1}` : "the first one"}`,
        onclick: () => select(i, true),
        onkeydown: (e) => {
          const to = e.key === "ArrowDown" ? i + 1 : e.key === "ArrowUp" ? i - 1 : -1;
          if (to < 0 || to >= n) return;
          e.preventDefault();
          select(to, true);
        },
      }, h("span", { class: "px-code" }, i), h("span", { class: "px-n" }, shared[i]), text);
    });
    stage.replaceChildren(h("div", { class: "px-list" },
      h("div", { class: "px-row px-head" }, h("span", {}, "code"), h("span", {}, "shared"), h("span", {}, file ? `the bytes that the file ${real ? "holds" : "would hold"}` : "entry (grey: the same as above)")), rows));

    const i = state.at, k = shared[i];
    build.replaceChildren(...parts.map((p) => h("div", { class: `px-part ${p.entry === i ? "own" : ""}`.trim() },
      h("b", {}, show(all[p.entry], p.from, p.to).replaceAll(" ", "␣")), h("span", {}, p.entry === i ? "its own bytes" : `from entry ${p.entry}`))));
    const others = parts.filter((p) => p.entry !== i).map((p) => p.entry);
    words.innerHTML = i === 0 ? "<b>Entry 0</b> is the first one. There is none before it, so the file holds all of it."
      : k === 0 ? `<b>Entry ${i}</b> shares nothing with entry ${i - 1}, so the file holds all of it.`
        : `<b>Entry ${i}</b> ${real ? "is" : "would be"} stored as the number ${k} and ${plural(all[i].length - k, "byte")} of its own. The number says: take the first ${plural(k, "byte")} from entry ${i - 1}. `
          + `They come from entr${others.length > 1 ? "ies" : "y"} ${list(others)}. Who wants entry ${i} alone has to go back to entry ${first} and look at ${plural(i - first + 1, "entry").replace("entrys", "entries")}. `
          + `In one pass from top to bottom, the start is always there already, in the entry above.`;

    before.set(plural(total, "byte"));
    after.set(plural(stored, "byte"));
    saved.set(`${Math.round((1 - stored / total) * 100)}%`.replace("-", "\u2212"));
    average.set(`${mean.toFixed(1)} bytes`);
    verdict.className = `w-verdict ${yes ? "good" : ""}`.trim();
    verdict.textContent = (yes ? `${mean.toFixed(1)} bytes are ${LEAST} or more: barrow leaves the shared parts out.` : `${mean.toFixed(1)} bytes are fewer than ${LEAST}: barrow stores these entries whole.`)
      + (state.order === "sorted" ? "" : " But it always sorts the entries first.");
  }

  const control = (label, node) => h("span", {}, h("span", { class: "w-label" }, label), " ", node);
  el.append(
    h("div", { class: "w-controls" },
      control("List", seg([{ value: "addresses", label: "Addresses" }, { value: "names", label: "Names" }, { value: "codes", label: "Codes" }, { value: "own", label: "Yours" }], state.list,
        (v) => { state.list = v; state.at = START[v]; draw(); })),
      control("Order", seg([{ value: "sorted", label: "Sorted" }, { value: "mixed", label: "Mixed up" }], state.order, (v) => { state.order = v; draw(); })),
      control("Show", seg([{ value: "whole", label: "Whole entries" }, { value: "file", label: "The file" }], state.view, (v) => { state.view = v; draw(); }))),
    own, limits, stage, build, words,
    readout, verdict);
  draw();
}
