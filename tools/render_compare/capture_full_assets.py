#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Run the curated GPU full-assets review. Run with access to the GPU devices."""

import argparse
import json
import math
import os
import os
from pathlib import Path
import re
import subprocess
import time
import uuid
import xml.etree.ElementTree as ET

import numpy as np
from PIL import Image, ImageDraw

import capture_usd_assets_test_set as batch
import render_compare_mcp as compare

TOOL_ROOT = Path(__file__).resolve().parents[2]
REPO = Path(os.environ.get("LIGHTUSD_ROOT", TOOL_ROOT)).resolve()
VEHICLES = ("4wd", "ambulance", "formula", "sedan", "tractor", "truckFlat", "van")
TIER1 = [
    f"Vehicles/USD_Mini_Car_Kit/assets/vehicles/{name}/asset/{name}FullAsset.usda"
    for name in VEHICLES
] + [
    "UsdCookie/UsdCookie.usdz", "Teapot/Teapot.usd",
    "ElephantWithMonochord/SoC-ElephantWithMonochord.usdc",
    "CarbonFrameBike/CarbonFrameBike.usdz",
    "SubdivisionSurfaces/Creases_SpinningPyramids.usda",
]
BALL = "StandardShaderBall/standard_shader_ball_scene.usda"
CHESS = "OpenChessSet/chess_set.usda"
BALL_VARIANTS = {
    f"StandardShaderBall/{material}{suffix}.usda": f"{material}{suffix}.mtlx"
    for material in ("bubblegum", "glass", "gold", "plastic")
    for suffix in ("", "_openpbr")
}
MATERIAL_DIR = TOOL_ROOT / "usd-wg/extensions/materials"
if not MATERIAL_DIR.is_dir():
    MATERIAL_DIR = Path(__file__).resolve().with_name("materials")
OWN_LOOK_CONFIG = MATERIAL_DIR / "shaderball-subsurface-anisotropic.json"
OWN_LOOK = json.loads(OWN_LOOK_CONFIG.read_text(encoding="utf-8"))
OWN_LOOKS = {entry["scene"]: entry for entry in [OWN_LOOK, *OWN_LOOK.get("controls", [])]}
for scene in OWN_LOOKS:
    BALL_VARIANTS[scene] = OWN_LOOK_CONFIG.parent / OWN_LOOK["material"]
TIER2 = (BALL, CHESS, *BALL_VARIANTS)
BLACK = [0.0, 0.0, 0.0]


def scene_rig(chess, bike=False):
    lights = [((-42, -32, 0), (1.0, 0.93, 0.82), 2.4, 5),
              ((-24, 148, 0), (0.66, 0.78, 1.0), 0.8, 8)]
    if bike:
        lights.append(((15, 32, 0), (1.0, 0.98, 0.95), 2.2, 12))
    text = 'def Scope "LightUSDCompareLights" {\n'
    for name, (rotation, rgb, power, angle) in zip(("Key", "Fill", "Rim"), lights):
        text += f'''    def DistantLight "{name}" {{
        float inputs:intensity = {power}
        bool inputs:normalize = 1
        float inputs:angle = {angle}
        color3f inputs:color = {rgb}
        double3 xformOp:rotateXYZ = {rotation}
        uniform token[] xformOpOrder = ["xformOp:rotateXYZ"]
    }}
'''
    color = (0.34, 0.25, 0.18) if chess else (0.5, 0.5, 0.5)
    return text + f'''    def DomeLight "World" {{
        color3f inputs:color = {color}
        float inputs:intensity = 0.35
    }}
}}
'''


