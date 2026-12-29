"""Finds links of the finished site that lead nowhere: a page, a file or a heading that does not exist."""

from html.parser import HTMLParser
from pathlib import Path
from urllib.parse import unquote, urlsplit

LINKS = {"a": "href", "link": "href", "script": "src", "img": "src"}


class _Page(HTMLParser):
    def __init__(self, text: str) -> None:
        super().__init__()
        self.links, self.ids = [], set()
        self.feed(text)

    def handle_starttag(self, tag, attrs) -> None:
        attrs = dict(attrs)
        if "id" in attrs:
            self.ids.add(attrs["id"])
        if attrs.get(LINKS.get(tag)):
            self.links.append(attrs[LINKS[tag]])


def broken_links(site: Path) -> list[str]:
    """One line for each link inside the site whose target is missing. Links to other sites are not followed."""
    pages = {path: _Page(path.read_text()) for path in site.rglob("*.html")}
    broken = []
    for path, page in pages.items():
        for link in page.links:
            url = urlsplit(link)
            if url.scheme or url.netloc:
                continue
            target = (path.parent / unquote(url.path)).resolve() if url.path else path
            if target.is_dir():
                target /= "index.html"
            target = next((p for p in pages if p.resolve() == target.resolve()), target)
            if not target.exists():
                broken.append(f"{path.relative_to(site)}: {link}: there is no such file")
            elif url.fragment and target in pages and unquote(url.fragment) not in pages[target].ids:
                broken.append(f"{path.relative_to(site)}: {link}: the page has no such heading")
    return broken
