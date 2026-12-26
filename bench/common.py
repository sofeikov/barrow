"""What the benchmarks share: datasets, files in every format, and timing."""

import ctypes
import gc
import json
import os
import platform
import statistics
import subprocess
import sys
import time
from pathlib import Path

import numpy as np
import pyarrow as pa
import pyarrow.compute as pc
import pyarrow.parquet as pq

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "python"))
DATA = ROOT / "data"
OUT = ROOT / "build" / "bench"
RESULTS = ROOT / "bench" / "results"
OUT.mkdir(parents=True, exist_ok=True)
RESULTS.mkdir(parents=True, exist_ok=True)


def _text(table: pa.Table) -> pa.Table:
    """Mark binary columns as text, so that every engine treats them alike."""
    for i, field in enumerate(table.schema):
        if pa.types.is_binary(field.type):
            table = table.set_column(i, field.name, table.column(i).cast(pa.string()))
    return table


def load_hits() -> pa.Table:
    """ClickBench: 2,000,000 rows, 105 columns, in the order of the source files."""
    table = pa.concat_tables(pq.read_table(DATA / f"hits_{i}.parquet") for i in (0, 1))
    table = _text(table)
    i = table.schema.get_field_index("EventDate")
    days = table.column(i).cast(pa.int32()).cast(pa.date32())
    return table.set_column(i, "EventDate", days).combine_chunks()


def load_taxi() -> pa.Table:
    """NYC yellow taxi, January and February 2019, without the four columns that are all null."""
    table = pa.concat_tables(pq.read_table(DATA / f"taxi_2019_0{m}.parquet") for m in (1, 2))
    drop = [n for n in table.column_names if table[n].null_count == table.num_rows]
    return table.drop_columns(drop).replace_schema_metadata(None).combine_chunks()


def load_sensors(n: int = 8_000_000) -> pa.Table:
    """Synthetic telemetry in time order: what zone maps and differences are made for."""
    rng = np.random.default_rng(7)
    ts = 1_700_000_000_000 + np.cumsum(rng.integers(8, 13, n))
    device = rng.integers(0, 500, n).astype(np.int32)
    temp = np.round(20 + 5 * np.sin(np.arange(n) / 50_000) + rng.normal(0, 0.8, n), 2)
    volts = np.round(rng.normal(3.3, 0.02, n), 3)
    noise = rng.normal(0, 1, n)
    status = np.where(rng.random(n) < 0.002, rng.integers(1, 6, n), 0).astype(np.int16)
    return pa.table({
        "ts": pa.array(ts, pa.timestamp("ms")), "device": device, "temperature": temp, "voltage": volts,
        "noise": noise, "status": status, "seq": np.arange(n, dtype=np.int64),
    })


def load_zones() -> pa.Table:
    """SYNTHETIC: 265 zone ids as in the taxi data, each with a made-up borough and name. The real lookup
    table is on the taxi host, which does not answer scripts. The shares of the boroughs are about right."""
    names, shares = ["Queens", "Manhattan", "Brooklyn", "Bronx", "Staten Island"], [0.26, 0.26, 0.23, 0.17, 0.08]
    borough = np.random.default_rng(265).choice(names, 265, p=shares)
    borough[0] = "EWR"
    return pa.table({
        "zone_id": np.arange(1, 266, dtype=np.int64), "borough": pa.array(borough.tolist()),
        "zone": [f"{b} zone {i + 1}" for i, b in enumerate(borough)],
    })


DATASETS = {"hits": load_hits, "taxi": load_taxi, "sensors": load_sensors, "zones": load_zones}
_loaded: dict[str, pa.Table] = {}


def written(path: Path, table, **options) -> Path:
    """The barrow file at `path`, with what `table()` gives. It is written when it is missing or older than the
    library, so that no benchmark reads what another version wrote."""
    import barrow as bw
    from barrow import _lib
    if not path.exists() or path.stat().st_mtime < Path(_lib._path()).stat().st_mtime:
        bw.write_table(table(), path, **options)
    return path


def brw(name: str) -> Path:
    """The barrow file of a dataset, written with the default options."""
    return written(OUT / f"{name}.brw", lambda: dataset(name))


def dataset(name: str) -> pa.Table:
    if name not in _loaded:
        _loaded[name] = DATASETS[name]()
    return _loaded[name]


