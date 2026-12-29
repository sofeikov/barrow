// One block of numbers, packed: subtract the minimum or take differences, give every number the same few bits, and keep
// the few numbers that need more on a list of patches.
//
// `choose` is src/kernels/_bitpacked.c in JavaScript: the same bounds, the same search for a window, the same rules for
// patches and for differences, with numbers modulo 2^64. With the sizes of REAL it gives the form that barrow writes for a
// block of 1,024 values. The figure has 16 values, so it uses SMALL: a group is 16 values and not 256, and a block of any
// length may have patches. The bits are drawn number after number, with the highest bit first, as one writes a number.
// barrow stores the lowest bit first, and spreads the 256 values of a group over lanes (src/kernels/_bp256.h).
//
// Attributes:
//   data-preset   "small", "outlier" (default), "times", "gap" or "equal": the numbers that the figure opens with
//   data-patches  "off" to open without patches

import { h, seg, stat, fmtN } from "./util.js";
import { hbars } from "./charts.js";

// ---- the rules of the writer ----

export const REAL = { group: 256, least: 64 };      // values in a group, and in the shortest block that may have patches
const SMALL = { group: 16, least: 2 };
const FOR = "for", DELTA = "delta", AUTO = "auto";
const BLOCK = 1024;
const PATCH_BYTES = 10;             // a position and a value
const PATCH_SAVES_PART = 20;        // patches must save 1/20 of the block
const PATCH_MOST_PART = 8;          // and at most 1 value in 8 may be one
const PATCH_SAMPLE_STEP = 8;
const DELTA_SAVES_SORTED = 2;       // bits for each value, where the numbers never fall
const DELTA_SHRINKS_UNSORTED = 2;   // times smaller, where they do

const I64_MIN = -(1n << 63n), I64_MAX = (1n << 63n) - 1n;
const unsigned = (x) => BigInt.asUintN(64, x), signed = (x) => BigInt.asIntN(64, x);
const bitLength = (x) => (x === 0n ? 0 : x.toString(2).length);
const mask = (width) => (1n << BigInt(width)) - 1n;
const least = (values) => values.reduce((a, b) => (b < a ? b : a));
const most = (values) => values.reduce((a, b) => (b > a ? b : a));

const blockBytes = (count, width, rules) => Math.ceil(count / rules.group) * (rules.group / 8) * width;
const windowBytes = (count, width, patches, rules) => blockBytes(count, width, rules) + patches * PATCH_BYTES;
const outside = (values, base, room) => values.filter((v) => unsigned(v - base) > room || v < base).length;

function medianOfNine(v) {
  const part = Math.floor(v.length / 9);
  return Array.from({ length: 9 }, (_, k) => v[k * part + ((k * 37) % part)]).sort((a, b) => (a < b ? -1 : a > b ? 1 : 0))[4];
}

