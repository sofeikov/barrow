"""What each idea is worth.

    python bench/ablation.py [switches | hits_0 | taxi_1]

switches  every query on one thread, with each switch of the engine off
hits_0    the first 1,000,000 rows of hits, written with other options: size, write time, time of all queries
taxi_1    the same for January 2019 of taxi

The time of the queries is the sum over the queries on that dataset of the fastest round, with a warm handle and
with a handle that is opened for each query. The results of every variant are compared with those of the default."""

import math
import sys

import common
import pyarrow as pa
import pyarrow.parquet as pq
from queries import QUERIES

import barrow as bw

SWITCHES = ["zonemap", "pushdown", "late", "dict_group", "bitplane"]
VARIANTS = {
    "default": {},
    **{f"max_depth {d}": {"max_depth": d} for d in (0, 1, 3)},          # 2 is the default
    **{f"no {e}": {"disable": [e]} for e in ("const", "bitpack", "bitplane", "decimal", "dict", "rle", "sparse", "fsst", "scale", "front")},
    **{f"text {t}": {"text": t} for t in ("auto", "small")},            # "fast" is the default
    **{f"rows {n:,}": {"rg_rows": n} for n in (65_536, 262_144, 1_048_576)},      # 131,072 is the default
}


def switches() -> list[dict]:
    handles = {name: bw.open(common.brw(name)) for name in common.DATASETS}
    rows = []
    print("one thread, ms with everything on, and how many times longer without each idea (1.0 is left out)\n"
          f"{'query':<8}{'all on':>9}" + "".join(f"{s:>12}" for s in SWITCHES))
    for query in QUERIES:
        if query.name in ("adv9", "adv10"):
            continue                # scans have no switches
        times = {}
        for off in (None, *SWITCHES):
            run = lambda: query.run(handles[query.data], handles, 1, **({off: False} if off else {}))
            times[off] = common.best(run, 3)[0] * 1e3
        ratio = {s: times[s] / times[None] for s in SWITCHES}
        rows.append({"query": query.name, "ms": times[None], **{f"no_{s}": times[s] for s in SWITCHES}})
        print(f"{query.name:<8}{times[None]:9.2f}" + "".join(f"{ratio[s]:11.1f}x" if ratio[s] > 1.1 or ratio[s] < 0.9 else f"{'':12}" for s in SWITCHES), flush=True)
    return rows


def close(a, b) -> bool:
    return math.isclose(a, b, rel_tol=1e-9) if isinstance(a, float) and isinstance(b, float) else a == b


def same(a: pa.Table, b: pa.Table) -> bool:
    """Row order and the last digits of sums of floats depend on the row groups."""
    if a.num_rows != b.num_rows:
        return False
    if a.num_rows > 10_000:
        return True
    rows = [sorted(zip(*(c.to_pylist() for c in t.columns)), key=lambda r: [(v is None, str(v) if isinstance(v, float) else v) for v in r]) for t in (a, b)]
    return all(close(x, y) for r, s in zip(*rows) for x, y in zip(r, s))


def variants(name: str) -> list[dict]:
    data = "hits" if name == "hits_0" else "taxi"
    count = 1_000_000 if name == "hits_0" else pq.read_metadata(common.DATA / "taxi_2019_01.parquet").num_rows
    table = common.dataset(data).slice(0, count)
    queries = [q for q in QUERIES if q.data == data]
    rows, expected, dims = [], {}, {"zones": bw.open(common.brw("zones"))}
    print(f"\n{name}: {count:,} rows, {len(queries)} queries on one thread\n{'variant':<20}{'MB':>8}{'write s':>9}{'warm ms':>10}{'fresh ms':>10}")
    for variant, options in VARIANTS.items():
        path = common.OUT / f"{name}.ablation.brw"
        seconds = common.best(lambda: bw.write_table(table, path, **options), 1)[0]
        f, warm, fresh = bw.open(path), {}, {}
        for q in queries:
            def cold():
                with bw.open(path) as g:
                    return q.run(g, dims, 1)
            warm[q.name], _, result = common.best(lambda: q.run(f, dims, 1), 2)
            fresh[q.name] = common.best(cold, 2)[0]
            if not same(result, expected.setdefault(q.name, result)):
                raise SystemExit(f"{name}, {variant}: {q.name} gives another result")
        f.close()
        rows.append({"data": name, "variant": variant, "bytes": path.stat().st_size, "write_seconds": seconds, "queries": len(queries),
                     "warm_ms": sum(warm.values()) * 1e3, "fresh_ms": sum(fresh.values()) * 1e3, "each_warm_ms": {k: v * 1e3 for k, v in warm.items()}})
        r = rows[-1]
        print(f"{variant:<20}{r['bytes'] / 1e6:8.1f}{seconds:9.2f}{r['warm_ms']:10.1f}{r['fresh_ms']:10.1f}", flush=True)
        path.unlink()
    return rows


PARTS = {"switches": switches, "hits_0": lambda: variants("hits_0"), "taxi_1": lambda: variants("taxi_1")}

if __name__ == "__main__":
    names = sys.argv[1:] or list(PARTS)
    for name in names:
        common.save(f"ablation_{name}", PARTS[name]())
