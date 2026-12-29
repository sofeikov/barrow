"""Draws the charts of README.md as SVG files, from the same recorded results as the site.

    python -m docsite charts

GitHub shows an SVG file as a picture without style sheets of the page, so each chart exists in light and in dark, and
README.md chooses with <picture>. The colours are those of site.css.
"""

import logging
import math
from html import escape
from pathlib import Path

from . import data as D

log = logging.getLogger(__name__)

OUT = Path(__file__).resolve().parent.parent / "docs" / "images"
FONT = "-apple-system, BlinkMacSystemFont, 'Segoe UI', Helvetica, Arial, sans-serif"
THEMES = {
    "light": {"ink": "#1e1b17", "muted": "#595349", "rule": "#e3dccd", "strong": "#8b8374",
              "barrow": "#c23d0a", "duckdb": "#2f6db3", "parquet": "#1f9a82"},
    "dark": {"ink": "#ece6d9", "muted": "#b5ad9e", "rule": "#37322a", "strong": "#8b8374",
             "barrow": "#e06a2c", "duckdb": "#6a9ee0", "parquet": "#1a8f78"},
}
WIDTH = 900


class _Svg:
    """A list of shapes with a height that is known at the end."""

    def __init__(self, theme: dict[str, str], title: str) -> None:
        self.theme, self.title, self.parts = theme, title, []

    def text(self, x: float, y: float, words: str, size: float = 12, tone: str = "ink", anchor: str = "start", weight: int = 400) -> None:
        self.parts.append(f'<text x="{x:.1f}" y="{y:.1f}" font-size="{size}" font-weight="{weight}" fill="{self.theme[tone]}" text-anchor="{anchor}">{escape(words)}</text>')

    def line(self, x1: float, y1: float, x2: float, y2: float, tone: str = "rule") -> None:
        self.parts.append(f'<path d="M{x1:.1f} {y1:.1f}L{x2:.1f} {y2:.1f}" stroke="{self.theme[tone]}" stroke-width="1"/>')

    def square(self, x: float, y: float, tone: str) -> None:
        self.parts.append(f'<rect x="{x:.1f}" y="{y:.1f}" width="10" height="10" rx="2" fill="{self.theme[tone]}"/>')

    def bar(self, x: float, base: float, end: float, thick: float, tone: str, upright: bool) -> None:
        """A bar from `base` to `end` with a round end. `x` is its left edge, or its top edge if it lies."""
        length, r = abs(end - base), min(3, abs(end - base), thick / 2)
        sign = 1 if end > base else -1
        if length < 0.5:
            return
        if upright:
            d = (f"M{x:.1f} {base:.1f}V{end - sign * r:.1f}Q{x:.1f} {end:.1f} {x + r:.1f} {end:.1f}H{x + thick - r:.1f}"
                 f"Q{x + thick:.1f} {end:.1f} {x + thick:.1f} {end - sign * r:.1f}V{base:.1f}Z")
        else:
            d = (f"M{base:.1f} {x:.1f}H{end - sign * r:.1f}Q{end:.1f} {x:.1f} {end:.1f} {x + r:.1f}V{x + thick - r:.1f}"
                 f"Q{end:.1f} {x + thick:.1f} {end - sign * r:.1f} {x + thick:.1f}H{base:.1f}Z")
        self.parts.append(f'<path d="{d}" fill="{self.theme[tone]}"/>')

    def done(self, height: float) -> str:
        return (f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {WIDTH} {height:.0f}" width="{WIDTH}" height="{height:.0f}" role="img" '
                f'font-family="{FONT}"><title>{escape(self.title)}</title>{"".join(self.parts)}</svg>\n')


