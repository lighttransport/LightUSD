#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Host-local stdio MCP server for native LightUSD renderer captures."""
import argparse
from array import array
import json
import math
import os
from pathlib import Path
import re
import signal
import struct
import subprocess
import sys
import uuid

BACKENDS = {
    "lusdview": ("gl", "vk", "vkr", "hip", "metal"),
    "lusdrender": ("cpu", "vk", "vkraster", "vkr", "hip", "d3d11", "metal"),
    "lusdquicklook": ("cpu", "gl", "vk", "metal"),
    "lmetalview": ("metal",),
    "ld3d12view": ("d3d12", "warp"),
}

CAPTURE_SCHEMA = {
    "app": {"type": "string", "enum": list(BACKENDS)},
    "backend": {"type": "string"},
    "scene": {"type": "string"},
    "width": {"type": "integer", "minimum": 16, "maximum": 2048},
    "height": {"type": "integer", "minimum": 16, "maximum": 2048},
    "camera": {"type": "string"},
    "time": {"type": "number"},
    "mode": {"type": "string", "enum": ["shaded", "albedo", "roughness", "metallic"]},
    "require_graph": {"type": "string", "description": "USD material prim path"},
}


def tool(name, description, properties=None, required=()):
    return {
        "name": name,
        "description": description,
        "inputSchema": {
            "type": "object", "properties": properties or {},
            "required": list(required), "additionalProperties": False,
        },
    }


TOOLS = [
    tool("list_backends", "List configured applications and their capture backend options."),
    tool("capture", "Render with an explicit native backend and retain its image and diagnostics.",
         CAPTURE_SCHEMA, ("app", "backend", "scene")),
    tool("inspect_material", "Read the material execution report from a capture.",
         {"capture": {"type": "string"}, "prim_path": {"type": "string"}},
         ("capture", "prim_path")),
    tool("compare", "Compare compatible PNG or float material captures and save a difference image.",
         {"left": {"type": "string"}, "right": {"type": "string"}}, ("left", "right")),
]


def host_backends(app):
    if sys.platform == "darwin":
        return tuple(backend for backend in BACKENDS[app] if backend in ("cpu", "metal"))
    omitted = ("hip", "metal") if os.name == "nt" else ("d3d11", "d3d12", "warp", "metal")
    return tuple(backend for backend in BACKENDS[app] if backend not in omitted)


def settings(args):
    app, backend = args["app"], args["backend"]
    if backend not in BACKENDS[app]:
        raise ValueError(f"{backend} is unavailable for {app}")
    scene = Path(args["scene"]).expanduser().resolve(strict=True)
    if not scene.is_file() or scene.suffix.lower() not in {".usd", ".usdc", ".usda", ".usdz"}:
        raise ValueError("scene must be a local USD file")
    width, height = args.get("width", 480), args.get("height", 360)
    if any(type(n) is not int or not 16 <= n <= 2048 for n in (width, height)):
        raise ValueError("width and height must be integers in [16, 2048]")
    camera, time = args.get("camera"), args.get("time")
    if camera is not None and (not isinstance(camera, str) or not camera or camera.startswith("-")):
        raise ValueError("camera must be a USD camera name, prim path, or index")
    if time is not None and (type(time) not in (int, float) or not math.isfinite(time)):
        raise ValueError("time must be finite")
    mode = args.get("mode", "shaded")
    if mode not in CAPTURE_SCHEMA["mode"]["enum"]:
        raise ValueError("unknown capture mode")
    return dict(scene=str(scene), width=width, height=height, camera=camera,
                time=time, mode=mode)


