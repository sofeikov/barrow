// GROUP BY on 16 rows, twice: with the text of the key and a hash table, and with dictionary codes as places in an array.
//
// The reader goes through the rows one by one. With text, every row costs one hash and mostly one comparison of two
// texts. With codes, a text is looked up once for each entry of a dictionary, and all other rows read one place of an
// array. The second row group has a dictionary of its own, so the same city has another code there: the array starts
// empty again, and each entry finds its group by its text, once.
//
// The rules are those of src/exec_group.c: a table at most half full, the next box when one is taken, the hash beside the
// number of the group so that texts are compared only when their hashes are equal, and an array that is filled when a code
// first appears (look_up_all). Three things are smaller here: the table has 8 boxes, and that of barrow begins with
// 2,048 for texts; the hash only adds up the letters; and barrow looks up the new codes of 1,024 rows together.
//
// Attributes:
//   data-mode  "codes" (default) or "text"
//   data-row   how many rows are done when the figure opens (default 11)

import { h, seg, range, button } from "./util.js";

const SF = "San Francisco", RIO = "Rio de Janeiro", SALT = "Salt Lake City", HCM = "Ho Chi Minh City";
// City, and fare in cents. Row groups of 8 rows.
const ROWS = [[SF, 1450], [RIO, 820], [SF, 3100], [SALT, 1275], [SF, 940], [RIO, 2210], [RIO, 690], [SF, 1730],
  [RIO, 1180], [HCM, 560], [RIO, 1925], [SALT, 2790], [HCM, 715], [RIO, 1000], [SALT, 1545], [RIO, 1360]];
const GROUP_ROWS = 8, BOXES = 8, CODE_BITS = 2;
const STEP_MS = 1100;
// The entries of a dictionary are sorted.
const DICTS = [0, 1].map((rg) => [...new Set(ROWS.slice(rg * GROUP_ROWS, (rg + 1) * GROUP_ROWS).map(([city]) => city))].sort());

const CITIES = new Set(ROWS.map(([city]) => city)).size;

const hash = (text) => [...text].reduce((sum, letter) => sum + letter.charCodeAt(0), 0);
const money = (cents) => `$${(cents / 100).toFixed(2)}`;
const plural = (n, word) => `${n} ${word}${n === 1 ? "" : "s"}`;

