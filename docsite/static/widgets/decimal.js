// Can a float be stored as a whole number? The reader types a number and sees its 64 bits, all 55 ways that barrow knows to
// make a whole number of it and to come back, and whether the number that comes back has the same 64 bits.
//
// `attempt` is dec_encode_one() of src/kernels/_decimal.c. JavaScript numbers are the same doubles, with the same rounding,
// so every step gives the same bits. What the figure leaves out: barrow picks the two best ways for a whole column chunk
// from a sample, by the bytes they take, and each block uses one of them. Here one number gets the way with the smallest
// whole number, and the first of these in the order of dec_list_cands().
//
// Attributes:
//   data-value  the number that the figure opens with (default 19.99)

import { h, stat, fmtN } from "./util.js";

const MAX_SCALE = 18;
const SWEET = 6755399441055744;         // 2^52 + 2^51: adding it rounds to the nearest whole number
const SWEET_EXPONENT = 0x433n;          // the exponent of the sum, as long as the whole number is within 51 bits
const DIV = "div", MUL = "mul", INT = "int";
const WAYS = [
  { mode: DIV, sign: "÷ 10", up: "s" },
  { mode: MUL, sign: "× 10", up: "−s" },
  { mode: INT, sign: "× 10", up: "s" },
];
const PLAIN_POWER = 6;                  // up to a million a power is written out, and above it as 10 with an exponent
const POWERS = Array.from({ length: MAX_SCALE + 1 }, (_, s) => Number(`1e${s}`));
const INVERSES = Array.from({ length: MAX_SCALE + 1 }, (_, s) => Number(`1e-${s}`));
const PRESETS = ["19.99", "0.1", "0.333333", "1/3", "0.1 + 0.2", "1500", "−0.0"];

export const css = `
.dcm-input { font: inherit; font-family: var(--mono); font-size: .95rem; width: 13rem; max-width: 100%; padding: .4rem .6rem; border-radius: 8px; border: 1px solid var(--rule-strong); background: var(--bg-raised); color: var(--ink); }
.dcm-input[aria-invalid="true"] { border-color: var(--bad); background: var(--bad-soft); }
.dcm-presets { display: flex; flex-wrap: wrap; gap: .4rem; }
.dcm-presets .w-btn { font-family: var(--mono); font-size: .78rem; padding: .32rem .6rem; }
.w p.dcm-h { font-size: .84rem; font-weight: 650; margin: 1.3rem 0 .55rem; line-height: 1.4; }
.dcm-h span { font-weight: 400; color: var(--muted); }
.dcm-bits { display: grid; grid-template-columns: repeat(64, minmax(0, 1fr)); font-family: var(--mono); font-size: .72rem; text-align: center; line-height: 1.55rem; row-gap: 4px; }
.dcm-bits i { font-style: normal; background: var(--e-decimal-soft); }
.dcm-bits i.sign { background: var(--e-scale-soft); }
.dcm-bits i.exponent { background: var(--e-raw-soft); }
.dcm-bits i.differs { background: var(--hot); color: var(--bg-raised); font-weight: 700; }
.dcm-name { font-size: .78rem; color: var(--muted); margin: .5rem 0 .25rem; }
.dcm-name b { color: var(--ink); font-family: var(--mono); font-weight: 650; } .dcm-name b.bad { color: var(--bad); font-family: inherit; }
.dcm-ways { display: grid; grid-template-columns: max-content repeat(19, minmax(0, 1fr)); gap: 3px; align-items: center; font-size: .78rem; }
.dcm sup { font-size: .7rem; line-height: 0; }
.dcm-ways .lab { padding-right: .8rem; white-space: nowrap; }
.dcm-ways .num { text-align: center; color: var(--muted); font-size: .7rem; font-variant-numeric: tabular-nums; }
.dcm-ways button { font: inherit; font-size: .74rem; line-height: 1; height: 1.5rem; padding: 0; border-radius: 4px; border: 1px solid var(--rule); background: transparent; color: var(--muted); cursor: pointer; min-width: 0; }
.dcm-ways button:hover { border-color: var(--hot); }
.dcm-ways button.works { background: var(--good-soft); border-color: var(--good); color: var(--good); font-weight: 700; }
.dcm-ways button[aria-pressed="true"] { box-shadow: 0 0 0 2px var(--ink); }
.dcm-path { display: grid; grid-template-columns: repeat(auto-fit, minmax(11rem, 1fr)); gap: .5rem; counter-reset: dcm; }
.dcm-path > div { border: 1px solid var(--rule-strong); border-radius: 8px; padding: .5rem .7rem; font-size: .76rem; color: var(--muted); }
.dcm-path b { display: block; color: var(--ink); font-family: var(--mono); font-size: .88rem; font-weight: 650; overflow-wrap: anywhere; line-height: 1.35; margin-top: .15rem; }
@media (max-width: 40rem) {
  .dcm-bits { grid-template-columns: repeat(32, minmax(0, 1fr)); font-size: .7rem; }
  .dcm-ways { grid-template-columns: repeat(19, minmax(0, 1fr)); gap: 2px; }
  .dcm-ways .lab { grid-column: 1 / -1; padding-top: .3rem; } .dcm-ways .lab.empty { display: none; }
  .dcm-path { grid-template-columns: 1fr 1fr; }
}
`;

