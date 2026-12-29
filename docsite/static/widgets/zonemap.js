// The bounds of 512 real blocks, and what they decide about `column >= constant`.
//
// Each block of 1,024 values is one thin bar from its smallest to its largest value, in the order of the file. The slider
// moves the constant. A bar below the line has no row that passes, and in a bar above it every row does. Only the bars
// that the line crosses have to be looked into. The frames behind the bars are the row groups with the bounds of the
// footer. It teaches that this works for sorted columns and is worth nothing for columns in random order.
//
// Data: data/blocks.json has the bounds (docsite/record.py), and data/filters.json has the constants, one for about each
// percent of the rows, with the number of rows that pass (docsite/record_filters.py).
//
// The bars are the true smallest and largest values. The file has the same ones, but in a block of decimals it may keep a
// few outliers apart, which barrow then compares one by one. So for `temperature` it looks into up to 17 of the 512 blocks
// less than the figure says, and for `trip_distance` into one less at some constants.
//
// Attributes:
//   data-column="taxi.pickup_datetime"   the column at the start

import { h, loadData, range, stat, onTheme, cssColor, fmtN } from "./util.js";
import { tooltip } from "./charts.js";

const BLOCK = 1024, PER_GROUP = 128;
const day = (ms) => new Date(ms).toISOString();
const MONTHS = ["Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"];
const time = (ms) => { const t = day(ms); return `${Number(t.slice(8, 10))} ${MONTHS[Number(t.slice(5, 7)) - 1]}, ${t.slice(11, 16)}`; };
const seconds = (ms) => `${time(ms)}:${day(ms).slice(17, 19)}`;
const COLUMNS = {
  "sensors.ts": { name: "ts", what: "sensors: the time, sorted", format: seconds,
    why: "The rows are sorted by this time. No two blocks overlap, so the line crosses one block at most." },
  "taxi.pickup_datetime": { name: "pickup_datetime", what: "taxi: the start of the trip, nearly sorted", format: time,
    why: "The trips are nearly in the order of this time, so most bars are short. Each one overlaps its neighbours, so the line crosses several." },
  "sensors.temperature": { name: "temperature", what: "sensors: changes slowly", format: (v) => `${v.toFixed(1)} °C`,
    why: "The temperature changes slowly. The values of one block are alike, so a bar covers only a part of the range." },
  "taxi.trip_distance": { name: "trip_distance", what: "taxi: miles, in no order", format: (v) => `${v.toFixed(1)} miles`,
    why: "The trips are in no order of distance, so nearly every block has short and long ones." },
  "hits.EventTime": { name: "EventTime", what: "ClickBench: the time, in order only for each user", format: (v) => time(v * 1000),
    why: "The file is in the order of the website and the user. So nearly every block has page views from the whole day." },
  "sensors.noise": { name: "noise", what: "sensors: random numbers", format: (v) => (Math.round(v * 100) / 100 + 0).toFixed(2), unbounded: true,       // + 0: no "-0.00"
    why: "Random numbers do not get smaller, so they are stored as they are, and such a column has no bounds of blocks. Only the footer can decide, for a whole row group. The bars show that bounds of blocks would not help." },
};