// patched_window() of _bitpacked.c: the best range of values to keep in the fields, or `clean` when patches do not pay.
function patchedWindow(v, count, min, max, clean, bytesAllowed, rules) {
  const n = v.length;
  if (n < Math.max(rules.least, 9) || clean.width < 2) return clean;
  const limit = Math.min(clean.bytes - Math.floor(clean.bytes / PATCH_SAVES_PART), bytesAllowed), allowed = Math.floor(n / PATCH_MOST_PART);
  const step = n < BLOCK - 1 ? 1 : PATCH_SAMPLE_STEP, pivot = medianOfNine(v);
  const seen = [new Array(65).fill(0), new Array(65).fill(0)];        // [below the pivot][bit length of the distance]
  for (let i = 0; i < n; i += step) seen[v[i] < pivot ? 1 : 0][bitLength(unsigned(v[i] < pivot ? pivot - v[i] : v[i] - pivot))]++;
  const lengths = (counts) => [...Array.from({ length: 64 }, (_, i) => 64 - i).filter((l) => counts[l] > 0), 0];
  const ups = lengths(seen[0]), downs = lengths(seen[1]);
  let best = limit + 1, down = 0, up = 0;
  for (let i = 0, cutUp = 0; i < ups.length && cutUp <= allowed; cutUp += seen[0][ups[i++]] * step) {
    for (let j = 0, cut = cutUp; j < downs.length && cut <= allowed; cut += seen[1][downs[j++]] * step) {
      const u = ups[i], d = downs[j], width = Math.max(u, d) + (u > 0 && d > 0 && Math.abs(u - d) < 2 ? 1 : 0);
      const bytes = windowBytes(count, Math.min(width, 64), cut, rules);
      if (bytes < best) { best = bytes; down = d; up = u; }
    }
  }
  if (best > limit) return clean;

  const lowRoom = unsigned(pivot - min), highRoom = unsigned(max - pivot);
  const lo = signed(pivot - (mask(down) < lowRoom ? mask(down) : lowRoom)), hi = signed(pivot + (mask(up) < highRoom ? mask(up) : highRoom));
  const inner = v.filter((x) => x >= lo && x <= hi), base = least(inner), width = bitLength(unsigned(most(inner) - base));
  let w = { base, width, patches: outside(v, base, mask(width)) };
  w.bytes = windowBytes(count, w.width, w.patches, rules);

  if (lo === min) {       // nothing is left out below, so the base is the minimum, and a smaller width may do better
    const seenAbove = new Array(65).fill(0);
    for (let i = 0; i < n; i += step) seenAbove[bitLength(unsigned(v[i] - min))]++;
    let cut = 0, fewest = w.bytes, pick = clean.width;
    for (let width = clean.width; width > 0; width--) {
      cut += seenAbove[width] * step;
      if (cut > allowed) break;
      const bytes = windowBytes(count, width - 1, cut, rules);
      if (bytes < fewest) { fewest = bytes; pick = width - 1; }
    }
    if (pick < clean.width) {
      const one = { base: min, width: pick, patches: outside(v, min, mask(pick)) };
      one.bytes = windowBytes(count, pick, one.patches, rules);
      if (one.bytes < w.bytes && one.patches <= allowed) w = one;
    }
  }
  return w.bytes <= limit && w.patches <= allowed ? w : clean;
}

// choose() of _bitpacked.c for an array of BigInt. `form` is "auto", "for" or "delta".
export function choose(x, { form = AUTO, patches = true, rules = REAL } = {}) {
  const count = x.length, min = least(x), max = most(x), falls = x.some((v, i) => i > 0 && v < x[i - 1]);
  const steps = x.slice(1).map((v, i) => signed(v - x[i])), dmin = steps.length ? least(steps) : 0n, dmax = steps.length ? most(steps) : 0n;
  const clean = (base, top) => {
    const width = bitLength(unsigned(top - base));
    return { base, width, patches: 0, bytes: blockBytes(count, width, rules) };
  };
  let plain = clean(min, max);
  if (patches && form !== DELTA) plain = patchedWindow(x, count, min, max, plain, Infinity, rules);
  if (form === FOR || (form === AUTO && plain.width === 0)) return { form: FOR, falls, ...plain };
  let allowed = Infinity;
  const margin = blockBytes(count, DELTA_SAVES_SORTED, rules);
  if (form === AUTO) allowed = falls ? Math.floor(plain.bytes / DELTA_SHRINKS_UNSORTED) : Math.max(0, plain.bytes - margin);
  let delta = clean(dmin, dmax);
  if (patches) delta = patchedWindow(steps, count, dmin, dmax, delta, allowed, rules);
  return delta.bytes > allowed ? { form: FOR, falls, ...plain } : { form: DELTA, falls, ...delta };
}

// bp_pack() of _bitpacked.c: the field of each value, and the patches as [position, offset]. The file has the offsets
// modulo 2^64. Here a value below the base has a negative one, as one would write it.
export function pack(x, block) {
  const list = [], room = mask(block.width);
  const offsets = x.map((v, i) => (block.form === FOR ? v - block.base : i === 0 ? 0n : signed(v - x[i - 1]) - block.base));
  const fields = offsets.map((r, i) => {
    if (r >= 0n && r <= room) return r;
    list.push([i, r]);
    return 0n;
  });
  return { offsets, fields, list };
}

