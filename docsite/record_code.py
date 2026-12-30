"""Records how large the parts of the repository are, and how many tests there are. It runs no test: pytest only lists them.

    .venv/bin/python docsite/record_code.py

Writes recorded/code.json:

commit    the version that was counted
files     lines of each file of the core and of the Python layer
groups    lines of the parts: core, engine (the files exec* and top.c), kernels, zstd, python, tests_c, tests_py, bench
tests     `default` and `long`: the Python tests of `make test-py` and those that only `make test-long` runs, in all and by
          file; `programs`: the C tests, each a program of its own"""

import json
import re
import subprocess
from collections import Counter
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
GROUPS = {"core": ["src/*.c", "src/*.h"], "engine": ["src/exec*", "src/top.c"], "kernels": ["src/kernels/*.[ch]"], "zstd": ["src/zstd/**/*.[ch]"],
          "python": ["python/barrow/*.py"], "tests_c": ["tests/c/*.c"], "tests_py": ["tests/py/*.py"], "bench": ["bench/*.py"]}


def lines(path: Path) -> int:
    return len(path.read_text(errors="replace").splitlines())


def tests(marker: str) -> Counter:
    """The number of Python tests in each file."""
    out = subprocess.run([ROOT / ".venv/bin/python", "-m", "pytest", "--collect-only", "-q", "-p", "no:cacheprovider", "-m", marker, "tests/py"],
                         cwd=ROOT, capture_output=True, text=True, check=True).stdout
    return Counter(re.findall(r"^tests/py/(\w+\.py)::", out, re.M))


def main() -> None:
    default, long = tests("not long"), tests("long")
    out = {
        "commit": subprocess.run(["git", "rev-parse", "--short", "HEAD"], cwd=ROOT, capture_output=True, text=True, check=True).stdout.strip(),
        "files": {str(p.relative_to(ROOT)): lines(p) for pattern in ("src/*.[ch]", "include/*.h", "python/barrow/*.py") for p in sorted(ROOT.glob(pattern))},
        "groups": {name: sum(lines(p) for pattern in patterns for p in ROOT.glob(pattern)) for name, patterns in GROUPS.items()},
        "tests": {"default": default.total(), "long": long.total(), "programs": len(list(ROOT.glob("tests/c/test_*.c"))),
                  "files": {name: {"default": default[name], "long": long[name]} for name in sorted(default | long)}},
    }
    text = json.dumps(out, separators=(",", ":"))
    (Path(__file__).resolve().parent / "recorded" / "code.json").write_text(text + "\n")
    print(text)


if __name__ == "__main__":
    main()
