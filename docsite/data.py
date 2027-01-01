"""The numbers of the site, read from `bench/results/` and `docsite/recorded/` when it is built.

A page never repeats a measured number by hand. It asks for it: `[[ data.summary.t1.native.won ]]`. So new results change
the whole site at once, and a file whose layout has changed fails the build instead of leaving a hole in a page.

Every entry that `collect` returns is also written to `data/<name>.json` for the interactive figures."""

import json
import re
from math import exp, log
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
RESULTS = ROOT / "bench" / "results"
RECORDED = Path(__file__).resolve().parent / "recorded"
DECISIONS = ROOT / "docs" / "DECISIONS.md"

# The run of all queries that the site shows, and how its files were made. The run with checksums is the one that says
# what a user gets, because they are on by default.
# bench/query_times.py writes queries.json. After a new run, copy it over queries_checked.json, or name it here.
QUERY_RUN, SCAN_RUN, TAKE_RUN = "queries_checked", "scans_checked", "takes_checked"
RUN = {"text": "auto", "checksums": True}
SQL_RUN = {"text": "fast", "checksums": True}       # sql.json is newer

TIE = 1.1       # within 10% counts as a tie, as in bench/summary.py
FORMATS = {     # names in sizes.json -> names on the site
    "barrow": "barrow", "duckdb": "DuckDB file", "parquet zstd duckdb": "Parquet zstd, DuckDB", "parquet zstd": "Parquet zstd, pyarrow",
    "parquet snappy": "Parquet snappy, pyarrow", "vortex": "Vortex", "lance": "Lance"}


# ---- how pages write numbers: filters of the templates ----

def times(ratio: float, digits: int = 1) -> str:
    """1.834 -> 1.8x"""
    return f"{ratio:.{digits}f}x"


def thousands(n: float) -> str:
    """131072 -> 131,072"""
    return f"{n:,.0f}"


def megabytes(n: float) -> str:
    """231360856 -> 231 MB"""
    return f"{n / 1e6:,.0f}\u00a0MB" if n >= 10e6 else f"{n / 1e6:.1f}\u00a0MB"


def milliseconds(ms: float) -> str:
    """Three digits that mean something: 0.0119 -> 0.012 ms, 8.61 -> 8.6 ms, 419.2 -> 419 ms"""
    return f"{ms:.3f}\u00a0ms" if ms < 0.1 else f"{ms:.2f}\u00a0ms" if ms < 1 else f"{ms:.1f}\u00a0ms" if ms < 100 else f"{ms:,.0f}\u00a0ms"


def percent(ratio: float) -> str:
    """0.224 -> 22%"""
    return f"{ratio * 100:.0f}%"


# ---- the results ----

def _rows(name: str, where: str = "") -> list[dict]:
    return json.loads((RESULTS / where / f"{name}.json").read_text())["rows"]


def _recorded(name: str):
    return json.loads((RECORDED / f"{name}.json").read_text())


def sources() -> list[Path]:
    """Every file that `collect` reads."""
    return [DECISIONS, *sorted(RESULTS.glob("**/*.json")), *sorted(RECORDED.glob("*.json"))]


def geomean(ratios) -> float:
    ratios = list(ratios)
    return exp(sum(map(log, ratios)) / len(ratios))


def score(ratios: dict[str, float]) -> dict:
    """Wins, ties, losses and the geometric mean of `their time / our time`, by query."""
    lost = [q for q, x in ratios.items() if x < 1 / TIE]
    won = [q for q, x in ratios.items() if x > TIE]
    return {"of": len(ratios), "won": len(won), "lost": len(lost), "tied": len(ratios) - len(won) - len(lost),
            "mean": geomean(ratios.values()), "lost_queries": lost}


def queries(run: str = QUERY_RUN, where: str = "") -> list[dict]:
    """Every query with its times in ms: `t1` and `t8` for the threads, and in them `new`, `open`, `native`, `parquet`."""
    out = []
    times_of = {(r["query"], r["threads"]): r for r in _rows(run, where)}
    for q in _recorded("queries"):
        # bench/queries.py names ClickBench queries cb01, cb02, ... The site uses their official numbers.
        entry = {**q, "what": re.sub(r"\bcb0?(\d+)", r"Q\1", q["what"]).removeprefix("ClickBench Q29: ")}
        for threads in (1, 8):
            r = times_of[q["name"], threads]
            entry[f"t{threads}"] = {"new": r["fresh"], "open": r["warm"], "native": r["native"], "parquet": r["parquet"], "plan": r["plan"]}
        out.append(entry)
    return sorted(out, key=lambda q: (q["hard"], ("hits", "taxi", "sensors").index(q["data"]) if not q["hard"] else 0, int(re.search(r"\d+", q["label"])[0])))


