// How threads share the row groups of a query: one lane for each thread, one block for each piece of work.
//
// A small simulation that follows brw_parallel, brw_share_late (src/util.c), run_task and brw_x_walk (src/exec.c):
//
//   - a thread takes the next whole row group while there is one, the largest first when there are more than threads;
//   - its owner opens and filters it alone, and then walks over the rows that are left in pieces of 16 blocks. A full
//     row group of 131,072 rows has 8 of them;
//   - the owner does the first piece alone. If the rest would take it 0.1 ms or more, threads that find no whole row
//     group may take pieces, from the row group that asked last. The owner goes on when the last piece is done.
//
// What it leaves out: that a search in texts and the unpacking of zstd are shared too, that a row group with fewer rows
// has fewer pieces, the time to wake a thread, the merge of what the threads found, and that cores share the memory.
// The times are a model: all row groups together are 16 ms of work, and a quarter of each is the part of the owner. That
// quarter is an assumption and not a measurement.
// "Real" sizes are the bytes of the column URL of ClickBench in each row group: data/engine.json, by record_engine.py.
//
// Attributes:
//   data-sizes    "real" (default), "alike", "uneven" or "one"
//   data-helpers  "yes" to start with helpers (default no)

import { h, loadData, seg, range, stat, rng, fmtX } from "./util.js";
import { tooltip } from "./charts.js";

const TOTAL_MS = 16;
const ALONE = 0.25; // share of a row group that only its owner can do
const PIECES = 8; // 131,072 rows / (16 * 1,024)
const HELP_MS = 0.1; // brw_help_ns
const SEED = 11;

export const css = `
.sch-lanes { position: relative; display: grid; gap: 4px; }
.sch-lane { display: grid; grid-template-columns: 4.4rem minmax(0, 1fr); align-items: center; }
.sch-name { font-size: .76rem; color: var(--muted); }
.sch-track { position: relative; height: 1.55rem; background: repeating-linear-gradient(135deg, var(--panel) 0 5px, transparent 5px 10px); border-radius: 3px; }
.sch-track.after { background: none; }
.sch-idle { position: absolute; top: 0; bottom: 0; left: 0; border-radius: 3px; background: repeating-linear-gradient(135deg, var(--rule) 0 4px, var(--bg-raised) 4px 9px); }
.sch-block { position: absolute; top: 0; bottom: 0; border: 1px solid; border-radius: 3px; overflow: hidden; font-size: .7rem; line-height: 1.45rem; text-align: center; color: var(--ink); font-variant-numeric: tabular-nums; }
.sch-block.alone { background: var(--hot); border-color: var(--hot); }
.sch-block.own { background: var(--hot-soft); border-color: var(--hot); }
.sch-block.help { background: var(--np-soft); border-color: var(--np); }
.sch-block.thin { border-width: 1px 0; border-radius: 0; }            /* with side lines, the narrow pieces would look solid */
.sch-lanes.pick .sch-block:not(.same) { opacity: .28; }
.sch-axis { display: grid; grid-template-columns: 4.4rem minmax(0, 1fr); font-size: .72rem; color: var(--muted); margin-top: .25rem; }
.sch-axis div:last-child { position: relative; height: 1.1rem; }
.sch-axis span { position: absolute; transform: translateX(-50%); font-variant-numeric: tabular-nums; white-space: nowrap; }
.sch-axis span:first-child { transform: none; } .sch-axis span.end { transform: translateX(-100%); }
.sch-legend i.alone { background: var(--hot); }
.sch-legend i.own { background: var(--hot-soft); box-shadow: inset 0 0 0 1px var(--hot); }
.sch-legend i.help { background: var(--np-soft); box-shadow: inset 0 0 0 1px var(--np); }
.sch-legend i.idle { background: repeating-linear-gradient(135deg, var(--rule-strong) 0 2px, var(--bg-raised) 2px 5px); box-shadow: inset 0 0 0 1px var(--rule-strong); }
.sch-note { min-height: 3em; }
@media (max-width: 40rem) {
  .sch-lane, .sch-axis { grid-template-columns: 3.6rem minmax(0, 1fr); }
  .sch .w-seg button { padding: .36rem .55rem; } .sch-note { min-height: 7.5em; }
}
`;

// ---- the simulation ----

