"""The headline numbers, computed from bench/results/*.json. Run after the other scripts."""

import json
from math import exp, log

from common import RESULTS
from queries import QUERIES

DATA = {q.name: q.data for q in QUERIES}
TIE = 1.1   # within 10% counts as a tie


def rows(name):
    return json.loads((RESULTS / f"{name}.json").read_text())["rows"]


def geomean(ratios):
    return exp(sum(map(log, ratios)) / len(ratios))


def compare(rs, mine, theirs):
    """'wins/ties/losses geometric mean [lost queries]' of `mine` against `theirs`."""
    ratio = {r["query"]: r[theirs] / r[mine] for r in rs if r.get(theirs) and r.get(mine)}
    lost = [f"{q} {x:.2f}" for q, x in ratio.items() if x < 1 / TIE]
    won = sum(x > TIE for x in ratio.values())
    return f"{won}/{len(ratio) - won - len(lost)}/{len(lost)} of {len(ratio)}, mean {geomean(ratio.values()):.2f}x, lost: {', '.join(lost) or 'none'}"


def queries():
    for name in ("queries", "queries_shuffled"):
        for threads in (1, 8):
            rs = [r for r in rows(name) if r["threads"] == threads]
            regular = [r for r in rs if not r["query"].startswith("adv")]
            groups = {"regular": regular, "regular, no sensors": [r for r in regular if DATA[r["query"]] != "sensors"],
                      "adversarial": [r for r in rs if r["query"].startswith("adv")]}
            for label, group in groups.items():
                print(f"{name} {threads}T {label}: fresh/native {compare(group, 'fresh', 'native')}")
                if name == "queries" and label != "regular, no sensors":
                    print(f"    warm/native {compare(group, 'warm', 'native')}")
                    print(f"    fresh/parquet {compare(group, 'fresh', 'parquet')}")


if __name__ == "__main__":
    queries()
    print("cold 8T: barrow/native", compare(rows("cold"), "barrow", "native"))
    print("cold 8T: barrow/parquet", compare(rows("cold"), "barrow", "parquet"))
