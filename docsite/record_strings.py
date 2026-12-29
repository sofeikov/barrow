"""Records what the chapter about text shows: `docsite/recorded/strings.json`. It needs the library and the ClickBench data.

    .venv/bin/python docsite/record_strings.py

steps      the four columns of long text of ClickBench, written with some of the encodings: how much each idea saves. Then
           the bytes of each row group with the default. Only sizes and counts are kept, no text
order      how many different strings a row group of these columns has, in the stored order and in random order
training   the symbol table of FSST after each round of its training, on the made-up addresses of record.py. This is
           src/fsst.c once more in Python, because the library gives only the last table. It must be the same one"""

import json
import struct
import tempfile
from collections import Counter
from os.path import commonprefix
from pathlib import Path

import numpy as np
import pyarrow as pa
import pyarrow.compute as pc
import pyarrow.parquet as pq
from record import OUT, _addresses, common, symbols

import barrow as bw

LONG = ["URL", "Referer", "OriginalURL", "Title"]
ROWS = 131_072
MOST_ENTRIES = 65_536        # of a dictionary, and at most half as many as rows
STEPS = {       # what the writer may use
    "plain": {"disable": ["dict", "front", "fsst"]},
    "fsst": {"disable": ["dict", "front"]},
    "dict": {"disable": ["front", "fsst"]},
    "dict_front": {"disable": ["fsst"]},
    "dict_fsst": {"disable": ["front"]},
    "fast": {},
    "auto": {"text": "auto"},
    "small": {"text": "small"},
}


# ---- ClickBench ----

def _long_text() -> pa.Table:
    """The columns as common.load_hits() makes them, without the other 101."""
    table = pa.concat_tables(pq.read_table(common.DATA / f"hits_{i}.parquet", columns=LONG) for i in (0, 1))
    return pa.table({name: table[name].cast(pa.string()) for name in LONG}).combine_chunks()