def _queries(theme: dict[str, str], data: dict) -> str:
    """One upright bar for each regular query, on a logarithmic scale around 1x."""
    queries = [q for q in data["queries"] if not q["hard"]]
    svg = _Svg(theme, "How many times faster barrow answers each of 33 queries than DuckDB on its own file, on one thread")
    s = data["summary"]["t1"]["native"]
    svg.text(0, 18, "How many times faster than DuckDB on its own file, for each query", 16, weight=600)
    svg.text(0, 38, f"One thread, {data['run']['machine']['cpu']}, files in memory. Faster in {s['won']} of {s['of']} queries, within 10% in {s['tied']}, "
             f"slower in {s['lost']}. Geometric mean {s['mean']:.1f}x.", 12.5, "muted")
    ratios = {q["name"]: q["t1"]["native"] / q["t1"]["new"] for q in queries}
    top, bottom, left = 78, 318, 34
    ticks = [t for t in (0.1, 0.2, 0.5, 1, 2, 5, 10) if min(ratios.values()) / 1.5 <= t <= max(ratios.values()) * 1.5]
    low, high = math.log(min(min(ratios.values()) / 1.3, ticks[0])), math.log(max(max(ratios.values()) * 1.15, ticks[-1]))

    def y(ratio: float) -> float:
        return bottom - (math.log(ratio) - low) / (high - low) * (bottom - top)

    for t in ticks:
        svg.line(left, y(t), WIDTH, y(t), "strong" if t == 1 else "rule")
        svg.text(left - 6, y(t) + 4, f"{t:g}x", 11, "muted", "end")
    groups = [("ClickBench", "hits"), ("Taxi", "taxi"), ("Sensors", "sensors")]
    gap = 22
    step = (WIDTH - left - gap * len(groups)) / len(queries)
    x = left + gap / 2
    for title, name in groups:
        mine = [q for q in queries if q["data"] == name]
        svg.text(x + step * len(mine) / 2, bottom + 42, title, 12, "ink", "middle", 600)
        svg.line(x + 3, bottom + 26, x + step * len(mine) - 3, bottom + 26)
        for q in mine:
            ratio, middle = ratios[q["name"]], x + step / 2
            wins = ratio >= 1
            svg.bar(middle - 7, y(1), y(ratio), 14, "barrow" if wins else "duckdb", upright=True)
            svg.text(middle, y(ratio) + (-5 if wins else 13), f"{ratio:.1f}", 10, "ink", "middle")
            svg.text(middle, bottom + 18, q["label"] if name == "hits" else q["label"][-1], 10, "muted", "middle")
            x += step
        x += gap
    at = bottom + 66
    svg.square(left, at - 9, "barrow")
    svg.text(left + 16, at, "barrow needs less time", 12, "muted")
    svg.square(left + 180, at - 9, "duckdb")
    svg.text(left + 196, at, "DuckDB needs less time", 12, "muted")
    return svg.done(at + 12)


def _sizes(theme: dict[str, str], data: dict) -> str:
    """Lying bars for the size of each data set, one panel for each, all starting at zero."""
    svg = _Svg(theme, "Size of three data sets in barrow, Parquet and DuckDB files")
    svg.text(0, 18, "Size of the same table in each format, in MB", 16, weight=600)
    svg.text(0, 38, "Each program writes with its default settings, except where a setting is named. Shorter is better.", 12.5, "muted")
    formats = [("barrow fast", "barrow", "barrow"), ("barrow small", 'barrow, text="small"', "barrow"), ("parquet zstd", "Parquet zstd, pyarrow", "parquet"),
               ("parquet zstd duckdb", "Parquet zstd, DuckDB", "parquet"), ("duckdb", "DuckDB's own file", "duckdb")]
    label, gap, top, row = 150, 34, 84, 26
    panel = (WIDTH - label - gap * 2 - 30) / 3
    for f, (_, name, _) in enumerate(formats):
        svg.text(label - 10, top + f * row + 13, name, 12, "ink", "end")
    for p, (key, title) in enumerate([("hits", "ClickBench"), ("taxi", "Taxi"), ("sensors", "Sensors")]):
        x = label + p * (panel + gap)
        sizes = data["sizes"][key]
        largest = max(sizes[f]["bytes"] for f, _, _ in formats if f in sizes)
        svg.text(x, top - 14, title, 12, "ink", weight=600)
        svg.line(x, top - 4, x, top + len(formats) * row - 4, "strong")
        for f, (name, _, tone) in enumerate(formats):
            if name not in sizes:
                svg.text(x + 6, top + f * row + 13, "not measured", 11, "muted")
                continue
            end = x + sizes[name]["bytes"] / largest * (panel - 34)
            svg.bar(top + f * row, x, end, 17, tone, upright=False)
            svg.text(end + 6, top + f * row + 13, f"{sizes[name]['bytes'] / 1e6:.0f}", 12)
    return svg.done(top + len(formats) * row + 8)


def write_charts() -> None:
    data = D.collect()
    OUT.mkdir(parents=True, exist_ok=True)
    for name, draw in (("queries", _queries), ("sizes", _sizes)):
        for theme, colors in THEMES.items():
            path = OUT / f"{name}-{theme}.svg"
            path.write_text(draw(colors, data), encoding="utf-8")
            log.info("Wrote %s", path.relative_to(OUT.parent.parent))