export const css = `
.gc { display: grid; grid-template-columns: minmax(15rem, 5fr) minmax(0, 7fr); gap: 1.1rem 1.8rem; align-items: start; }
.gc-title { font-size: .74rem; font-weight: 650; letter-spacing: .06em; text-transform: uppercase; color: var(--muted); margin: 0 0 .4rem; }
.gc-title + .gc-sub { margin-top: -.2rem; }
.gc-sub { font-size: .78rem; color: var(--muted); margin: 0 0 .4rem; }
.gc-rows { display: grid; gap: 1px; margin-bottom: .8rem; }
.gc-row { display: grid; grid-template-columns: 1.6rem minmax(0, 1fr) 2.4rem 3.6rem; align-items: center; gap: .4rem; padding: .1rem .4rem; border-radius: 5px; font-size: .82rem; border: 1px solid transparent; }
.gc-row span:first-child { color: var(--muted); font-size: .72rem; }
.gc-row .num { font-family: var(--mono); font-size: .76rem; text-align: right; font-variant-numeric: tabular-nums; }
.gc-row.head { font-size: .72rem; color: var(--muted); padding-bottom: 0; } .gc-row.head .num { font-family: inherit; font-size: inherit; } .gc-row.head :nth-child(3) { text-align: center; }
.gc-row.done { color: var(--muted); }
.gc-row.now { background: var(--hot-soft); border-color: var(--hot); }
.gc-row .off { color: var(--muted); }
.gc-code { font-family: var(--mono); font-size: .76rem; text-align: center; border-radius: 4px; background: var(--panel); }
.gc-row.now .gc-code.on { outline: 1.5px solid var(--hot); background: var(--bg-raised); }
.gc-boxes { display: grid; grid-template-columns: repeat(4, minmax(0, 1fr)); gap: 5px; margin-bottom: 1.1rem; }
.gc-box { border: 1px solid var(--rule-strong); border-radius: 6px; padding: .22rem .45rem .28rem; min-height: 3.65rem; font-size: .8rem; line-height: 1.3; }
.gc-box small { display: block; font-size: .7rem; color: var(--muted); }
.gc-box.empty { border-style: dashed; color: var(--muted); }
.gc-box.tried { border-color: var(--np); background: var(--np-soft); }
.gc-box.hit { border-color: var(--hot); background: var(--hot-soft); }
.gc-boxes.dict { grid-template-columns: repeat(3, minmax(0, 1fr)); }
.gc-boxes.dict .gc-box { min-height: 0; }
.gc-groups { width: 100%; font-size: .84rem; }
.gc-groups th, .gc-groups td { padding: .26rem .6rem .26rem .3rem; }
.gc-groups td { height: 1.8rem; } .gc-groups th:first-child { width: 2.4rem; }
.gc-groups tr.hit td { background: var(--hot-soft); }
.gc-groups .num { text-align: right; font-variant-numeric: tabular-nums; }
.gc-status { min-height: 6em; }
.gc-top .w-range output { min-width: 5rem; }
.gc-count { width: 100%; margin-top: 1rem; font-size: .86rem; }
.gc-count th, .gc-count td { padding: .34rem .8rem .34rem .5rem; }
.gc-count th { white-space: normal; }
.gc-count .num { text-align: right; font-variant-numeric: tabular-nums; }
.gc-count .on { background: var(--hot-soft); color: var(--ink); font-weight: 650; }
@media (max-width: 46rem) {
  .gc { grid-template-columns: minmax(0, 1fr); gap: .6rem; }
  .gc-half.other { display: none; }
  .gc-boxes { grid-template-columns: repeat(4, minmax(0, 1fr)); }
  .gc-boxes.dict { grid-template-columns: repeat(3, minmax(0, 1fr)); }
  .gc-box { padding: .2rem .3rem; font-size: .74rem; }
}
`;

// The table of groups with a text as the key. `look` finds the group of a text or makes it, and notes what that cost.
function newState() {
  return { boxes: new Array(BOXES).fill(null), groups: [], bytes: 0, hashes: 0, compared: 0, codes: 0 };
}

function look(state, city) {
  const value = hash(city), tried = [];
  state.hashes++;
  state.bytes += city.length;
  let at = value % BOXES;
  for (; state.boxes[at]; at = (at + 1) % BOXES) {
    if (state.boxes[at].hash !== value) { tried.push(at); continue; }
    state.compared++;
    state.bytes += 2 * city.length; // both texts are read
    return { group: state.boxes[at].group, isNew: false, at, tried, value };
  }
  const group = state.groups.length;
  state.boxes[at] = { hash: value, group };
  state.groups.push({ city, trips: 0, fares: 0 });
  return { group, isNew: true, at, tried, value };
}

// The state after `done` rows, and what the last of them did.
function run(mode, done) {
  const state = newState();
  let map = [], last = null;
  for (let i = 0; i < done; i++) {
    const [city, fare] = ROWS[i], rg = Math.floor(i / GROUP_ROWS);
    if (i % GROUP_ROWS === 0) map = new Array(DICTS[rg].length).fill(null);
    let found = null, group, code = null;
    if (mode === "text") {
      found = look(state, city);
      group = found.group;
    } else {
      code = DICTS[rg].indexOf(city);
      state.codes++;
      if (map[code] === null) { found = look(state, city); map[code] = found.group; }
      group = map[code];
    }
    state.groups[group].trips++;
    state.groups[group].fares += fare;
    last = { i, rg, city, fare, group, code, found };
  }
  return { ...state, map, last };
}

