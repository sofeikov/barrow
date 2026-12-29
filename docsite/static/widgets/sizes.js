// The size of the same table in each format, and the time to write it. The sentence compares barrow with zstd Parquet in the
// unit that is shown, and in the times it also names the fastest format, which is not always barrow.
// Data: data/sizes.json, made by sizes() in docsite/data.py from bench/results/sizes.json and text.json.

import { h, loadData, seg, fmtBytes, fmtX } from "./util.js";
import { hbars, table, legend } from "./charts.js";

const DATA = [{ value: "hits", label: "ClickBench" }, { value: "taxi", label: "Taxi" }, { value: "sensors", label: "Sensors" }];
const SHOWN = ["barrow fast", "barrow auto", "barrow small", "parquet zstd duckdb", "parquet zstd", "parquet snappy", "duckdb", "vortex", "lance"];
const TONE = { "barrow fast": "barrow", "barrow auto": "barrow", "barrow small": "barrow", duckdb: "duckdb", "parquet zstd duckdb": "parquet", "parquet zstd": "parquet", "parquet snappy": "parquet" };

// Steps of 1, 2 or 5 times a power of ten, so that the axis has 4 to 7 round ticks. Megabytes need steps of 200, and seconds steps of 0.05.
function ticksTo(top) {
  const step = [0.01, 0.02, 0.05, 0.1, 0.2, 0.5, 1, 2, 5, 10, 20, 50, 100, 200, 500].find((s) => top / s <= 6) ?? 1000;
  return Array.from({ length: Math.ceil(top / step) + 1 }, (_, i) => Number((i * step).toFixed(2)));
}

export default async function mount(el) {
  const sizes = await loadData("sizes");
  const state = { data: el.dataset.data || "hits", what: "bytes" };
  const stage = h("div", { class: "w-stage" });
  const words = h("p", { class: "w-note", "aria-live": "polite" }), numbers = h("div");

  function draw() {
    const formats = SHOWN.filter((f) => sizes[state.data][f]).map((f) => ({ key: f, ...sizes[state.data][f] }));
    const ours = formats[0], plain = sizes[state.data].barrow.arrow_bytes;
    const value = (f) => (state.what === "bytes" ? f.bytes / 1e6 : f.seconds[state.what]);
    const unit = state.what === "bytes" ? "MB" : "s";
    const text = (v) => (state.what === "bytes" ? `${Math.round(v)} MB` : v === undefined ? "–" : `${v.toFixed(2)} s`);
    const rows = formats.filter((f) => value(f) !== undefined).sort((a, b) => value(a) - value(b)).map((f) => ({
      label: f.name, sub: f.key === "barrow fast" ? "the default" : null, values: [{ value: value(f), tone: TONE[f.key] || "other", text: text(value(f)) }],
      tip: `<p><b>${f.name}</b></p><div>size <b>${fmtBytes(f.bytes)}</b></div><div>of the plain data <b>${(100 * f.bytes / plain).toFixed(1)}%</b></div>`
        + `<div>written on 1 thread <b>${text2(f.seconds["1"])}</b></div><div>on 8 threads <b>${text2(f.seconds["8"])}</b></div>`,
    }));
    stage.replaceChildren(
      hbars({ rows, ticks: ticksTo(Math.max(...rows.map((r) => r.values[0].value))), format: (t) => `${t} ${unit}`, label: "Each format" }),
      legend([["barrow", "barrow"], ["parquet", "Parquet"], ["duckdb", "DuckDB's own file"], ["other", "other formats"]]));
    numbers.replaceChildren(
      table(["Format", "Size", "Plain data ÷ size", "Written, 1 thread", "8 threads"], formats.map((f) => [f.name, fmtBytes(f.bytes), fmtX(plain / f.bytes), text2(f.seconds["1"]), text2(f.seconds["8"])])));
    const other = sizes[state.data]["parquet zstd duckdb"];
    const share = Math.round((ours.bytes / other.bytes - 1) * 100);
    if (state.what === "bytes") {
      const small = sizes[state.data]["barrow small"];
      const against = (n) => `${Math.abs(n)}% ${n > 0 ? "larger" : "smaller"}`;
      words.textContent = `The plain data in memory takes ${fmtBytes(plain)}. barrow's default file is ${against(share)} than Parquet with zstd from DuckDB.`
        + (small ? ` With text="small" it is ${against(Math.round((small.bytes / other.bytes - 1) * 100))}.` : "");
    } else {
      const fastest = formats.filter((f) => value(f) !== undefined).reduce((a, b) => (value(a) <= value(b) ? a : b));
      words.textContent = `On ${state.what === "1" ? "one thread" : "8 threads"}, barrow writes this table in ${text(value(ours))} with its default settings. DuckDB writes Parquet with zstd in ${text(value(other))}, which is ${fmtX(value(other) / value(ours))} as long. `
        + (fastest === ours ? "Nothing else here is written faster." : `${fastest.name} is the fastest here, with ${text(value(fastest))}.`)
        + (state.what === "8" ? " pyarrow writes Parquet on one thread only, so it has no bar here." : "");
    }
  }
  const text2 = (s) => (s === undefined ? "–" : `${s.toFixed(2)} s`);

  el.append(
    h("div", { class: "w-controls" },
      h("span", {}, h("span", { class: "w-label" }, "Data"), " ", seg(DATA, state.data, (v) => { state.data = v; draw(); })),
      h("span", {}, h("span", { class: "w-label" }, "Show"), " ", seg([{ value: "bytes", label: "Size" }, { value: "1", label: "Write, 1 thread" }, { value: "8", label: "Write, 8 threads" }], state.what, (v) => { state.what = v; draw(); }))),
    stage, words, numbers);
  draw();
}
