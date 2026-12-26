"""Time to read a whole table, and three of its columns, into an Arrow table with plain utf8 strings.

    python bench/scans.py [datasets, all by default]

Each read opens the file again, and the file is in the page cache. "busy" is the number of threads that worked on
average: polars and Lance take their limit from the environment, and Vortex gets one worker less than the limit,
because the thread that calls works too. The barrow and pyarrow readers take the limit in the call. The last
result of every reader is compared with the table, value by value."""

import sys

import common

COLUMNS = {"hits": ["UserID", "EventTime", "URL"], "taxi": ["pickup_datetime", "total_amount", "payment_type"]}
ORDER = ["barrow", "parquet snappy", "parquet zstd", "polars snappy", "polars zstd", "vortex", "vortex mmap", "lance"]


def part(threads: int, name: str) -> list[dict]:
    from formats import READERS, file, same
    table, rows = common.dataset(name), []
    for what, columns in (("all", None), ("3 columns", COLUMNS[name])):
        want = table if columns is None else table.select(columns)
        print(f"\n{name}, {what}, {threads} thread{'s' * (threads > 1)}: {want.nbytes / 1e6:.0f} MB as Arrow data")
        for reader in ORDER:
            fmt, read = READERS[reader]
            path = file(name, fmt)
            least, median, busy, got = common.timed(lambda: read(path, columns, threads), 3 if columns else 2)
            if not same(got, want):
                raise SystemExit(f"{reader}: what is read from {path} is not what was written")
            rows.append({"data": name, "columns": what, "threads": threads, "reader": reader, "ms": least * 1e3,
                         "ms_median": median * 1e3, "busy": busy, "arrow_bytes": want.nbytes})
            print(f"  {reader:<16}{least * 1e3:9.1f} ms  {want.nbytes / 1e9 / least:6.1f} GB/s  busy {busy:4.1f}", flush=True)
            del got
    return rows


def main() -> None:
    names = sys.argv[1:] or list(COLUMNS)
    rows = [row for name in names for threads in (1, 8) for row in common.limited(__file__, threads, name)]
    common.save("scans", rows)


if __name__ == "__main__":
    here = common.part()
    common.answer(part(here[0], *here[1])) if here else main()
