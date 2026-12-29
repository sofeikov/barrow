// The decisions of the project, as a list to search. It opens with a short path of entries that explain the most.
//
// Data: data/decisions.json, made by decisions() in docsite/data.py from docs/DECISIONS.md: {number, section, title, text}.
// The text is Markdown with code, bold and links. It is turned into elements one by one and never into HTML, so nothing in
// it can run. `text` is the first paragraph of an entry, so the entries in LONGER link to the rest.

import { h, loadData, seg } from "./util.js";

// A first path, with the reason to read each entry.
const START = [
  [7, "One number that much of the design depends on."],
  [9, "Why a table with 10,000 columns opens quickly."],
  [12, "A simple idea with a surprising bug: chapter 11 tells it."],
  [18, "What “the same result” means, down to the last bit."],
  [26, "The switches that make each idea testable and measurable."],
  [53, "Safety that costs time, with the cost written down."],
  [70, "How eight threads share one row group."],
  [51, "A rule that was set before the measurement."],
  [79, "The same rule again, in another order of the rows. The answer changed."],
];
const LONGER = new Set([42, 45, 51, 70, 77]); // entries with tables or more paragraphs in the document

export const css = `
.dec-search { font: inherit; font-size: .86rem; padding: .36rem .6rem; border-radius: 8px; border: 1px solid var(--rule-strong); background: var(--bg-raised); color: var(--ink); width: 13rem; max-width: 100%; }
.dec-list { max-height: 36rem; overflow-y: auto; border: 1px solid var(--rule); border-radius: 10px; }
.dec-sec { font-family: var(--sans); font-size: .74rem; font-weight: 650; letter-spacing: .06em; text-transform: uppercase; color: var(--muted); margin: 0; padding: .8rem .9rem .35rem; }
.dec-list details { border-top: 1px solid var(--rule); }
.dec-list > details:first-child { border-top: 0; }
.dec-list summary { cursor: pointer; display: grid; grid-template-columns: 1.8rem 1fr; gap: .5rem; padding: .5rem .9rem; font-weight: 600; list-style: none; }
.dec-list summary::-webkit-details-marker { display: none; }
.dec-list summary:hover { background: var(--panel); }
.dec-list summary:focus-visible { outline: 2px solid var(--hot); outline-offset: -2px; }
.dec-list summary > span:first-child { font-family: var(--mono); font-size: .8rem; font-weight: 500; color: var(--hot); padding-top: .08rem; }
.dec-why { display: block; font-weight: 400; font-size: .82rem; color: var(--muted); }
.dec-list details[open] { background: var(--panel); }
.dec-body { padding: 0 .9rem .8rem 3.2rem; color: var(--ink-soft); line-height: 1.55; }
.dec-list code { font-family: var(--mono); font-size: .86em; background: var(--code-bg); border: 1px solid var(--rule); border-radius: 4px; padding: 0 .25em; overflow-wrap: anywhere; }
.dec-body .dec-link { display: block; margin-top: .4rem; font-size: .82rem; }
.dec-none { padding: 1.2rem .9rem; color: var(--muted); }
@media (max-width: 40rem) { .dec-body { padding-left: .9rem; } .dec-search { width: 100%; } }
`;

// `code`, **bold** and [links](https://…) as elements. Everything else stays text.
function inline(text) {
  const nodes = [];
  let from = 0;
  for (const m of text.matchAll(/`([^`]+)`|\*\*([^*]+)\*\*|\[([^\]]+)\]\((https?:\/\/[^)\s]+)\)/g)) {
    nodes.push(text.slice(from, m.index));
    if (m[1]) nodes.push(h("code", {}, m[1]));
    else if (m[2]) nodes.push(h("strong", {}, inline(m[2])));
    else nodes.push(h("a", { href: m[4] }, m[3]));
    from = m.index + m[0].length;
  }
  nodes.push(text.slice(from));
  return nodes;
}

// A few titles end in the document before a parenthesis: "**Kernels are copied** (`file` names the commit). A fix …"
function tidy(d) {
  const m = d.text.match(/^(\([^)]*\))\.\s*/);
  return m ? { ...d, title: `${d.title} ${m[1]}.`, text: d.text.slice(m[0].length) } : d;
}

export default async function mount(el) {
  const all = (await loadData("decisions")).map(tidy);
  const base = document.body.dataset.root || "";
  const sections = [...new Set(all.map((d) => d.section))];
  const state = { view: "start", section: "", words: "" };

  const search = h("input", { type: "search", class: "dec-search", placeholder: "Search, for example: null", "aria-label": "Search the decisions", oninput: () => { state.words = search.value; toAll(); } });
  const select = h("select", { class: "w-select", "aria-label": "Section", onchange: () => { state.section = select.value; toAll(); } },
    h("option", { value: "" }, "All sections"), sections.map((name) => h("option", { value: name }, `${name} (${all.filter((d) => d.section === name).length})`)));
  const view = seg([{ value: "start", label: "Start here" }, { value: "all", label: `All ${all.length}` }], "start", (v) => {
    state.view = v; state.words = search.value = ""; state.section = select.value = "";
    draw();
  });
  const listing = h("div", { class: "dec-list" });
  const count = h("p", { class: "w-note", "aria-live": "polite" });
  function toAll() { state.view = "all"; view.set("all"); draw(); }

  const entry = (d, why, open) => h("details", { open },
    h("summary", {}, h("span", {}, d.number), h("span", {}, inline(d.title), why ? h("span", { class: "dec-why" }, why) : null)),
    h("div", { class: "dec-body" }, inline(d.text),
      h("a", { class: "dec-link", href: `${base}decisions/#n${d.number}` }, LONGER.has(d.number) ? "The rest of this entry, with its table" : "This entry in the full list")));

  function draw() {
    listing.scrollTop = 0;
    if (state.view === "start") {
      listing.replaceChildren(...START.map(([number, why], i) => entry(all.find((d) => d.number === number), why, i === 0)));
      count.textContent = `${START.length} of the ${all.length} decisions, as a first path. Click a line to open it.`;
      return;
    }
    const words = state.words.toLowerCase().split(/\s+/).filter(Boolean);
    const found = all.filter((d) => (!state.section || d.section === state.section) && words.every((w) => `${d.number} ${d.title} ${d.text}`.toLowerCase().includes(w)));
    listing.replaceChildren(...sections.flatMap((name) => {
      const mine = found.filter((d) => d.section === name);
      return mine.length ? [h("div", { class: "dec-sec" }, name), ...mine.map((d) => entry(d, null, found.length <= 3))] : [];
    }));
    if (!found.length) listing.append(h("p", { class: "dec-none" }, "No decision has all of these words."));
    count.textContent = `${found.length} of ${all.length} decisions.`;
  }

  el.append(h("div", { class: "w-controls" }, view, search, select), listing, count);
  draw();
}
