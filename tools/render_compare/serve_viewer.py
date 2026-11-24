#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Review existing renderer captures through a loopback-only web server."""
import argparse
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path, PurePosixPath
import re
import tempfile
from urllib.parse import urlsplit

from render_compare_mcp import CaptureServer

VIEWER = Path(__file__).with_name("viewer")
CAPTURE_ID = re.compile(r"[0-9a-f]{32}")
DIFF_NAME = re.compile(r"diff-[0-9a-f]{32}\.png")
ASSETS = {"index.html": "text/html", "viewer.css": "text/css",
          "viewer.js": "text/javascript"}
CAPTURE_FILES = {"capture.png": "image/png", "renderer.log": "text/plain",
                 "native-report.json": "application/json"}
MAX_LOG = 256 * 1024


def local_file(directory, name):
    path = directory / name
    if path.is_symlink() or not path.is_file():
        return None
    return path


def load_capture(root, ident):
    folder = root / ident
    if folder.is_symlink() or not folder.is_dir():
        raise FileNotFoundError(ident)
    manifest = local_file(folder, "manifest.json")
    image = local_file(folder, "capture.png")
    if not manifest or not image:
        raise FileNotFoundError(ident)
    with manifest.open(encoding="utf-8") as file:
        record = json.load(file)
    if not isinstance(record, dict) or not isinstance(record.get("settings"), dict):
        raise ValueError("invalid capture manifest")
    record["image"] = str(image)
    if record.get("linear_aov"):
        linear = local_file(folder, "material.rgba32f")
        if linear is None:
            raise FileNotFoundError("capture is missing material.rgba32f")
        record["linear_aov"] = str(linear)
    return record


def scene_name(scene):
    return PurePosixPath(str(scene).replace("\\", "/")).name


def summarize(root, index, folder):
    record = load_capture(root, folder.name)
    key = f"{index}-{folder.name}"
    base_url = f"/capture/{key}/"
    return {
        "key": key, "source": root.name, "status": "captured",
        "app": record.get("app"), "backend": record.get("actual_backend"),
        "requested_backend": record.get("requested_backend"),
        "adapter": record.get("adapter"), "settings": record["settings"],
        "materials": record.get("materials", {}), "encoding": record.get("encoding"),
        "image": base_url + "capture.png",
        "log": base_url + "renderer.log" if local_file(folder, "renderer.log") else None,
        "native_report": (base_url + "native-report.json"
                          if local_file(folder, "native-report.json") else None),
    }


def compatible(left, right, match_filename):
    first, second = left["settings"], right["settings"]
    if not match_filename or first == second:
        return
    # Only relax the machine-local scene path. Keep all other settings exact.
    if scene_name(first.get("scene")) != scene_name(second.get("scene")):
        raise ValueError("Scene filenames differ")
    right["settings"] = {**second, "scene": first.get("scene")}