def _shared(column: pa.ChunkedArray) -> dict:
    """What the entries of the dictionaries have in common with the entry before, as cut_shared() in src/node_str.c counts.
    A row group with too many different strings has no dictionary, and does not count."""
    entries = total = shared = 0
    for at in range(0, len(column), ROWS):
        part = column.slice(at, ROWS)
        texts = sorted(s.encode() for s in pc.unique(part).to_pylist())
        if len(texts) > min(MOST_ENTRIES, len(part) // 2):
            continue
        entries += len(texts)
        total += sum(map(len, texts))
        shared += sum(min(len(commonprefix(pair)), 255) for pair in zip(texts, texts[1:]))
    return {"entries": entries, "entry_bytes": total, "shared_bytes": shared}


def _chunk_bytes(path: Path) -> list[int]:
    """The bytes of each row group of a file with one column, from its footer: see docs/FORMAT.md."""
    raw = path.read_bytes()
    footer = struct.unpack_from("<Q", raw, len(raw) - 32)[0]
    groups = struct.unpack_from("<QII", raw, footer)[2]
    return [struct.unpack_from("<QQ", raw, footer + 40 + 16 + 64 * g)[1] for g in range(groups)]


def steps(table: pa.Table) -> list[dict]:
    path, out = Path(tempfile.mkdtemp()) / "x.brw", []
    for name in LONG:
        column = table[name]
        row = {"column": name, "text": pc.sum(pc.binary_length(column)).as_py(), "arrow": column.nbytes, "rows": len(column), **_shared(column)}
        for step, options in STEPS.items():
            bw.write_table(table.select([name]), path, threads=1, **options)
            with bw.open(path) as f:
                row[step] = f.sizes()[name]
            if step == "fast":
                row["chunks"] = _chunk_bytes(path)
        out.append(row)
    path.unlink()
    return out


def order(table: pa.Table) -> list[dict]:
    """The permutation is the one of bench/query_times.py --shuffled."""
    index = np.random.default_rng(1).permutation(len(table))
    out = []
    for name in LONG:
        row = {"column": name}
        for kind, column in (("stored", table[name]), ("random", table[name].combine_chunks().cast(pa.large_string()).take(index))):
            row[kind] = [pc.count_distinct(column.slice(at, ROWS)).as_py() for at in range(0, len(column), ROWS)]
        out.append(row)
    return out


# ---- the training of FSST, as in src/fsst.c ----

SAMPLE_BYTES, PIECE, ROUNDS, GROWING = 32768, 512, 8, 3
M64 = (1 << 64) - 1


def _mix(x: int) -> int:
    for _ in range(2):
        x = ((x ^ x >> 32) * 0xD6E8FEB86659FD93) & M64
    return x ^ x >> 32


def _sample(texts: list[bytes]) -> list[bytes]:
    total = sum(map(len, texts))
    step = total // SAMPLE_BYTES + (total > SAMPLE_BYTES)
    piece = following = size = 0
    rnd, out = 1, []
    for text in texts:
        for at in range(0, len(text), PIECE):
            if piece == following:
                out.append(text[at:at + min(PIECE, SAMPLE_BYTES - size)])
                size += len(out[-1])
                if size == SAMPLE_BYTES:
                    return out
                rnd = _mix(rnd + 1)
                following += 1 if step <= 1 else 1 + rnd % (2 * step - 1)
            piece += 1
    return out


def _cut(table: dict[bytes, int], text: bytes) -> list[bytes]:
    """The symbols that the encoder takes: always the longest one that matches. A byte without a symbol is an escape."""
    out, at = [], 0
    while at < len(text):
        k = next((k for k in range(min(8, len(text) - at), 0, -1) if text[at:at + k] in table), 1)
        out.append(text[at:at + k])
        at += k
    return out


def _size(table: dict[bytes, int], pieces: list[bytes]) -> int:
    return sum(1 if s in table else 2 for text in pieces for s in _cut(table, text))


def _next_table(old: dict[bytes, int], pieces: list[bytes], scale: int) -> dict[bytes, int]:
    one, two = Counter(), Counter()             # a symbol and an escaped byte are different things to the C code
    for text in pieces:
        before = None
        for s in _cut(old, text):
            this = (s, s in old)
            options = [this, (s[:1], False)] if len(s) > 1 else [this]
            for option in options:
                one[option] += 1
                if before:
                    two[before, option] += 1
            before = this
    least = 2 + 3 * sum(map(len, pieces)) // SAMPLE_BYTES
    pays = lambda count, k: count * scale > k + 1
    gain = Counter()
    for (s, _), count in one.items():
        if count >= least and pays(count, len(s)):
            gain[s] += count * (8 if len(s) == 1 else len(s))
    for ((a, _), (b, _)), count in two.items():
        s = (a + b)[:8]
        if count >= least and len(a) < 8 and pays(count, len(s)):
            gain[s] += count * len(s)
    table, slots = {}, set()
    for s in sorted(gain, key=lambda s: (-gain[s], -len(s), int.from_bytes(s, "little"))):
        if len(table) == 255:
            break
        if len(s) >= 3:                         # one symbol to a slot: the better one was first
            slot = (int.from_bytes(s[:3], "little") * 2654435761 & 0xFFFFFFFF) >> 22
            if slot in slots:
                continue
            slots.add(slot)
        table[s] = len(table)
    return table


def training() -> dict:
    recorded = symbols()
    texts = [s.encode() for s in _addresses(recorded["strings"])]
    pieces = _sample(texts)
    scale = sum(map(len, texts)) // sum(map(len, pieces))
    table, best, rounds = {}, None, []
    for round_ in range(ROUNDS + 1):
        some = len(pieces) if round_ >= GROWING else len(pieces) * (round_ + 1) // (GROWING + 1)
        size = _size(table, pieces)
        rounds.append({"symbols": [s.decode() for s in table], "size": size, "seen": sum(map(len, pieces[:some]))})
        if some == len(pieces) and (best is None or size < rounds[best]["size"]):
            best = round_
        if round_ < ROUNDS:
            table = _next_table(table, pieces[:some], scale)
    if rounds[best]["symbols"] != recorded["symbols"]:
        raise SystemExit("this training does not end with the table of the library")
    return {"sample": sum(map(len, pieces)), "pieces": len(pieces), "best": best, "rounds": rounds}


if __name__ == "__main__":
    data = {"training": training()}
    table = _long_text()
    data |= {"steps": steps(table), "order": order(table)}
    text = json.dumps(data, separators=(",", ":"))
    (OUT / "strings.json").write_text(text + "\n")
    print(f"strings: {len(text):,} bytes")
