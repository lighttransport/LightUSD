#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Review existing renderer captures through a local web server."""
import argparse
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path, PurePosixPath
import re
import tempfile
from urllib.parse import parse_qs, quote, unquote, urlsplit

from render_compare_mcp import CaptureServer, validate_openusd_time

VIEWER = Path(__file__).with_name("viewer")
CAPTURE_ID = re.compile(r"[0-9a-f]{32}")
DIFF_NAME = re.compile(r"diff-[0-9a-f]{32}\.png")
ASSETS = {"index.html": "text/html", "viewer.css": "text/css",
          "viewer.js": "text/javascript"}
CAPTURE_FILES = {"capture.png": "image/png", "renderer.log": "text/plain",
                 "native-report.json": "application/json",
                 "subsurface-analysis.png": "image/png", "linear.exr": "application/octet-stream",
                 "offline-crops.png": "image/png"}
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
    if record.get("app") in ("usdview", "usdrecord"):
        report_path = local_file(folder, "native-report.json")
        if report_path:
            with report_path.open(encoding="utf-8") as file:
                report = json.load(file)
            if "time" in report:
                validate_openusd_time(record["settings"], report)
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
        "operating_system": record.get("operating_system"),
        "requested_backend": record.get("requested_backend"),
        "gpu_backend": record.get("gpu_backend"),
        "profile": record.get("profile"), "machine": record.get("machine"),
        "openusd_version": record.get("openusd_version"),
        "build_revision": record.get("build_revision"),
        "checkout_revision": record.get("checkout_revision"),
        "delegate": record.get("delegate"), "hgi": record.get("hgi"),
        "material_support": record.get("material_support"),
        "graphics_context": record.get("graphics_context"),
        "look": record.get("look"), "look_description": record.get("look_description"),
        "look_material": record.get("look_material"),
        "display_transform": record.get("display_transform"),
        "adapter": record.get("adapter"), "settings": record["settings"],
        "materials": record.get("materials", {}), "encoding": record.get("encoding"),
        "image": base_url + "capture.png",
        "log": base_url + "renderer.log" if local_file(folder, "renderer.log") else None,
        "offline_crops": (base_url + "offline-crops.png"
                          if local_file(folder, "offline-crops.png") else None),
        "linear_image": (base_url + "linear.exr" if local_file(folder, "linear.exr") else None),
        "subsurface_analysis": (base_url + "subsurface-analysis.png"
                                if local_file(folder, "subsurface-analysis.png") else None),
        "native_report": (base_url + "native-report.json"
                          if local_file(folder, "native-report.json") else None),
    }


def capture_identity(record):
    """Stable identity for one rendering variant, ignoring capture run age.

    Repeated batch runs leave several captures with the same scene/settings.
    The viewer lists the newest one so a scene has one tile per rendering.
    """
    settings = record.get("settings", {})
    keys = ("scene", "mode", "time", "frame_label", "camera", "width", "height",
            "material_shading", "display_transform", "reference_camera_light",
            "cpu_subsurface", "subsurface_seed", "integrator", "seed", "max_depth", "lens",
            "reference_camera_light_add", "distant_solid_angle", "no_shadows", "ambient",
            "exposure_stops", "raster_transparency", "raster_transmission", "complexity", "background",
            "samples", "path_trace_max_depth", "smooth", "reference_foreground")
    boolean_keys = {"reference_camera_light", "reference_camera_light_add",
                    "distant_solid_angle", "no_shadows"}
    if (record.get("app"), record.get("requested_backend")) in (
            ("lusdrender", "vkraster"), ("lusdview", "vk")):
        settings = {**settings, "raster_transmission": settings.get("raster_transmission") or "native"}
    values = [False if key in boolean_keys and settings.get(key) is None
              else settings.get(key) for key in keys]
    return json.dumps([
        record.get("app"), record.get("requested_backend"), record.get("backend"),
        record.get("gpu_backend"), record.get("profile"), record.get("look"),
        record.get("operating_system"), record.get("machine"), record.get("adapter"),
        values,
    ], sort_keys=True, default=str)


def compatible(left, right, match_filename):
    first, second = left["settings"], right["settings"]
    if not match_filename or first.get("scene") == second.get("scene"):
        return
    # Only relax the machine-local scene path. Keep all other settings exact.
    if scene_name(first.get("scene")) != scene_name(second.get("scene")):
        raise ValueError("Scene filenames differ")
    right["settings"] = {**second, "scene": first.get("scene")}


