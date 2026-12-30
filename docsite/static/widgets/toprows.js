// The search for the first rows in an order: which row groups and blocks are read, and how the bound rises.
//
// Made-up fares in 6 row groups with 8 blocks each. The reader goes from one row group to the next. As in src/top.c:
//
//   - the row group with the largest fare comes first. There is no bound yet, so it begins with the blocks that have the
//     largest fares, and these give a bound for the others;
//   - after each row group, the worst of the best rows is the bound of the next one;
//   - a row group or a block is skipped when its largest fare is below the bound. It is also skipped when that is equal to
//     the bound and its rows are later in the file, because then they lose the tie.
//
// A block has 32 rows here and not 1,024, a row group has 8 blocks and not 128, and the first look is at 2 blocks and not
// at 8. One thread does all of it.
//
// Attributes:
//   data-order  "random" (default), "slow" or "sorted": how the fares lie in the file
//   data-step   how many row groups are done when the figure opens (default 1)

import { h, s, seg, range, button, stat, rng, scale, fmtN } from "./util.js";

const GROUPS = 6, BLOCKS = 8, ROWS = 32, TOTAL = GROUPS * BLOCKS * ROWS;
const FEW = 2; // blocks that come first when there is no bound
const W = 760, H = 270, LEFT = 40, TOP = 14, BOTTOM = 34, GAP = 14;

export const css = `
.tr-stage svg { min-width: 34rem; }
.tr-bar { fill: var(--rule-strong); }
.tr-bar.read { fill: var(--hot); }
.tr-bar.skipped { fill: var(--np); opacity: .38; }
.tr-back { fill: var(--panel); }
.tr-back.now { fill: var(--hot-soft); }
.tr-bound { stroke: var(--ink); stroke-width: 1.5; stroke-dasharray: 5 4; }
.tr-best { fill: var(--ink); stroke: var(--bg-raised); stroke-width: 1.5; }
.tr-stage svg text { font-size: 11.5px; }
.tr-stage svg text.strong { font-weight: 650; }
.tr-legend i.read { background: var(--hot); }
.tr-legend i.skipped { background: var(--np); opacity: .38; }
.tr-legend i.wait { background: var(--rule-strong); }
.tr-legend i.best { background: var(--ink); border-radius: 50%; }
.tr-note { min-height: 3.2em; }
@media (max-width: 40rem) { .tr-note { min-height: 6em; } }
`;

function fares(kind) {
  const random = rng(7);
  const one = () => 4 - 9 * Math.log(1 - random()) - 5 * Math.log(1 - random());
  const all = Array.from({ length: TOTAL }, (_, i) => (kind === "slow" ? 0.35 * one() + 26 + 24 * Math.sin(i / 260 - 1) : one()));
  if (kind === "sorted") all.sort((a, b) => a - b);
  return all.map((v) => Math.round(v * 100) / 100);
}

const money = (v) => `$${v.toFixed(2)}`;
const groupOf = (row) => Math.floor(row / (BLOCKS * ROWS));

// What is known after each row group: steps[0] is the start.
export function search(all, n) {
  const largest = (from, rows) => Math.max(...all.slice(from, from + rows));
  const blocks = Array.from({ length: GROUPS * BLOCKS }, (_, b) => ({ max: largest(b * ROWS, ROWS), min: Math.min(...all.slice(b * ROWS, (b + 1) * ROWS)) }));
  const groups = Array.from({ length: GROUPS }, (_, g) => ({ g, max: largest(g * BLOCKS * ROWS, BLOCKS * ROWS) }));
  groups.sort((a, b) => b.max - a.max || a.g - b.g);
  const better = (a, b) => all[b] - all[a] || a - b;
  const rowsOf = (b) => Array.from({ length: ROWS }, (_, i) => b * ROWS + i);
  const state = new Array(blocks.length).fill("wait"), steps = [{ state: [...state], best: [], bound: null, last: null }];
  let best = [];
  for (const { g, max } of groups) {
    const none = best.length < n, before = new Set(best), first = none ? [...blocks.keys()].slice(g * BLOCKS, (g + 1) * BLOCKS).sort((a, b) => blocks[b].max - blocks[a].max || a - b).slice(0, FEW) : [];
    best = [...best, ...first.flatMap(rowsOf)].sort(better).slice(0, n);
    const worst = best[n - 1], bound = all[worst];
    const lost = (value, group) => value < bound || (value === bound && group > groupOf(worst));
    const whole = lost(max, g);
    let read = 0;
    for (let b = g * BLOCKS; b < (g + 1) * BLOCKS; b++) {
      state[b] = first.includes(b) || !lost(blocks[b].max, g) ? "read" : "skipped";
      if (state[b] === "skipped" || first.includes(b)) continue;
      read++;
      best.push(...rowsOf(b));
    }
    best = best.sort(better).slice(0, n);
    steps.push({ state: [...state], best: [...best], bound: all[best[best.length - 1]], last: { g, max, whole, read, none, asked: bound, found: best.filter((r) => !before.has(r)).length } });
  }
  return { blocks, steps };
}

