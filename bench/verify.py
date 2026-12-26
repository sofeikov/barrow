"""What it costs to compare each column chunk with its checksum before its first use.

    python bench/verify.py [memory] [few] [again] [wide] [cold], all by default; from half a minute to 5 minutes each

Each case runs with and without the check in turns, so both see the same noise. All but `again` use a new file handle for
each run. The times are the fastest of all rounds, and `cpu` is the CPU time of all threads.

memory  the queries of queries.py, `take`, full scans, and small files, all in the page cache
few     calls that need few bytes of large chunks, in the page cache: the worst for the check, which reads whole chunks
again   scans with a handle that has read the same chunks before, in the page cache
wide    the table of wide.py with 10,000 columns, in the page cache
cold    some of these when no page of the file is in the page cache: see cold.py. `read` is what is there afterwards, so what
        was read from the disk, with the reading ahead of the system. The disk may have a cache of its own.
"""

import gc
import math
import sys
import time

import common
import numpy as np
import pyarrow as pa
import pyarrow.compute as pc
from cold import NAMES, evict, in_cache
from queries import LARGE, QUERIES
from takes import COLUMNS

import barrow as bw
from barrow import col

THREADS = (1, 8)
ROWS = (1, 100, 10_000)
FOUR = ["c00001", "c04002", "c07003", "c09001"]     # of the wide table
rows = []


def compare(where: str, what: str, threads: int, run, *, seconds: float = 0.25, least: int = 5, path=None) -> None:
    """Time run(verify) for both, for so many seconds and at least so many rounds. With `path`, the file is dropped from
    the page cache before each run."""
    times, cpu, read, left = ({True: [], False: []} for _ in range(4))
    run(False), run(True)
    end = time.perf_counter() + seconds
    while len(times[True]) < least or (time.perf_counter() < end and len(times[True]) < 500):
        for verify in ((True, False) if len(times[True]) % 2 else (False, True)):
            if path:
                left[verify].append(evict(path))
            gc.collect(0)
            gc.disable()
            c, t = time.process_time(), time.perf_counter()
            got = run(verify)
            times[verify].append(time.perf_counter() - t)
            cpu[verify].append(time.process_time() - c)
            gc.enable()
            if path:
                read[verify].append(in_cache(path))
            del got
    row = {"data": where, "what": what, "threads": threads, "rounds": len(times[True])}
    for name, verify in (("off", False), ("on", True)):
        row |= {f"{name}_ms": min(times[verify]) * 1e3, f"{name}_cpu_ms": min(cpu[verify]) * 1e3}
        if path:
            row |= {f"{name}_read": float(np.median(read[verify])), f"{name}_left": max(left[verify])}
    rows.append(row)
    print(f"{where:<7}{what:<28}{threads:2}{row['off_ms']:10.3f}{row['on_ms']:10.3f}{row['on_ms'] / row['off_ms']:7.2f}x"
          f"{row['off_cpu_ms']:10.3f}{row['on_cpu_ms']:10.3f}{row['on_cpu_ms'] / row['off_cpu_ms']:7.2f}x"
          + (f"{row['off_read'] / 1e6:9.2f}{row['on_read'] / 1e6:9.2f}" if path else ""), flush=True)


def query(q, dims, threads):
    path = common.brw(q.data)

    def run(verify):
        with bw.open(path, verify=verify) as f:
            return q.run(f, dims[verify], threads)
    return run


def take(path, columns, n, threads):
    """Rows at the same places for both, and at other ones in the next round."""
    with bw.open(path) as f:
        total = f.num_rows
    wanted = [np.sort(np.random.default_rng(k).choice(total, n, replace=False)) for k in range(8)]
    calls = {True: 0, False: 0}

    def run(verify):
        calls[verify] += 1
        with bw.open(path, verify=verify) as f:
            return f.take(wanted[calls[verify] % 8], columns, threads=threads)
    return run


def scan(path, columns, threads):
    def run(verify):
        with bw.open(path, verify=verify) as f:
            return f.scan(columns, threads=threads).to_arrow()
    return run


def opening(path):
    def run(verify):
        bw.open(path, verify=verify).close()
    return run


def memory() -> None:
    dims = {v: {"zones": bw.open(common.brw("zones"), verify=v)} for v in (True, False)}
    for threads in THREADS:
        for q in QUERIES + LARGE:
            compare("memory", f"query {q.name}", threads, query(q, dims, threads))
    for data, columns in COLUMNS.items():
        for n in ROWS:
            for threads in THREADS:
                compare("memory", f"take {n} {data}", threads, take(common.brw(data), columns, n, threads))
    for data in ("hits", "taxi", "sensors", "zones"):
        for threads in THREADS:
            compare("memory", f"scan {data}", threads, scan(common.brw(data), None, threads), least=3)
    # A column of random floats lies in the file as Arrow has it, so without the check nobody reads it before its user does.
    noise = scan(common.brw("sensors"), ["noise"], 1)
    compare("memory", "scan noise", 1, noise)
    compare("memory", "scan noise, and add it up", 1, lambda verify: pc.sum(noise(verify)["noise"]))
    for data in ("hits", "zones"):
        compare("memory", f"open {data}", 1, opening(common.brw(data)))