function sentence(mode, state) {
  const { last } = state;
  if (!last) return mode === "text" ? "No row is read yet. The table has 8 free boxes, and there are no groups." : "No row is read yet. The array has one place for each entry of the dictionary, and all are empty.";
  const row = `<b>Row ${last.i + 1}</b>`, add = `The trip and its fare of ${money(last.fare)} go to group ${last.group + 1}.`, f = last.found;
  if (mode === "text") {
    const start = `${row}: read “${last.city}” and compute its hash. ${f.value} divided by 8 leaves ${f.value % BOXES}, so look in box ${f.value % BOXES}. `;
    const walk = !f.tried.length ? "" : f.tried.length === 1 ? `It holds another hash, so go on to box ${f.at}. ` : `Boxes ${f.tried.join(" and ")} hold other hashes, so go on to box ${f.at}. `;
    return start + walk + (f.isNew ? `Box ${f.at} is free: this is a new group. ` : `The hash there is the same, so compare the two texts, letter by letter: equal. `) + add;
  }
  const first = last.i === GROUP_ROWS ? `<b>A new row group with a dictionary of its own.</b> The array starts empty again. ` : "";
  if (!f) return `${row}: the code is ${last.code}. Place ${last.code} of the array says group ${state.map[last.code] + 1}. No text is read. ${add}`;
  return `${first}${row}: the code is ${last.code}, and place ${last.code} of the array is still empty. So “${last.city}” is looked up by its text, this one time. `
    + (f.isNew ? "It is a new group. " : `Its hash is known, and the texts are equal: it is group ${f.group + 1} from before. `) + add;
}

