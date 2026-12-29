"""The site's command line: see the package."""

import argparse
import logging
import sys
from pathlib import Path

from .build import DEFAULT_OUT, build
from .check import broken_links
from .chart import write_charts
from .serve import serve


def main() -> int:
    parser = argparse.ArgumentParser(prog="python -m docsite", description="Build and preview the documentation of barrow.")
    parser.add_argument("command", choices=["build", "serve", "charts"], help="'charts' redraws the SVG files that README.md shows")
    parser.add_argument("--out", type=Path, default=DEFAULT_OUT, help="directory of the finished site")
    parser.add_argument("--port", type=int, default=8000, help="for 'serve'")
    parser.add_argument("--show-errors", action="store_true", help="for 'build': a page that fails shows its error, and links are not checked")
    args = parser.parse_args()
    logging.basicConfig(level=logging.INFO, format="%(message)s")
    if args.command == "serve":
        serve(args.out, args.port)
        return 0
    if args.command == "charts":
        write_charts()
        return 0
    build(args.out, strict=not args.show_errors)
    if args.show_errors:
        return 0
    broken = broken_links(args.out)
    for line in broken:
        logging.error(line)
    return 1 if broken else 0


if __name__ == "__main__":
    sys.exit(main())