// costs: ms of work of each row group, in the order of the file. Returns the blocks of every thread, and the end.
export function simulate(costs, { threads, helpers, largestFirst }) {
  const order = costs.map((_, i) => i);
  // As order_tasks: with no more row groups than threads, the order would change nothing.
  if (largestFirst && threads > 1 && costs.length > threads) order.sort((a, b) => costs[b] - costs[a] || a - b);
  const blocks = [], events = [], waiting = [];
  let nextWhole = 0, jobs = [], sequence = 0, end = 0;
  const at = (time, action) => events.push({ time, n: sequence++, action });
  const work = (thread, rg, kind, time, length, piece) => {
    blocks.push({ thread, rg, kind, start: time, end: time + length, piece });
    end = Math.max(end, time + length);
    return time + length;
  };

  function look(thread, time) {
    if (nextWhole < order.length) { own(thread, order[nextWhole++], time); return; }
    const job = helpers ? jobs.find((j) => j.next < PIECES && j.joined < j.workers) : null;
    if (!job) { waiting.push(thread); return; }
    job.joined++;
    job.running++;
    take(thread, job, time);
  }

  function own(thread, rg, time) {
    const alone = costs[rg] * ALONE, piece = (costs[rg] - alone) / PIECES;
    at(work(thread, rg, "alone", time, alone), (now) => at(work(thread, rg, "own", now, piece, 1), (then) => {
      const job = { rg, piece, next: 1, owner: thread, joined: 1, running: 1, workers: Math.min(threads, PIECES - 1), ownerDone: false };
      if (threads > 1 && helpers && piece * (PIECES - 1) >= HELP_MS) {
        jobs.unshift(job);
        for (const idle of waiting.splice(0)) at(then, (t) => look(idle, t));
      }
      take(thread, job, then);
    }));
  }

  function take(thread, job, time) {
    if (job.next < PIECES) {
      const k = ++job.next;
      at(work(thread, job.rg, thread === job.owner ? "own" : "help", time, job.piece, k), (now) => take(thread, job, now));
      return;
    }
    job.running--;
    if (thread === job.owner) job.ownerDone = true; else look(thread, time);
    if (job.running === 0 && job.ownerDone) {
      jobs = jobs.filter((j) => j !== job);
      look(job.owner, time);
    }
  }

  for (let t = 0; t < threads; t++) at(0, (time) => look(t, time));
  while (events.length) {
    events.sort((a, b) => a.time - b.time || a.n - b.n);
    const { time, action } = events.shift();
    action(time);
  }
  return { blocks, end };
}

function sizes(kind, n, real) {
  const random = rng(SEED);
  const raw = kind === "real" ? real : Array.from({ length: n }, (_, i) => (kind === "uneven" ? 0.25 + 3 * random() ** 3 : kind === "one" && i === n - 1 ? 6 : 1));
  const sum = raw.reduce((a, b) => a + b, 0);
  return raw.map((x) => (x / sum) * TOTAL_MS);
}

const ms = (x) => `${x.toFixed(x < 10 ? 1 : 0)} ms`;
const pct = (x) => `${Math.round(x * 100)}%`;

