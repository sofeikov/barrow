// The sum of floats depends on where it is cut into parts.
//
// Six fares, added from left to right with the doubles of the browser, which are the float64 of C and Python. A click
// between two numbers cuts the row there: each part gets a sum of its own, as when each part belongs to a thread, and
// then the sums are added from left to right. The digits that differ from those of the row without a cut are marked.
//
// No attributes.

import { h, button, rng } from "./util.js";

const FARES = [9.8, 9.3, 53.7, 0.3, 1.1, 36.4];
const START = [false, false, true, false, false];

export const css = `
.flt-title { font-size: .8rem; font-weight: 650; margin: 0 0 .5rem !important; } .flt-title span { font-weight: 400; color: var(--muted); }
.flt-row { display: flex; flex-wrap: wrap; align-items: center; row-gap: .5rem; }
.flt-num { font-family: var(--mono); font-size: .92rem; font-variant-numeric: tabular-nums; padding: .4rem .55rem; border: 1px solid var(--rule-strong); border-radius: 6px; background: var(--panel); }
.flt-cut { font: inherit; font-family: var(--mono); width: 1.9rem; height: 2.3rem; border: 0; background: transparent; color: var(--muted); cursor: pointer; border-radius: 5px; padding: 0; }
.flt-cut:hover { background: var(--hot-soft); color: var(--ink); }
.flt-cut.on { color: var(--ink); }
.flt-cut.on::before { content: ""; display: block; width: 3px; height: 2.3rem; margin: 0 auto; background: var(--hot); border-radius: 2px; }
.flt-sums { margin: 1rem 0 0; font-size: .88rem; display: grid; grid-template-columns: max-content minmax(0, 1fr); gap: .3rem 1rem; align-items: baseline; }
.flt-sums dt { color: var(--muted); font-size: .8rem; }
.flt-sums dd { margin: 0; font-family: var(--mono); overflow-wrap: anywhere; font-variant-numeric: tabular-nums; }
.flt-sums dd.total { font-size: 1.15rem; font-weight: 650; }
@media (max-width: 40rem) { .flt-sums { gap: .3rem .7rem; } .flt-sums dd.total { font-size: 1rem; } }
.flt-sums mark { background: var(--hot-soft); color: var(--ink); border-bottom: 2px solid var(--hot); }
`;

const add = (list) => list.reduce((a, b) => a + b, 0);
const parts = (list, cuts) => list.reduce((out, v, i) => { if (i > 0 && cuts[i - 1]) out.push([]); out.at(-1).push(v); return out; }, [[]]);
const total = (list, cuts) => add(parts(list, cuts).map(add));

export default async function mount(el) {
  const random = rng(4);
  const state = { list: [...FARES], cuts: [...START] };
  const row = h("div", { class: "flt-row", role: "group", "aria-label": "Six fares. The buttons between them cut the row into parts." });
  const sums = h("dl", { class: "flt-sums" }), words = h("p", { class: "w-note", "aria-live": "polite" });
  const exact = (FARES.reduce((a, b) => a + Math.round(b * 10), 0) / 10).toFixed(1);

  // The digits of `value`, with a mark on those from the first one that differs from `than`.
  function digits(value, than) {
    const a = String(value), b = String(than);
    let same = 0;
    while (same < a.length && a[same] === b[same]) same++;
    return a === b ? a : [a.slice(0, same), h("mark", {}, a.slice(same) || " (ends here)")];
  }

  function draw() {
    const focused = document.activeElement?.dataset?.cut;
    row.replaceChildren(...state.list.flatMap((v, i) => [h("span", { class: "flt-num" }, String(v)),
      i < state.list.length - 1 && h("button", { type: "button", class: `flt-cut ${state.cuts[i] ? "on" : ""}`.trim(), "data-cut": i, "aria-pressed": state.cuts[i] ? "true" : "false",
        "aria-label": `Cut between ${v} and ${state.list[i + 1]}`, onclick: () => { state.cuts[i] = !state.cuts[i]; draw(); } }, state.cuts[i] ? "" : "+")]).filter(Boolean));
    if (focused !== undefined) row.querySelector(`[data-cut="${focused}"]`)?.focus();

    const cut = parts(state.list, state.cuts), whole = add(state.list), result = total(state.list, state.cuts);
    // Every way to cut a row of six numbers, and what comes out.
    const ways = Array.from({ length: 2 ** (state.list.length - 1) }, (_, k) => total(state.list, state.list.slice(1).map((_, i) => Boolean(k >> i & 1))));
    sums.replaceChildren(
      ...(cut.length > 1 ? cut.flatMap((p, i) => [h("dt", {}, `Part ${i + 1}`), h("dd", {}, p.length > 1 ? `${p.join(" + ")} = ${add(p)}` : String(p[0]))]) : []),
      h("dt", {}, cut.length > 1 ? "Sum of the parts" : "From left to right"), h("dd", { class: "total" }, cut.length > 1 ? digits(result, whole) : String(whole)),
      ...(cut.length > 1 ? [h("dt", {}, "Without a cut"), h("dd", {}, String(whole))] : []));
    const kinds = new Set(ways).size;
    words.innerHTML = `On paper the sum is ${exact}. ${cut.length === 1 ? "Click a plus sign to see what a cut does." : result !== whole ? "The numbers and their order are the same, and only the cut is new." : kinds > 1 ? "This cut changes nothing. Try another one." : "This cut changes nothing."} `
      + `This row can be cut in ${ways.length} ways, and ${kinds > 1 ? `they give <b>${kinds} different sums</b>` : "all of them give the same sum. Try another order"}.`;
  }

  el.append(h("div", { class: "w-controls" },
    button("Another order", () => { for (let i = state.list.length - 1; i > 0; i--) { const j = Math.floor(random() * (i + 1)); [state.list[i], state.list[j]] = [state.list[j], state.list[i]]; } draw(); }),
    button("No cuts", () => { state.cuts.fill(false); draw(); }),
    button("Start again", () => { state.list = [...FARES]; state.cuts = [...START]; draw(); })),
    h("p", { class: "flt-title" }, "Six fares, in dollars. ", h("span", {}, "Click between two of them to cut the row there, or to join it again.")), row, sums, words);
  draw();
}
