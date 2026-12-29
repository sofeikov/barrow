"""Markdown to HTML for the pages of the site.

Pages are CommonMark with tables, footnotes, `$maths$`, `::: note` boxes, fenced `mermaid` diagrams, and two kinds of short
links. A link to `/report/file/` becomes relative to its page, so the site works below any address. A link to
`repo:src/scan.c` leads to that file on GitHub."""

import re
from dataclasses import dataclass
from html import escape
from pathlib import Path

from markdown_it import MarkdownIt
from mdit_py_plugins.anchors import anchors_plugin
from mdit_py_plugins.container import container_plugin
from mdit_py_plugins.dollarmath import dollarmath_plugin
from mdit_py_plugins.footnote import footnote_plugin
from pygments import highlight
from pygments.formatters import HtmlFormatter
from pygments.lexers import get_lexer_by_name
from pygments.util import ClassNotFound

ROOT = Path(__file__).resolve().parent.parent
MERMAID = "mermaid"
REPO = "repo:"
CALLOUTS = ("note", "aside", "warning", "takeaway")     # `::: note An optional title`


@dataclass
class Rendered:
    html: str
    toc: list[tuple[str, str]]      # id and text of the second-level headings
    has_diagram: bool
    has_math: bool


def _fence(self, tokens, idx, options, env) -> str:
    """A diagram for `mermaid`, whose caption is the rest of the first line, and highlighted code for all others."""
    token = tokens[idx]
    language, _, rest = token.info.strip().partition(" ")
    if language == MERMAID:
        caption = f"<figcaption>{escape(rest)}</figcaption>" if rest else ""
        return f'<figure class="diagram"><pre class="mermaid">{escape(token.content)}</pre>{caption}</figure>\n'
    try:
        lexer = get_lexer_by_name(language or "text")
    except ClassNotFound:
        lexer = get_lexer_by_name("text")
    code = highlight(token.content, lexer, HtmlFormatter(nowrap=True))
    return f'<pre class="code" data-lang="{escape(language)}"><code>{code}</code></pre>\n'


def _in_repo(path: str, env: dict) -> str:
    """The address of a file on GitHub. A file that does not exist fails the build."""
    if not (ROOT / path.partition("#")[0]).exists():
        raise ValueError(f"a page links to {path}, and there is no such file")
    return f"{env['repo']}/blob/main/{path}"


def _link(href: str, env: dict) -> str:
    if href.startswith(REPO):
        return _in_repo(href[len(REPO):], env)
    if href.startswith("/"):
        return env["root"] + href[1:]
    if env["documents"] is None or re.match(r"[a-z]+:|#", href):
        return href
    # A document of docs/ links to its neighbours by file name. Some of them are pages of the site.
    name, mark, heading = href.partition("#")
    if name in env["documents"]:
        return f"{env['root']}{env['documents'][name]}/{mark}{heading}"
    return _in_repo(name[3:] if name.startswith("../") else f"docs/{name}", env) + mark + heading


def _link_open(self, tokens, idx, options, env) -> str:
    tokens[idx].attrSet("href", _link(tokens[idx].attrGet("href") or "", env))
    return self.renderToken(tokens, idx, options, env)


def _item_open(self, tokens, idx, options, env) -> str:
    """Give an entry of a numbered list in a document an address. Example: `/decisions/#n51`."""
    if env["documents"] is not None and tokens[idx].level == 1 and tokens[idx].info:
        tokens[idx].attrSet("id", f"n{tokens[idx].info}")
    return self.renderToken(tokens, idx, options, env)


def _table_open(self, tokens, idx, options, env) -> str:
    """A table scrolls sideways inside its own box on a narrow screen."""
    return '<div class="table-wrap">' + self.renderToken(tokens, idx, options, env)


def _table_close(self, tokens, idx, options, env) -> str:
    return self.renderToken(tokens, idx, options, env) + "</div>"


def _callout(self, tokens, idx, options, env) -> str:
    if tokens[idx].nesting != 1:
        return "</aside>\n"
    kind, _, title = tokens[idx].info.strip().partition(" ")
    heading = f'<p class="callout-title">{escape(title)}</p>' if title else ""
    return f'<aside class="callout {kind}">{heading}\n'


def make_parser() -> MarkdownIt:
    md = MarkdownIt("commonmark", {"html": True, "typographer": True}).enable(["table", "replacements", "smartquotes"])
    md.use(anchors_plugin, min_level=2, max_level=3)
    md.use(footnote_plugin)
    md.use(dollarmath_plugin, allow_labels=False, double_inline=False, allow_space=False, allow_digits=False)
    for kind in CALLOUTS:
        md.use(container_plugin, name=kind, render=_callout)
    for rule, function in {"fence": _fence, "link_open": _link_open, "list_item_open": _item_open,
                           "table_open": _table_open, "table_close": _table_close}.items():
        md.add_render_rule(rule, function)
    return md


def _toc(tokens: list) -> list[tuple[str, str]]:
    return [(token.attrGet("id") or "", "".join(c.content for c in tokens[i + 1].children or [] if c.type in ("text", "code_inline")))
            for i, token in enumerate(tokens) if token.type == "heading_open" and token.tag == "h2"]


def render(md: MarkdownIt, text: str, root: str, repo: str, documents: dict[str, str] | None = None) -> Rendered:
    """Render one page. `root` leads from the page to the root of the site.

    For a document of docs/, `documents` names those that are pages of the site, with their paths. Its links are then
    read as on GitHub, relative to docs/."""
    env = {"root": root, "repo": repo, "documents": documents}
    tokens = md.parse(text, env)
    html = md.renderer.render(tokens, md.options, env)
    return Rendered(html, _toc(tokens), 'class="mermaid"' in html, 'class="math' in html)