export default async function mount(el) {
  const real = (await loadData("engine")).row_groups.url_bytes;
  const state = { sizes: el.dataset.sizes || "real", n: 12, threads: 8, helpers: el.dataset.helpers === "yes", largestFirst: true };
  const lanes = h("div", { class: "sch-lanes" }), axis = h("div", {});
  const words = h("p", { class: "w-note sch-note", "aria-live": "polite" });
  const time = stat("time of the query", "hot"), speed = stat("faster than one thread"), idle = stat("of the time, threads wait"), best = stat("if the work could be split evenly");

  // Other blocks fade while the pointer is on one of the same row group.
  function pick(rg) {
    lanes.classList.toggle("pick", rg !== null);
    for (const b of lanes.querySelectorAll(".sch-block")) b.classList.toggle("same", Number(b.dataset.rg) === rg);
  }

  function draw() {
    const costs = sizes(state.sizes, state.n, real), { threads } = state;
    const run = simulate(costs, state);
    // The axis stays when helpers or the order change, so that the picture gets shorter or longer.
    const longest = Math.max(...[true, false].flatMap((helpers) => [true, false].map((largestFirst) => simulate(costs, { threads, helpers, largestFirst }).end)));
    const left = (t) => `${(t / longest) * 100}%`;
    const pixels = Math.max(200, lanes.clientWidth - 70); // width of a lane, to see where a number fits

    lanes.replaceChildren(...Array.from({ length: threads }, (_, t) => {
      const mine = run.blocks.filter((b) => b.thread === t), busy = mine.reduce((sum, b) => sum + b.end - b.start, 0);
      const track = h("div", { class: "sch-track after" }, h("div", { class: "sch-idle", style: `width:${left(run.end)}` }));
      for (const b of mine) {
        const width = ((b.end - b.start) / longest) * 100;
        const block = h("div", { class: `sch-block ${b.kind} ${b.kind !== "alone" && (width / 100) * pixels < 5 ? "thin" : ""}`.trim(), "data-rg": b.rg, style: `left:${left(b.start)};width:${width}%` }, b.kind !== "alone" && (width / 100) * pixels > 19 ? b.rg + 1 : "");
        const what = b.kind === "alone" ? "opened and filtered by its owner" : `piece ${b.piece} of ${PIECES}, done by ${b.kind === "own" ? "its owner" : "a helper"}`;
        tooltip(block, `<p><b>Row group ${b.rg + 1}</b>, ${what}</p><div>this block <b>${(b.end - b.start).toFixed(2)} ms</b></div><div>the whole row group <b>${costs[b.rg].toFixed(2)} ms</b></div>`);
        block.addEventListener("pointerenter", () => pick(b.rg));
        block.addEventListener("pointerleave", () => pick(null));
        track.append(block);
      }
      const owned = mine.filter((b) => b.kind === "alone").map((b) => b.rg + 1), helped = [...new Set(mine.filter((b) => b.kind === "help").map((b) => b.rg + 1))];
      const label = `Thread ${t + 1}: ${owned.length ? `row groups ${owned.join(", ")}` : "no row group of its own"}${helped.length ? `, helps with ${helped.join(", ")}` : ""}, waits ${pct(1 - busy / run.end)}`;
      return h("div", { class: "sch-lane", role: "img", "aria-label": label }, h("span", { class: "sch-name" }, `Thread ${t + 1}`), track);
    }));
    const step = longest > 10 ? 4 : longest > 5 ? 2 : longest > 2.5 ? 1 : 0.5;
    const ticks = Array.from({ length: Math.floor(longest / step + 1e-9) + 1 }, (_, i) => i * step);
    axis.replaceChildren(h("div", { class: "sch-axis", "aria-hidden": "true" }, h("div", {}),
      h("div", {}, ticks.map((t) => h("span", { style: `left:${left(t)}`, class: t / longest > 0.96 ? "end" : "" }, t === 0 ? "0 ms" : t)))));

    const waits = 1 - TOTAL_MS / (run.end * threads), x = TOTAL_MS / run.end, largest = Math.max(...costs);
    time.set(ms(run.end)); speed.set(fmtX(x)); idle.set(pct(waits)); best.set(ms(TOTAL_MS / threads));
    sizeSlider.style.visibility = state.sizes === "real" ? "hidden" : "";
    const other = simulate(costs, { ...state, helpers: !state.helpers }).end;
    const big = costs.indexOf(largest) + 1;
    if (threads === 1) {
      words.innerHTML = `One thread does everything, one row group after the other. Nothing waits, and nothing is shared.`;
    } else if (!state.helpers) {
      const stuck = run.end - largest < 1e-9 && largest - Math.min(...costs) > 1e-9;
      words.innerHTML = (stuck ? `<b>The largest row group decides.</b> Number ${big} alone is ${ms(largest)} of work, ${pct(largest / TOTAL_MS)} of all, and the query cannot be shorter than that.` : waits < 0.02 ? "<b>The row groups fit the threads.</b> All threads end at about the same time, so hardly any of them waits."
        : `<b>A thread works on whole row groups only.</b> When none is left, it waits for the others.`)
        + (run.end - other > 0.05 * run.end ? ` With helpers, the same work takes ${ms(other)} and not ${ms(run.end)}.` : " Helpers would bring little here.");
    } else {
      words.innerHTML = other - run.end > 0.05 * run.end
        ? `<b>Threads without a row group take pieces of others.</b> The query takes ${ms(run.end)}, and ${ms(other)} without helpers. What stays is the solid part of each row group, which only its owner does.`
        : `<b>Helpers bring little here.</b> ${waits > 0.1 ? "They make some row groups shorter, but others take as long as before" : "The threads are busy with whole row groups nearly to the end"}: ${ms(run.end)}, and ${ms(other)} without helpers.`;
    }
  }

  const sizeSlider = range({ label: "Row groups", min: 1, max: 24, value: state.n, onInput: (v) => { state.n = v; draw(); } });
  const control = (label, control_) => h("span", {}, h("span", { class: "w-label" }, label), " ", control_);
  const flag = (key, off, on) => seg([{ value: "no", label: off }, { value: "yes", label: on }], state[key] ? "yes" : "no", (v) => { state[key] = v === "yes"; draw(); });
  el.append(h("div", { class: "sch" },
    h("div", { class: "w-controls" },
      control("Helpers", flag("helpers", "Off", "On")),
      range({ label: "Threads", min: 1, max: 8, value: state.threads, onInput: (v) => { state.threads = v; draw(); } }),
      control("Order", flag("largestFirst", "As in the file", "Largest first"))),
    h("div", { class: "w-controls" },
      control("Sizes", seg([{ value: "real", label: "A real file" }, { value: "alike", label: "Alike" }, { value: "uneven", label: "Uneven" }, { value: "one", label: "One large" }], state.sizes, (v) => { state.sizes = v; draw(); })),
      sizeSlider),
    lanes, axis,
    h("div", { class: "w-legend sch-legend" }, [["alone", "open and filter: owner only"], ["own", "rows, by the owner"], ["help", "rows, by a helper"], ["idle", "waiting"]].map(([tone, text]) => h("span", {}, h("i", { class: tone }), text))),
    words, h("div", { class: "w-readout" }, time, speed, idle, best)));
  draw();
  let width = lanes.clientWidth;
  new ResizeObserver(() => { if (Math.abs(lanes.clientWidth - width) > 20) { width = lanes.clientWidth; draw(); } }).observe(lanes);
}