def native_args(app, backend, spec, output):
    scene, camera, time, mode = (spec[key] for key in ("scene", "camera", "time", "mode"))
    width, height = str(spec["width"]), str(spec["height"])
    size = f"{width}x{height}"
    if app == "lusdview":
        native_backend = {"hip": "gl", "vkr": "vk"}.get(backend, backend)
        args = [scene, "--size", size, "--frames", "1", "--screenshot", str(output),
                "--backend", native_backend,
                "--render-report", str(output.with_name("native-report.json")),
                "--no-grid", "--no-axes", "--no-skeleton"]
        if backend in ("vk", "vkr", "metal"):
            args += ["--headless"]
        if backend == "vkr":
            args += ["--rt"]
        if backend == "hip":
            if mode != "shaded":
                raise ValueError("lusdview HIP capture exposes shaded output")
            args += ["--hip"]
        if mode != "shaded":
            args += ["--mode", mode]
        return args + (["--camera", camera] if camera is not None else []) + (
            ["--time", str(time)] if time is not None else [])
    if app == "lusdrender":
        if mode != "shaded" and (backend not in ("vkr", "vkraster", "metal") or mode != "albedo"):
            raise ValueError("lusdrender exposes shaded captures and albedo on Metal and supported Vulkan paths")
        args = [scene, str(output), "-w", width, "-height", height, "-stats"]
        args += {
            "cpu": [], "vk": ["-vk"], "vkraster": ["-vkRaster"],
            "vkr": ["-vkr", "-gpuShade", "preview"],
            "hip": ["-hip", "-gpuShade", "preview"], "d3d11": ["-d3d"],
            "metal": ["-metal"],
        }[backend]
        if mode == "albedo":
            args += ["-rtDebugAov", "base"]
            if backend == "vkr":
                args += ["-vkDumpF32", str(output.with_name("material.rgba32f"))]
        return args + (["-camera", camera] if camera is not None else []) + (
            ["-timecode", str(time)] if time is not None else [])
    if app == "lusdquicklook":
        args = [scene, "--screenshot", str(output), "--size", size, "--frames", "8",
                "--backend", backend, "--shading-mode", mode, "--verbose"]
        return args + (["--camera", camera] if camera is not None else []) + (
            ["--time", str(time)] if time is not None else [])
    if app == "lmetalview":
        if mode not in ("shaded", "albedo"):
            raise ValueError("lmetalview exposes shaded and albedo captures")
        args = [scene, "--headless", "--size", size, "--screenshot", str(output), "--no-grid"]
        if mode == "albedo":
            args += ["--material-aov", mode, "--no-background"]
        return args + (["--camera", camera] if camera is not None else []) + (
            ["--time", str(time)] if time is not None else [])
    if camera is not None and (not camera.isascii() or not camera.isdecimal()):
        raise ValueError("ld3d12view camera selection uses a zero-based index")
    args = [scene, "--offscreen", "--no-hud", "--size", size, "--frames", "4",
            "--screenshot", str(output)]
    if mode != "shaded":
        args += ["--material-aov", mode, "--no-background", "--no-grid"]
    return args + (["--warp"] if backend == "warp" else []) + (
        ["--camera", camera] if camera is not None else []) + (
        ["--time", str(time)] if time is not None else [])


