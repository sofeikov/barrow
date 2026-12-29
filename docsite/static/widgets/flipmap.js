// Every bit of one chunk, flipped one after the other: what each flip did to a sum.
//
// Each square is one byte of the chunk. docsite/record_damage.py flipped each of its 8 bits in turn, and asked barrow for the
// sum of the column, with and without the check. The switch shows both. A square has the worst of its 8 results.
// Data: data/damage.json.

import { h, loadData, seg, stat, fmtN } from "./util.js";

export const css = `
.flip-map { display: grid; grid-template-columns: repeat(auto-fill, minmax(9px, 1fr)); gap: 1.5px; }
.flip-map i { aspect-ratio: 1; border-radius: 2px; background: var(--rule-strong); }
.flip-map i.w { background: var(--bad); }
.flip-map i.e { background: var(--np); }
@media (max-width: 40rem) { .flip-map { grid-template-columns: repeat(auto-fill, minmax(6.5px, 1fr)); } .flip-three > :last-child { grid-column: 1 / -1; } }
.flip-legend i.e { background: var(--np); } .flip-legend i.w { background: var(--bad); } .flip-legend i.r { background: var(--rule-strong); }
`;

export default async function mount(el) {
  const data = await loadData("damage");
  const map = h("div", { class: "flip-map", role: "img" });
  const words = h("p", { class: "w-verdict", "aria-live": "polite" });
  const wrong = stat("flips that gave a wrong sum and no error", "bad"), error = stat("flips that gave an error"), right = stat("flips that did not change the sum");
  const cells = [...data.map].map(() => h("i"));
  map.append(...cells);
  function draw(way) {
    const count = data[way];
    cells.forEach((cell, i) => { cell.className = way === "checked" ? "e" : data.map[i]; });
    wrong.classList.toggle("bad", count.wrong > 0);
    wrong.set(fmtN(count.wrong)); error.set(fmtN(count.error)); right.set(fmtN(count.right));
    map.setAttribute("aria-label", `${fmtN(data.bytes)} bytes. ${fmtN(count.wrong)} flips gave a wrong sum, ${fmtN(count.error)} an error, ${fmtN(count.right)} the right sum.`);
    words.className = `w-verdict ${way === "checked" ? "good" : "bad"}`;
    words.textContent = way === "checked" ? `With the check, each of the ${fmtN(data.bits)} flips gives an error.` : `Without the check, ${Math.round((100 * count.wrong) / data.bits)}% of the flips give a wrong sum, and nothing says so.`;
  }
  el.append(
    h("div", { class: "w-controls" }, h("span", { class: "w-label" }, "The file is opened"), seg([{ value: "unchecked", label: "with verify=False" }, { value: "checked", label: "as usual" }], "unchecked", draw)),
    h("div", { class: "w-stage" }, map),
    h("div", { class: "w-legend flip-legend" }, [["w", "a wrong sum, no error"], ["e", "an error"], ["r", "the right sum"]].map(([kind, text]) => h("span", {}, h("i", { class: kind }), text))),
    words, h("div", { class: "w-readout flip-three" }, wrong, error, right));
  draw("unchecked");
}
