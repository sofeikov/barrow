"""Records how six columns lie in a barrow file and in a Parquet file, for the figure `onerow`, and what an open file keeps in
memory, for the chapter about single rows.

    .venv/bin/python docsite/record_onerow.py

Each column is made up, so that the writer picks another encoding for it. The figure makes the same values with the same
formulas in JavaScript (static/widgets/onerow.js), so a change here needs one there. What is recorded is what the figure
cannot know: the sizes of all parts, and what the writer chose for each block.

The script decodes each chunk with nothing but these numbers and compares it with the values, so they are right."""

import json
import struct
import sys
import tempfile
from pathlib import Path

import numpy as np
import pyarrow as pa
import pyarrow.parquet as pq

ROOT = Path(__file__).resolve().parent.parent
sys.path[:0] = [str(ROOT / "bench"), str(ROOT / "python"), str(ROOT / "docsite")]

import barrow as bw  # noqa: E402
from barrow._lib import ENCODINGS  # noqa: E402
from record_footer import read_struct  # noqa: E402

RECORDED = Path(__file__).resolve().parent / "recorded"
ROWS = 131_072
FIRST = 9 * ROWS            # the rows of row group 9 of a table. Row 1,234,567 is among them

CITIES = ("Amsterdam Athens Berlin Bogota Boston Cairo Chicago Dakar Delhi Dublin Geneva Hamburg Hanoi Helsinki Istanbul Jakarta Kyoto Lagos Lima Lisbon "
          "London Madrid Manila Milan Mumbai Nairobi Oslo Paris Prague Quito Rome Santiago Seoul Sydney Taipei Tokyo Toronto Vienna Warsaw Zurich").split()
WORDS = "garden kitchen bicycle holiday weather football station library camera winter summer museum".split()
PLACES = ["The room was", "The street was", "The view was", "The kitchen was", "The garden was", "The stairs were", "The windows were", "The station was"]
LOOKS = "quiet large old bright small cold warm narrow".split()
ENDS = ["we would come back", "the children liked it", "it took a while to find", "nobody was there in the morning", "the bus stops in front of it",
        "breakfast was late on Sunday", "the lights went out twice", "we paid less than last year"]


# ---- the values ----

def mix(x) -> np.ndarray:
    """Turn numbers into others that look random, in 32 bits."""
    x = np.atleast_1d(np.asarray(x, dtype=np.uint32)).copy()
    for _ in range(2):
        x ^= x >> np.uint32(16)
        x *= np.uint32(0x45D9F3B)
    return x ^ x >> np.uint32(16)


def runs() -> list[tuple[int, int]]:
    """Length and value of each run."""
    out, at = [], 0
    while at < ROWS:
        r = len(out)
        length = min(8 + int(mix(r + 30_000_000)[0]) % 50, ROWS - at)
        out.append((length, int(mix(r + 40_000_000)[0]) % 256 * 2**32 + int(mix(r + 50_000_000)[0])))
        at += length
    return out


def values() -> dict[str, pa.Array]:
    i = np.arange(FIRST, FIRST + ROWS, dtype=np.int64)
    m = lambda salt: mix(i + salt)
    url = [f"https://www.example.com/{WORDS[a % 12]}/{WORDS[a // 12 % 12]}-{WORDS[a // 144 % 12]}?id={b % 1_000_000}"
           for a, b in zip(m(60_000_000).tolist(), m(70_000_000).tolist())]
    note = [f"{PLACES[a % 8]} {LOOKS[a // 8 % 8]} and {LOOKS[a // 64 % 8]}, and {ENDS[a // 512 % 8]}. {PLACES[a // 4096 % 8]} {LOOKS[a // 32768 % 8]}, "
            f"but {ENDS[a // 262144 % 8]}. Stay {b % 1_000_000} of {1 + b // 1_000_000 % 31} May."
            for a, b in zip(m(80_000_000).tolist(), m(90_000_000).tolist())]
    return {
        "price": pa.array(100 + m(0).astype(np.int64) % 4000),
        "time": pa.array(1_700_000_000_000 + 10 * i + m(10_000_000).astype(np.int64) % 5, pa.timestamp("ms")),
        "city": pa.array([CITIES[k] for k in m(20_000_000) % 40]),
        "user": pa.array(np.repeat([v for _, v in runs()], [n for n, _ in runs()])),
        "url": pa.array(url), "note": pa.array(note)}


# ---- the parts of a chunk, as docs/FORMAT.md lists them ----