def raw() -> pa.Table:
    rng, n = np.random.default_rng(0), 4 << 20
    return pa.table({"x": rng.random(n), "gaps": pa.array(rng.random(n), mask=rng.random(n) < 0.1), "id": np.arange(n)})


def few() -> None:
    sensors, large = common.brw("sensors"), common.written(common.OUT / "raw.brw", raw, rg_rows=1 << 20)
    spread = np.arange(5, 8_000_000, 80_000)

    def fresh(path, use):
        def run(verify):
            with bw.open(path, verify=verify) as f:
                return use(f)
        return run
    for threads in THREADS:
        for what, path, use in (
            ("take 1 noise", sensors, lambda f: f.take([4_000_001], ["noise"], threads=threads)),
            ("take 100 noise", sensors, lambda f: f.take(spread, ["noise"], threads=threads)),
            ("take 1, groups of 1M", large, lambda f: f.take([1_500_000], ["x"], threads=threads)),
            ("scan 1 row, groups of 1M", large, lambda f: f.scan(["x"], where=col("id") == 1_500_000, threads=threads).to_arrow()),
            ("query count of null floats", large, lambda f: f.query(bw.count(), where=col("gaps").is_null(), threads=threads)),
        ):
            compare("few", what, threads, fresh(path, use))


def again() -> None:
    f = {(data, v): bw.open(common.brw(data), verify=v) for data in ("hits", "taxi", "sensors") for v in (True, False)}
    for threads in THREADS:
        for what, data, columns in (("noise", "sensors", ["noise"]), ("two ids of hits", "hits", ["UserID", "WatchID"]),
                                    ("sensors", "sensors", None), ("taxi", "taxi", None), ("hits", "hits", None)):
            compare("again", f"scan {what}", threads, lambda v: f[data, v].scan(columns, threads=threads).to_arrow())

        def noise(v, **where):
            return f["sensors", v].scan(["noise"], threads=threads, **where)
        compare("again", "scan noise, first batch", threads, lambda v: noise(v).reader().read_next_batch())
        compare("again", "scan noise, 1 row", threads, lambda v: noise(v, where=col("seq") == 4_000_001).to_arrow())
        compare("again", "scan noise, and add it up", threads, lambda v: pc.sum(noise(v).to_arrow()["noise"]))


def wide_file():
    import wide
    return common.written(common.OUT / "wide.brw", wide.make)


def wide() -> None:
    path = wide_file()
    compare("wide", "open", 1, opening(path))
    for threads in THREADS:
        compare("wide", "scan 1 column", threads, scan(path, ["c05001"], threads))
        compare("wide", "scan 100 columns", threads, scan(path, [f"c{i:05}" for i in range(0, 10_000, 100)], threads))
        compare("wide", "take 1, 4 columns", threads, take(path, FOUR, 1, threads))
        compare("wide", "take 1, all columns", threads, take(path, None, 1, threads), least=8)
        compare("wide", "scan all", threads, scan(path, None, threads))


def cold() -> None:
    dims = {v: {"zones": bw.open(common.brw("zones"), verify=v)} for v in (True, False)}
    big = wide_file()
    for threads in THREADS:
        for q in (q for q in QUERIES if q.name in NAMES):
            compare("cold", f"query {q.name}", threads, query(q, dims, threads), path=common.brw(q.data), least=10, seconds=0.6)
        for data, columns in COLUMNS.items():
            for n in ROWS:
                compare("cold", f"take {n} {data}", threads, take(common.brw(data), columns, n, threads), path=common.brw(data), least=10, seconds=0.6)
        for data in ("hits", "taxi", "sensors", "zones"):
            compare("cold", f"scan {data}", threads, scan(common.brw(data), None, threads), path=common.brw(data), least=3)
        compare("cold", "scan noise", threads, scan(common.brw("sensors"), ["noise"], threads), path=common.brw("sensors"), least=25)
        compare("cold", "scan 1 column of wide", threads, scan(big, ["c05001"], threads), path=big, least=25)
        compare("cold", "take 1 wide, 4 columns", threads, take(big, FOUR, 1, threads), path=big, least=25)
        compare("cold", "take 1 wide, all columns", threads, take(big, None, 1, threads), path=big)


def main() -> None:
    parts = {"memory": memory, "few": few, "again": again, "wide": wide, "cold": cold}
    names = sys.argv[1:] or list(parts)
    print(f"{'':<37}{'off ms':>10}{'on ms':>10}{'':>8}{'off cpu':>10}{'on cpu':>10}{'':>8}{'off MB':>9}{'on MB':>9}")
    for name in names:
        parts[name]()
    print()
    for where in names:
        for kind in dict.fromkeys(r["what"].split()[0] for r in rows if r["data"] == where):
            some = [r for r in rows if r["data"] == where and r["what"].split()[0] == kind]
            ratios = {f"{r['what']} ({r['threads']})": r["on_ms"] / r["off_ms"] for r in some}
            worst = max(ratios, key=ratios.get)
            print(f"{where:<7}{kind:<7} {len(some):3} cases, geometric mean {math.exp(sum(map(math.log, ratios.values())) / len(some)):.3f}x,"
                  f" more than 1.1x: {sum(x > 1.1 for x in ratios.values())}, worst {ratios[worst]:.2f}x {worst}")
    common.save("verify", rows)


if __name__ == "__main__":
    main()
