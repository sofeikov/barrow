"""The headline numbers, computed from bench/results/*.json. Run after the other scripts."""

import json
from math import exp, log

from common import RESULTS
from queries import QUERIES

DATA = {q.name: q.data for q in QUERIES}
TIE = 1.1   # within 10% counts as a tie


def hard(name):
    """Queries written to hurt barrow. adv1 is ClickBench Q29, so it counts as a regular query."""
    return name.startswith("adv") and name != "adv1"


def rows(name):
    return json.loads((RESULTS / f"{name}.json").read_text())["rows"]


def geomean(ratios):
    return exp(sum(map(log, ratios)) / len(ratios))


def compare(rs, mine, theirs):
    """'wins/ties/losses geometric mean [lost queries]' of `mine` against `theirs`."""
    ratio = {r["query"]: r[theirs] / r[mine] for r in rs if theirs in r}
    lost = [f"{q} {x:.2f}" for q, x in ratio.items() if x < 1 / TIE]
    won = sum(x > TIE for x in ratio.values())
    return f"{won}/{len(ratio) - won - len(lost)}/{len(lost)} of {len(ratio)}, mean {geomean(ratio.values()):.2f}x, lost: {', '.join(lost) or 'none'}"


def queries():
    for name in ("queries", "queries_shuffled"):
        for threads in (1, 8):
            rs = [r for r in rows(name) if r["threads"] == threads]
            # EXPLAIN takes longer than the query itself for adv1, so that query cannot be corrected for planning.
            for r in rs:
                if r["query"] != "adv1":
                    r["native_unplanned"] = max(r["native"] - r["plan"], 1e-3)
            regular = [r for r in rs if not hard(r["query"])]
            groups = {"regular": regular,
                      "ClickBench": [r for r in regular if DATA[r["query"]] == "hits"],
                      "taxi": [r for r in regular if DATA[r["query"]] == "taxi"],
                      "sensors": [r for r in regular if DATA[r["query"]] == "sensors"],
                      "hard": [r for r in rs if hard(r["query"])]}
            for label, group in groups.items():
                print(f"{name} {threads}T {label}: fresh/native {compare(group, 'fresh', 'native')}")
                if name == "queries" and label in ("regular", "hard"):
                    print(f"    warm/native {compare(group, 'warm', 'native')}")
                    print(f"    fresh/parquet {compare(group, 'fresh', 'parquet')}")
                    print(f"    fresh/native without planning {compare(group, 'fresh', 'native_unplanned')}")


if __name__ == "__main__":
    queries()
    print("cold 8T: barrow/native", compare(rows("cold"), "barrow", "native"))
    print("cold 8T: barrow/parquet", compare(rows("cold"), "barrow", "parquet"))
