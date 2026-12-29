"""Records what one flipped bit does to a file. It writes a small file with made-up trips, flips every single bit in the
chunk of one column, one after the other, and asks for the sum of that column, with and without the check. It needs the
library only, and takes a few seconds.

    .venv/bin/python docsite/record_damage.py

Writes recorded/damage.json:

checked, unchecked   how many of the flips gave an error, a wrong sum or the right sum
map                  one letter for each byte, without the check, for the worst that a flip in it does: "w" a wrong sum and
                     no error, "e" an error, "r" the right sum
messages             the errors without the check, with one example each"""

import json
import re
import struct
import sys
import tempfile
from collections import Counter
from pathlib import Path

import numpy as np
import pyarrow as pa

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "python"))

import barrow as bw  # noqa: E402

ROWS, SEED = 2000, 11
COLUMN = 2          # fare


def trips() -> pa.Table:
    """The fare is in whole dollars, so its sum has one exact right answer."""
    rng = np.random.default_rng(SEED)
    miles = np.round(rng.gamma(1.6, 2.2, ROWS) + 0.3, 2)
    return pa.table({"trip": np.arange(ROWS), "miles": miles, "fare": (3 + 2.6 * miles + rng.gamma(1.5, 2, ROWS)).astype(np.int64)})


def chunk(raw: bytes, column: int) -> tuple[int, int]:
    """Offset and length of the chunk of a column in the only row group: see docs/FORMAT.md."""
    footer, = struct.unpack_from("<Q", raw, len(raw) - 32)
    _, columns, groups = struct.unpack_from("<QII", raw, footer)
    assert groups == 1
    return struct.unpack_from("<QQ", raw, footer + 40 + 16 * columns + 64 * column)


def outcome(path: Path, right: int, verify: bool) -> tuple[str, str]:
    try:
        with bw.open(path, verify=verify) as f:
            total = f.query(bw.sum("fare"), threads=1)["sum_fare"][0].as_py()
    except bw.BarrowError as error:
        return "error", str(error).replace(str(path), "trips.brw")
    return ("right" if total == right else "wrong"), str(total)


def main() -> None:
    count = {"checked": Counter(), "unchecked": Counter()}
    letters, messages, wrong = [], {}, []
    with tempfile.TemporaryDirectory() as folder:
        good, bad = Path(folder) / "trips.brw", Path(folder) / "bad.brw"
        bw.write_table(trips(), good)
        raw = good.read_bytes()
        at, size = chunk(raw, COLUMN)
        with bw.open(good) as f:
            right, encoding = f.query(bw.sum("fare"))["sum_fare"][0].as_py(), f.describe("fare")[0]
        for byte in range(at, at + size):
            results = []
            for bit in range(8):
                data = bytearray(raw)
                data[byte] ^= 1 << bit
                bad.write_bytes(data)
                count["checked"][outcome(bad, right, True)[0]] += 1
                kind, text = outcome(bad, right, False)
                count["unchecked"][kind] += 1
                results.append(kind)
                if kind == "error":
                    messages.setdefault(re.sub(r"\d+", "#", text), text)
                elif kind == "wrong":
                    wrong.append(int(text))
            letters.append("w" if "wrong" in results else "e" if "error" in results else "r")
    out = {"rows": ROWS, "file_bytes": len(raw), "bytes": size, "bits": 8 * size, "encoding": encoding, "right": right, "least": min(wrong), "most": max(wrong),
           **{way: {kind: c[kind] for kind in ("error", "wrong", "right")} for way, c in count.items()}, "map": "".join(letters), "messages": list(messages.values())}
    text = json.dumps(out, separators=(",", ":"))
    (Path(__file__).resolve().parent / "recorded" / "damage.json").write_text(text + "\n")
    print(text)


if __name__ == "__main__":
    main()