def capture_backend(app, requested, log):
    """Extract native device evidence. Fail closed if the selected path is unclear."""
    if app == "lusdquicklook":
        hits = re.findall(r"\[lusdquicklook\] renderer: (\w+) \((.*)\)", log)
        return hits[-1] if hits else (None, None)
    if app == "lmetalview":
        found = re.search(r"lmetalview: renderer: metal \((.*)\)", log)
        return ("metal", found[1]) if found else (None, None)
    if app == "ld3d12view":
        found = re.search(r'ld3d12view: adapter "([^"]+)"', log)
        if found:
            adapter = found[1]
            warp = "basic render" in adapter.lower() or "warp" in adapter.lower()
            return ("warp" if warp else "d3d12"), adapter
        return None, None
    if app == "lusdview":
        if requested == "hip":
            found = re.search(r"HIP RT wrote [^\r\n]+, ([^,)]+)\)", log)
            return ("hip", found[1]) if found else (None, None)
        found = re.search(r"renderer: ([^,]+), GPU: ([^\r\n]+), API:", log)
        if found:
            name, device = found.groups()
            if "opengl" in name.lower() or name == "GL":
                return "gl", device
            if name == "Metal":
                return "metal", device
            if "vulkan" in name.lower():
                caps = re.findall(r"backend=vulkan [^\r\n]*?\brt=(\S+)", log)
                if caps:
                    return ("vk" if caps[-1] == "off" else "vkr"), device
                return ("vk" if "raster" in name.lower() or name == "Vulkan" else "vkr"), device
        return None, None
    if requested == "cpu":
        return "cpu", None
    patterns = {
        "vk": r"Vulkan device: ([^\r\n]+)",
        "vkr": r"Vulkan device: ([^\r\n]+)",
        "metal": r"backend: shared Metal raster \((.*)\)",
        "vkraster": r"backend: shared Vulkan raster \((.*)\)",
        "hip": r"(?:HIP device: |HIP device\[\d+\]: )([^\r\n]+)",
        "d3d11": r"Direct3D 11 device: ([^\r\n]+)",
    }
    if requested == "vkr" and "backend: LightRT VK (ray_query" not in log:
        return None, None
    if requested == "hip":
        found = re.search(r"backend: shared HIP RT \((.*)\)", log)
    else:
        found = re.search(patterns[requested], log)
    return (requested, found[1].split(" (WARNING:", 1)[0]) if found else (None, None)


def read_float_aov(path, dimensions):
    with Path(path).open("rb") as source:
        header = source.read(8)
        if len(header) != 8 or struct.unpack("<ii", header) != dimensions:
            raise ValueError("invalid float AOV dimensions")
        count = dimensions[0] * dimensions[1] * 4
        values = array("f")
        try:
            values.fromfile(source, count)
        except EOFError as error:
            raise ValueError("incomplete float AOV") from error
        if source.read(1):
            raise ValueError("trailing float AOV data")
        if sys.byteorder != "little":
            values.byteswap()
        return values


def material_encoding(backend, linear_aov, mode):
    if linear_aov:
        return "linear-f32"
    if backend in ("vk", "vkr", "vkraster") or (backend == "metal" and mode != "albedo"):
        return "linear-u8"
    return "srgb-u8"


def material_pixels(record, dimensions):
    from PIL import Image

    raw = record.get("linear_aov")
    if raw:
        return read_float_aov(raw, dimensions), None
    with Image.open(record["image"]) as image:
        if image.size != dimensions:
            raise ValueError("captured image dimensions differ")
        rows = image.convert("RGBA").tobytes()
    transfer = record["encoding"]
    luma = [value / 255.0 for value in range(256)]
    if transfer == "srgb-u8":
        luma = [value / 12.92 if value <= 0.04045 else ((value + 0.055) / 1.055) ** 2.4
                for value in luma]
    mask = rows[3::4] if record["foreground_alpha"] else None
    return (luma[value] for value in rows), mask