def shaderball_variant(source, destination, filename, overrides=None):
    """Translate the example's constant surface inputs to a USD shader network."""
    material = Path(filename)
    if not material.is_absolute():
        material = source.parent / "example_materials" / material
    document = ET.parse(material).getroot()
    surface = document.find("surfacematerial/input[@name='surfaceshader']")
    shader_name = surface.get("nodename") if surface is not None else None
    shader = next((node for node in document
                   if shader_name and node.get("name") == shader_name), None)
    if shader is None or shader.tag not in ("standard_surface", "open_pbr_surface"):
        raise ValueError(f"unsupported surface shader in {filename}")
    overrides = dict(overrides or {})
    inputs = []
    for port in shader:
        kind, name, value = (port.get(key) for key in ("type", "name", "value"))
        if port.tag != "input" or not re.fullmatch(r"[A-Za-z_][A-Za-z_0-9]*", name or ""):
            raise ValueError(f"unsupported input in {filename}: {name}")
        if name in overrides:
            if kind != "float" or type(overrides[name]) not in (int, float):
                raise ValueError(f"unsupported override in {filename}: {name}")
            value = str(overrides.pop(name))
        components = [float(component) for component in (value or "").split(",")]
        if not all(map(math.isfinite, components)):
            raise ValueError(f"nonfinite input in {filename}: {name}")
        if kind == "color3" and len(components) == 3:
            authored = str(tuple(components))
            kind = "color3f"
        elif kind == "float" and len(components) == 1:
            authored = str(components[0])
        else:
            raise ValueError(f"unsupported input type in {filename}: {kind}")
        inputs.append(f"        {kind} inputs:{name} = {authored}")
    if overrides:
        raise ValueError(f"unknown input overrides in {filename}: {', '.join(overrides)}")
    destination.write_text(f'''#usda 1.0
(
    defaultPrim = "standard_shader_ball_scene"
    metersPerUnit = 0.01
    upAxis = "Y"
    startTimeCode = 3
    endTimeCode = 3
    subLayers = [@./{source.name}@]
)

def Material "CompareMaterial"
{{
    token outputs:mtlx:surface.connect = </CompareMaterial/Surface.outputs:out>
    def Shader "Surface"
    {{
        uniform token info:id = "ND_{shader.tag}_surfaceshader"
{chr(10).join(inputs)}
        token outputs:out
    }}
}}

over "standard_shader_ball_scene"
{{
    over "shader_ball"
    {{
        over "material_surface" (prepend apiSchemas = ["MaterialBindingAPI"])
        {{
            rel material:binding = </CompareMaterial>
        }}
    }}
}}
''', encoding="utf-8")


def shot(args, profiles, scene):
    source = args.assets_root / scene
    scene = scene.removeprefix("full_assets/")
    if scene in BALL_VARIANTS:
        base = args.assets_root / "full_assets" / BALL
        destination = batch.mirror_asset_parent(
            base, args.assets_root, args.artifacts / "_shots") / source.name
        if scene in OWN_LOOKS and scene != OWN_LOOK["scene"]:
            primary = destination.with_name(Path(OWN_LOOK["scene"]).name)
            shaderball_variant(base, primary, BALL_VARIANTS[OWN_LOOK["scene"]])
        shaderball_variant(base, destination, BALL_VARIANTS[scene],
                           OWN_LOOKS.get(scene, {}).get("overrides"))
        return destination, "/standard_shader_ball_scene/camera", 3.0, args.size, args.size, None
    if scene.startswith("SubdivisionSurfaces/"):
        width = 800 if args.phase == "preview" else args.size
        destination = batch.mirror_asset_parent(
            source, args.assets_root, args.artifacts / "_shots") / "LightUSDCompare.usda"
        destination.write_text(f'''#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 1
    upAxis = "Y"
    startTimeCode = 1
    endTimeCode = 192
    subLayers = [@./{source.name}@]
)

''' + scene_rig(False), encoding="utf-8")
        return destination, "/World/Camera", 24.0, width, width * 3 // 7, None
    width, height = ((args.size, args.size) if scene in TIER2 else (800, 600))
    frame = 3.0 if scene == BALL else (
        0.0 if scene.startswith(("ElephantWithMonochord/", "CarbonFrameBike/")) else None)
    metadata = compare.openusd_capture.inspect_scene(
        profiles["v26.11"], str(source), bounds_time=frame)
    if scene == BALL:
        return source, "/standard_shader_ball_scene/camera", frame, width, height, None
    wrapper = "LightUSDCompareDetail.usda" if scene == CHESS else "LightUSDCompare.usda"
    destination = batch.mirror_asset_parent(
        source, args.assets_root, args.artifacts / "_shots") / wrapper
    direction = (0.62, 0.42, 0.66) if scene == CHESS else (
        (0.28, 0.38, 1.0) if scene.startswith("CarbonFrameBike/") else (1.0, 0.52, 1.0))
    view = batch.camera_layer(source, destination, metadata["bounds"], metadata["up_axis"],
                              batch.normalize(direction), None, width, height)
    if not view:
        raise ValueError(f"cannot frame {scene}: no geometry bounds")
    content = destination.read_text(encoding="utf-8")
    if scene == CHESS:
        content = content.replace("    subLayers", '    metersPerUnit = 1\n    upAxis = "Y"\n    subLayers', 1)
        # USD camera optics are in tenths of a stage unit. Convert the
        # millimeter values used by the framing helper to this meter stage.
        content = re.sub(
            r"(float (?:focalLength|horizontalAperture|verticalAperture) = )([\d.e+-]+)",
            lambda match: match[1] + f"{float(match[2]) * 0.01:.9g}", content)
        # Keep the camera position and clipping range while filling more of the
        # frame with the board and its smaller materials.
        content = re.sub(
            r"(float focalLength = )([\d.e+-]+)",
            lambda match: match[1] + f"{float(match[2]) * 1.36:.9g}", content)
    destination.write_text(content + scene_rig(scene == CHESS, scene.startswith("CarbonFrameBike/")),
                           encoding="utf-8")
    focus = round(view["distance"] * 0.94, 6) if scene == CHESS else None
    return destination, view["path"], frame, width, height, focus


