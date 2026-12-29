"""Records the bytes of a real footer, and how large the footers of a very wide table are. Both are for the figure `footer`.

    .venv/bin/python docsite/record_footer.py

The file is the one of anatomy() in record.py: 300,000 taxi trips with 6 columns. The script stops when its footer is not
the one that recorded/anatomy.json describes. The wide table has 10,000 columns. bench/wide.py writes it, in barrow and in
Parquet, and this script reads only the footers."""

import json
import struct
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path[:0] = [str(ROOT / "bench"), str(ROOT / "python")]

RECORDED = Path(__file__).resolve().parent / "recorded"


# ---- Thrift, the notation of the metadata of Parquet ----

def _varint(raw: bytes, at: int) -> tuple[int, int]:
    value = shift = 0
    while True:
        byte = raw[at]
        value |= (byte & 127) << shift
        at, shift = at + 1, shift + 7
        if byte < 128:
            return value, at


def _value(raw: bytes, at: int, kind: int):
    if kind in (1, 2):
        return kind == 1, at
    if kind == 3:
        return raw[at], at + 1
    if kind in (4, 5, 6):
        value, at = _varint(raw, at)
        return value >> 1 ^ -(value & 1), at
    if kind == 7:
        return struct.unpack_from("<d", raw, at)[0], at + 8
    if kind == 8:
        size, at = _varint(raw, at)
        return raw[at:at + size], at + size
    if kind == 9:
        size, item, at = raw[at] >> 4, raw[at] & 15, at + 1
        if size == 15:
            size, at = _varint(raw, at)
        out = []
        for _ in range(size):
            value, at = _value(raw, at, item)
            out.append(value)
        return out, at
    if kind == 12:
        return read_struct(raw, at)
    raise ValueError(f"no Thrift type {kind} was expected here")


def read_struct(raw: bytes, at: int) -> tuple[dict, int]:
    """A struct of Thrift's compact protocol as {number of the field: value}, with its end under "end", and that end."""
    out, field = {}, 0
    while raw[at]:
        kind, step = raw[at] & 15, raw[at] >> 4
        at += 1
        if step:
            field += step
        else:
            value, at = _varint(raw, at)
            field = value >> 1 ^ -(value & 1)
        out[field], at = _value(raw, at, kind)
    out["end"] = at + 1
    return out, at + 1


# ---- the two files ----

def small() -> dict:
    """The first 8 bytes of the file, and all bytes from its footer to its end."""
    import common

    import barrow as bw
    seen = json.loads((RECORDED / "anatomy.json").read_text())
    table = common.dataset("taxi").select([c["name"] for c in seen["columns"]]).slice(0, seen["rows"])
    with tempfile.TemporaryDirectory() as folder:
        path = Path(folder) / "trips.brw"
        bw.write_table(table, path)
        raw = path.read_bytes()
    at = seen["footer"]["offset"]
    same = len(raw) == seen["bytes"] and struct.unpack_from("<QQQ", raw, len(raw) - 32) == (at, seen["footer"]["length"], int(seen["footer"]["checksum"], 16))
    if not same:
        raise SystemExit("this is not the file of recorded/anatomy.json: run record.py anatomy first")
    return {"at": at, "head": raw[:8].hex(), "bytes": raw[at:].hex()}


def wide() -> dict:
    """The footers of the same table in barrow and in Parquet. `chunks_at` is where the records of the column chunks begin in
    Parquet's footer, and `ends` where some of them end, always from the start of the footer."""
    import common
    barrow, parquet = common.OUT / "wide.brw", common.OUT / "wide.pyarrow-zstd.parquet"
    with open(barrow, "rb") as f:
        f.seek(-32, 2)
        footer, length, *_ = struct.unpack("<QQQI4s", f.read(32))
        f.seek(footer)
        rows, columns, groups, _, _, strings, _ = struct.unpack("<QIIIIQQ", f.read(40))
    with open(parquet, "rb") as f:
        f.seek(-8, 2)
        size = struct.unpack("<I", f.read(4))[0]
        f.seek(-8 - size, 2)
        meta, _ = read_struct(f.read(size), 0)
    chunks = meta[4][0][1]              # of the first row group
    assert len(meta[4]) == groups == 1 and len(chunks) == columns
    return {"rows": rows, "columns": columns, "row_groups": groups, "barrow": {"footer": length, "strings": strings},
            "parquet": {"footer": size, "schema_end": meta[2][-1]["end"], "first_end": chunks[0]["end"], "last_end": chunks[-1]["end"],
                        "ends": {i: chunks[i]["end"] for i in range(0, columns, 500)}}}


if __name__ == "__main__":
    text = json.dumps({"small": small(), "wide": wide()}, separators=(",", ":"))
    (RECORDED / "footer.json").write_text(text + "\n")
    print(f"footer: {len(text):,} bytes")