def handler_for(roots, comparer):
    class ViewerHandler(BaseHTTPRequestHandler):
        def send_data(self, payload, mime, status=HTTPStatus.OK):
            self.send_response(status)
            self.send_header("Content-Type", mime)
            self.send_header("Content-Length", str(len(payload)))
            self.send_header("Cache-Control", "no-store")
            self.send_header("X-Content-Type-Options", "nosniff")
            self.send_header("Content-Security-Policy",
                             "default-src 'self'; base-uri 'none'; frame-ancestors 'none'")
            self.end_headers()
            self.wfile.write(payload)

        def json_response(self, value, status=HTTPStatus.OK):
            self.send_data(json.dumps(value).encode(), "application/json", status)

        def valid_host(self):
            return self.headers.get("Host") in {
                f"127.0.0.1:{self.server.server_port}", f"localhost:{self.server.server_port}"
            }

        def capture_folder(self, key):
            source, sep, ident = key.partition("-")
            if not sep or not source.isascii() or not source.isdecimal() or len(source) > 6:
                raise FileNotFoundError(key)
            index = int(source)
            if index >= len(roots) or not CAPTURE_ID.fullmatch(ident):
                raise FileNotFoundError(key)
            folder = roots[index] / ident
            if folder.is_symlink():
                raise FileNotFoundError(key)
            return roots[index], folder

        def list_captures(self):
            records = []
            for index, root in enumerate(roots):
                for folder in root.iterdir():
                    if not CAPTURE_ID.fullmatch(folder.name) or folder.is_symlink() or not folder.is_dir():
                        continue
                    try:
                        record = summarize(root, index, folder)
                    except (ValueError, OSError):
                        if not local_file(folder, "renderer.log"):
                            continue
                        key = f"{index}-{folder.name}"
                        record = {"key": key, "source": root.name, "status": "log only",
                                  "log": f"/capture/{key}/renderer.log"}
                    records.append((folder.stat().st_mtime, record))
            records.sort(key=lambda pair: pair[0], reverse=True)
            return [record for _, record in records]

        def do_GET(self):
            if not self.valid_host():
                self.json_response({"error": "Invalid local host"}, HTTPStatus.FORBIDDEN)
                return
            route = urlsplit(self.path).path
            if route == "/api/captures":
                self.json_response(self.list_captures())
                return
            try:
                segments = route.strip("/").split("/")
                if route == "/" or (len(segments) == 1 and segments[0] in ASSETS):
                    filename = segments[0] or "index.html"
                    path, mime = local_file(VIEWER, filename), ASSETS[filename]
                elif len(segments) == 3 and segments[0] == "capture" and segments[2] in CAPTURE_FILES:
                    _, folder = self.capture_folder(segments[1])
                    path, mime = local_file(folder, segments[2]), CAPTURE_FILES[segments[2]]
                    if path and segments[2] == "renderer.log":
                        with path.open("rb") as log:
                            offset = max(0, path.stat().st_size - MAX_LOG)
                            log.seek(offset)
                            prefix = b"[Showing the last 256 KiB]\n" if offset else b""
                            self.send_data(prefix + log.read(MAX_LOG), "text/plain; charset=utf-8")
                        return
                elif len(segments) == 2 and segments[0] == "diff" and DIFF_NAME.fullmatch(segments[1]):
                    path, mime = local_file(comparer.artifacts, segments[1]), "image/png"
                else:
                    raise FileNotFoundError(route)
                if path is None:
                    raise FileNotFoundError(route)
                self.send_data(path.read_bytes(), mime)
            except OSError:
                self.json_response({"error": "Artifact unavailable"}, HTTPStatus.NOT_FOUND)

        def do_POST(self):
            allowed_origin = "http://" + self.headers.get("Host", "")
            if not self.valid_host() or self.headers.get("Origin") not in (None, allowed_origin):
                self.json_response({"error": "Invalid local origin"}, HTTPStatus.FORBIDDEN)
                return
            if self.path != "/api/compare":
                self.json_response({"error": "Unknown endpoint"}, HTTPStatus.NOT_FOUND)
                return
            try:
                length = int(self.headers.get("Content-Length", "0"))
                if not 0 < length <= 2048 or self.headers.get_content_type() != "application/json":
                    raise ValueError("Expected a small JSON comparison request")
                request = json.loads(self.rfile.read(length))
                captures = []
                for side in ("left", "right"):
                    root, folder = self.capture_folder(request[side])
                    captures.append(load_capture(root, folder.name))
                compatible(*captures, request.get("match_filename") is True)
                result = comparer.compare(*captures)
                result["image"] = f"/diff/{Path(result['image']).name}"
                self.json_response(result)
            except (ValueError, TypeError, KeyError, OSError, ImportError, AttributeError) as error:
                self.json_response({"error": str(error)}, HTTPStatus.BAD_REQUEST)

    return ViewerHandler


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("artifacts", type=Path, nargs="+", help="MCP capture directories")
    parser.add_argument("--port", type=int, default=8787, help="Loopback port, or 0 for an available port")
    args = parser.parse_args()
    roots = [path.resolve() for path in args.artifacts]
    if any(not root.is_dir() for root in roots):
        parser.error("every capture root must be an existing directory")
    with tempfile.TemporaryDirectory(prefix="lightusd-viewer-") as scratch:
        comparer = CaptureServer({}, Path(scratch), 0)
        with ThreadingHTTPServer(("127.0.0.1", args.port), handler_for(roots, comparer)) as server:
            print(f"Local: http://127.0.0.1:{server.server_port}", flush=True)
            try:
                server.serve_forever()
            except KeyboardInterrupt:
                pass


if __name__ == "__main__":
    main()