def summary(rows: list[dict]) -> dict:
    """The scores behind the headline numbers. `t1.native` counts the 33 regular queries on one thread against DuckDB's own
    file. The groups `clickbench`, `taxi`, `sensors` and `hard` are against that file as well."""
    regular = [q for q in rows if not q["hard"]]
    groups = {"clickbench": [q for q in regular if q["data"] == "hits"], "taxi": [q for q in regular if q["data"] == "taxi"],
              "sensors": [q for q in regular if q["data"] == "sensors"], "hard": [q for q in rows if q["hard"]]}
    # For Q29, planning alone takes longer than the query in the measurement. For Q6, DuckDB does nearly nothing else.
    planned = [q for q in regular if q["name"] not in ("adv1", "cb06")]
    out = {}
    for t in ("t1", "t8"):
        ratio = lambda group, mine, theirs: score({q["name"]: q[t][theirs] / q[t][mine] for q in group})
        out[t] = {"native": ratio(regular, "new", "native"), "parquet": ratio(regular, "new", "parquet"),
                  "with_planning": ratio(planned, "new", "native"),
                  "without_planning": score({q["name"]: max(q[t]["native"] - q[t]["plan"], 1e-3) / q[t]["new"] for q in planned}),
                  "open": ratio(regular, "open", "native"), "hard_open": ratio(groups["hard"], "open", "native"),
                  **{name: ratio(group, "new", "native") for name, group in groups.items()}}
    return out


def cold(where: str = "") -> dict:
    rows = _rows("cold", where)
    return {"rows": rows, "native": score({r["query"]: r["native"] / r["barrow"] for r in rows}),
            "parquet": score({r["query"]: r["parquet"] / r["barrow"] for r in rows})}


def sizes() -> dict:
    """Bytes and seconds to write, by data set and format. barrow has one entry for each value of `text`."""
    out: dict[str, dict] = {}
    for r in _rows("sizes"):
        entry = out.setdefault(r["data"], {}).setdefault(r["format"], {"name": FORMATS[r["format"]], "bytes": r["bytes"], "arrow_bytes": r["arrow_bytes"], "seconds": {}})
        entry["seconds"][str(r["threads"])] = r["seconds"]
    # sizes.json has one value of `text`. text.json has all three, and only ClickBench has long text.
    for r in _rows("text"):
        if r["data"] == "size" and r["what"] == "file" and r["format"] in ("fast", "auto", "small"):
            out["hits"][f"barrow {r['format']}"] = {"name": f'barrow, text="{r["format"]}"', "bytes": r["bytes"], "seconds": r["write_seconds"]}
    for data in ("taxi", "sensors"):
        out[data]["barrow fast"] = {**out[data]["barrow"], "name": 'barrow, text="fast"'}
    for data in out.values():
        ours = data["barrow fast"]["bytes"]
        data["against"] = {name: ours / data[name]["bytes"] - 1 for name in ("parquet zstd", "parquet zstd duckdb", "duckdb", "vortex")}
    return out


def text_columns() -> dict:
    """A text setting for each column: `size.stored["mixed"]` in bytes, `write["mixed"]["1"]` in seconds, and the queries
    that read one of the two columns, `queries["adv7"]["1"]`, in ms, and `random` with the rows in random order."""
    out: dict[str, dict] = {"size": {}, "write": {}, "queries": {}, "random": {}, "rows": {}}
    for r in _rows("text_columns"):
        if r["data"] == "size":
            out["size"].setdefault(r["order"], {})[r["format"]] = r["bytes"]
            if r.get("write_seconds"):
                out["write"][r["format"]] = r["write_seconds"]
        elif r["data"] in ("queries", "random"):
            out[r["data"]].setdefault(r["query"], {})[str(r["threads"])] = r
        elif r["data"] == "rows":
            out["rows"].setdefault(r["columns"], {})[str(r["rows"])] = r
    return out


def takes() -> dict:
    """The median time in ms to fetch random rows: `takes.hits["barrow warm"]["100"]`."""
    out: dict[str, dict] = {}
    for r in _rows(TAKE_RUN):
        out.setdefault(r["data"], {}).setdefault(r["engine"], {})[str(r["rows"])] = r["ms_median"]
    return out


def scans() -> dict:
    """The time in ms to read into Arrow: `scans.hits["all"]["barrow"]["1"]`."""
    out: dict[str, dict] = {}
    for r in _rows(SCAN_RUN):
        out.setdefault(r["data"], {}).setdefault(r["columns"], {}).setdefault(r["reader"], {})[str(r["threads"])] = r["ms"]
    return out