const view = new DataView(new ArrayBuffer(8));
export function bitsOf(x) {
  view.setFloat64(0, x);
  return view.getBigUint64(0);
}

const comeBack = (q, mode, scale) => (mode === DIV ? q / POWERS[scale] : mode === MUL ? q * INVERSES[scale] : scale === 0 ? q : q * POWERS[scale]);

// One way: { scaled, q, back, fits, works }. `fits` says that the whole number is within its 51 bits and a sign.
export function attempt(x, mode, scale) {
  const scaled = mode === INT ? (scale === 0 ? x : x / POWERS[scale]) : x * POWERS[scale];
  const sum = scaled + SWEET, fits = bitsOf(sum) >> 52n === SWEET_EXPONENT;
  const q = sum - SWEET, back = comeBack(q, mode, scale);
  return { mode, scale, scaled, q, back, fits, works: fits && bitsOf(back) === bitsOf(x) };
}

// All ways in the order of dec_list_cands(). Scale 0 is the same for all three, and barrow counts it once, as INT.
export function allWays(x) {
  const scales = (from) => Array.from({ length: MAX_SCALE + 1 - from }, (_, i) => from + i);
  return [...scales(0).map((s) => attempt(x, INT, s)), ...scales(1).map((s) => attempt(x, DIV, s)), ...scales(1).map((s) => attempt(x, MUL, s))];
}

// The way that works and has the smallest whole number.
const smallest = (ways) => ways.filter((w) => w.works).reduce((a, b) => (a && Math.abs(a.q) <= Math.abs(b.q) ? a : b), undefined);

// "19.99", "1/3" or "0.1 + 0.2" as a number, or null.
function parse(typed) {
  const clean = typed.replace(/[−–]/g, "-").replace(/[×*]/g, "*").replace(/[\s,_]/g, "");
  if (/^nan$/i.test(clean)) return NaN;
  if (/^-?inf(inity)?$/i.test(clean)) return clean.startsWith("-") ? -Infinity : Infinity;
  const number = "(-?(?:\\d+\\.?\\d*|\\.\\d+)(?:e[+-]?\\d+)?)", match = clean.match(new RegExp(`^${number}(?:([*/+])${number})?$`, "i"));
  if (!match) return null;
  const a = Number(match[1]), b = Number(match[3]);
  return match[2] === "/" ? a / b : match[2] === "*" ? a * b : match[2] === "+" ? a + b : a;
}