def best(fn, rounds: int = 7, min_time: float = 0.0):
    """(seconds of the fastest round, median, last result). The first round warms up and does not count."""
    fn()
    times, result = [], None
    start = time.perf_counter()
    while len(times) < rounds or time.perf_counter() - start < min_time:
        gc.disable()
        t = time.perf_counter()
        result = fn()
        times.append(time.perf_counter() - t)
        gc.enable()
        if len(times) >= 200:
            break
    return min(times), statistics.median(times), result


def thread_env(n: int) -> dict[str, str]:
    """Environment variables for libraries that read their number of threads when they start."""
    return {k: str(n) for k in ("POLARS_MAX_THREADS", "LANCE_CPU_THREADS", "LANCE_IO_THREADS", "TOKIO_WORKER_THREADS", "RAYON_NUM_THREADS")}


def limited(script: str, threads: int, *args: str):
    """Run `script --part threads args` in a process where every library has so many threads, and return what
    it gives to `answer`."""
    run = subprocess.run([sys.executable, script, "--part", str(threads), *args], env={**os.environ, **thread_env(threads)},
                         stdout=subprocess.PIPE, text=True)
    if run.returncode:
        raise SystemExit(f"{Path(script).name} {' '.join(args)}: failed with {threads} threads")
    *lines, last = run.stdout.rstrip("\n").split("\n")
    print(*lines, sep="\n", flush=True)
    return json.loads(last)


def part() -> tuple[int, list[str]] | None:
    """In a process started by `limited`: the number of threads, set where a call sets it, and the arguments."""
    if sys.argv[1:2] != ["--part"]:
        return None
    n = int(sys.argv[2])
    pa.set_cpu_count(n)
    pa.set_io_thread_count(n)
    import vortex
    vortex.set_worker_threads(n - 1)        # the thread that calls works too
    return n, sys.argv[3:]


def answer(rows) -> None:
    print(json.dumps(rows, default=str))


def timed(fn, rounds: int = 3, warmup: bool = True):
    """(fastest seconds, median, threads that were busy on average, last result)"""
    if warmup:
        fn()
    times, cpu, result = [], 0.0, None
    for _ in range(rounds):
        result = None               # give its memory back before the clock starts
        gc.collect()
        gc.disable()
        c, t = time.process_time(), time.perf_counter()
        result = fn()
        times.append(time.perf_counter() - t)
        cpu += time.process_time() - c
        gc.enable()
    return min(times), statistics.median(times), cpu / sum(times), result


def machine() -> dict:
    def sysctl(key):
        try:
            return subprocess.run(["sysctl", "-n", key], capture_output=True, text=True).stdout.strip()
        except OSError:
            return ""
    import duckdb, polars
    versions = {"python": platform.python_version(), "numpy": np.__version__, "pyarrow": pa.__version__,
                "duckdb": duckdb.__version__, "polars": polars.__version__}
    for name in ("vortex", "lance"):
        try:
            import importlib.metadata as md
            versions[name] = md.version({"vortex": "vortex-data", "lance": "pylance"}[name])
        except Exception:
            pass
    return {"cpu": sysctl("machdep.cpu.brand_string") or platform.processor(), "cores": os.cpu_count(), "versions": versions}


class _Heap(ctypes.Structure):
    _fields_ = [(n, ctypes.c_size_t) for n in ("total", "chunks_used", "used", "chunks_free", "free")]


def heap_bytes() -> int:
    """What malloc has handed out and did not get back. 0 where there is no way to ask (all but macOS)."""
    if sys.platform != "darwin":
        return 0
    gc.collect()
    mstats = ctypes.CDLL(None).mstats
    mstats.restype = _Heap
    return mstats().used


def save(name: str, rows) -> None:
    """Write bench/results/`name`.json. Rows with a key "data" replace those of the same datasets only, so the
    datasets can be measured one by one."""
    path = RESULTS / f"{name}.json"
    new = {r.get("data") for r in rows}
    old = json.loads(path.read_text())["rows"] if path.exists() and None not in new else []
    rows = [r for r in old if r.get("data") not in new] + rows
    path.write_text(json.dumps({"machine": machine(), "rows": rows}, indent=1, default=str))