def sql(where: str = "") -> dict:
    """SQL over a barrow file, against DuckDB on its own file and on Parquet: `clickbench_t1` is DuckDB on bw.dataset, and
    `clickbench_t1_own` is bw.sql, which is also compared with the first (`barrow`). An older run has only the first."""
    rows = _rows("sql", where)
    out = {"rows": rows}
    for t in (1, 8):
        for name, wanted in (("clickbench", lambda q: q.startswith("Q")), ("other", lambda q: not q.startswith("Q"))):
            group = [r for r in rows if r["threads"] == t and wanted(r["query"])]
            out[f"{name}_t{t}"] = {theirs: score({r["query"]: r[theirs] / r["barrow"] for r in group}) for theirs in ("native", "parquet")}
            if all("sql" in r for r in group):
                out[f"{name}_t{t}_own"] = {theirs: score({r["query"]: r[theirs] / r["sql"] for r in group}) for theirs in ("native", "parquet", "barrow")}
    return out


def many() -> dict:
    """Many files and new rows, in ms: `many.files["200"].open` and `many.new["1000"].append_table`."""
    rows = _rows("many")
    return {"files": {str(r["files"]): r for r in rows if "files" in r}, "new": {str(r["new rows"]): r for r in rows if "new rows" in r}}


def ssb() -> dict:
    """The Star Schema Benchmark, in ms."""
    rows = [r for r in _rows("ssb") if "query" in r]
    return {"rows": [r for r in rows if r["query"] != "all"], "all": next(r for r in rows if r["query"] == "all")}


def tpch() -> dict:
    """The queries of TPC-H that barrow answers or makes the groups for, in ms, and the sums of these and of the others."""
    rows = _rows("tpch")
    return {"rows": [r for r in rows if r.get("by") in ("barrow", "both")], "all": {r["all_by"]: r for r in rows if "all_by" in r}}


def switches() -> list[dict]:
    """How many times longer each query takes without one idea."""
    names = ("zonemap", "pushdown", "late", "dict_group")
    return [{"query": r["query"], "ms": r["ms"], **{s: r[f"no_{s}"] / r["ms"] for s in names}} for r in _rows("ablation_switches")]


def encodings() -> dict:
    """The size of a file that is written without one encoding, or with another option."""
    return {name: [{"variant": r["variant"], "bytes": r["bytes"]} for r in _rows(f"ablation_{name}")] for name in ("hits_0", "taxi_1")}


def decisions() -> list[dict]:
    """The entries of docs/DECISIONS.md: number, section, the first bold sentence, the rest of the first paragraph as Markdown,
    and whether more paragraphs or tables follow."""
    out, section = [], ""
    for line in DECISIONS.read_text().splitlines():
        if line.startswith("## "):
            section = line[3:]
        elif match := re.match(r"(\d+)\. \*\*(.+?)\*\* ?(.*)$", line):
            out.append({"number": int(match[1]), "section": section, "title": match[2], "text": match[3], "more": False})
        elif line.startswith("    ") and out:
            out[-1]["more"] = True
    return out


def collect() -> dict:
    """All data by name. The files of `docsite/recorded/` keep their names."""
    rows = queries()
    machine = json.loads((RESULTS / f"{QUERY_RUN}.json").read_text())["machine"]
    memory = {r["query"]: r for r in _rows("memory")}
    return {
        **{path.stem: json.loads(path.read_text()) for path in sorted(RECORDED.glob("*.json"))},
        "run": {**RUN, "machine": machine},
        "queries": rows,
        "summary": summary(rows),
        "shuffled": summary(queries("queries_shuffled")),       # without checksums, like the next one
        "unchecked": summary(queries("queries_unchecked")),
        "x86": {"summary": summary(queries("queries_checked", "x86-64")), "cold": cold("x86-64"), "sql": sql("x86-64"), "verify": _rows("verify", "x86-64")},
        "cold": cold(),
        "sizes": sizes(),
        "takes": takes(),
        "scans": scans(),
        "sql": {**sql(), "run": SQL_RUN},
        "many": many(),
        "ssb": ssb(),
        "tpch": tpch(),
        "switches": switches(),
        "encodings": encodings(),
        "wide": {r["reader"]: r for r in _rows("wide")},
        "memory": memory,
        "text": _rows("text"),
        "text_columns": text_columns(),
        "conditions": _rows("conditions"),
        "verify": _rows("verify"),
        "decisions": decisions(),
    }