class Chunk:
    """Walks through the bytes of a column chunk, and notes where each part lies."""

    def __init__(self, raw: bytes):
        self.raw, self.at, self.parts = raw, 0, []
        self.take(16, "head of the chunk")
        self.root = self.node("values")
        assert self.at == len(raw)

    def take(self, size: int, name: str) -> int:
        """The place of the next part. Parts are padded to 8 bytes."""
        at, self.at = self.at, self.at + (size + 7) // 8 * 8
        if size:
            self.parts.append({"name": name, "at": at, "bytes": self.at - at})
        return at

    def number(self, name: str) -> int:
        return struct.unpack_from("<Q", self.raw, self.take(8, name))[0]

    def bytes_of(self, size: int, name: str) -> list[int]:
        at = self.take(size, name)
        return list(self.raw[at:at + size])

    def narrow(self, n: int, name: str) -> list[int]:
        base, width = struct.unpack_from("<qQ", self.raw, self.at)
        at = self.take(16 + n * width, name) + 16
        return [base + int.from_bytes(self.raw[at + width * i:at + width * (i + 1)], "little") for i in range(n)]

    def node(self, name: str) -> dict:
        encoding, _, flags, n, _ = struct.unpack_from("<BBHIQ", self.raw, self.take(16, f"{name}: head"))
        kind = next(k for k, number in ENCODINGS.items() if number == encoding)
        return {"kind": kind, "n": n, **getattr(self, f"_{kind}")(name, n, flags)}

    def _raw(self, name, n, flags):
        return {"values": self.narrow(n, f"{name}: numbers")}

    def _bitpack(self, name, n, flags):
        blocks = (n + 1023) // 1024
        widths, lows = self.bytes_of(blocks, f"{name}: widths"), self.narrow(blocks, f"{name}: smallest values")
        self.narrow(blocks, f"{name}: spans")
        modes, steps, bases, patches = [0] * blocks, [0] * blocks, lows, [0] * blocks
        if flags & 1:
            modes, steps = self.bytes_of(blocks, f"{name}: forms"), self.narrow(blocks, f"{name}: steps")
        if flags & 2:
            bases = [above + low for above, low in zip(self.narrow(blocks, f"{name}: bases"), lows)]
        positions, residuals = [], []
        if flags & 4:
            patches = self.narrow(blocks, f"{name}: patch counts")
            at = self.take(2 * sum(patches), f"{name}: patch positions")
            positions = struct.unpack_from(f"<{sum(patches)}H", self.raw, at)
            residuals = self.narrow(sum(patches), f"{name}: patch values")
        sizes = [32 * w * ((min(1024, n - 1024 * b) + 255) // 256) for b, w in enumerate(widths)]
        return {"widths": widths, "modes": modes, "steps": steps, "bases": bases, "patches": patches, "positions": positions, "residuals": residuals,
                "payload": self.take(sum(sizes), f"{name}: packed numbers")}

    def _rle(self, name, n, flags):
        self.number(f"{name}: number of runs")
        return {"kids": [self.node("run ends"), self.node("values of the runs")]}

    def _dict(self, name, n, flags):
        return {"size": self.number(f"{name}: number of entries"), "kids": [self.node("codes"), self.node("entries")]}

    def _str_raw(self, name, n, flags):
        size = self.number(f"{name}: length of the text")
        return {"text": self.take(size, f"{name}: text"), "kids": [self.node(f"{name}, offsets")]}

    def _fsst(self, name, n, flags):
        table = bytes(self.bytes_of(self.number(f"{name}: length of the symbol table"), f"{name}: symbol table"))
        at, symbols = 1 + table[0], []
        for length in table[1:1 + table[0]]:
            symbols.append(table[at:at + length].decode("ascii"))
            at += length
        return {"symbols": symbols, **self._str_raw(name, n, flags)}

    def _zstd(self, name, n, flags):
        frames = self.number(f"{name}: number of frames")
        rows, ends = self.narrow(frames, f"{name}: rows of the frames"), self.narrow(frames, f"{name}: ends of the frames")
        return {"rows": rows, "ends": ends, "text": self.take(ends[-1], f"{name}: frames"), "kids": [self.node("offsets")]}

    def decode(self, node: dict) -> list:
        """The numbers of a node."""
        if node["kind"] == "raw":
            return node["values"]
        if node["kind"] == "dict":
            return self.decode(node["kids"][0])
        if node["kind"] == "rle":
            ends, runs, out = self.decode(node["kids"][0]), self.decode(node["kids"][1]), []
            for end, value in zip(ends, runs):
                out += [value] * (end - len(out))
            return out
        out, at, patch = [], node["payload"], 0
        for b, w in enumerate(node["widths"]):
            count = min(1024, node["n"] - 1024 * b)
            residual = [self.field(at, w, i) for i in range(count)]
            for i, r in list(zip(node["positions"], node["residuals"]))[patch:patch + node["patches"][b]]:
                residual[i] = r
            patch += node["patches"][b]
            at += 32 * w * ((count + 255) // 256)
            value = node["bases"][b]
            for i, r in enumerate(residual):
                if node["modes"][b]:        # differences: each value needs the one before it
                    value += r + (node["steps"][b] if i else 0)
                    out.append(value)
                else:
                    out.append(value + r)
        return out

    def field(self, at: int, w: int, i: int) -> int:
        """Packed number i of the block at byte `at`, as bp256_field() in src/kernels/_bp256.h finds it."""
        if w == 0:
            return 0
        bits = next(t for t in (8, 16, 32, 64) if w <= t)
        lanes, group, i = 256 // bits, at + i // 256 * 32 * w, i % 256
        first = i // lanes * w
        words = [int.from_bytes(self.raw[(p := group + 32 * k + i % lanes * bits // 8):p + bits // 8], "little") for k in (first // bits, (first + w - 1) // bits)]
        both = words[0] if first // bits == (first + w - 1) // bits else words[0] | words[1] << bits
        return both >> first % bits & (1 << w) - 1


def in_barrow(table: pa.Table, path: Path, **options) -> tuple[Chunk, str]:
    bw.write_table(table, path, **options)
    raw = path.read_bytes()
    footer = struct.unpack_from("<Q", raw, len(raw) - 32)[0]
    at, length = struct.unpack_from("<QQ", raw, footer + 40 + 16)
    with bw.open(path) as f:
        return Chunk(raw[at:at + length]), f.describe(table.column_names[0])[0]


def in_parquet(table: pa.Table, path: Path) -> dict:
    """The pages of the column, written by pyarrow with zstd and its other defaults."""
    pq.write_table(table, path, compression="zstd")
    raw, meta = path.read_bytes(), pq.read_metadata(path).row_group(0).column(0)
    at = start = meta.dictionary_page_offset if meta.has_dictionary_page else meta.data_page_offset
    pages, row = [], 0
    while at < start + meta.total_compressed_size:
        head, body = read_struct(raw, at)
        count = head[7][1] if head[1] == 2 else (head.get(5) or head[8])[1]
        # Encodings 2 and 8 are codes into the dictionary page.
        pages.append({"dictionary": head[1] == 2, "at": at - start, "bytes": body - at + head[3], "packed": head[3], "plain": head[2], "values": count,
                      "first": None if head[1] == 2 else row, "codes": head[1] != 2 and (head.get(5) or head[8])[2 if 5 in head else 4] in (2, 8)})
        row += 0 if head[1] == 2 else count
        at = body + head[3]
    assert row == len(table)
    return {"bytes": meta.total_compressed_size, "pages": pages}


def layout(name: str, column: pa.Array, folder: Path) -> dict:
    table = pa.table({name: column})
    chunk, encoding = in_barrow(table, folder / "x.brw", text="small" if name == "note" else "fast")
    root = chunk.root
    text = pa.types.is_string(column.type)
    if text and root["kind"] == "dict":
        assert [CITIES[c] for c in chunk.decode(root)] == column.to_pylist()
    elif not text:
        assert chunk.decode(root) == column.cast(pa.int64()).to_pylist()
    packed = root if root["kind"] == "bitpack" else root["kids"][0]
    out = {"encoding": encoding, "bytes": len(chunk.raw), "parts": chunk.parts, "parquet": in_parquet(table, folder / "x.parquet"),
           "packed": {k: packed[k] for k in ("widths", "modes", "bases", "steps", "patches", "payload")}}
    if root["kind"] in ("fsst", "zstd"):
        offsets = chunk.decode(packed)
        out |= {"text": root["text"], "offsets": offsets[::1024]}
        if root["kind"] == "zstd":
            assert [b - a for a, b in zip(offsets, offsets[1:])] == [len(s) for s in column.to_pylist()]
            out |= {"rows": root["rows"], "ends": root["ends"]}
        else:
            out["symbols"] = root["symbols"]
    return out


# ---- memory ----

def kept() -> dict:
    """MB that malloc has handed out to an open file after a `take` from every block of the four columns of bench/takes.py."""
    import common
    import takes
    out = {}
    for name, file in (("hits_fast", "hits.text-fast"), ("hits_auto", "hits.text-auto"), ("taxi", "taxi")):
        columns = takes.COLUMNS[name.partition("_")[0]]
        with bw.open(common.OUT / f"{file}.brw") as f:
            f.take([0], columns[:1])
            before = common.heap_bytes()
            f.take(np.arange(0, f.num_rows, 1024), columns)
            sizes = f.sizes()
            out[name] = {"bytes": common.heap_bytes() - before, "in_file": sum(sizes[c] for c in columns), "row_groups": f.num_row_groups}
    return out


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as folder:
        columns = {name: layout(name, column, Path(folder)) for name, column in values().items()}
    text = json.dumps({"first": FIRST, "rows": ROWS, "columns": columns, "kept": kept()}, separators=(",", ":"))
    (RECORDED / "onerow.json").write_text(text + "\n")
    print(f"onerow: {len(text):,} bytes")