def handler_for(roots, comparer, assets_root=None, batch_only=False, host="127.0.0.1"):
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
            port = self.server.server_port
            allowed = {f"127.0.0.1:{port}", f"localhost:{port}"}
            if host == "0.0.0.0":
                # Wildcard binding receives connections on a concrete local
                # interface. Accept that address, not arbitrary Host names.
                allowed.add(f"{self.connection.getsockname()[0]}:{port}")
            elif host not in ("127.0.0.1", "localhost"):
                allowed.add(f"{host}:{port}")
            return self.headers.get("Host") in allowed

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
                if batch_only:
                    report = local_file(root, "usd-assets-test-set-results.json")
                    if report is None:
                        continue
                    try:
                        scenes = json.loads(report.read_text(encoding="utf-8"))["scenes"]
                        ids = {cid for scene in scenes for cid in scene["captures"]
                               if isinstance(cid, str) and CAPTURE_ID.fullmatch(cid)}
                    except (OSError, ValueError, KeyError, TypeError):
                        continue
                    folders = (root / cid for cid in ids)
                else:
                    folders = root.iterdir()
                for folder in folders:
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
            seen = set()
            unique = []
            for _, record in records:
                if record["status"] == "captured":
                    identity = capture_identity(record)
                    if identity in seen:
                        continue
                    seen.add(identity)
                unique.append(record)
            return unique

        def list_references(self, scene):
            if assets_root is None or not scene:
                return []
            relative = PurePosixPath(scene)
            if relative.is_absolute() or any(part in ("", ".", "..") for part in relative.parts):
                raise ValueError("invalid scene path")
            tree = "full_assets" if relative.parts[0] == "full_assets" else "test_assets"
            tail = relative.parts[1:] if tree == "full_assets" else relative.parts
            scene_file = (assets_root / tree / Path(*tail)).resolve()
            allowed = (assets_root / tree).resolve()
            if not scene_file.is_relative_to(allowed) or not scene_file.is_file():
                return []
            folders = (scene_file.parent / "screenshot", scene_file.parent / "screenshots")
            images = []
            for folder in folders:
                if folder.is_symlink() or not folder.is_dir():
                    continue
                for image in sorted(folder.iterdir(), key=lambda item: item.name.casefold()):
                    if image.is_symlink() or not image.is_file() or image.suffix.lower() not in {
                        ".png", ".jpg", ".jpeg", ".gif", ".webp"
                    }:
                        continue
                    images.append({"src": "/asset/" + quote(image.relative_to(assets_root).as_posix(), safe="/"),
                                   "caption": f"{scene_file.parent.name} · {image.name}"})
            return images

        def do_GET(self):
            if not self.valid_host():
                self.json_response({"error": "Invalid local host"}, HTTPStatus.FORBIDDEN)
                return
            route = urlsplit(self.path).path
            if route == "/api/captures":
                self.json_response(self.list_captures())
                return
            if route == "/api/references":
                try:
                    scene = parse_qs(urlsplit(self.path).query).get("scene", [""])[0]
                    self.json_response({"images": self.list_references(scene)})
                except ValueError as error:
                    self.json_response({"error": str(error)}, HTTPStatus.BAD_REQUEST)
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
                elif route.startswith("/asset/") and assets_root is not None:
                    relative = PurePosixPath(unquote(route[len("/asset/"):]))
                    if relative.is_absolute() or any(part in ("", ".", "..") for part in relative.parts):
                        raise FileNotFoundError(route)
                    path = (assets_root / Path(*relative.parts)).resolve()
                    if not path.is_relative_to(assets_root) or path.suffix.lower() not in {
                        ".png", ".jpg", ".jpeg", ".gif", ".webp"
                    }:
                        raise FileNotFoundError(route)
                    mime = {".png": "image/png", ".jpg": "image/jpeg", ".jpeg": "image/jpeg",
                            ".gif": "image/gif", ".webp": "image/webp"}[path.suffix.lower()]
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
                result = comparer.compare(*captures, resize=request.get("resize") is True)
                result["image"] = f"/diff/{Path(result['image']).name}"
                self.json_response(result)
            except (ValueError, TypeError, KeyError, OSError, ImportError, AttributeError) as error:
                self.json_response({"error": str(error)}, HTTPStatus.BAD_REQUEST)

    return ViewerHandler


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("artifacts", type=Path, nargs="+", help="MCP capture directories")
    parser.add_argument("--port", type=int, default=8787, help="Listen port, or 0 for an available port")
    parser.add_argument("--host", default="127.0.0.1",
                        help="Listen address and hostname used in the URL (default: 127.0.0.1)")
    parser.add_argument("--batch-only", action="store_true",
                        help="List only captures indexed by each root's USD asset batch report")
    parser.add_argument("--assets-root", type=Path,
                        default=Path(os.environ["USD_ASSETS_ROOT"]) if os.environ.get("USD_ASSETS_ROOT") else None,
                        help="USD assets root containing test_assets/ or full_assets/")
    args = parser.parse_args()
    roots = [path.resolve() for path in args.artifacts]
    if any(not root.is_dir() for root in roots):
        parser.error("every capture root must be an existing directory")
    assets_root = args.assets_root.expanduser().resolve() if args.assets_root else None
    if assets_root is not None and not any((assets_root / part).is_dir()
                                           for part in ("test_assets", "full_assets")):
        parser.error("--assets-root must contain test_assets or full_assets")
    with tempfile.TemporaryDirectory(prefix="lightusd-viewer-") as scratch:
        comparer = CaptureServer({}, Path(scratch), 0)
        handler = handler_for(roots, comparer, assets_root, batch_only=args.batch_only,
                              host=args.host)
        with ThreadingHTTPServer((args.host, args.port), handler) as server:
            display_host = f"[{args.host}]" if ":" in args.host else args.host
            print(f"Viewer: http://{display_host}:{server.server_port}", flush=True)
            try:
                server.serve_forever()
            except KeyboardInterrupt:
                pass


if __name__ == "__main__":
    main()
