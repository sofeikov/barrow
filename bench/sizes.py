"""Size of each dataset in every format, and the time to write it from an Arrow table in memory.

    python bench/sizes.py [datasets, all by default]

Writers have their defaults, except the codec of Parquet. pyarrow writes Parquet on one thread only. A write that
takes less than a second is done twice, and the faster one counts. Every file is read back once and compared with
the table. A dataset takes 15 to 50 seconds, and may be measured on its own."""

import sys
import time

import common


def part(threads: int, name: str) -> list[dict]:
    from formats import FORMATS, file, same, size, store
    table, rows = common.dataset(name), []
    print(f"\n{name}, {threads} thread{'s' * (threads > 1)}: {table.num_rows:,} rows, {table.num_columns} columns, {table.nbytes / 1e6:.0f} MB as Arrow data")

    def write() -> float:
        start = time.perf_counter()
        store(table, name, fmt, threads)
        return time.perf_counter() - start

    for fmt, f in FORMATS.items():
        if threads > 1 and f.writes_on == "one":
            continue
        best = write()
        best = best if best > 1 else min(best, write())
        row = {"data": name, "format": fmt, "threads": threads, "bytes": size(file(name, fmt)), "arrow_bytes": table.nbytes, "seconds": best}
        if threads == 1:
            row["same"] = same(f.read(file(name, fmt), None, 8), table)
            if not row["same"]:
                raise SystemExit(f"{fmt}: what is read from the file is not what was written")
        rows.append(row)
        print(f"  {fmt:<20} {row['bytes'] / 1e6:8.1f} MB  written in {best:6.2f} s, {table.nbytes / 1e6 / best:6.0f} MB/s", flush=True)
    return rows


def main() -> None:
    names = sys.argv[1:] or ["hits", "taxi", "sensors"]
    rows = [row for name in names for threads in (1, 8) for row in common.limited(__file__, threads, name)]
    common.save("sizes", rows)


if __name__ == "__main__":
    here = common.part()
    common.answer(part(here[0], *here[1])) if here else main()