export const css = `
.zm-head { display: grid; grid-template-columns: repeat(4, 1fr); margin-left: 4.6rem; gap: 2px; font-size: .72rem; line-height: 1.3; color: var(--muted); }
.zm-head div { padding: .25rem .3rem; border-radius: 6px 6px 0 0; background: var(--panel); min-width: 0; }
.zm-head b { display: block; color: var(--ink); font-weight: 650; }
.zm-plot { position: relative; margin-left: 4.6rem; height: 17rem; }
.zm-plot canvas { position: absolute; inset: 0; width: 100%; height: 100%; }
.zm-axis { position: absolute; right: 100%; width: 4.5rem; padding-right: .45rem; text-align: right; font-size: .7rem; line-height: 1.15; color: var(--muted); transform: translateY(-50%); font-variant-numeric: tabular-nums; }
.zm-axis.top { transform: none; } .zm-axis.bottom { transform: translateY(-100%); }
.zm-line { position: absolute; left: 0; right: 0; height: 0; border-top: 2px solid var(--ink); pointer-events: none; }
.zm-line span { position: absolute; right: 0; bottom: 3px; background: var(--ink); color: var(--bg); font-size: .74rem; font-weight: 650; padding: .1rem .45rem; border-radius: 5px; white-space: nowrap; }
.zm-line.low span { bottom: 3px; } .zm-line.high span { bottom: auto; top: 3px; }
.zm-foot { margin-left: 4.6rem; font-size: .72rem; color: var(--muted); padding-top: .3rem; display: flex; justify-content: space-between; }
.zm-note { min-height: 3em; }
.zm-legend i.look { background: var(--hot); } .zm-legend i.every { background: var(--np); } .zm-legend i.none { background: var(--c-other); }
.zm-others { margin-top: 1.1rem; border-top: 1px solid var(--rule); padding-top: .8rem; }
.zm-others > p { font-size: .82rem; color: var(--muted); margin: 0 0 .4rem !important; }
.zm-row { font: inherit; display: grid; grid-template-columns: 9rem 1fr 3.2rem; gap: .8rem; align-items: center; width: 100%; text-align: left; background: none; border: 0; border-radius: 6px; padding: .2rem .35rem; color: var(--ink); cursor: pointer; font-size: .82rem; }
.zm-row:hover { background: var(--panel); } .zm-row.on { background: var(--panel); font-weight: 650; }
.zm-row .track { height: .7rem; background: color-mix(in srgb, var(--rule) 55%, transparent); border-radius: 3px; position: relative; }
.zm-row .fill { position: absolute; inset: 0 auto 0 0; background: var(--hot); border-radius: 3px; min-width: 2px; transition: width .2s; } .zm-row .fill.zero { display: none; }
.zm-row .pct { text-align: right; font-variant-numeric: tabular-nums; }
@media (max-width: 40rem) {
  .zm-head, .zm-plot, .zm-foot { margin-left: 3.4rem; } .zm-axis { width: 3.3rem; font-size: .69rem; } .zm-plot { height: 14rem; }
  .zm-row { grid-template-columns: 7rem 1fr 2.7rem; gap: .5rem; } .zm-head { font-size: .69rem; } .zm-head div { min-height: calc(6.5em + .5rem); } .zm-note { min-height: 7.5em; }
  .zm-wrap .w-range { flex-wrap: wrap; } .zm-wrap .w-range input[type="range"] { width: 100%; }
}
`;

// What the bounds say about `value >= c`: the C code calls the three answers "no row", "every row" and "not known".
const outcome = (low, high, c) => (high < c ? "none" : low >= c ? "every" : "look");

// The bounds of a row group, as the footer has them.
function group({ low, high }, k) {
  const part = [k * PER_GROUP, (k + 1) * PER_GROUP];
  return [Math.min(...low.slice(...part)), Math.max(...high.slice(...part))];
}

// The outcome of each block. Without bounds of its own, a block has only those of its row group.
function outcomes(b, c, unbounded) {
  const groups = [0, 1, 2, 3].map((k) => outcome(...group(b, k), c));
  return b.low.map((low, i) => (unbounded ? groups[Math.floor(i / PER_GROUP)] : outcome(low, b.high[i], c)));
}

function count(list) {
  const n = { none: 0, every: 0, look: 0 };
  for (const kind of list) n[kind]++;
  return n;
}

const quantile = (list, q) => [...list].sort((a, b) => a - b)[Math.min(list.length - 1, Math.floor(q * list.length))];

