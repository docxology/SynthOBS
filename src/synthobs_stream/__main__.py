"""Export local graphics or serve read-only wind data on loopback."""
from __future__ import annotations

import argparse
from datetime import datetime, timezone
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from importlib.resources import files
import json
from pathlib import Path
import threading
import time

from synthobs.broadcast import wind_reading
from .health import Sample
from synthobs.telemetry import NOAA_SOLAR_WIND_URL, TelemetryUnavailable, _http_get


VIEWS = ("opening", "wind", "phase", "lower", "standby", "closing")
ASSETS = files("synthobs_stream")
CAPTURE = datetime(2026, 12, 15, 19, 43, tzinfo=timezone.utc)


def page(view, *, replay):
    if view not in VIEWS:
        raise ValueError("Unknown audience view")
    if view == "closing":
        return ASSETS.joinpath("closing.html").read_bytes()
    initial = None
    if replay and view != "standby":
        reading = wind_reading(ASSETS.joinpath("replay.json").read_bytes(), CAPTURE)
        initial = reading.display("replay")
    template = ASSETS.joinpath("scene.html").read_text(encoding="utf-8")
    # The engine returns numbers, ISO timestamps and closed status labels only.
    payload = json.dumps(initial, allow_nan=False, separators=(",", ":"))
    return template.replace("__VIEW__", view).replace("__INITIAL__", payload).encode()


def export(directory):
    pages = {view + ".html": page(view, replay=True) for view in VIEWS}
    pages["eclipse.png"] = ASSETS.joinpath("eclipse.png").read_bytes()
    directory.mkdir(parents=True, exist_ok=False)
    for name, data in pages.items():
        (directory / name).write_bytes(data)


def utcnow():
    return datetime.now(timezone.utc)


def poll(server, stop):
    while not stop.is_set():
        try:
            _, raw = _http_get(NOAA_SOLAR_WIND_URL, timeout=8)
        except TelemetryUnavailable:
            raw = None
        if stop.is_set():
            return
        server.sample = server.sample.accept(raw, utcnow(), time.monotonic())
        stop.wait(60)


class Source(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_GET(self):
        host, port = self.server.server_address
        if self.headers.get("Host") != f"{host}:{port}":
            return self.send_error(403)
        if self.path in ("/state.json", "/health.json"):
            state, health = self.server.sample.snapshot(utcnow(), time.monotonic())
            body = json.dumps(health if self.path == "/health.json" else state, allow_nan=False).encode()
            mime = "application/json"
        elif self.path == "/eclipse.png":
            body = ASSETS.joinpath("eclipse.png").read_bytes()
            mime = "image/png"
        elif self.path in self.server.views:
            body = self.server.views[self.path]
            mime = "text/html; charset=utf-8"
        else:
            return self.send_error(404)
        self.send_response(200)
        self.send_header("Cache-Control", "no-store")
        self.send_header("Content-Type", mime)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Content-Security-Policy",
                         "default-src 'none'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; "
                         "img-src 'self'; connect-src 'self'; frame-ancestors 'none'; base-uri 'none'")
        self.end_headers()
        try:
            self.wfile.write(body)
        except (ConnectionResetError, BrokenPipeError):
            pass


def local_server(port):
    views = {"/" + name: page(name, replay=False) for name in VIEWS}
    server = ThreadingHTTPServer(("127.0.0.1", port), Source)
    server.sample = Sample()
    server.views = {**views, "/": views["/wind"]}
    return server


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--export", type=Path, metavar="NEW_DIRECTORY",
                      help=f"write {len(VIEWS)} offline Browser Sources and their shared artwork")
    mode.add_argument("--live", action="store_true", help="poll NOAA once a minute")
    parser.add_argument("--port", type=int, default=8766, help="loopback port for live mode")
    args = parser.parse_args(argv)
    if args.export:
        try:
            export(args.export)
        except FileExistsError:
            parser.error("Choose a new directory. No files were replaced.")
        print("Open wind.html in a browser. Keep eclipse.png beside the HTML files.")
        return
    if not 0 <= args.port <= 65535:
        parser.error("Port must be between 0 and 65535.")
    with local_server(args.port) as server:
        stop = threading.Event()
        worker = threading.Thread(target=poll, args=(server, stop), daemon=True)
        worker.start()
        try:
            print(f"Browser Source health at http://127.0.0.1:{server.server_port}/health.json", flush=True)
            for name in VIEWS:
                print(f"http://127.0.0.1:{server.server_port}/{name}", flush=True)
            server.serve_forever()
        except KeyboardInterrupt:
            pass
        finally:
            stop.set()
            worker.join(1)


if __name__ == "__main__":
    main()