def check_image(path, size):
    with Image.open(path) as image:
        if image.size != size or max(np.asarray(image.convert("RGB")).std(axis=(0, 1))) < 1.0:
            raise ValueError(f"unexpected dimensions or blank image at {path}")


def offline_capture(args, app, backend, spec, lens=False):
    directory = args.artifacts / uuid.uuid4().hex
    directory.mkdir()
    image, linear, native, log = (directory / name for name in (
        "capture.png", "linear.exr", "native-report.json", "renderer.log"))
    width, height = spec["width"], spec["height"]
    if app == "cycles":
        command = [str(args.blender), "--background", "--factory-startup", "--python-exit-code", "1",
                   "--python", str(Path(__file__).with_name("repro_full_assets_cycles.py")),
                   "--", spec["capture_scene"], spec["camera"], str(args.assets_root),
                   str(directory), str(width), str(height), str(args.samples),
                   str(spec["focus_distance"]) if lens else "0",
                   str(spec["time"] if spec["time"] is not None else 1)]
    else:
        common = ["--path-trace", "--pt-quality", "final", "--pt-samples", str(args.samples),
                  "--pt-max-depth", "12", "--pt-rr-depth", "5", "--pt-seed", "1",
                  "--pt-variance", "0", "--linear-output", str(linear)]
        if app == "lusdview":
            command = [str(args.lusdview), spec["capture_scene"], "--headless", "--backend", "vk",
                       *(["--hip"] if backend == "hip" else []),
                       "--camera", spec["camera"], "--size", f"{width}x{height}", "--no-grid",
                       "--pt-denoise", "off", "--pt-firefly-clamp", "0", "--no-rt-lod",
                       "--screenshot", str(image), "--render-report", str(native), *common]
            if lens:
                command += ["--f-stop", "4", "--focus-distance", str(spec["focus_distance"])]
            if spec["time"] is not None:
                command += ["--time", str(spec["time"])]
            if spec.get("dome_light_visible") is False:
                command.append("--capture-black-background")
        else:
            command = [str(args.lusdrender), spec["capture_scene"], str(image),
                       "-hip" if backend == "hip" else "-vkr", "-gpuShade", "preview",
                       "-camera", spec["camera"], "-width", str(width), "-height", str(height),
                       "-purpose", "default,render", *common]
            if spec["time"] is not None:
                command += ["-timecode", str(spec["time"])]
            if spec.get("dome_light_visible") is False:
                command += ["-hideDome", "-bg", "0,0,0"]
    start = time.monotonic()
    environment = os.environ.copy()
    if backend == "vksw":
        environment.update(LUSDVIEW_RT_FORCE_SW="1", LUSDVIEW_RT_ALLOW_COLD_COMPILE="1")
    with log.open("w", encoding="utf-8") as stream:
        subprocess.run(command, stdout=stream, stderr=subprocess.STDOUT,
                       check=True, timeout=args.timeout, env=environment)
    log_text = log.read_text(errors="replace")
    if re.search(r"unsupported_mtlx=[1-9]|missing_textures=[1-9]|degraded_materials=[1-9]",
                 log_text):
        raise ValueError(f"scene load degraded; see {log}")
    shader_variant = None
    if app == "cycles":
        report = json.loads(native.read_text())
        adapter = report["device"]
        if report["samples"] != args.samples or report["backend"] != backend.upper():
            raise ValueError(f"Cycles device and sample settings were not confirmed; see {log}")
    else:
        actual, adapter = compare.capture_backend(app, backend, log_text)
        detected_backend = "vkr" if backend == "vksw" else backend
        if actual != detected_backend or not adapter or "llvmpipe" in adapter.lower():
            raise ValueError(f"unexpected device {actual}: {adapter}; see {log}")
        if app == "lusdview":
            report = json.loads(native.read_text())
            progress = report["render"]
            shader_variant = report["backend"].get("rt_shader_variant")
            if backend == "vkr" and report["backend"]["name"] != "Vulkan (ray query)":
                raise ValueError(f"hardware Vulkan ray query did not run; see {native}")
            if backend == "vksw" and shader_variant != "compute-bvh-full":
                raise ValueError(f"full Vulkan compute-BVH shader did not run; see {native}")
            bad = report.get("load_diagnostics", {})
            if (report["status"] != "ok" or progress["integrator"] != "path"
                or progress["samples"] < args.samples or progress.get("rt_build_incomplete")
                or any(bad.get(key, 0) for key in ("missing_textures", "unsupported_mtlx",
                                                   "degraded_materials"))):
                raise ValueError(f"unfinished or degraded path trace; see {native}")
        else:
            pattern = (r"production path, samples=(\d+)" if backend == "vkr"
                       else r"path samples=(\d+)")
            found = re.search(pattern, log_text)
            if not found or int(found[1]) != args.samples:
                raise ValueError(f"GPU path dispatch not confirmed; see {log}")
    if not linear.is_file() or linear.stat().st_size == 0:
        raise ValueError(f"missing linear EXR; see {log}")
    check_image(image, (width, height))
    common_display(linear, image)
    record = dict(id=directory.name, app=app, requested_backend=backend, actual_backend=backend,
                  adapter=adapter, operating_system="Linux", image=str(image), log=str(log),
                  seconds=round(time.monotonic() - start, 3), settings={
                      **spec, "integrator": "path", "samples": args.samples, "seed": 1,
                      "max_depth": 12, "lens": "f/4" if lens else "pinhole"},
                  display_transform="filmic")
    if shader_variant:
        record["rt_shader_variant"] = shader_variant
    (directory / "manifest.json").write_text(json.dumps(record, indent=2), encoding="utf-8")
    return record