// ---- the figure ----

const N = 16;
const SMALL_NUMBERS = [48, 47, 31, 24, 72, 16, 8, 44, 93, 25, 61, 88, 12, 77, 3, 59];
const TIMES = [1000, 1002, 998, 1001, 1003, 999, 1000, 997, 1002, 1001, 998, 1000, 1003, 999, 1001]     // from one reading to the next, in ms
  .reduce((all, step) => [...all, all[all.length - 1] + step], [3_600_000]);
const PRESETS = {
  small: { label: "Small numbers", values: SMALL_NUMBERS },
  outlier: { label: "One outlier", values: SMALL_NUMBERS.map((v, i) => (i === 9 ? 5_000_000 : v)) },
  times: { label: "Rising times", values: TIMES },
  gap: { label: "Times with a pause", values: TIMES.map((v, i) => (i < 9 ? v : v + 600_000)) },
  equal: { label: "All equal", values: new Array(N).fill(42) },
};
const PLAIN_BYTES = N * 8;
// Bits in one row of the strip, on wide and narrow figures. Whole bytes, so that a row starts with one.
const WIDE_ROW = 64, NARROW_ROW = 32, NARROW_PX = 620;

export const css = `
.w p.bpk-h { font-size: .84rem; font-weight: 650; margin: 1.3rem 0 .55rem; line-height: 1.4; }
.bpk-h span { font-weight: 400; color: var(--muted); }
.bpk-group { display: inline-flex; flex-wrap: wrap; align-items: center; gap: .4rem .6rem; }
.bpk-presets { display: flex; flex-wrap: wrap; gap: .4rem; }
.bpk-presets .w-btn { font-size: .8rem; padding: .32rem .65rem; }
.bpk-presets .w-btn[aria-pressed="true"] { background: var(--ink); color: var(--bg); border-color: var(--ink); }
.bpk-cards { display: grid; grid-template-columns: repeat(8, minmax(0, 1fr)); gap: 6px; }
.bpk-card { border: 1px solid var(--rule-strong); border-radius: 7px; overflow: hidden; background: var(--bg-raised); text-align: center; font-family: var(--mono); font-variant-numeric: tabular-nums; }
.bpk-card input { width: 100%; border: 0; border-bottom: 1px solid var(--rule); background: transparent; color: var(--ink); font: inherit; font-size: .78rem; text-align: center; padding: .38rem .1rem; border-radius: 0; }
.bpk-card input:focus { outline: 2px solid var(--hot); outline-offset: -2px; }
.bpk-card input[aria-invalid="true"] { background: var(--bad-soft); color: var(--bad); }
.bpk-step { font-size: .7rem; color: var(--muted); padding-top: .25rem; line-height: 1.3; overflow-wrap: anywhere; }
.bpk-off { font-size: .86rem; font-weight: 700; padding: .22rem .1rem .3rem; line-height: 1.35; overflow-wrap: anywhere; background: var(--e-bitpack-soft); }
.bpk-card:nth-child(even) .bpk-off { background: color-mix(in srgb, var(--e-bitpack) 34%, var(--bg-raised)); }
.bpk-card.patched .bpk-off { background: var(--hot-soft) !important; }
.bpk-card.on { border-color: var(--ink); box-shadow: 0 0 0 1px var(--ink); }
.bpk-strip { display: grid; row-gap: .3rem; }
.bpk-row { display: grid; }
.bpk-seg { display: grid; grid-auto-flow: column; grid-auto-columns: 1fr; position: relative; background: var(--e-bitpack-soft); font-family: var(--mono); font-size: .72rem; line-height: 1.5rem; height: 1.5rem; text-align: center; margin-top: 1.05rem; }
.bpk-seg.even { background: color-mix(in srgb, var(--e-bitpack) 34%, var(--bg-raised)); }
.bpk-seg.patched { background: var(--hot-soft); } .bpk-seg.patched b { font-family: var(--sans); letter-spacing: -.02em; }
.bpk-seg.on { box-shadow: 0 0 0 1.5px var(--ink); z-index: 1; }
.bpk-seg b { position: absolute; left: 0; right: 0; top: -1.1rem; font-size: .7rem; line-height: 1.1rem; font-weight: 600; color: var(--muted); white-space: nowrap; pointer-events: none; }
.bpk-seg.on b { color: var(--ink); }
.bpk-seg i { font-style: normal; }
.bpk-seg i.zero { color: var(--muted); }
.bpk-bytes { display: grid; font-size: .69rem; color: var(--muted); font-family: var(--sans); line-height: 1.1; }
.bpk-bytes span { border-left: 1px solid var(--rule-strong); padding: .12rem 0 0 .25rem; white-space: nowrap; overflow: hidden; }
.bpk-none { font-size: .84rem; color: var(--muted); padding: .55rem .8rem; border: 1px dashed var(--rule-strong); border-radius: 8px; }
.bpk-list { display: flex; flex-wrap: wrap; gap: .4rem; font-size: .8rem; }
.bpk-list > span { background: var(--hot-soft); border: 1px solid var(--hot); border-radius: 7px; padding: .22rem .6rem; font-variant-numeric: tabular-nums; }
.w p.bpk-say { font-size: .9rem; color: var(--ink); min-height: 4.2em; margin-top: 1.1rem; }
.bpk .hb-bar.bpk-now { background: var(--e-bitpack); }
.bpk .hb-bar.bpk-then { background: var(--c-other); }
@media (max-width: 40rem) {
  .bpk-cards { grid-template-columns: repeat(4, minmax(0, 1fr)); gap: 5px; }
  .bpk-card input { font-size: .7rem; } .bpk-off { font-size: .78rem; }
}
`;