const show = (x) => (Object.is(x, -0) ? "−0.0" : Number.isFinite(x) && Math.abs(x) < 1e21 && Number.isInteger(x) ? fmtN(x).replace("-", "−") : String(x).replace("-", "−"));
// 100, or 10 with a small 15. For `mode` MUL it is 0.01, or 10 with a small −15.
const power = (mode, scale) => (scale <= PLAIN_POWER ? [show(mode === MUL ? INVERSES[scale] : POWERS[scale])] : ["10", h("sup", {}, `${mode === MUL ? "−" : ""}${scale}`)]);
const bitLength = (q) => (q === 0 ? 0 : BigInt(Math.abs(q)).toString(2).length);

export default async function mount(el) {
  const state = { x: parse(el.dataset.value || PRESETS[0]), chosen: null };
  const input = h("input", {
    class: "dcm-input", type: "text", autocomplete: "off", spellcheck: "false", value: el.dataset.value || PRESETS[0], "aria-label": "A number",
    oninput: () => {
      const x = parse(input.value);
      input.setAttribute("aria-invalid", x === null ? "true" : "false");
      if (x !== null) take(x);
      else typedName.replaceChildren(h("b", { class: "bad" }, "This is not a number."), " The figure still shows ", h("b", {}, show(state.x)), ". Try 12.5, 1/3, 0.1 + 0.2 or 1e6.");
    },
  });
  const typedBits = h("div", { class: "dcm-bits", "aria-hidden": "true" }), backBits = h("div", { class: "dcm-bits", "aria-hidden": "true" });
  const typedName = h("div", { class: "dcm-name", "aria-live": "polite" }), backName = h("div", { class: "dcm-name" });
  const ways = h("div", { class: "dcm-ways" }), path = h("div", { class: "dcm-path" }), pathHeading = h("p", { class: "dcm-h" });
  const verdict = h("p", { class: "w-verdict", "aria-live": "polite" });
  const count = stat("of 55 ways give all 64 bits back"), whole = stat("the whole number"), size = stat("bits for it alone, of 64", "hot");

  const key = (w) => `${w.scale === 0 ? INT : w.mode}${w.scale}`;

  function take(x) {
    state.x = x;
    const all = allWays(x);
    // Without a way that works, show the attempt with the most digits that still fits, or scale 0.
    state.chosen = smallest(all) ?? all.filter((w) => w.mode === DIV && w.fits).at(-1) ?? all[0];
    render();
  }

  function drawBits(box, x, against) {
    const bits = bitsOf(x).toString(2).padStart(64, "0"), other = bitsOf(against).toString(2).padStart(64, "0");
    box.replaceChildren(...[...bits].map((b, i) => h("i", { class: b !== other[i] ? "differs" : i === 0 ? "sign" : i < 12 ? "exponent" : "" }, b)));
    return [...bits].filter((b, i) => b !== other[i]).length;
  }

  function render() {
    const { x, chosen } = state, all = allWays(x), working = all.filter((w) => w.works), best = smallest(all);
    drawBits(typedBits, x, x);
    typedName.replaceChildren("The number ", h("b", {}, show(x)));
    const differing = chosen.fits ? drawBits(backBits, chosen.back, x) : 0;
    backBits.style.display = chosen.fits ? "" : "none";
    backName.replaceChildren(...(chosen.fits ? ["What comes back: ", h("b", {}, show(chosen.back)), differing ? `. ${differing} bit${differing === 1 ? " is" : "s are"} different.` : ". All 64 bits are the same."]
      : [Number.isNaN(x) ? "Nothing comes back: NaN has no whole number." : "Nothing comes back: the whole number would not fit."]));

    const focused = ways.contains(document.activeElement) ? document.activeElement.dataset.way : null;
    ways.replaceChildren(h("span", { class: "lab empty" }), ...POWERS.map((_, s) => h("span", { class: "num" }, s)));
    for (const { mode, sign, up } of WAYS) {
      ways.append(h("span", { class: "lab" }, `whole number ${sign}`, h("sup", {}, up)));
      for (let s = 0; s <= MAX_SCALE; s++) {
        if (s === 0 && mode !== DIV) { ways.append(h("span", {})); continue; }
        const w = attempt(x, s === 0 ? INT : mode, s);
        ways.append(h("button", {
          type: "button", class: w.works ? "works" : "", "data-way": key(w), "aria-pressed": key(w) === key(chosen) ? "true" : "false",
          "aria-label": `whole number ${sign} to the power of ${mode === MUL ? -s : s}: ${w.works ? "works" : w.fits ? "other bits" : "no whole number that fits"}`,
          onclick: () => { state.chosen = w; render(); },
        }, w.works ? "✓" : w.fits ? "×" : "–"));
      }
    }
    if (focused) ways.querySelector(`[data-way="${focused}"]`)?.focus();

    const { mode, scale } = chosen, back = (w) => (w.scale === 0 ? [] : [w.mode === DIV ? "÷ " : "× ", ...power(w.mode, w.scale)]);
    const box = (label, value) => h("div", {}, label, h("b", {}, value));
    pathHeading.replaceChildren("The way that is marked", h("span", {}, `, with s = ${scale}, step by step.`));
    path.replaceChildren(
      box(scale === 0 ? "1. Take the number" : ["1. ", mode === INT ? "Divide by " : "Multiply by ", ...power(DIV, scale)], show(chosen.scaled)),
      box("2. Round to a whole number", chosen.fits ? show(chosen.q) : Number.isNaN(x) ? "there is none" : "too large"),
      box(["3. Come back", scale ? ": " : "", ...back(chosen)], chosen.fits ? show(chosen.back) : "–"),
      box("4. Compare all 64 bits", chosen.works ? "the same" : chosen.fits ? `${differing} different` : "–"));

    verdict.className = `w-verdict ${best ? "good" : "bad"}`;
    verdict.replaceChildren(...(best ? [`Stored as the whole number ${show(best.q)}, with scale ${best.scale}`, best.scale ? `: ${show(best.q)} ` : "", ...back(best), "."]
      : ["No scale works, so it is an exception: its position and its 64 bits go to a list, 10 bytes in all."]));
    count.set(String(working.length));
    whole.set(best ? show(best.q) : "none");
    size.set(best ? String(bitLength(best.q)) : "64");
  }

  el.classList.add("dcm");
  el.append(
    h("div", { class: "w-controls" }, h("label", { class: "w-range" }, h("span", { class: "w-label" }, "Number"), input),
      h("div", { class: "dcm-presets" }, PRESETS.map((p) => h("button", { type: "button", class: "w-btn", onclick: () => { input.value = p; input.setAttribute("aria-invalid", "false"); take(parse(p)); } }, p)))),
    typedName, typedBits, backName, backBits,
    h("div", { class: "w-legend" },
      h("span", {}, h("i", { style: "background:var(--e-scale-soft);border:1px solid var(--rule-strong)" }), "sign, 1 bit"),
      h("span", {}, h("i", { style: "background:var(--e-raw-soft);border:1px solid var(--rule-strong)" }), "exponent, 11 bits"),
      h("span", {}, h("i", { style: "background:var(--e-decimal-soft);border:1px solid var(--rule-strong)" }), "fraction, 52 bits"),
      h("span", {}, h("i", { class: "hot" }), "a bit that came back wrong")),
    verdict,
    h("p", { class: "dcm-h" }, "All 55 ways", h("span", {}, ", by the scale s from 0 to 18. ✓ gives the same bits back, × gives other bits, – means that the whole number is too large, or that there is none. Click one to see it.")),
    ways, pathHeading, path,
    h("div", { class: "w-readout" }, whole, size, count));
  take(state.x);
}