def read_exr(path):
    with Image.open(path.with_name("capture.png")) as image:
        width, height = image.size
    raw = subprocess.check_output([
        "ffmpeg", "-v", "error", "-threads", "1", "-i", str(path), "-frames:v", "1",
        "-threads", "1", "-f", "rawvideo", "-pix_fmt", "gbrapf32le", "-"])
    pixels = np.frombuffer(raw, dtype="<f4").reshape(4, height, width)
    if not np.isfinite(pixels).all():
        raise ValueError(f"invalid EXR: {path}")
    return pixels[[2, 0, 1]].transpose(1, 2, 0)



def common_display(linear, image):
    raw = np.maximum(read_exr(linear), 0.0)
    mapped = raw / (1.0 + raw)
    rgb = np.where(mapped <= 0.0031308, mapped * 12.92,
                   1.055 * mapped ** (1 / 2.4) - 0.055)
    Image.fromarray(np.round(rgb * 255).astype(np.uint8)).save(image)


def save_metrics(root, entries):
    groups = {}
    for scene, entry in entries.items():
        if not any(scene.endswith(s) for s in TIER2):
            continue
        records = [json.loads((root / cid / "manifest.json").read_text())
                   for cid in entry["captures"] if (root / cid / "linear.exr").is_file()]
        pinhole = {(item["app"], item["actual_backend"]): item for item in records
                   if item["settings"]["lens"] == "pinhole"}
        reference = next((pinhole[key] for key in (("lusdview", "vkr"),
                          ("lusdview", "hip"), ("lusdview", "vksw"), ("lusdrender", "vkr"),
                          ("lusdrender", "hip"), ("cycles", "hip"))
                          if key in pinhole), None)
        if not reference:
            continue
        truth = read_exr(root / reference["id"] / "linear.exr").astype(np.float64)
        stats = {}
        rows = []
        for item in records:
            if item["settings"]["lens"] != "pinhole":
                continue
            pixels = read_exr(root / item["id"] / "linear.exr").astype(np.float64)
            if pixels.shape != truth.shape:
                continue
            with Image.open(root / item["id"] / "capture.png") as image:
                w, h = image.size
                crop = image.crop((w * 0.19, h * 0.33, w * 0.81, h * 0.79))
                crop.thumbnail((280, 208))
                rows.append((f"{item['app']} / {item['actual_backend']}", crop.copy()))
            error = float(np.sqrt(np.mean((pixels - truth)**2)))
            stats[f"{item['app']}/{item['actual_backend']}"] = {
                "linear_rmse": error,
                "linear_absolute_error_p99": float(np.quantile(np.abs(pixels - truth), 0.99)),
                "peak_linear_rgb": float(pixels.max()),
                "linear_normalized_rmse": error / max(1e-8, float(np.sqrt(np.mean(truth**2)))),
            }
        groups[scene] = {
            "reference": {"id": reference["id"], "app": reference["app"],
                          "backend": reference["actual_backend"]},
            "comparisons": stats,
        }
        if rows:
            height = max(crop.height for _, crop in rows) + 27
            sheet = Image.new("RGB", (560, height * math.ceil(len(rows) / 2)), "#18191c")
            draw = ImageDraw.Draw(sheet)
            for index, (label, crop) in enumerate(rows):
                x, y = index % 2 * 280, index // 2 * height
                draw.text((x + 8, y + 6), label, fill="white")
                sheet.paste(crop, (x, y + 23))
            for item in records:
                sheet.save(root / item["id"] / "offline-crops.png")
    (root / "offline-metrics.json").write_text(json.dumps(groups, indent=2), encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--assets-root", type=Path, default=Path(os.environ.get("USD_ASSETS_ROOT", TOOL_ROOT / "usd-wg/assets")))
    parser.add_argument("--artifacts", type=Path, required=True)
    parser.add_argument("--lusdrender", type=Path,
                        default=REPO / "build_ninja/lusdview_lightrt_c_build/lusdrender")
    parser.add_argument("--lusdview", type=Path, default=REPO / "build_ninja/lusdview")
    parser.add_argument("--blender", type=Path)
    parser.add_argument("--openusd-release", type=Path,
                        default=os.environ.get("OPENUSD_RELEASE_ROOT"))
    parser.add_argument("--openusd-dev", type=Path,
                        default=os.environ.get("OPENUSD_DEV_ROOT"))
    parser.add_argument("--vulkan-icd", default=os.environ.get("VK_DRIVER_FILES"))
    parser.add_argument("--phase", choices=("preview", "offline", "cycles", "report"), required=True)
    parser.add_argument("--tier", choices=("1", "2", "all"), default="all")
    parser.add_argument("--scene", choices=[*TIER1, *TIER2], action="append")
    parser.add_argument("--replace", action="store_true")
    parser.add_argument("--lens", choices=("pinhole", "f4"))
    parser.add_argument("--app", choices=("lusdrender", "lusdview", "usdrecord", "usdview", "cycles"))
    parser.add_argument("--backend", choices=("vk", "vkraster", "vkr", "vksw", "hip", "gl", "default"))
    parser.add_argument("--size", type=int, default=640)
    parser.add_argument("--samples", type=int, default=256)
    parser.add_argument("--timeout", type=int, default=1800)
    parser.add_argument("--require-gpu", default="", help="optional required GPU name substring")
    args = parser.parse_args()
    if not args.openusd_release and args.phase != "report":
        parser.error("--openusd-release or OPENUSD_RELEASE_ROOT is required")
    if args.phase == "preview" and not args.openusd_dev:
        parser.error("--openusd-dev or OPENUSD_DEV_ROOT is required for preview")
    if args.backend == "vksw" and (args.phase != "offline" or args.app not in (None, "lusdview")):
        parser.error("--backend vksw requires the lusdview offline phase")
    args.assets_root = args.assets_root.resolve(strict=True)
    args.artifacts = args.artifacts.resolve()
    args.artifacts.mkdir(parents=True, exist_ok=True)
    if args.phase == "cycles" and not (args.blender and args.blender.is_file()):
        parser.error("cycles phase requires a working --blender binary")
    env = {"LIGHTUSD_USDVIEW_HEADLESS_GPU": "1",
           "XCTEST_REAL_DISPLAY": "0", "XCTEST_ACTIVE": "0"}
    if args.vulkan_icd:
        env.update(VK_DRIVER_FILES=args.vulkan_icd, VK_ICD_FILENAMES=args.vulkan_icd)
    if args.require_gpu:
        env["LIGHTUSD_OPENUSD_EXPECT_GPU_NAME"] = args.require_gpu
    os.environ.update(env)
    profiles = {"v26.11": {"root": str(args.openusd_release) if args.openusd_release else None, "env": env},
                "dev": {"root": str(args.openusd_dev) if args.openusd_dev else None, "env": env}}
    server = compare.CaptureServer({"lusdview": args.lusdview, "lusdrender": args.lusdrender},
                                   args.artifacts, args.timeout, profiles)
    index = args.artifacts / "usd-assets-test-set-results.json"
    results = json.loads(index.read_text()) if index.is_file() else {
        "name": "USD WG Full Assets", "scenes": [],
        "asset_revision": subprocess.check_output(
            ["git", "-C", str(args.assets_root), "rev-parse", "HEAD"], text=True).strip(),
        "lightusd_revision": subprocess.check_output(
            ["git", "-C", str(REPO), "rev-parse", "HEAD"], text=True).strip(),
        "credits": "USD Assets Working Group. See each asset directory for its credits and license.",
    }
    if "comparison_tools_revision" not in results:
        results["comparison_tools_revision"] = subprocess.check_output(
            ["git", "-C", str(TOOL_ROOT), "rev-parse", "HEAD"], text=True).strip()
    if "lightusd_revision" not in results:
        results["lightusd_revision"] = subprocess.check_output(
            ["git", "-C", str(REPO), "rev-parse", "HEAD"], text=True).strip()
    entries = {item["scene"]: item for item in results["scenes"]}
    if args.phase == "report":
        for entry in entries.values():
            for capture_id in entry["captures"]:
                folder = args.artifacts / capture_id
                linear = folder / "linear.exr"
                if linear.is_file():
                    common_display(linear, folder / "capture.png")
        save_metrics(args.artifacts, entries)
        batch.write_results(args.artifacts, results)
        return 0
    cases = TIER1 if args.phase == "preview" and args.tier != "2" else []
    if args.tier != "1":
        cases = [*cases, *TIER2]
    if args.phase in ("offline", "cycles") and args.scene and args.tier != "2":
        cases += [scene for scene in args.scene if scene.startswith("SubdivisionSurfaces/")]
    if args.scene:
        cases = [scene for scene in cases if scene in args.scene]
    failures = 0
    for scene in cases:
        relative = "full_assets/" + scene
        path, camera, frame, width, height, focus = shot(args, profiles, relative)
        entry = entries.setdefault(relative, {"scene": relative, "captures": [], "errors": []})
        if scene in OWN_LOOKS:
            source = path.with_name(Path(OWN_LOOK["scene"]).name)
        else:
            source = path if scene in BALL_VARIANTS else args.assets_root / relative
        spec = {"scene": str(source), "capture_scene": str(path),
                "camera": camera, "time": frame, "width": width, "height": height,
                "mode": "shaded", "frame_label": "matched", "disable_camera_light": True}
        if scene == CHESS:
            spec.update(background=BLACK, dome_light_visible=False)
        if args.phase == "preview":
            renderers = [("lusdrender", "vkraster", None, False), ("lusdview", "vk", None, False)]
            if scene in TIER2:
                if scene not in BALL_VARIANTS:
                    renderers = []
                renderers += [(app, backend, None, False)
                              for app in ("lusdrender", "lusdview")
                              for backend in ("vkr", "hip")]
            renderers += [(app, backend, profile, False)
                          for profile in (("v26.11", "dev") if scene in TIER2 else ("v26.11",))
                          for app, backend in (("usdrecord", "gl"), ("usdview", "default"))]
        elif args.phase == "offline":
            renderers = [(app, backend, None, False) for app in ("lusdrender", "lusdview")
                         for backend in ("vkr", "hip")]
            if scene == CHESS and args.samples > 16:
                renderers += [("lusdview", backend, None, True) for backend in ("vkr", "hip")]
            if args.backend == "vksw":
                renderers = [("lusdview", "vksw", None, False)]
                if scene == CHESS and args.samples > 16:
                    renderers.append(("lusdview", "vksw", None, True))
        else:
            cycles_backend = os.environ.get("LIGHTUSD_CYCLES_DEVICE", "HIP").lower()
            renderers = [("cycles", cycles_backend, None, False)]
            if scene == CHESS and args.samples > 16:
                renderers.append(("cycles", cycles_backend, None, True))
        for app, backend, profile, lens in renderers:
            if (args.app and app != args.app) or (args.backend and backend != args.backend):
                continue
            if args.lens and lens != (args.lens == "f4"):
                continue
            mode = "preview" if args.phase == "preview" else "path"
            label = f"{app}/{backend}/{profile or mode}/{('f4' if lens else 'pinhole')}"
            def matches(cid, check_shot=False):
                try:
                    manifest = json.loads((args.artifacts / cid / "manifest.json").read_text())
                except (OSError, ValueError):
                    return False
                s = manifest["settings"]
                return (manifest["app"] == app and manifest["requested_backend"] == backend
                        and manifest.get("profile") == profile
                        and s.get("integrator", "preview") == mode
                        and s.get("lens", "pinhole") == ("f/4" if lens else "pinhole")
                        and s["width"] == width and s["height"] == height
                        and (not check_shot or s.get("capture_scene") == str(path))
                        and (mode == "preview" or s["samples"] == args.samples))
            previous = [cid for cid in entry["captures"] if matches(cid)]
            if not args.replace and any(matches(cid, check_shot=True) for cid in previous):
                continue
            entry["errors"] = [e for e in entry["errors"] if not e.startswith(label + ":")]
            try:
                if mode == "preview":
                    options = {**spec, "app": app, "backend": backend}
                    options = {key: value for key, value in options.items() if value is not None}
                    if profile:
                        options.update(profile=profile, background=BLACK)
                    if backend in ("vkraster", "vk"):
                        options.update(background=BLACK, dome_light_visible=False)
                    extra = ["-gpuTriangleChunk", "2500000"] if (
                        app == "lusdrender" and backend == "vkr") else []
                    record = server.capture(options, native_extra=extra)
                    if app == "lusdrender" and backend == "vkr":
                        log_text = Path(record["log"]).read_text(errors="replace")
                        if "descriptor MaterialX, OpenPBR preview" not in log_text:
                            raise ValueError(f"GPU preview shading not confirmed; see {record['log']}")
                    adapter = record.get("adapter") or ""
                    if args.require_gpu.casefold() not in adapter.casefold():
                        raise ValueError(f"unexpected GPU {adapter}; see {record['log']}")
                    check_image(Path(record["image"]), (width, height))
                else:
                    record = offline_capture(args, app, backend,
                                             {**spec, "focus_distance": focus if lens else None}, lens)
                if scene in OWN_LOOKS:
                    record["look"] = OWN_LOOKS[scene]["label"]
                    record["look_description"] = OWN_LOOKS[scene]["description"]
                    record["look_material"] = str(
                        (OWN_LOOK_CONFIG.parent / OWN_LOOK["material"]).relative_to(TOOL_ROOT))
                    (args.artifacts / record["id"] / "manifest.json").write_text(
                        json.dumps(record, indent=2), encoding="utf-8")
                entry["captures"] = [cid for cid in entry["captures"] if cid not in previous]
                entry["captures"].append(record["id"])
                print(f"OK {relative} {label} {record['id']}", flush=True)
            except (OSError, ValueError, KeyError, subprocess.SubprocessError) as error:
                failures += 1
                entry["errors"].append(f"{label}: {error}")
                print(f"FAIL {relative} {label}: {error}", flush=True)
            batch.publish_scene(args.artifacts, results, entry)
    save_metrics(args.artifacts, entries)
    return int(failures != 0)


if __name__ == "__main__":
    raise SystemExit(main())