const text = (x) => fmtN(x).replace("-", "−");
const plural = (n, one, many = `${one}s`) => `${text(n)} ${n === 1 || n === 1n ? one : many}`;

// "48" or "1,000" as a BigInt, or null when it is no whole number of 64 bits.
function parse(typed) {
  const clean = typed.replace(/[\s,_]/g, "").replace(/^[−–]/, "-");
  if (!/^-?\d+$/.test(clean)) return null;
  const x = BigInt(clean);
  return x < I64_MIN || x > I64_MAX ? null : x;
}

export default async function mount(el) {
  const first = PRESETS[el.dataset.preset] ? el.dataset.preset : "outlier";
  const state = { preset: first, values: PRESETS[first].values.map(BigInt), form: AUTO, patches: el.dataset.patches !== "off" };
  let narrow = el.clientWidth < NARROW_PX;

  // The cards stay, and only their content changes, so that typing keeps its place.
  const cards = Array.from({ length: N }, (_, i) => {
    const input = h("input", {
      type: "text", inputmode: "numeric", autocomplete: "off", spellcheck: "false", "aria-label": `Number ${i + 1}`,
      oninput: () => {
        const x = parse(input.value);
        input.setAttribute("aria-invalid", x === null ? "true" : "false");
        if (x === null) { say.replaceChildren(h("b", {}, "This is not a whole number of 64 bits."), " The rest of the figure still shows the last number that was one."); return; }
        state.values[i] = x;
        state.preset = null;
        render();
      },
      onblur: () => {
        input.value = text(state.values[i]);
        if (input.getAttribute("aria-invalid") !== "true") return;
        input.setAttribute("aria-invalid", "false");
        render();                                                 // brings the paragraph back
      },
    });
    const step = h("div", { class: "bpk-step" }), off = h("div", { class: "bpk-off" });
    const box = h("div", { class: "bpk-card" }, input, step, off);
    box.addEventListener("pointerenter", () => light(i));
    box.addEventListener("pointerleave", () => light(-1));
    input.addEventListener("focus", () => light(i));
    return { box, input, step, off };
  });

  function light(i) {
    cards.forEach((c, k) => c.box.classList.toggle("on", k === i));
    for (const part of strip.querySelectorAll(".bpk-seg")) part.classList.toggle("on", Number(part.dataset.i) === i);
  }

  const heading = h("p", { class: "bpk-h" }), stripHeading = h("p", { class: "bpk-h" });
  const strip = h("div", { class: "bpk-strip" });
  const listBox = h("div", {});
  const say = h("p", { class: "w-note bpk-say", "aria-live": "polite" });
  const chart = h("div", {});
  const width = stat("bits for each number", "hot"), bytes = stat("bytes for the bits"), extra = stat("bytes for patches"), factor = stat("of 8 bytes for each number");

  // The bits of all fields in rows of whole bytes. A field that crosses the end of a row continues in the next one.
  function drawStrip(block, fields, patched) {
    strip.replaceChildren();
    if (block.width === 0) {
      strip.append(h("div", { class: "bpk-none" }, `No bits at all. ${block.form === FOR ? "The minimum" : "The first number, the step"} and the width 0 say everything${patched.size ? ", except for the patches" : ""}.`));
      return;
    }
    const bits = fields.map((f) => f.toString(2).padStart(block.width, "0")).join("");
    const perRow = narrow ? NARROW_ROW : WIDE_ROW, total = bits.length;
    for (let from = 0; from < total; from += perRow) {
      const to = Math.min(from + perRow, total), row = h("div", { class: "bpk-row", style: `grid-template-columns:repeat(${perRow},minmax(0,1fr))`, "aria-hidden": "true" });
      for (let at = from; at < to;) {
        const i = Math.floor(at / block.width), start = i * block.width, end = Math.min(start + block.width, to);
        // The number is written above the longest part of its field.
        const parts = [];
        for (let a = start; a < start + block.width;) { const b = Math.min((Math.floor(a / perRow) + 1) * perRow, start + block.width); parts.push([a, b - a]); a = b; }
        const longest = parts.reduce((x, y) => (y[1] > x[1] ? y : x))[0];
        const lead = block.width - (fields[i] === 0n ? 1 : bitLength(fields[i]));       // zeros in front of the number
        const part = h("div", { class: `bpk-seg ${i % 2 ? "even" : ""} ${patched.has(i) ? "patched" : ""}`, "data-i": i, style: `grid-column:span ${end - at}` },
          at === longest ? h("b", {}, patched.has(i) ? "patch" : text(fields[i])) : null,
          [...bits.slice(at, end)].map((b, k) => h("i", { class: at + k - start < lead ? "zero" : "" }, b)));
        part.addEventListener("pointerenter", () => light(i));
        part.addEventListener("pointerleave", () => light(-1));
        row.append(part);
        at = end;
      }
      const ruler = h("div", { class: "bpk-bytes", style: `grid-template-columns:repeat(${perRow / 8},minmax(0,1fr))`, "aria-hidden": "true" },
        Array.from({ length: Math.ceil((to - from) / 8) }, (_, k) => h("span", {}, `byte ${from / 8 + k + 1}`)));
      strip.append(h("div", {}, row, ruler));
    }
  }

  // What the four forms take, with the one that is shown marked.
  function drawChart(block) {
    const now = (form, patches) => block.form === form && (block.patches > 0) === patches;
    const bar = (value, on) => [{ value, tone: on ? "bpk-now" : "bpk-then", text: plural(value, "byte") }];
    const rows = [{ label: "8 bytes for each number", values: bar(PLAIN_BYTES, false) }];
    for (const [form, label] of [[FOR, "Minus the minimum (FOR)"], [DELTA, "Differences (DELTA)"]]) {
      const clean = choose(state.values, { form, patches: false, rules: SMALL }), best = choose(state.values, { form, rules: SMALL });
      rows.push({ label, values: bar(clean.bytes, now(form, false)), sub: now(form, false) ? "shown above" : "" });
      if (best.patches) rows.push({ label: `${form === FOR ? "FOR" : "DELTA"} with patches`, values: bar(best.bytes, now(form, true)), sub: now(form, true) ? "shown above" : "" });
    }
    chart.replaceChildren(hbars({ rows, ticks: [0, 32, 64, 96, 128], label: "Bytes for the 16 numbers in each form" }));
  }

  // One paragraph that says what the block looks like and why.
  function describe(block, packed) {
    const { offsets, list } = packed, kept = offsets.filter((_, i) => !list.some(([at]) => at === i)), top = most(kept);
    const b = (x) => h("b", {}, text(x)), out = [];
    const total = blockBytes(N, block.width, SMALL);
    if (block.width === 0 && !list.length) {
      out.push(block.form === FOR ? "All numbers are equal. Every offset is 0, and a 0 needs no bits. " : "All differences are equal. What is left of each is 0, and a 0 needs no bits. ",
        block.form === FOR ? "The minimum is stored once, in the header of the block. " : "The first number and the step are stored once, in the header of the block. ");
    } else if (block.form === FOR) {
      out.push("The ", list.length ? "base is " : "smallest number is ", b(block.base), ". The largest offset ", list.length ? "that stays is " : "is ", b(top), ", and it needs ", b(block.width),
        ` bit${block.width === 1 ? "" : "s"}. So every number gets ${plural(block.width, "bit")}: 16 × ${block.width} bits are ${plural(total, "byte")}. `);
    } else {
      out.push("The first number, ", b(state.values[0]), ", is stored as it is. The smallest difference is ", b(block.base), ", the step. What each difference has above the step is at most ", b(top),
        `, and that needs ${plural(block.width, "bit")}: 16 × ${block.width} bits are ${plural(total, "byte")}. `);
    }
    if (list.length) {
      const [at, r] = list[0], one = list.length === 1;
      out.push(one ? h("span", {}, "Number ", b(at + 1), ` does not fit: its ${block.form === FOR ? "offset is" : "difference minus the step is"} `, b(r), ". ") : h("span", {}, b(list.length), " numbers do not fit. "),
        `${one ? "Its field is" : "Their fields are"} 0, and ${one ? "its" : "each"} position and exact offset go to the list of patches, 10 bytes for ${one ? "it" : "each"}. `);
      if (block.form === DELTA) out.push("Adding up the differences then puts this and all later numbers right. ");
    } else if (!state.patches) {
      const better = choose(state.values, { form: state.form, rules: SMALL });
      if (better.patches && better.form === block.form) out.push(h("b", {}, `${N - better.patches} of the 16 numbers would fit into ${plural(better.width, "bit")}. `), "Switch the patches on. ");
      else if (better.patches && better.bytes < block.bytes) out.push(`With patches, ${better.form.toUpperCase()} would take ${better.bytes} bytes. Switch them on. `);
    }
    if (state.form === AUTO) {
      const other = choose(state.values, { form: block.form === FOR ? DELTA : FOR, patches: state.patches, rules: SMALL });
      if (block.form === DELTA) out.push(block.falls ? `The numbers fall somewhere, so differences had to take at most half of the ${other.bytes} bytes of FOR, and they do.`
        : `The numbers never fall, so differences only had to save 2 bits for each number. FOR would take ${other.bytes} bytes.`);
      else if (other.bytes < block.bytes) {
        const enough = block.falls ? Math.floor(block.bytes / DELTA_SHRINKS_UNSORTED) : block.bytes - blockBytes(N, DELTA_SAVES_SORTED, SMALL);
        out.push(`Differences would take ${other.bytes} bytes. ` + (block.width === 0 ? "But with 0 bits for each number the writer does not try them."
          : other.bytes <= enough ? "But the writer estimates their size before it packs, and here its estimate was too high."
            : block.falls ? "But the numbers fall somewhere, and then the writer wants half the size, because differences must be added up before they can be compared."
              : "That is not 2 bits less for each number, so the writer keeps the form that is quicker to read."));
      }
    }
    say.replaceChildren(...out.map((x) => (typeof x === "string" ? document.createTextNode(x) : x)));
  }

  function render() {
    const block = choose(state.values, { form: state.form, patches: state.patches, rules: SMALL });
    const packed = pack(state.values, block), patched = new Set(packed.list.map(([at]) => at));
    cards.forEach((c, i) => {
      if (document.activeElement !== c.input) c.input.value = text(state.values[i]);
      c.input.title = text(state.values[i]);                      // a card has no room for 19 digits
      const difference = i ? signed(state.values[i] - state.values[i - 1]) : null;
      c.step.textContent = block.form === FOR ? "" : i ? `${difference >= 0n ? "+" : ""}${text(difference)}` : "first";
      c.step.style.display = block.form === FOR ? "none" : "";
      c.off.textContent = patched.has(i) ? "patch" : text(packed.offsets[i]);
      c.box.classList.toggle("patched", patched.has(i));
    });
    heading.replaceChildren("The numbers", h("span", {}, block.form === FOR
      ? `. Below each: the number minus ${text(block.base)}. Click a number to change it.`
      : `. Below each: the step from the number before, and that step minus ${text(block.base)}. Click a number to change it.`));
    stripHeading.replaceChildren("What is stored", h("span", {}, block.width ? `: ${plural(block.width, "bit")} for each number, one after the other, across the borders of bytes.` : "."));
    drawStrip(block, packed.fields, patched);
    listBox.replaceChildren(...(packed.list.length ? [h("p", { class: "bpk-h" }, "Patches", h("span", {}, ": the numbers that did not fit, by position.")),
      h("div", { class: "bpk-list" }, packed.list.map(([at, r]) => h("span", {}, "position ", h("b", {}, at + 1), ", offset ", h("b", {}, text(r)))))] : []));
    describe(block, packed);
    drawChart(block);
    width.set(String(block.width));
    bytes.set(String(blockBytes(N, block.width, SMALL)));
    extra.set(String(block.patches * PATCH_BYTES));
    factor.set(`${Math.round((block.bytes / PLAIN_BYTES) * 100)}%`);
    for (const b of presets.children) b.setAttribute("aria-pressed", b.dataset.preset === state.preset ? "true" : "false");
  }

  const presets = h("div", { class: "bpk-presets", role: "group", "aria-label": "Numbers to start from" }, Object.entries(PRESETS).map(([name, p]) => h("button", {
    type: "button", class: "w-btn", "data-preset": name,
    onclick: () => { state.preset = name; state.values = p.values.map(BigInt); render(); },
  }, p.label)));
  const group = (label, control) => h("span", { class: "bpk-group" }, h("span", { class: "w-label" }, label), control);
  el.classList.add("bpk");
  el.append(
    h("div", { class: "w-controls" }, presets),
    h("div", { class: "w-controls" },
      group("Form", seg([{ value: AUTO, label: "Writer's choice" }, { value: FOR, label: "FOR" }, { value: DELTA, label: "DELTA" }], state.form, (v) => { state.form = v; render(); })),
      group("Patches", seg([{ value: "off", label: "Off" }, { value: "on", label: "Allowed" }], state.patches ? "on" : "off", (v) => { state.patches = v === "on"; render(); }))),
    heading, h("div", { class: "bpk-cards" }, cards.map((c) => c.box)),
    stripHeading, strip, listBox, say,
    h("div", { class: "w-readout" }, width, bytes, extra, factor),
    h("p", { class: "bpk-h" }, "Every form of these numbers", h("span", {}, ", in bytes.")), chart);
  render();
  new ResizeObserver(() => {
    if (narrow === el.clientWidth < NARROW_PX) return;
    narrow = !narrow;
    render();
  }).observe(el);
}
