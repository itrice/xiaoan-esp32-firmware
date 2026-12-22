#!/usr/bin/env python3
"""Serve the study logs read-only over HTTP so any phone or PC on the LAN can
watch the device and control-plane logs while the child is using them.

Read-only on purpose: this is a debugging aid on a home network, so there is no
upload, no delete and no arbitrary path access. Everything it serves comes from
the shared log folder mirrored on the Windows machine.

    python3 scripts/study_log_server.py                # http://0.0.0.0:8090/
    python3 scripts/study_log_server.py --port 8091

Pages:
    /                 index with the log files and their sizes/ages
    /view?name=...    last N lines, auto-refreshed
    /raw?name=...     download the file

Log rotation remains owned by whichever producer writes into the shared folder.
"""

import argparse
import html
import os
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlparse

DEFAULT_LOG_DIR = Path("/mnt/extend/WorkingExtend/esp32-logs")
# Same share, reachable from a Windows python without WSL.
WINDOWS_LOG_DIR = Path(r"\\192.168.1.66\Extend\WorkingExtend\esp32-logs")
TAIL_LINES = 300


def default_log_dir() -> Path:
    """Pick the shared folder whichever machine starts this script."""
    if DEFAULT_LOG_DIR.is_dir():
        return DEFAULT_LOG_DIR
    return WINDOWS_LOG_DIR


def _files(log_dir: Path):
    entries = []
    for path in sorted(log_dir.glob("*"), key=lambda p: p.stat().st_mtime, reverse=True):
        if path.is_file() and not path.name.startswith("."):
            entries.append(path)
    return entries


def _tail(path: Path, lines: int) -> str:
    with path.open("rb") as handle:
        handle.seek(0, os.SEEK_END)
        size = handle.tell()
        # Read progressively larger blocks until enough newlines are collected.
        block = 64 * 1024
        data = b""
        while size > 0 and data.count(b"\n") <= lines:
            step = min(block, size)
            size -= step
            handle.seek(size)
            data = handle.read(step) + data
            block *= 2
    text = data.decode("utf-8", "replace")
    return "\n".join(text.splitlines()[-lines:])


class Handler(BaseHTTPRequestHandler):
    log_dir: Path = DEFAULT_LOG_DIR

    def log_message(self, fmt, *args):  # keep the console quiet
        pass

    def _resolve(self, name: str):
        if not name:
            return None
        candidate = (self.log_dir / name).resolve()
        try:
            candidate.relative_to(self.log_dir.resolve())
        except ValueError:
            return None
        return candidate if candidate.is_file() else None

    def _send(self, status: int, body: str, content_type="text/html; charset=utf-8"):
        payload = body.encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(payload)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(payload)

    def do_GET(self):
        parsed = urlparse(self.path)
        query = parse_qs(parsed.query)
        if parsed.path == "/":
            rows = []
            for path in _files(self.log_dir):
                stat = path.stat()
                age = max(0, int(time.time() - stat.st_mtime))
                rows.append(
                    f'<tr><td><a href="/view?name={path.name}">{html.escape(path.name)}</a></td>'
                    f"<td>{stat.st_size // 1024} KB</td><td>{age}s 前</td>"
                    f'<td><a href="/raw?name={path.name}">下载</a></td></tr>'
                )
            body = (
                "<!doctype html><meta charset=utf-8>"
                "<meta http-equiv=refresh content=15>"
                "<title>学习助手日志</title>"
                "<h2>学习助手日志</h2>"
                "<p>共享目录：" + html.escape(str(self.log_dir)) + "</p>"
                "<table border=1 cellpadding=6>" + "".join(rows) + "</table>"
                "<p>页面每 15 秒自动刷新；点文件名看最后 " + str(TAIL_LINES) + " 行。</p>"
            )
            self._send(200, body)
            return
        if parsed.path in ("/view", "/raw"):
            path = self._resolve(query.get("name", [""])[0])
            if path is None:
                self._send(404, "<meta charset=utf-8>没有这个日志文件")
                return
            if parsed.path == "/raw":
                data = path.read_bytes()
                self.send_response(200)
                self.send_header("Content-Type", "text/plain; charset=utf-8")
                self.send_header("Content-Length", str(len(data)))
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                self.wfile.write(data)
                return
            text = _tail(path, TAIL_LINES)
            body = (
                "<!doctype html><meta charset=utf-8>"
                "<meta http-equiv=refresh content=5>"
                f"<title>{html.escape(path.name)}</title>"
                f"<h3>{html.escape(path.name)}（最后 {TAIL_LINES} 行，每 5 秒刷新）</h3>"
                '<p><a href="/">返回</a></p>'
                "<pre style='white-space:pre-wrap;font-size:13px'>"
                + html.escape(text)
                + "</pre>"
            )
            self._send(200, body)
            return
        self._send(404, "<meta charset=utf-8>未知页面")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--log-dir", type=Path, default=None)
    parser.add_argument("--port", type=int, default=8090)
    parser.add_argument("--host", default="0.0.0.0")
    args = parser.parse_args()
    if args.log_dir is None:
        args.log_dir = default_log_dir()

    if not args.log_dir.is_dir():
        raise SystemExit(f"log dir not found: {args.log_dir}")
    Handler.log_dir = args.log_dir
    server = ThreadingHTTPServer((args.host, args.port), Handler)
    print(f"serving {args.log_dir} on http://{args.host}:{args.port}/")
    server.serve_forever()


if __name__ == "__main__":
    main()
