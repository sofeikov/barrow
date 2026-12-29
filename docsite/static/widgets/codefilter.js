// A condition on text becomes a condition on small codes.
//
// A column of 48 rows is stored as a sorted dictionary of 8 words and a code of 3 bits for each row. The reader chooses a
// condition. Step 1 finds the codes in the dictionary: by binary search for =, >= and "starts with", and by a test of each
// word for "contains". Step 2 is the question that is left, a range of codes or a few ranges. Step 3 compares the packed
// codes and gives one bit for each row. The words of the rows are never looked at.
//
// The model follows mask_dict() in src/node_str.c: the same binary search, >= as "not below", and codes that are not read
// when no word or every word matches. `compared` counts the comparisons of text: those of the searches, and for = one
// more that tests whether the word at that place is the right one. It leaves out the bounds of blocks. In a file, "contains" is one search over the
// joined text of many words, and more than 16 codes that match are looked up in a table.
//
// Attributes:
//   data-op="="   the condition at the start: "=", ">=", "prefix" or "contains"
//   data-text     the text of the condition at the start

import { h, button, rng, seg, stat } from "./util.js";

const WORDS = ["Airport", "Astoria", "Bronx", "Brooklyn", "Chelsea", "Harlem", "Midtown", "SoHo"];
const WEIGHTS = [3, 5, 4, 8, 6, 5, 11, 6];
const BITS = 3, ROWS = 48;
const OPS = {
  "=": { label: "=", words: "=", try: ["Chelsea", "Midtown", "Queens"] },
  ">=": { label: ">=", words: ">=", try: ["C", "Harlem", "Z"] },
  prefix: { label: "starts with", words: "starts with", try: ["Br", "A", "M"] },
  contains: { label: "contains", words: "contains", try: ["o", "s", "or", "York"] },
};

export const css = `
.cf-text { font: inherit; font-family: var(--mono); font-size: .86rem; width: 8.5rem; padding: .34rem .6rem; border-radius: 8px; border: 1px solid var(--rule-strong); background: var(--bg-raised); color: var(--ink); }
.cf-try { display: inline-flex; flex-wrap: wrap; gap: .35rem; align-items: center; }
.cf-try .w-btn { font-family: var(--mono); font-size: .78rem; padding: .22rem .55rem; font-weight: 500; }
.cf-steps { display: grid; grid-template-columns: 14.5rem minmax(0, 1fr); gap: 1.2rem 1.8rem; }
.cf-title { font-size: .8rem; font-weight: 650; margin: 0 0 .5rem !important; } .cf-title span { color: var(--hot); margin-right: .35rem; } .cf-title b { font-weight: inherit; }
.cf-dict { display: grid; gap: 2px; }
.cf-word { display: grid; grid-template-columns: 1.7rem 1fr auto; align-items: center; gap: .5rem; padding: .2rem .5rem .2rem .3rem; border-radius: 6px; border: 1px solid transparent; font-size: .84rem; }
.cf-word i { font-style: normal; font-family: var(--mono); font-size: .78rem; text-align: center; background: var(--e-dict-soft); border-radius: 4px; padding: .1rem 0; }
.cf-word em { font-style: normal; font-size: .7rem; color: var(--muted); }
.cf-word.hit { background: var(--hot-soft); border-color: var(--hot); font-weight: 650; }
.cf-question { font-family: var(--mono); font-size: 1.05rem; font-weight: 650; padding: .55rem .8rem; border-radius: 8px; background: var(--hot-soft); border: 1px solid var(--hot); display: inline-block; max-width: 100%; overflow-wrap: anywhere; }
.cf-how { font-size: .82rem; color: var(--muted); margin: .5rem 0 0 !important; min-height: 2.9em; }
.cf-show { margin-top: .7rem; }
.cf-rows { display: grid; grid-template-columns: repeat(16, minmax(0, 1fr)); gap: .5rem 3px; margin-top: .2rem; }
.cf-row { display: grid; gap: 2px; text-align: center; font-family: var(--mono); font-size: .76rem; font-variant-numeric: tabular-nums; }
.cf-row span { border: 1px solid var(--rule-strong); border-radius: 4px; padding: .12rem 0; transition: background .18s; }
.cf-row b { font-weight: 500; border-radius: 4px; padding: .06rem 0; color: var(--muted); background: var(--panel); }
.cf-row.pass span { background: var(--hot-soft); border-color: var(--hot); } .cf-row.pass b { background: var(--ink); color: var(--bg); font-weight: 700; }
.cf-row.unread span { opacity: .4; border-style: dashed; }
.cf-packed { font-family: var(--mono); font-size: .76rem; line-height: 1.7; color: var(--muted); margin: .7rem 0 0 !important; overflow-wrap: anywhere; }
.cf-packed b { color: var(--hot); font-weight: 700; }
.cf-words { font-size: .8rem; color: var(--muted); line-height: 1.6; margin: .7rem 0 0 !important; } .cf-words b { color: var(--ink); }
.cf-title.cf-second { margin-top: 1.2rem !important; }
@media (max-width: 40rem) { .cf-steps { grid-template-columns: minmax(0, 1fr); } .cf-rows { grid-template-columns: repeat(12, minmax(0, 1fr)); } .cf-dict { grid-template-columns: repeat(2, minmax(0, 1fr)); } .cf-word { grid-template-columns: 1.35rem minmax(0, 1fr) auto; gap: .3rem; padding-right: .3rem; } .cf-word em { font-size: .69rem; font-weight: 400; } .cf-how { min-height: 5.8em; } }
`;