class CaptureServer:
    def __init__(self, binaries, artifacts, timeout):
        self.binaries = binaries
        self.artifacts = artifacts
        self.timeout = timeout

    def capture(self, args):
        app, backend = args["app"], args["backend"]
        if app not in self.binaries:
            raise ValueError(f"{app} has no configured executable")
        if backend not in host_backends(app):
            raise ValueError(f"{backend} is unavailable for {app} on this host")
        spec = settings(args)
        ident = uuid.uuid4().hex
        directory = self.artifacts / ident
        output = directory / "capture.png"
        command = native_args(app, backend, spec, output)
        directory.mkdir()
        log_path = directory / "renderer.log"
        env = os.environ.copy()
        env["LIGHTUSD_RENDER_DIAGNOSTICS"] = "1"
        launch = [str(self.binaries[app]), *command]
        if sys.platform.startswith("linux") and app == "lusdview" and backend in ("gl", "hip"):
            wrapper = Path(__file__).resolve().parents[2] / "scripts" / "xctest.sh"
            launch.insert(0, str(wrapper))
        with log_path.open("wb") as log_file:
            with subprocess.Popen(launch, stdin=subprocess.DEVNULL, stdout=log_file,
                                  stderr=subprocess.STDOUT, env=env,
                                  start_new_session=os.name != "nt") as process:
                try:
                    returncode = process.wait(timeout=self.timeout)
                except subprocess.TimeoutExpired as error:
                    if os.name == "nt":
                        process.kill()
                    else:
                        os.killpg(process.pid, signal.SIGKILL)
                    raise ValueError(f"capture timed out; log {log_path}") from error
        with log_path.open("rb") as log_file:
            log_file.seek(max(0, log_path.stat().st_size - 1024 * 1024))
            log = log_file.read().decode("utf-8", errors="replace")
        actual, adapter = capture_backend(app, backend, log)
        if returncode != 0 or not output.is_file() or actual != backend:
            raise ValueError(f"capture failed ({returncode}, backend {actual}); log {log_path}")
        native_report = directory / "native-report.json"
        materials = {}
        if native_report.is_file():
            report = json.loads(native_report.read_text(encoding="utf-8"))
            materials = report.get("materials", {})
        for match in re.finditer(r"^LIGHTUSD_MATERIAL (\S+) (\S+)(?: (.*))?$", log, re.M):
            path, mode, reason = match.groups()
            materials[path] = {"mode": mode, "detail": (reason or "").strip()}
        required = args.get("require_graph")
        if required is not None and materials.get(required, {}).get("mode") != "executable-graph":
            raise ValueError(f"graph execution for {required} was not confirmed; log {log_path}")
        linear = directory / "material.rgba32f"
        if app == "lusdrender" and backend == "vkr" and spec["mode"] == "albedo" and not linear.is_file():
            raise ValueError(f"capture did not produce the float material AOV; log {log_path}")
        manifest = dict(id=ident, app=app, requested_backend=backend,
                        actual_backend=actual, adapter=adapter, settings=spec,
                        image=str(output), log=str(log_path), materials=materials,
                        linear_aov=str(linear) if linear.is_file() else None)
        if spec["mode"] != "shaded":
            manifest["encoding"] = material_encoding(backend, manifest["linear_aov"], spec["mode"])
            manifest["foreground_alpha"] = (backend in ("vkraster", "metal") or app == "ld3d12view"
                                             or app == "lusdquicklook")
        (directory / "manifest.json").write_text(json.dumps(manifest, indent=2), encoding="utf-8")
        return manifest

    def load(self, ident):
        if not isinstance(ident, str) or not re.fullmatch(r"[0-9a-f]{32}", ident):
            raise ValueError("invalid capture ID")
        return json.loads((self.artifacts / ident / "manifest.json").read_text(encoding="utf-8"))

    def compare(self, left, right):
        from PIL import Image, ImageChops, ImageStat

        if left["settings"] != right["settings"]:
            raise ValueError("capture scene, camera, time, resolution, and mode must match")
        output = self.artifacts / f"diff-{uuid.uuid4().hex}.png"
        if left["settings"]["mode"] != "shaded":
            dimensions = (left["settings"]["width"], left["settings"]["height"])
            a, mask_a = material_pixels(left, dimensions)
            b, mask_b = material_pixels(right, dimensions)
            use_mask = mask_a is not None and mask_b is not None
            errors = bytearray()
            total, maximum, samples = 0.0, 0.0, 0
            for i, (x, y) in enumerate(zip(a, b)):
                if i % 4 == 3:
                    continue
                pixel = i // 4
                if use_mask and (mask_a[pixel] == 0 or mask_b[pixel] == 0):
                    errors.append(0)
                    continue
                error = abs(x - y)
                if not math.isfinite(error):
                    raise ValueError("nonfinite material sample")
                total += error
                maximum = max(maximum, error)
                samples += 1
                errors.append(round(min(error, 1.0) * 255))
            if not samples:
                raise ValueError("captures have no matching foreground pixels")
            Image.frombytes("RGB", dimensions, bytes(errors)).save(output)
            return {"space": "linear material RGB",
                    "region": "matching foreground" if use_mask else "whole frame",
                    "encodings": [left["encoding"], right["encoding"]],
                    "pixels_compared": samples // 3,
                    "image": str(output), "mean_absolute_error": total / samples,
                    "max_absolute_error": maximum}
        with Image.open(left["image"]) as a, Image.open(right["image"]) as b:
            if a.size != b.size:
                raise ValueError("captured image dimensions differ")
            diff = ImageChops.difference(a.convert("RGB"), b.convert("RGB"))
        diff.save(output)
        return {"space": "display RGB", "region": "whole frame", "image": str(output),
                "mean_absolute_error": sum(ImageStat.Stat(diff).mean) / (3 * 255),
                "max_absolute_error": max(hi for _, hi in diff.getextrema()) / 255}

    def call(self, name, args):
        if name == "list_backends":
            return {app: {"executable": str(binary), "backends": host_backends(app)}
                    for app, binary in self.binaries.items()}
        if name == "capture":
            app = args["app"]
            if app not in BACKENDS:
                raise ValueError("unknown application")
            return self.capture(args)
        if name == "inspect_material":
            report = self.load(args["capture"])
            path = args["prim_path"]
            return {"prim_path": path, "material": report["materials"].get(path),
                    "capture": report["id"], "log": report["log"]}
        if name == "compare":
            return self.compare(self.load(args["left"]), self.load(args["right"]))
        raise ValueError("unknown tool")


