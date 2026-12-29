"""Serves the site on this computer and rebuilds it when a source changes, for writing pages."""

import logging
import subprocess
import sys
import threading
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

from . import data as D
from .build import DOCUMENTS, SITE

log = logging.getLogger(__name__)

HOST = "127.0.0.1"


def _newest_change() -> float:
    """The latest time at which a file that the build reads has changed."""
    own = [p for p in SITE.rglob("*") if p.is_file() and p.suffix != ".pyc"]
    return max(p.stat().st_mtime for p in [*own, *DOCUMENTS.glob("*.md"), *D.RESULTS.glob("**/*.json")])


class _Server(ThreadingHTTPServer):
    def __init__(self, address: tuple[str, int], out: Path) -> None:
        self.out = out
        self.built_at = 0.0
        self.lock = threading.Lock()        # requests come on several threads, and only one may build
        self.rebuild_if_stale()
        super().__init__(address, partial(_Handler, directory=str(out)))

    def rebuild_if_stale(self) -> None:
        """Build in a new process, so that changes of the generator itself count too. If it fails, the previous site stays."""
        with self.lock:
            newest = _newest_change()
            if newest <= self.built_at:
                return
            self.built_at = newest
            command = [sys.executable, "-m", "docsite", "build", "--show-errors", "--out", str(self.out)]
            if subprocess.run(command, cwd=SITE.parent).returncode:
                log.error("The build failed. This is still the previous site")


class _Handler(SimpleHTTPRequestHandler):
    def do_GET(self) -> None:
        if self.path.split("?")[0].endswith("/"):
            self.server.rebuild_if_stale()
        else:
            with self.server.lock:          # not from a directory that is being replaced
                pass
        super().do_GET()

    def end_headers(self) -> None:
        self.send_header("Cache-Control", "no-store")
        super().end_headers()

    def log_message(self, format: str, *args) -> None:
        log.debug(format, *args)


def serve(out: Path, port: int) -> None:
    server = _Server((HOST, port), out)
    log.info("Serving %s at http://%s:%d/ (Ctrl-C to stop)", out, HOST, port)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        log.info("Stopped")
    finally:
        server.server_close()
