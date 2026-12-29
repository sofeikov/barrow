"""Builds the site: pages, template, static files and data, into one directory.

`site.toml` lists the pages. A page is a Markdown file under `pages/`, or a document of `docs/` that the site shows as it
is. A page under `pages/` first goes through Jinja, so it quotes numbers from the recorded results and does not repeat
them. The usual signs of Jinja collide with code and diagrams, so pages use square ones: `[[ value ]]`,
`[% for ... %]` and `[# note #]`."""

import hashlib
import json
import logging
import re
import shutil
import tomllib
from dataclasses import dataclass
from pathlib import Path

from jinja2 import Environment, FileSystemLoader, StrictUndefined

from . import data as D
from .markdown import Rendered, make_parser, render

log = logging.getLogger(__name__)

SITE = Path(__file__).resolve().parent
PAGES, TEMPLATES, STATIC = SITE / "pages", SITE / "templates", SITE / "static"
DOCUMENTS = D.ROOT / "docs"
DEFAULT_OUT = D.ROOT / "build" / "site"

DOCUMENT = "docs:"          # in `source`: a file of docs/, shown without a copy of it under pages/
MARKER = ".docsite"         # a build leaves this file. A directory without it is not ours to delete
WORDS_PER_MINUTE = 230


@dataclass
class Page:
    """One page, as `site.toml` lists it."""
    path: str               # of the URL below the root of the site; "" is the home page
    source: str             # a file under pages/, or "docs:NAME.md"
    title: str
    summary: str            # the line under the title, and the description for search engines
    layout: str             # "home", "doc", "report" or "reference"
    label: str = ""         # a shorter title for the navigation
    chapter: int | None = None      # the position in the report, from 0

    @property
    def url(self) -> str:
        return f"{self.path}/" if self.path else ""

    @property
    def root(self) -> str:
        """The way from this page back to the root of the site."""
        return "../" * len(self.path.split("/")) if self.path else ""


def load_config() -> tuple[dict, list[Page]]:
    """The settings of the site, and its pages in the order of the file, with the chapters of the report numbered."""
    config = tomllib.loads((SITE / "site.toml").read_text())
    pages = [Page(**entry) for entry in config.pop("page")]
    chapters = 0
    for page in pages:
        page.label = page.label or page.title
        if page.layout == "report":
            page.chapter, chapters = chapters, chapters + 1
    return config, pages


def _version() -> str:
    """A short hash of the static files and the data. It is a part of their URLs, so a browser loads them again when they change."""
    digest = hashlib.sha256()
    for path in sorted(p for p in STATIC.rglob("*") if p.is_file()) + D.sources():
        digest.update(path.read_bytes())
    return digest.hexdigest()[:10]


def _staging(out: Path) -> Path:
    """An empty directory next to `out`. The build replaces `out` only at its end, so a failed one leaves the old site."""
    if out.exists() and any(out.iterdir()) and not (out / MARKER).exists():
        raise ValueError(f"{out} exists and is not an earlier build of this site, so it stays")
    staging = out.with_name(out.name + ".staging")
    shutil.rmtree(staging, ignore_errors=True)
    staging.mkdir(parents=True)
    (staging / MARKER).write_text("Built by `python -m docsite build`. It can be deleted.\n")
    (staging / ".nojekyll").write_text("")      # GitHub Pages then serves the files as they are
    return staging


def _minutes(html: str) -> int:
    return max(1, round(len(re.sub(r"<[^>]+>", " ", html).split()) / WORDS_PER_MINUTE))


def build(out: Path = DEFAULT_OUT, strict: bool = True) -> int:
    """Build the site into `out`, and return the number of pages. Without `strict`, a page that fails shows its error, and
    the others are built: that is for writing."""
    config, pages = load_config()
    documents = {page.source.removeprefix(DOCUMENT): page.path for page in pages if page.source.startswith(DOCUMENT)}
    md = make_parser()
    data = D.collect()

    staging = _staging(out)
    shutil.copytree(STATIC, staging / "static")
    (staging / "data").mkdir()
    for name, value in data.items():
        (staging / "data" / f"{name}.json").write_text(json.dumps(value))

    template = Environment(loader=FileSystemLoader(TEMPLATES), undefined=StrictUndefined, autoescape=True,
                           trim_blocks=True, lstrip_blocks=True).get_template("page.html.j2")
    content = Environment(loader=FileSystemLoader(PAGES), undefined=StrictUndefined,
                          variable_start_string="[[", variable_end_string="]]", block_start_string="[%", block_end_string="%]",
                          comment_start_string="[#", comment_end_string="#]", trim_blocks=True, lstrip_blocks=True)
    content.filters.update(x=D.times, n=D.thousands, mb=D.megabytes, ms=D.milliseconds, pct=D.percent)
    chapters = [p for p in pages if p.layout == "report"]
    reference = [p for p in pages if p.layout == "reference"]
    version = _version()

    def _render(page: Page) -> Rendered:
        if page.source.startswith(DOCUMENT):
            text = (DOCUMENTS / page.source.removeprefix(DOCUMENT)).read_text()
            text = re.sub(r"\A# .*\n", "", text)        # the template shows the title
            return render(md, text, page.root, config["repo"], documents=documents)
        text = content.get_template(page.source).render(data=data, site=config, page=page, root=page.root, chapters=chapters)
        return render(md, text, page.root, config["repo"])

    for page in pages:
        try:
            rendered = _render(page)
        except Exception as error:
            if strict:
                raise ValueError(f"{page.source}: {error}") from error
            log.exception("%s", page.source)
            rendered = render(md, f"```\n{page.source}\n{error!r}\n```", page.root, config["repo"])
        i = page.chapter
        html = template.render(
            site=config, page=page, chapters=chapters, reference=reference, root=page.root, content=rendered.html, toc=rendered.toc,
            has_diagram=rendered.has_diagram, has_math=rendered.has_math, minutes=_minutes(rendered.html), version=version,
            previous=chapters[i - 1] if i else None,
            next=chapters[i + 1] if i is not None and i + 1 < len(chapters) else None)
        target = staging / page.path / "index.html"
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(html)

    shutil.rmtree(out, ignore_errors=True)
    staging.rename(out)
    log.info("Built %d pages into %s", len(pages), out)
    return len(pages)