function sentence(step, k, n) {
  const l = step.last;
  if (!l) return "No row is read yet. barrow knows the smallest and the largest fare of each block and of each row group from the file. It begins with the row group that has the largest one.";
  const name = `<b>Row group ${l.g + 1}</b>`, worst = n === 1 ? "The best fare" : `The worst of the best ${n}`, now = `${worst} is now ${money(step.bound)}.`;
  if (l.none) return `${name} has the largest fare, ${money(l.max)}. There is no bound yet, so barrow begins with the ${FEW === 2 ? "two" : FEW} blocks that have the largest ones. ${worst} there is ${money(l.asked)}, so ${l.read === 0 ? "no other block" : l.read === 1 ? "one other block" : `${l.read} other blocks`} can have a better one. ${now}`;
  if (l.whole) return `${name} is skipped. Its largest fare is ${money(l.max)}, and no fare below ${money(l.asked)} can win any more. Nothing of it is read.`;
  const kept = l.read === BLOCKS ? `all ${BLOCKS} blocks` : l.read === 1 ? "one of its blocks" : `${l.read} of its blocks`;
  return `${name} may have a better fare than ${money(l.asked)}, but only in ${kept}. barrow compares the packed fares there, and ${l.found === 0 ? "finds none that is good enough" : l.found === 1 ? "finds one" : `finds ${l.found}`}. ${now}`;
}

export default async function mount(el) {
  const state = { order: el.dataset.order || "random", n: 3, step: Number(el.dataset.step ?? 1) };
  const stage = h("div", { class: "w-stage tr-stage" });
  const note = h("p", { class: "w-note tr-note", "aria-live": "polite" });
  const read = stat("fares compared", "hot"), left = stat("fares skipped", "np"), bound = stat("the bound");

  function draw() {
    const all = fares(state.order), { blocks, steps } = search(all, state.n), step = steps[state.step];
    const width = (W - LEFT - GAP * (GROUPS - 1)) / GROUPS, slot = width / BLOCKS;
    const top = Math.max(...blocks.map((b) => b.max)), y = scale([0, top * 1.04], [H - BOTTOM, TOP]);
    const x = (b) => LEFT + Math.floor(b / BLOCKS) * (width + GAP) + (b % BLOCKS) * slot;
    const ticks = [0, 20, 40, 60, 80, 100].filter((v) => v <= top);
    stage.replaceChildren(s("svg", { viewBox: `0 0 ${W} ${H}`, role: "img", "aria-label": `Range of the fares in ${GROUPS} row groups with ${BLOCKS} blocks each` },
      Array.from({ length: GROUPS }, (_, g) => [
        s("rect", { class: `tr-back ${step.last?.g === g ? "now" : ""}`.trim(), x: x(g * BLOCKS) - 2, y: TOP - 6, width: width + 2, height: H - BOTTOM - TOP + 10, rx: 5 }),
        s("text", { class: step.last?.g === g ? "strong" : "muted", x: x(g * BLOCKS) + width / 2, y: H - 12, "text-anchor": "middle" }, `Row group ${g + 1}`)]),
      ticks.map((v) => s("text", { class: "muted", x: LEFT - 8, y: y(v) + 4, "text-anchor": "end" }, `$${v}`)),
      blocks.map((b, i) => s("rect", { class: `tr-bar ${step.state[i]}`, x: x(i) + 2, width: slot - 4, y: y(b.max), height: Math.max(3, y(b.min) - y(b.max)), rx: 2 },
        s("title", {}, `Fares from ${money(b.min)} to ${money(b.max)}`))),
      step.bound === null ? null : s("line", { class: "tr-bound", x1: LEFT - 4, x2: W, y1: y(step.bound), y2: y(step.bound) }),
      step.best.map((row) => s("circle", { class: "tr-best", cx: x(Math.floor(row / ROWS)) + slot / 2, cy: y(all[row]), r: 4 }, s("title", {}, money(all[row]))))));
    // On a narrow screen, the row group of this step moves into view.
    if (step.last) stage.scrollLeft = ((x(step.last.g * BLOCKS) + width / 2) / W) * stage.scrollWidth - stage.clientWidth / 2;
    const count = (kind) => step.state.filter((v) => v === kind).length * ROWS;
    read.set(`${fmtN(count("read"))} of ${fmtN(TOTAL)}`);
    left.set(fmtN(count("skipped")));
    bound.set(step.bound === null ? "–" : money(step.bound));
    note.innerHTML = sentence(step, state.step, state.n);
    // A button that is switched off would lose the keyboard focus, so the other one takes it.
    if (state.step === GROUPS && document.activeElement === next) back.focus();
    if (state.step === 0 && document.activeElement === back) next.focus();
    next.disabled = state.step === GROUPS;
    back.disabled = state.step === 0;
  }

  const go = (step) => { state.step = step; draw(); };
  const back = button("Back", () => go(state.step - 1)), next = button("Next row group", () => go(state.step + 1), "primary");
  el.append(
    h("div", { class: "w-controls" }, h("span", { class: "w-label" }, "Fares in the file"),
      seg([{ value: "random", label: "In no order" }, { value: "slow", label: "Changing slowly" }, { value: "sorted", label: "Sorted" }], state.order, (v) => { state.order = v; draw(); }),
      range({ label: "Limit", min: 1, max: 20, value: state.n, onInput: (n) => { state.n = n; draw(); } }), h("span", {}, back, " ", next)),
    stage,
    h("div", { class: "w-legend tr-legend" }, h("span", {}, h("i", { class: "read" }), "read"), h("span", {}, h("i", { class: "skipped" }), "skipped"), h("span", {}, h("i", { class: "wait" }), "not yet decided"), h("span", {}, h("i", { class: "best" }), "the best rows")),
    note, h("div", { class: "w-readout" }, read, left, bound));
  draw();
}