export default async function mount(el) {
  const state = { mode: el.dataset.mode === "text" ? "text" : "codes", row: Math.min(ROWS.length, Number(el.dataset.row ?? 11)) };
  let timer = null;
  const left = h("div", {}), right = h("div", {}), counts = h("div", {});
  const status = h("p", { class: "w-note gc-status", "aria-live": "polite" });

  function tableRows(now) {
    return [0, 1].map((rg) => h("div", { class: `gc-half ${rg === Math.floor(Math.max(0, now) / GROUP_ROWS) ? "" : "other"}`.trim() },
      h("div", { class: "gc-title" }, `Row group ${rg + 1}`),
      h("div", { class: "gc-rows" }, h("div", { class: "gc-row head" }, h("span", {}, "Row"), h("span", {}, "City"), h("span", {}, state.mode === "codes" ? "Code" : ""), h("span", { class: "num" }, "Fare")), ROWS.slice(rg * GROUP_ROWS, (rg + 1) * GROUP_ROWS).map(([city, fare], k) => {
        const i = rg * GROUP_ROWS + k, codes = state.mode === "codes";
        return h("div", { class: `gc-row ${i === now ? "now" : i < now ? "done" : ""}`.trim() },
          h("span", {}, i + 1), h("span", { class: codes ? "off" : "" }, city),
          codes ? h("span", { class: "gc-code on" }, DICTS[rg].indexOf(city)) : h("span", {}),
          h("span", { class: "num" }, money(fare)));
      }))));
  }

  function hashTable(s) {
    const f = s.last?.found;
    return [h("div", { class: "gc-title" }, "Hash table"),
      h("div", { class: "gc-boxes" }, s.boxes.map((box, i) => h("div", { class: `gc-box ${box ? "" : "empty"} ${f?.at === i ? "hit" : ""} ${f?.tried.includes(i) ? "tried" : ""}` },
        h("small", {}, `box ${i}`), box ? [`group ${box.group + 1}`, h("small", {}, `hash ${box.hash}`)] : "free")))];
  }

  function codeArray(s) {
    const rg = s.last ? s.last.rg : 0, dict = DICTS[rg];
    return [h("div", { class: "gc-title" }, `Array for the codes of row group ${rg + 1}`),
      h("div", { class: "gc-boxes dict" }, dict.map((city, code) => {
        const group = s.map[code] ?? null;
        return h("div", { class: `gc-box ${group === null ? "empty" : ""} ${s.last?.code === code ? "hit" : ""}` },
          h("small", {}, `code ${code}: ${city}`), group === null ? "empty" : `group ${group + 1}`);
      }))];
  }

  function groupTable(s) {
    return [h("div", { class: "gc-title" }, "Groups"),
      h("table", { class: "gc-groups" }, h("thead", {}, h("tr", {}, ["", "City"].map((t) => h("th", {}, t)), ["Trips", "Fares"].map((t) => h("th", { class: "num" }, t)))),
        h("tbody", {}, s.groups.length ? s.groups.map((g, i) => h("tr", { class: s.last?.group === i ? "hit" : "" },
          h("td", {}, i + 1), h("td", {}, g.city), h("td", { class: "num" }, g.trips), h("td", { class: "num" }, money(g.fares)))) : h("tr", {}, h("td", { colspan: 4 }, "none yet")),
          // The place of the groups that are still to come, so that nothing below moves.
          Array.from({ length: CITIES - Math.max(1, s.groups.length) }, () => h("tr", { class: "wait", "aria-hidden": "true" }, h("td", { colspan: 4 })))))];
  }

  function countTable(text, codes) {
    const line = (label, a, b) => h("tr", {}, h("td", {}, label), h("td", { class: `num ${state.mode === "text" ? "on" : ""}` }, a), h("td", { class: `num ${state.mode === "codes" ? "on" : ""}` }, b));
    return h("table", { class: "gc-count" },
      h("thead", {}, h("tr", {}, h("th", {}, `After ${plural(state.row, "row")}`), h("th", { class: "num" }, "With text"), h("th", { class: "num" }, "With codes"))),
      h("tbody", {}, line("Bytes of text read", text.bytes, codes.bytes), line("Texts compared", text.compared, codes.compared), line("Hashes computed", text.hashes, codes.hashes),
        line("Codes read, 2 bits each", "–", `${codes.codes} (${plural(Math.ceil((codes.codes * CODE_BITS) / 8), "byte")})`)));
  }

  function render() {
    const s = run(state.mode, state.row), other = run(state.mode === "text" ? "codes" : "text", state.row);
    left.replaceChildren(...tableRows(state.row - 1));
    right.replaceChildren(...(state.mode === "text" ? hashTable(s) : codeArray(s)), ...groupTable(s));
    counts.replaceChildren(state.mode === "text" ? countTable(s, other) : countTable(other, s));
    status.innerHTML = sentence(state.mode, s);
    slider.set(state.row);
    // A button that is switched off would lose the keyboard focus, so the other one takes it.
    if (state.row === ROWS.length && document.activeElement === next) back.focus();
    if (state.row === 0 && document.activeElement === back) next.focus();
    next.disabled = state.row === ROWS.length;
    back.disabled = state.row === 0;
    if (state.row === ROWS.length) stop();
  }

  function stop() {
    if (timer) clearInterval(timer);
    timer = null;
    play.textContent = "Play";
  }
  const go = (row) => { state.row = row; render(); };
  const back = button("Back", () => { stop(); go(state.row - 1); });
  const next = button("Next row", () => { stop(); go(state.row + 1); }, "primary");
  const play = button("Play", () => {
    if (timer) return stop();
    if (state.row === ROWS.length) go(0);
    play.textContent = "Pause";
    timer = setInterval(() => go(state.row + 1), STEP_MS);
  });
  const slider = range({ label: "Rows", min: 0, max: ROWS.length, value: state.row, format: (n) => `${n} of ${ROWS.length}`, onInput: (n) => { stop(); go(n); } });

  el.append(
    h("div", { class: "w-controls gc-top" },
      seg([{ value: "text", label: "With text" }, { value: "codes", label: "With codes" }], state.mode, (v) => { state.mode = v; render(); }),
      slider, h("span", {}, back, " ", next, " ", play)),
    h("div", { class: "gc" }, left, h("div", {}, right, status, counts)));
  render();
}