// dict_bound() of the C code: the first entry from `lo` on that is not below x, or with `after` the first above it. With
// `prefix`, entries that start with x count as equal to it. `seen` collects the entries that were compared.
function bound(x, lo, after, prefix, seen) {
  let n = WORDS.length - lo;
  while (n > 0) {
    const half = Math.floor(n / 2), word = WORDS[lo + half];
    seen.push(lo + half);
    const order = prefix && word.startsWith(x) ? 0 : word < x ? -1 : word > x ? 1 : 0;
    const below = after ? order <= 0 : order < 0;
    if (below) { lo += half + 1; n -= half + 1; } else n = half;
  }
  return lo;
}

// The codes that match, the words that were compared, how many comparisons that took, and how the codes were found.
function translate(op, x) {
  const seen = [], range = (lo, hi) => WORDS.map((_, c) => c).filter((c) => c >= lo && c < hi);
  if (x === "" && op !== "=") return { codes: range(0, 8), seen, compared: 0, how: op === ">=" ? "No text is below the empty one." : "Every text contains and starts with nothing." };
  if (op === "contains") {
    const codes = range(0, 8).filter((c) => WORDS[c].includes(x));
    return { codes, seen: range(0, 8), compared: 8, how: "The order of the words does not help here, so each word is tested once. " + (codes.length ? "Then the codes that match are collected." : "None contains the text.") };
  }
  const lo = bound(x, 0, false, false, seen);
  if (op === "=") {
    const found = lo < WORDS.length && WORDS[lo] === x;
    const behind = lo === WORDS.length;
    return { codes: found ? [lo] : [], seen, compared: seen.length + (behind ? 0 : 1), how: `A binary search finds the place of "${x}". ${found ? "The word is there, and its code is the answer." : `${behind ? "That is behind the last word" : "Another word is at that place"}, so no row can have it.`}` };
  }
  if (op === ">=") {
    return { codes: range(lo, 8), seen, compared: seen.length, how: "A binary search finds the first word that is not below the text. "
      + (lo === WORDS.length ? "There is none here: even the last word is below it." : lo === 0 ? "Here it is the first word, so all of them match." : "The dictionary is sorted, so all codes from there on match.") };
  }
  const codes = range(lo, bound(x, lo, true, true, seen));
  return { codes, seen, compared: seen.length, how: "Words with the same beginning are neighbours in a sorted list. Two binary searches find the first and the end. " + (codes.length ? "" : "Here both end at the same place, so no word starts like this.") };
}

// Codes that are neighbours are tested as one range.
function ranges(codes) {
  const out = [];
  for (const c of codes) if (out.length && out.at(-1)[1] === c - 1) out.at(-1)[1] = c; else out.push([c, c]);
  return out;
}

const question = (list) => list.map(([lo, hi]) => (lo === hi ? `code = ${lo}` : hi === WORDS.length - 1 ? `code >= ${lo}` : lo === 0 ? `code <= ${hi}` : `${lo} <= code <= ${hi}`)).join(" or ");

function column() {
  const random = rng(5), all = WEIGHTS.flatMap((n, c) => Array(n).fill(c));
  return Array.from({ length: ROWS }, () => all[Math.floor(random() * all.length)]);
}

