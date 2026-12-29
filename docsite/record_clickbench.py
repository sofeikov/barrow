"""Records the text of the 43 ClickBench queries, which the figure `sqltimes` shows beside their times.

    python3 docsite/record_clickbench.py

It takes the queries from bench/clickbench.py and needs neither the library nor the data."""

import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "bench"))

from clickbench import QUERIES  # noqa: E402

OUT = Path(__file__).resolve().parent / "recorded" / "clickbench.json"


def shown(sql: str) -> str:
    """Q29 adds up one column 90 times, and the first two sums tell enough. Q19 looks for one user, whose number need not
    be on a web page."""
    sql = re.sub(r"(SUM\(ResolutionWidth \+ 1\)), .*SUM\(ResolutionWidth \+ 89\)", r"\1, ... 88 more sums", sql)
    return re.sub(r"UserID = \d+", "UserID = ...", sql)


def main() -> None:
    queries = [{"query": f"Q{i}", "sql": shown(sql)} for i, sql in enumerate(QUERIES)]
    assert len(queries) == 43 and max(len(q["sql"]) for q in queries) < 500
    OUT.write_text(json.dumps(queries, separators=(",", ":")) + "\n")
    print(f"{OUT.name}: {OUT.stat().st_size:,} bytes")


if __name__ == "__main__":
    main()