export default async function mount(el) {
  const [blocks, { steps }] = await Promise.all([loadData("blocks"), loadData("filters")]);
  el.classList.add("zm-wrap");
  const names = Object.keys(COLUMNS).filter((k) => blocks[k] && steps[k]);
  const state = { key: el.dataset.column in COLUMNS ? el.dataset.column : "taxi.pickup_datetime", share: 0.5 };

  // The constant nearest to the share of rows that is wanted.
  const nearest = (key, share) => {
    const { rows } = steps[key], total = blocks[key].rows;
    let best = 0;
    rows.forEach((r, i) => { if (Math.abs(r / total - share) < Math.abs(rows[best] / total - share)) best = i; });
    return best;
  };

  const select = h("select", { class: "w-select", "aria-label": "Column", onchange: () => { state.key = select.value; draw(); } },
    names.map((k) => h("option", { value: k }, `${COLUMNS[k].name} – ${COLUMNS[k].what}`)));
  select.value = state.key;
  const slider = range({ label: "Rows that pass, about", min: 0, max: 100, value: 50, format: (v) => `${v}%`, onInput: (v) => { state.share = v / 100; draw(); } });

  const canvas = h("canvas", { "aria-hidden": "true" });
  const line = h("div", { class: "zm-line" }, h("span"));
  const axis = [h("div", { class: "zm-axis top", style: "top:0" }), h("div", { class: "zm-axis", style: "top:50%" }), h("div", { class: "zm-axis bottom", style: "top:100%" })];
  const plot = h("div", { class: "zm-plot" }, axis, canvas, line);
  const head = h("div", { class: "zm-head" });
  const verdict = h("p", { class: "w-verdict", "aria-live": "polite" });
  const note = h("p", { class: "w-note zm-note" });
  const none = stat("blocks where no row passes"), every = stat("blocks where every row passes", "np"), look = stat("blocks to look into", "hot"), share = stat("of the values are compared");
  const others = names.map((k) => {      // made once, so that the keyboard focus stays on a row that is chosen
    const fill = h("span", { class: "fill" }), pct = h("span", { class: "pct" });
    const row = h("button", { type: "button", class: "zm-row", onclick: () => { state.key = k; select.value = k; draw(); } },
      h("span", {}, COLUMNS[k].name), h("span", { class: "track" }, fill), pct);
    return { key: k, row, fill, pct };
  });

  // The part of the values that the chart shows. A few blocks of a column may reach many times higher than the others.
  function view(key) {
    const { low, high } = blocks[key];
    const all = [Math.min(...low), Math.max(...high)];
    const most = [quantile(low, 0.03), quantile(high, 0.6)];
    return (most[1] - most[0]) * 3 < all[1] - all[0] ? [Math.min(most[0], 0), most[1]] : all;
  }

  function paint(c, kinds) {
    const { low, high } = blocks[state.key], [from, to] = view(state.key);
    const box = plot.getBoundingClientRect(), dpr = Math.max(1, window.devicePixelRatio || 1);
    canvas.width = Math.round(box.width * dpr);
    canvas.height = Math.round(box.height * dpr);
    const g = canvas.getContext("2d"), W = canvas.width, H = canvas.height;
    const y = (v) => H - Math.max(0, Math.min(1, (v - from) / (to - from))) * H;
    const tone = { none: cssColor("--c-other"), every: cssColor("--np"), look: cssColor("--hot") };
    g.fillStyle = cssColor("--rule");
    for (const at of [0, 0.5, 1]) g.fillRect(0, Math.min(H - dpr, Math.round(at * H)), W, dpr);
    for (let k = 0; k * PER_GROUP < low.length; k++) {      // the bounds of the row groups, from the footer
      const [lo, hi] = group({ low, high }, k);
      const x = (k * PER_GROUP * W) / low.length, w = (PER_GROUP * W) / low.length - 2 * dpr;
      g.fillStyle = cssColor("--panel");
      g.fillRect(x + dpr, y(hi), w, Math.max(dpr, y(lo) - y(hi)));
      g.strokeStyle = cssColor("--rule-strong");
      g.lineWidth = dpr;
      g.strokeRect(x + 1.5 * dpr, y(hi) + dpr / 2, w - dpr, Math.max(dpr, y(lo) - y(hi) - dpr));
    }
    const step = W / low.length;
    for (let i = 0; i < low.length; i++) {
      g.fillStyle = tone[kinds[i]];
      const top = y(high[i]), bottom = y(low[i]);
      g.fillRect(i * step, Math.min(top, H - 2 * dpr), Math.max(step * 0.72, 1), Math.max(2 * dpr, bottom - top));
    }
    line.style.top = `${(y(c) / H) * 100}%`;
    line.className = `zm-line ${y(c) / H < 0.15 ? "high" : "low"}`;
  }

  function draw() {
    const key = state.key, column = COLUMNS[key], b = blocks[key], [from, to] = view(key);
    const i = nearest(key, state.share), c = steps[key].at[i], rows = steps[key].rows[i];
    const kinds = outcomes(b, c, column.unbounded), n = count(kinds), compared = (n.look * BLOCK) / b.rows;
    line.firstChild.textContent = `${column.name} >= ${column.format(c)}`;
    [to, (from + to) / 2, from].forEach((v, k) => { axis[k].textContent = column.format(v); });
    paint(c, kinds);

    head.replaceChildren(...[0, 1, 2, 3].map((k) => {
      const words = { none: "ruled out by the footer", every: "all rows, by the footer", look: column.unbounded ? "not decided" : "its blocks decide" }[outcome(...group(b, k), c)];
      return h("div", {}, h("b", {}, `Row group ${k}`), words);
    }));

    const pct = (x) => (x > 0 && x < 0.001 ? "Under 0.1%" : `${(100 * x).toFixed((x > 0 && x < 0.1) || (x > 0.99 && x < 1) ? 1 : 0)}%`);
    none.set(fmtN(n.none)); every.set(fmtN(n.every)); look.set(fmtN(n.look)); share.set(pct(compared));
    verdict.className = `w-verdict ${compared <= 0.5 ? "good" : "bad"}`;
    verdict.textContent = `${pct(rows / b.rows)} of the rows pass. ` + (n.look === b.low.length
      ? `${column.unbounded ? "The footer decides no row group" : "The line crosses every block"}, so the bounds decide nothing and all values are compared.`
      : `The bounds decide ${fmtN(b.low.length - n.look)} of ${b.low.length} blocks, and ${pct(compared)} of the values are compared.`);
    const beyond = b.high.filter((v) => v > to * 1.0001).length;
    note.textContent = column.why + (beyond ? ` The axis ends at ${column.format(to)}. ${fmtN(beyond)} blocks have larger values.` : "");

    for (const o of others) {
      const j = nearest(o.key, state.share), m = count(outcomes(blocks[o.key], steps[o.key].at[j], COLUMNS[o.key].unbounded));
      const part = m.look / blocks[o.key].low.length;
      o.row.classList.toggle("on", o.key === key);
      o.row.setAttribute("aria-pressed", String(o.key === key));
      o.fill.classList.toggle("zero", !part);
      o.fill.style.width = `${100 * part}%`;
      o.pct.textContent = pct(part);
    }
  }

  // The bounds of the block below the pointer. The listener that writes the text comes before the one that shows it.
  let tip = "";
  plot.addEventListener("pointermove", (e) => {
    const b = blocks[state.key], column = COLUMNS[state.key], box = plot.getBoundingClientRect();
    const i = Math.max(0, Math.min(b.low.length - 1, Math.floor(((e.clientX - box.left) / box.width) * b.low.length)));
    const c = steps[state.key].at[nearest(state.key, state.share)];
    tip = `<p>Block ${i}, in row group ${Math.floor(i / PER_GROUP)}</p><div>smallest <b>${column.format(b.low[i])}</b></div><div>largest <b>${column.format(b.high[i])}</b></div>`
      + `<div>${{ none: "no row passes", every: "every row passes", look: "look inside" }[outcomes(b, c, column.unbounded)[i]]}</div>`;
  });
  tooltip(plot, { toString: () => tip });

  el.append(
    h("div", { class: "w-controls" }, select, slider),
    head, plot, h("div", { class: "zm-foot" }, h("span", {}, "first row"), h("span", {}, "512 blocks of 1,024 rows"), h("span", {}, "row 524,288")),
    h("div", { class: "w-legend zm-legend" }, h("span", {}, h("i", { class: "none" }), "below the line: no row passes"), h("span", {}, h("i", { class: "every" }), "above it: every row passes"), h("span", {}, h("i", { class: "look" }), "crossed: look inside")),
    verdict, h("div", { class: "w-readout" }, none, every, look, share), note,
    h("div", { class: "zm-others" }, h("p", {}, "The same share of rows on each column, and how many of its blocks have to be looked into:"), others.map((o) => o.row)));
  draw();
  onTheme(draw);
  new ResizeObserver(draw).observe(plot);
}