export default async function mount(el) {
  const rows = column();
  const state = { op: el.dataset.op in OPS ? el.dataset.op : "prefix", text: el.dataset.text ?? "Br", words: false };
  const input = h("input", { class: "cf-text", type: "text", maxlength: 12, value: state.text, "aria-label": "Text of the condition", spellcheck: "false", autocomplete: "off", oninput: () => { state.text = input.value; draw(); } });
  const tries = h("span", { class: "cf-try" });
  const dict = h("div", { class: "cf-dict" }), ask = h("div"), cells = h("div", { class: "cf-rows" }), packed = h("p", { class: "cf-packed" }), plain = h("p", { class: "cf-words" });
  const third = h("b");
  const verdict = h("p", { class: "w-verdict hot", "aria-live": "polite" });
  const tested = stat(`comparisons of text, not ${ROWS}`, "hot"), read = stat("bytes of codes read"), passed = stat("rows pass"), decoded = stat("rows turned into words", "good");
  const show = button("Show the words of the rows", () => { state.words = !state.words; draw(); });

  // New buttons only for a new operator, or the keyboard would lose its place.
  const offer = () => tries.replaceChildren(h("span", { class: "w-label" }, "Try"), ...OPS[state.op].try.map((t) => button(t, () => { state.text = input.value = t; draw(); })));

  function draw() {
    const { op, text } = state, { codes, seen, compared, how } = translate(op, text), hit = new Set(codes);
    const none = codes.length === 0, every = codes.length === WORDS.length, skip = none || every;
    dict.replaceChildren(...WORDS.map((w, c) => h("div", { class: `cf-word ${hit.has(c) ? "hit" : ""}`.trim() }, h("i", {}, c), h("span", {}, w), h("em", {}, seen.includes(c) ? "compared" : ""))));
    const asked = none ? "no row passes" : every ? "every row passes" : question(ranges(codes));
    ask.replaceChildren(h("div", { class: "cf-question" }, asked), h("p", { class: "cf-how" }, how, skip ? " The codes of the rows are not even read." : ""));
    cells.replaceChildren(...rows.map((c, i) => h("div", { class: `cf-row ${hit.has(c) ? "pass" : ""} ${skip ? "unread" : ""}`.trim(), title: `row ${i}: code ${c}` }, h("span", {}, c), h("b", {}, hit.has(c) ? 1 : 0))));
    packed.replaceChildren("In the file, 3 bits each: ", ...rows.flatMap((c) => [h(hit.has(c) && !skip ? "b" : "span", {}, c.toString(2).padStart(BITS, "0")), " "]));
    plain.replaceChildren(...(state.words ? ["For you, not for barrow: ", ...rows.flatMap((c, i) => [i ? ", " : "", h(hit.has(c) ? "b" : "span", {}, WORDS[c])])] : []));
    show.textContent = state.words ? "Hide the words of the rows" : "Show the words of the rows";
    const n = rows.filter((c) => hit.has(c)).length;
    tested.set(String(compared)); read.set(skip ? "0" : String((ROWS * BITS) / 8)); passed.set(String(n)); decoded.set("0");
    verdict.textContent = `where place ${OPS[op].words} "${text}" ${skip ? `is answered by the dictionary alone: ${asked}` : `became ${asked}, and ${n} of ${ROWS} rows pass`}.`;
    third.textContent = skip ? "Nothing to compare: each bit is known" : `Compare the codes of the ${ROWS} rows. Below each: its bit in the answer`;
  }

  el.append(
    h("div", { class: "w-controls" }, h("span", { class: "w-label" }, "where place"),
      seg(Object.entries(OPS).map(([value, o]) => ({ value, label: o.label })), state.op, (op) => { state.op = op; state.text = input.value = OPS[op].try[0]; offer(); draw(); }), input, tries),
    h("div", { class: "cf-steps" },
      h("div", {}, h("p", { class: "cf-title" }, h("span", {}, "1"), "Ask the dictionary, once"), dict),
      h("div", {}, h("p", { class: "cf-title" }, h("span", {}, "2"), "The question that is left"), ask,
        h("p", { class: "cf-title cf-second" }, h("span", {}, "3"), third), cells, packed, h("div", { class: "cf-show" }, show), plain)),
    verdict, h("div", { class: "w-readout" }, tested, read, passed, decoded));
  offer();
  draw();
}
