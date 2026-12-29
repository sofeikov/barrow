"""Records what the figures of the chapter on numbers show, next to `shapes` of record.py. Needs the files that
bench/query_times.py writes. The site itself is built from the recorded JSON and does not need them.

    .venv/bin/python docsite/record_numbers.py

dots      the first block of each column of `shapes`: 1,024 values, scaled to whole numbers from 0 to 60
widths    the header of one real packed row group for each of three columns: bits and patches of each block, and what
          one width for all blocks would take"""

import json
import struct
from pathlib import Path

import numpy as np

from record import OUT, _shapes, common        # the same columns, from the same seed

import barrow as bw

ROWS = 131_072
BLOCK = 1024
TOP = 60
PATCH_BYTES = 10            # as src/kernels/_bitpacked.c counts them
BITPACK, SCALE = 2, 9       # encodings, as docs/FORMAT.md numbers them


# ---- dots ----

def dots() -> dict[str, list[int]]:
    out = {}
    for name, (_, values) in _shapes(ROWS).items():
        block = values[:BLOCK].astype(np.float64)
        span = block.max() - block.min()
        out[name] = np.round((block - block.min()) / (span or 1) * TOP).astype(int).tolist()
    return out


# ---- widths ----

class Reader:
    """Reads the parts of a node one after another. Each is padded to 8 bytes."""

    def __init__(self, raw, at: int):
        self.raw, self.at = raw, at

    def take(self, n: int) -> bytes:
        part = bytes(self.raw[self.at:self.at + n])
        self.at += (n + 7) // 8 * 8
        return part

    def narrow(self, n: int) -> list[int]:
        base, width = struct.unpack("<qQ", self.take(16))
        if width == 0:
            return [base] * n
        kind = {1: "u1", 2: "<u2", 4: "<u4", 8: "<i8"}[width]
        return [(base if width < 8 else 0) + int(x) for x in np.frombuffer(self.take(n * width), kind)]


def first_chunk(path: Path, column: str) -> tuple[memoryview, int]:
    """The bytes of a file, and where the root node of the first chunk of a column starts. The column has no nulls."""
    raw = memoryview(np.memmap(path, dtype="u1", mode="r"))
    footer = struct.unpack_from("<Q", raw, len(raw) - 32)[0]
    columns = struct.unpack_from("<I", raw, footer + 8)[0]
    with bw.open(path) as f:
        index = f.column_names.index(column)
    chunk = struct.unpack_from("<Q", raw, footer + 40 + 16 * columns + 64 * index)[0]
    assert struct.unpack_from("<I", raw, chunk + 8)[0] == 0, "a column with nulls"
    return raw, chunk + 16


def one_width(values: np.ndarray) -> dict:
    """The smallest form with one width for all values, with patches where they help: the best window for each width."""
    ordered, best = np.sort(values), None
    for width in range(65):
        inside = np.searchsorted(ordered, ordered + ((1 << width) - 1), side="right") - np.arange(len(ordered)) if width < 63 else np.array([len(ordered)])
        patches = len(ordered) - int(inside.max())
        size = len(ordered) * width // 8 + patches * PATCH_BYTES
        if best is None or size < best["bytes"]:
            best = {"width": width, "patches": patches, "bytes": size}
        if patches == 0:
            return {"clean": {"width": width, "bytes": len(ordered) * width // 8}, "patched": best}


def widths() -> list[dict]:
    wanted = [
        ("Taxi trips, in order", "the start of each trip, in the order of the source file", "taxi.brw", "pickup_datetime"),
        ("The same, shuffled", "the start of each trip, after all rows of the file were put into random order", "taxi.shuffled.brw", "pickup_datetime"),
        ("Visitors' clocks", "the time that the visitor's own clock showed, in the web analytics data", "hits.text-fast.brw", "ClientEventTime"),
    ]
    out = []
    for name, what, file, column in wanted:
        path = common.OUT / file
        raw, at = first_chunk(path, column)
        factor = 1
        if raw[at] == SCALE:
            factor = struct.unpack_from("<Q", raw, at + 24)[0]
            at += 32
        encoding, _, flags, rows, size = struct.unpack_from("<BBHIQ", raw, at)
        assert encoding == BITPACK and not flags & 1, "not packed, or with DELTA blocks"
        blocks, part = (rows + BLOCK - 1) // BLOCK, Reader(raw, at + 16)
        bits = list(part.take(blocks))
        part.narrow(blocks), part.narrow(blocks)
        if flags & 2:
            part.narrow(blocks)
        patches = part.narrow(blocks) if flags & 4 else [0] * blocks
        with bw.open(path) as f:
            values = np.asarray(f.take(np.arange(rows), [column])[column].cast("int64"))
        out.append({"name": name, "what": what, "column": column, "rows": rows, "factor": factor, "widths": bits, "patches": patches,
                    "bytes": size, "one": one_width(values // factor)})
    return out


if __name__ == "__main__":
    text = json.dumps({"rows": ROWS, "dots": dots(), "widths": widths()}, separators=(",", ":"))
    (OUT / "numbers.json").write_text(text + "\n")
    print(f"numbers: {len(text):,} bytes")