def serve(server):
    for line in sys.stdin:
        msg = {}
        try:
            msg = json.loads(line)
            if not isinstance(msg, dict) or msg.get("jsonrpc") != "2.0":
                raise ValueError("invalid JSON-RPC request")
            method = msg.get("method")
            if "id" not in msg:
                continue
            if method == "initialize":
                version = msg.get("params", {}).get("protocolVersion")
                result = {"protocolVersion": version if version in
                          ("2024-11-05", "2025-03-26", "2025-06-18") else "2025-03-26",
                          "capabilities": {"tools": {}},
                          "serverInfo": {"name": "lightusd-render-compare", "version": "1.0"}}
            elif method == "ping":
                result = {}
            elif method == "tools/list":
                result = {"tools": TOOLS}
            elif method == "tools/call":
                try:
                    params = msg["params"]
                    payload = server.call(params["name"], params.get("arguments", {}))
                    result = {"content": [{"type": "text", "text": json.dumps(payload)}]}
                except (KeyError, TypeError, ValueError, OSError, ImportError, subprocess.TimeoutExpired) as error:
                    result = {"isError": True, "content": [{"type": "text", "text": str(error)}]}
            else:
                print(json.dumps({"jsonrpc": "2.0", "id": msg["id"],
                                  "error": {"code": -32601, "message": "Method not found"}}), flush=True)
                continue
            reply = {"jsonrpc": "2.0", "id": msg["id"], "result": result}
        except (KeyError, TypeError, ValueError) as error:
            reply = {"jsonrpc": "2.0", "id": msg.get("id") if isinstance(msg, dict) else None,
                     "error": {"code": -32600, "message": str(error)}}
        print(json.dumps(reply), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for app in BACKENDS:
        parser.add_argument(f"--{app}", type=Path)
    parser.add_argument("--artifacts", required=True, type=Path)
    parser.add_argument("--timeout", type=int, default=180)
    options = parser.parse_args()
    if not 1 <= options.timeout <= 3600:
        parser.error("--timeout must be between 1 and 3600 seconds")
    binaries = {app: vars(options)[app].resolve(strict=True) for app in BACKENDS
                if vars(options)[app] is not None}
    artifacts = options.artifacts.resolve()
    artifacts.mkdir(parents=True, exist_ok=True)
    serve(CaptureServer(binaries, artifacts, options.timeout))


if __name__ == "__main__":
    main()
