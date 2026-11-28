#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Capture the Linux USD-WG test_assets render comparison set."""
import argparse
from collections import Counter
import json
import math
import os
import platform
import subprocess
from pathlib import Path
import sys
import time
import uuid

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import render_compare_mcp as compare  # noqa: E402


def git_revision(path):
    try:
        return subprocess.check_output(['git', '-C', str(path), 'rev-parse', 'HEAD'],
                                       text=True, stderr=subprocess.DEVNULL).strip()
    except (OSError, subprocess.CalledProcessError):
        return None


FRAME_LABELS = ("default/rest", "start", "end", "middle", "1/4", "3/4")
USDRECORD_SCENE_AMBIENT = 0.01
# These fixtures are being exercised by a separate concurrent LEAN validation
# effort. Keep them out of an unqualified batch run to avoid duplicate work.
PROTECTED_LEAN_SCENES = frozenset({
    "test_assets/MaterialXTest/basic.usda",
    "test_assets/TextureCoordinateTest/TextureCoordinateTestMaterialX.usda",
})


def use_reference_camera_light(scene_options, metadata):
    """Preserve authored scene lights unless a scene explicitly overrides this."""
    return bool(scene_options.get("reference_camera_light", not metadata.get("has_lights", True)))


def reference_shape(scene):
    """Estimate the foreground box ratio and occupancy in the asset-pack reference image."""
    try:
        from PIL import Image
    except ImportError:
        return None
    folders = (scene.parent / "screenshot", scene.parent / "screenshots")
    files = [path for folder in folders if folder.is_dir() and not folder.is_symlink()
             for path in sorted(folder.iterdir())
             if path.is_file() and not path.is_symlink() and
             path.suffix.lower() in (".png", ".jpg", ".jpeg", ".gif", ".webp")]
    # Prefer the asset's clean reference over application screenshots that
    # include toolbars, viewport chrome, and large borders. Those UI pixels can
    # form the largest connected component and distort the framing estimate.
    def reference_priority(path):
        name = path.name.casefold()
        scene_stem = scene.stem.casefold()
        if "gltf-reference" in name:
            return (0, name)
        if name.startswith(scene_stem) and "usdview" not in name:
            return (1, name)
        if path.stem.casefold() == "screenshot":
            return (2, name)
        if "usdview" in name:
            return (4, name)
        return (3, name)
    files.sort(key=reference_priority)
    for path in files:
        try:
            with Image.open(path) as source:
                image = source.convert("RGB")
            image.thumbnail((160, 160))
            width, height = image.size
            pixel_at = image.load()
            pixels = [pixel_at[x, y] for y in range(height) for x in range(width)]
            border = [pixels[y * width + x] for y in range(height // 10, height * 9 // 10)
                      for x in (*range(min(3, width)), *range(max(0, width - 3), width))]
            bucket = Counter(tuple(channel // 8 for channel in pixel) for pixel in border).most_common(1)[0][0]
            similar = [pixel for pixel in border if tuple(channel // 8 for channel in pixel) == bucket]
            background = tuple(round(sum(pixel[channel] for pixel in similar) / len(similar))
                               for channel in range(3))
            def distance(pixel):
                return max(abs(pixel[channel] - background[channel]) for channel in range(3))
            distances = sorted(distance(pixel) for pixel in pixels)
            border_distances = sorted(distance(pixel) for pixel in border)
            # A fixed 30/255 threshold reduced soft, low-contrast shadows to
            # only their darkest few pixels. Adapt to image contrast while
            # staying above ordinary border noise and preserving the old cap.
            threshold = min(30, max(4,
                border_distances[int((len(border_distances) - 1) * 0.95)] + 3,
                distances[int((len(distances) - 1) * 0.99)] * 0.30))
            mask = [distance(pixel) > threshold for pixel in pixels]
            # Ignore isolated UI glyphs while retaining disconnected pieces
            # of a scene, such as a grid of separately animated cubes.
            unseen = {index for index, foreground in enumerate(mask) if foreground}
            components = []
            while unseen:
                seed = unseen.pop()
                component, stack = [seed], [seed]
                while stack:
                    current = stack.pop()
                    x, y = current % width, current // width
                    for yy in range(max(0, y - 1), min(height, y + 2)):
                        for xx in range(max(0, x - 1), min(width, x + 2)):
                            neighbor = yy * width + xx
                            if neighbor in unseen:
                                unseen.remove(neighbor)
                                component.append(neighbor)
                                stack.append(neighbor)
                if len(component) >= 12:
                    components.append(component)
            if not components:
                continue
            largest = max(map(len, components))
            foreground = [index for component in components
                          if len(component) >= largest * 0.15 for index in component]
            xs, ys = [index % width for index in foreground], [index // width for index in foreground]
            box_width = max(xs) - min(xs) + 1
            box_height = max(ys) - min(ys) + 1
            # A long, thin UI bar can be the largest connected component in a
            # screenshot or the first frame of an animated GIF. It is not a
            # useful estimate of the scene's framing: using its occupancy can
            # move the camera far away from the actual geometry. Try another
            # reference, or use the default framing if none is suitable.
            if box_width / width < 0.08 or box_height / height < 0.08:
                continue
            return dict(ratio=box_width / box_height,
                        width_fraction=box_width / width, height_fraction=box_height / height,
                        image=path.name)
        except (OSError, ValueError):
            continue
    return None


def normalize(vector):
    if any(not math.isfinite(value) for value in vector):
        raise ValueError("view direction values must be finite")
    length = math.sqrt(sum(value * value for value in vector))
    if length < 1e-10:
        raise ValueError("view direction cannot be zero")
    return tuple(value / length for value in vector)


def infer_view(bounds, up_axis, reference, explicit=None):
    if explicit is not None:
        return normalize(tuple(float(value) for value in explicit)), reference
    if not bounds:
        return normalize((1.0, 0.45, 1.0)), reference
    low, high = bounds
    center = tuple((a + b) * 0.5 for a, b in zip(low, high))
    corners = [(x, y, z) for x in (low[0], high[0])
               for y in (low[1], high[1]) for z in (low[2], high[2])]
    up_axis_index = {"X": 0, "Y": 1, "Z": 2}.get(up_axis, 1)
    up = tuple(1.0 if i == up_axis_index else 0.0 for i in range(3))
    horizontal = [i for i in range(3) if i != up_axis_index]
    if reference is None:
        # Without a reference image, a square projected bounds ratio is not a
        # useful framing target: it makes a long row of props look down its
        # length and hides every object behind the first. Use a stable oblique
        # view so the longest extent remains visible in the image.
        direction = [0.0, 0.0, 0.0]
        direction[up_axis_index] = 0.45
        direction[horizontal[0]] = 1.0
        direction[horizontal[1]] = 1.0
        direction = normalize(direction)
        forward = tuple(-value for value in direction)
        right = (forward[1] * up[2] - forward[2] * up[1],
                 forward[2] * up[0] - forward[0] * up[2],
                 forward[0] * up[1] - forward[1] * up[0])
        right = normalize(right)
        cam_up = (right[1] * forward[2] - right[2] * forward[1],
                  right[2] * forward[0] - right[0] * forward[2],
                  right[0] * forward[1] - right[1] * forward[0])
        projected_x = [sum((point[i] - center[i]) * right[i] for i in range(3)) for point in corners]
        projected_y = [sum((point[i] - center[i]) * cam_up[i] for i in range(3)) for point in corners]
        return direction, {"source": "stable oblique view without reference image",
                           "projected_width": max(projected_x) - min(projected_x),
                           "projected_height": max(projected_y) - min(projected_y)}
    target_ratio = reference["ratio"] if reference else 1.0
    candidates = []
    for degrees in (0, 15, 25, 35):
        elevation = math.radians(degrees)
        for yaw_degrees in range(0, 360, 45):
            yaw = math.radians(yaw_degrees)
            direction = [0.0, 0.0, 0.0]
            direction[up_axis_index] = math.sin(elevation)
            direction[horizontal[0]] = math.cos(elevation) * math.sin(yaw)
            direction[horizontal[1]] = math.cos(elevation) * math.cos(yaw)
            direction = normalize(direction)
            forward = tuple(-value for value in direction)
            right = (forward[1] * up[2] - forward[2] * up[1],
                     forward[2] * up[0] - forward[0] * up[2],
                     forward[0] * up[1] - forward[1] * up[0])
            if sum(v * v for v in right) < 1e-12:
                continue
            right = normalize(right)
            cam_up = (right[1] * forward[2] - right[2] * forward[1],
                      right[2] * forward[0] - right[0] * forward[2],
                      right[0] * forward[1] - right[1] * forward[0])
            projected_x = [sum((point[i] - center[i]) * right[i] for i in range(3)) for point in corners]
            projected_y = [sum((point[i] - center[i]) * cam_up[i] for i in range(3)) for point in corners]
            ratio = (max(projected_x) - min(projected_x)) / max(max(projected_y) - min(projected_y), 1e-9)
            candidates.append((abs(math.log(max(ratio, 1e-9) / target_ratio)), direction,
                               max(projected_x) - min(projected_x),
                               max(projected_y) - min(projected_y)))
    if not candidates:
        return normalize((1.0, 0.45, 1.0)), reference
    _, direction, projected_width, projected_height = min(candidates, key=lambda item: item[0])
    return direction, {**(reference or {}), "projected_width": projected_width,
                       "projected_height": projected_height}


def camera_layer(scene, destination, bounds, up_axis, direction, reference,
                 width, height, hide_prims=()):
    if not bounds:
        return None
    low, high = bounds
    center = [(a + b) * 0.5 for a, b in zip(low, high)]
    corners = [(x, y, z) for x in (low[0], high[0])
               for y in (low[1], high[1]) for z in (low[2], high[2])]
    up_index = {"X": 0, "Y": 1, "Z": 2}.get(up_axis, 1)
    up = tuple(1.0 if i == up_index else 0.0 for i in range(3))
    forward = tuple(-value for value in direction)
    right = normalize((forward[1] * up[2] - forward[2] * up[1],
                       forward[2] * up[0] - forward[0] * up[2],
                       forward[0] * up[1] - forward[1] * up[0]))
    cam_up = normalize((right[1] * forward[2] - right[2] * forward[1],
                        right[2] * forward[0] - right[0] * forward[2],
                        right[0] * forward[1] - right[1] * forward[0]))
    px = [sum((p[i] - center[i]) * right[i] for i in range(3)) for p in corners]
    py = [sum((p[i] - center[i]) * cam_up[i] for i in range(3)) for p in corners]
    pz = [sum((p[i] - center[i]) * direction[i] for i in range(3)) for p in corners]
    aspect = width / height
    fov = math.radians(45.0)
    wf = max(0.1, min(0.95, (reference or {}).get("width_fraction", 0.72)))
    hf = max(0.1, min(0.95, (reference or {}).get("height_fraction", 0.78)))
    distance = max((max(py) - min(py)) / (2 * math.tan(fov / 2) * hf),
                   (max(px) - min(px)) / (2 * math.tan(fov / 2) * aspect * wf))
    depth = max(pz) - min(pz)
    distance += depth * 0.5 + max(depth, 1.0) * 0.02
    position = [center[i] + direction[i] * distance for i in range(3)]
    matrix_rows = [(*right, 0.0), (*cam_up, 0.0), (*direction, 0.0), (*position, 1.0)]
    matrix = "(\n" + ",\n".join("        (" + ", ".join(f"{value:.12g}" for value in row) + ")"
                                       for row in matrix_rows) + "\n    )"
    source_path = scene.resolve().as_posix()
    if "@" in source_path:
        raise ValueError("scene paths containing @ cannot be wrapped for shared camera rendering")
    destination.parent.mkdir(parents=True, exist_ok=True)
    vertical_aperture = 36.0 / aspect
    focal_length = vertical_aperture / (2 * math.tan(fov / 2))
    # Projected bounds can have zero depth (a single plane).  Putting the
    # near plane on that surface lets float rounding or raster depth clipping
    # discard it, even when a ray tracer happens to include the boundary.
    closest = distance - max(pz)
    furthest = distance - min(pz)
    margin = max(distance * 0.01, depth * 0.02, 1e-9)
    near = max(closest * 0.001, closest - margin)
    far = furthest + margin
    def visibility_over(path):
        parts = path.strip("/").split("/")
        if not parts or any(not part for part in parts):
            raise ValueError(f"invalid hidden prim path: {path!r}")
        block = 'token visibility = "invisible"\n'
        for part in reversed(parts):
            block = f'over "{part}" {{\n' + "".join(
                "    " + line if line.strip() else line for line in block.splitlines(True)) + "}\n"
        return block

    overlays = "".join(visibility_over(path) for path in hide_prims)
    destination.write_text(
        "#usda 1.0\n(\n    subLayers = [ @" + source_path + "@ ]\n)\n"
        + overlays + 'def Camera "LightUSDCompareCamera" {\n'
        f'    float focalLength = {focal_length:.9g}\n'
        '    float horizontalAperture = 36\n'
        f'    float verticalAperture = {vertical_aperture:.9g}\n'
        f'    float2 clippingRange = ({near:.9g}, {far:.9g})\n'
        f'    matrix4d xformOp:transform = {matrix}\n'
        '    uniform token[] xformOpOrder = ["xformOp:transform"]\n'
        '}\n', encoding="utf-8")
    return dict(path="/LightUSDCompareCamera", direction=list(direction), target=center,
                distance=distance, reference=reference)


def mirror_asset_parent(scene, assets_root, mirror_root):
    """Create a symlink-backed folder mirror for relative paths in camera layers.

    LightUSD resolves some connected MaterialX assets relative to the root
    layer's directory. Keep generated camera layers at the same relative path
    depth as their source scenes so those lookups see the original siblings.
    Only the mirror is written; source asset directories are symlink targets.
    """
    source_parent = scene.parent.resolve()
    root = assets_root.resolve()
    relative = source_parent.relative_to(root)
    source_dir, mirror_dir = root, mirror_root
    for component in relative.parts:
        mirror_dir.mkdir(parents=True, exist_ok=True)
        for child in source_dir.iterdir():
            if child.name == component:
                continue
            link = mirror_dir / child.name
            if link.exists() or link.is_symlink():
                continue
            link.symlink_to(child.resolve(), target_is_directory=child.is_dir())
        source_dir = source_dir / component
        mirror_dir = mirror_dir / component
        if mirror_dir.is_symlink():
            mirror_dir.unlink()
        mirror_dir.mkdir(parents=True, exist_ok=True)
    mirror_dir.mkdir(parents=True, exist_ok=True)
    for child in source_dir.iterdir():
        link = mirror_dir / child.name
        if link.exists() or link.is_symlink():
            continue
        link.symlink_to(child.resolve(), target_is_directory=child.is_dir())
    return mirror_dir


def write_results(artifacts, results):
    results["capture_count"] = sum(len(scene["captures"]) for scene in results["scenes"])
    results["failure_count"] = sum(len(scene["errors"]) for scene in results["scenes"])
    path = artifacts / "usd-assets-test-set-results.json"
    pending = path.with_suffix(".json.tmp")
    pending.write_text(json.dumps(results, indent=2), encoding="utf-8")
    pending.replace(path)


def detect_vulkan_icd():
    """Prefer a Vulkan ICD matching the first DRM render device, if installed."""
    vendors = []
    for device in sorted(Path("/sys/class/drm").glob("renderD*/device/vendor")):
        try:
            vendor = device.read_text(encoding="ascii").strip().lower()
        except OSError:
            continue
        if vendor in ("0x1002", "0x10de", "0x8086"):
            vendors.append(vendor)
    if not vendors:
        return None
    icd_name = {"0x1002": "radeon_icd.json",
                "0x10de": "nvidia_icd.json",
                "0x8086": "intel_icd.json"}[vendors[0]]
    for directory in (Path("/usr/share/vulkan/icd.d"),
                      Path("/etc/vulkan/icd.d"),
                      Path("/usr/local/share/vulkan/icd.d")):
        candidate = directory / icd_name
        if candidate.is_file():
            return str(candidate)
    return None


def publish_scene(artifacts, results, entry):
    results["scenes"] = [scene for scene in results["scenes"]
                         if scene.get("scene") != entry["scene"]] + [entry]
    write_results(artifacts, results)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--assets-root", type=Path,
                        default=Path(os.environ.get(
                            "USD_ASSETS_ROOT",
                            os.environ.get("LIGHTUSD_COMPARE_ASSETS",
                                           str(HERE.parents[1] / "usd-wg/assets")))))
    parser.add_argument("--openusd-release", type=Path,
                        default=os.environ.get("OPENUSD_RELEASE_ROOT"))
    parser.add_argument("--openusd-dev", type=Path,
                        default=os.environ.get("OPENUSD_DEV_ROOT"))
    parser.add_argument("--lusdrender", type=Path, required=True)
    parser.add_argument("--lusdview", type=Path, help="include headless Vulkan raster captures")
    parser.add_argument("--raster-transmission-modes", default="native",
                        help="comma-separated native and/or storm-opacity modes")
    parser.add_argument("--artifacts", type=Path, required=True)
    parser.add_argument("--width", type=int, default=640)
    parser.add_argument("--fit-scale", type=float, default=0.4,
                        help="LightUSD auto-frame multiplier, matched against OpenUSD's default framing")
    parser.add_argument("--timeout", type=int, default=120)
    parser.add_argument("--openusd-backend", choices=("default", "storm", "gl", "embree"),
                        default="gl", help="usdrecord renderer (default: GL backed by Storm)")
    parser.add_argument("--usdview-backend", choices=("default", "storm", "embree"),
                        default="default")
    parser.add_argument("--camera", help="authored camera path/name shared by every capture")
    parser.add_argument("--view-dir", help="override no-camera view direction as x,y,z; otherwise infer it from the reference screenshot")
    parser.add_argument("--display-mode", choices=("xvfb", "gpu", "headless-gpu"),
                        default="headless-gpu",
                        help=("Keep usdview off the desktop through scripts/xctest.sh's "
                              "private Xvfb; headless-gpu also forces and verifies Mesa Zink "
                              "hardware GL for usdview and surfaceless usdrecord EGL "
                              "(default: headless-gpu; gpu is an alias)"))
    parser.add_argument("--vulkan-icd", metavar="JSON_OR_LIST",
                        help=("select Vulkan driver manifest(s) for Mesa Zink; may also be "
                              "set with VK_DRIVER_FILES or VK_ICD_FILENAMES"))
    parser.add_argument("--require-gpu-name", metavar="SUBSTRING",
                        help=("require this case-insensitive substring in the OpenUSD GPU "
                              "renderer report (for example: 'RX 9070 XT')"))
    parser.add_argument("--enable-openusd-skinned-normals", action="store_true",
                        help=("set USDSKELIMAGING_ENABLE_NORMAL_COMPUTATIONS=1 in "
                              "OpenUSD captures so Storm skins authored normals; the "
                              "CesiumMan CPU capture also uses smooth authored normals"))
    parser.add_argument("--scene", action="append", dest="selected_scenes",
                        help="Capture only this scene path relative to assets-root; repeatable")
    parser.add_argument("--lightusd-backends", default="cpu,vkraster",
                        help="comma-separated lusdrender backends")
    parser.add_argument("--test-set", type=Path,
                        default=HERE / "usd-assets-test-set.json",
                        help=("test-set JSON with a scenes list and scene_options "
                              "(default: usd-assets-test-set.json)"))
    parser.add_argument("--skip-openusd", action="store_true",
                        help="capture LightUSD only; OpenUSD installs are not required")
    parser.add_argument("--openusd-profiles", default="v26.11,dev",
                        help="comma-separated OpenUSD profiles to capture")
    parser.add_argument("--openusd-apps", default="usdrecord,usdview",
                        help="comma-separated OpenUSD apps to capture")
    args = parser.parse_args()
    # Keep the older spelling usable in existing capture scripts while making
    # the no-host-window requirement explicit in new batch manifests/commands.
    if args.display_mode == "gpu":
        args.display_mode = "headless-gpu"
    if platform.system() != "Linux":
        parser.error("this capture set runs on Linux only")
    if args.width < 16 or args.width > 2048:
        parser.error("--width must be in [16, 2048]")
    if args.timeout < 1:
        parser.error("--timeout must be positive")
    explicit_view = None
    if args.view_dir:
        try:
            explicit_view = normalize(tuple(float(value) for value in args.view_dir.split(",")))
            if len(args.view_dir.split(",")) != 3:
                raise ValueError
        except ValueError:
            parser.error("--view-dir must be three comma-separated finite values")
    if args.camera and explicit_view:
        parser.error("--camera and --view-dir are mutually exclusive")

    definition = json.loads(args.test_set.expanduser().resolve(strict=True).read_text(encoding="utf-8"))
    if not isinstance(definition.get("scenes"), list) or not definition["scenes"]:
        parser.error(f"test set has no scenes: {args.test_set}")
    openusd_apps = [value.strip() for value in args.openusd_apps.split(",") if value.strip()]
    if any(value not in ("usdrecord", "usdview") for value in openusd_apps):
        parser.error("--openusd-apps must contain usdrecord and/or usdview")
    openusd_profiles = [value.strip() for value in args.openusd_profiles.split(",") if value.strip()]
    known_profiles = {"v26.11": args.openusd_release, "dev": args.openusd_dev}
    unknown_profiles = sorted(set(openusd_profiles) - set(known_profiles))
    if unknown_profiles and not args.skip_openusd:
        parser.error(f"unknown OpenUSD profile: {unknown_profiles[0]}")
    if args.skip_openusd:
        openusd_apps = []
        openusd_profiles = []
    missing_profiles = [name for name in openusd_profiles if not known_profiles[name]]
    if missing_profiles:
        parser.error(f"configure an OpenUSD root for profile: {missing_profiles[0]}")
    root = args.assets_root.expanduser().resolve(strict=True)
    scene_root = root / "test_assets"
    if not scene_root.is_dir():
        parser.error(f"asset root has no test_assets directory: {root}")
    display_env = {"XCTEST_REAL_DISPLAY": "0", "XCTEST_ACTIVE": "0"}
    vulkan_icd = (args.vulkan_icd or os.environ.get("VK_DRIVER_FILES") or
                  os.environ.get("VK_ICD_FILENAMES"))
    if not vulkan_icd and args.display_mode == "headless-gpu":
        vulkan_icd = detect_vulkan_icd()
    if args.vulkan_icd or (vulkan_icd and not os.environ.get("VK_DRIVER_FILES") and
                            not os.environ.get("VK_ICD_FILENAMES")):
        # VK_DRIVER_FILES is the current Vulkan loader variable. Keep the
        # legacy name in sync because older installed OpenUSD builds can ship
        # loaders that do not recognize VK_DRIVER_FILES.
        display_env["VK_DRIVER_FILES"] = vulkan_icd
        display_env["VK_ICD_FILENAMES"] = vulkan_icd
    if args.display_mode == "headless-gpu":
        display_env["LIGHTUSD_USDVIEW_HEADLESS_GPU"] = "1"
    expected_gpu = args.require_gpu_name or os.environ.get("LIGHTUSD_OPENUSD_EXPECT_GPU_NAME")
    if expected_gpu and args.display_mode != "headless-gpu":
        parser.error("--require-gpu-name requires --display-mode headless-gpu")
    if expected_gpu:
        display_env["LIGHTUSD_OPENUSD_EXPECT_GPU_NAME"] = expected_gpu
    if args.enable_openusd_skinned_normals:
        display_env["USDSKELIMAGING_ENABLE_NORMAL_COMPUTATIONS"] = "1"
    profiles = {
        name: {"root": str(known_profiles[name].expanduser().resolve(strict=True)),
               "env": display_env}
        for name in openusd_profiles
    }
    binary = args.lusdrender.expanduser().resolve(strict=True)
    if not binary.is_file():
        parser.error(f"lusdrender is not a file: {binary}")
    artifacts = args.artifacts.expanduser().resolve()
    artifacts.mkdir(parents=True, exist_ok=True)
    backends = [value.strip() for value in args.lightusd_backends.split(",") if value.strip()]
    if not backends or any(value not in compare.BACKENDS["lusdrender"] for value in backends):
        parser.error("--lightusd-backends must contain lusdrender backends")

    modes = list(dict.fromkeys(args.raster_transmission_modes.split(",")))
    if any(mode not in ("native", "storm-opacity") for mode in modes):
        parser.error("--raster-transmission-modes must contain native and/or storm-opacity")
    binaries = {"lusdrender": binary}
    if args.lusdview is not None:
        binaries["lusdview"] = args.lusdview.expanduser().resolve(strict=True)
    server = compare.CaptureServer(binaries, artifacts, args.timeout, profiles)
    if args.selected_scenes is None:
        selected_scenes = [scene for scene in definition["scenes"]
                           if scene not in PROTECTED_LEAN_SCENES]
    else:
        selected_scenes = args.selected_scenes
    unknown = sorted(set(selected_scenes) - set(definition["scenes"]))
    if unknown:
        parser.error(f"scene is not in the configured test set: {unknown[0]}")
    protected = sorted(set(selected_scenes) & PROTECTED_LEAN_SCENES)
    if protected:
        parser.error(f"scene is reserved for concurrent LEAN validation: {protected[0]}")
    previous = None
    previous_path = artifacts / "usd-assets-test-set-results.json"
    if args.selected_scenes and previous_path.is_file():
        try:
            candidate = json.loads(previous_path.read_text(encoding="utf-8"))
            if candidate.get("assets_root") == str(root):
                previous = candidate
        except (OSError, ValueError):
            previous = None
    results = {
        "name": definition["name"],
        "asset_revision": git_revision(root),
        "comparison_tools_revision": git_revision(HERE.parents[1]),
        "lightusd_revision": git_revision(Path(os.environ.get("LIGHTUSD_ROOT", HERE.parents[1]))),
        "platform": "Linux",
        "assets_root": str(root),
        "profiles": list(profiles),
        "openusd_backend": args.openusd_backend,
        "usdview_backend": args.usdview_backend,
        "camera_override": args.camera,
        "view_direction_override": list(explicit_view) if explicit_view else None,
        "display_mode": args.display_mode,
        "openusd_skinned_normals": args.enable_openusd_skinned_normals,
        "vulkan_icd": vulkan_icd,
        "required_gpu_name": expected_gpu,
        "display_environment": ({
            "usdview": "headless private Xvfb via scripts/xctest.sh (no host window); Mesa Zink hardware GL, verified",
            "usdrecord": "surfaceless EGL via Mesa Zink hardware rendering",
        } if args.display_mode == "headless-gpu" else {
            "usdview": "headless private Xvfb via scripts/xctest.sh (no host window)",
            "usdrecord": "surfaceless EGL with the default OpenGL driver",
        }),
        "lightusd_backends": backends,
        "lightusd_viewer": args.lusdview is not None,
        "raster_transmission_modes": modes,
        "requested_scenes": selected_scenes,
        "openusd_apps": openusd_apps,
        "excluded_protected_scenes": sorted(set(definition["scenes"]) & PROTECTED_LEAN_SCENES),
        "width": args.width,
        "started_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "scenes": previous.get("scenes", []) if previous else [],
    }
    for relative in selected_scenes:
        scene = (root / relative).resolve()
        scene_options = definition.get("scene_options", {}).get(relative, {})
        entry = {"scene": relative, "frames": [], "captures": [], "errors": [], "view": None}
        reference_camera_light = bool(scene_options.get("reference_camera_light", False))
        if not scene.is_file() or not scene.is_relative_to(root):
            entry["errors"].append("scene is missing or escapes the configured asset root")
            publish_scene(artifacts, results, entry)
            print(f"SKIP {relative}: unavailable", flush=True)
            continue

        try:
            framing_prims = scene_options.get("framing_prims", [])
            if "framing_prim" in scene_options:
                framing_prims = [scene_options["framing_prim"], *framing_prims]
            if profiles:
                # Use whichever profile is configured; the default set has
                # both, while focused runs may capture only one.
                inspection = profiles.get("v26.11",
                                          next(iter(profiles.values())))
                metadata = compare.openusd_capture.inspect_scene(
                    inspection, str(scene), framing_prims)
            else:
                # LightUSD-only capture: the scene options carry the authored
                # camera so no OpenUSD install is needed for inspection.
                metadata = {
                    "cameras": ([scene_options["camera"]]
                                if scene_options.get("camera") else []),
                    "has_lights": True,
                    "times": [],
                    "bounds": None,
                    "up_axis": "Y",
                }
            reference_camera_light = use_reference_camera_light(scene_options, metadata)
            entry["reference_camera_light"] = reference_camera_light
            authored = metadata.get("cameras", [])
            camera = args.camera or (authored[0] if authored else None)
            if args.camera and authored and args.camera not in authored and args.camera.strip("/") not in {
                    path.rsplit("/", 1)[-1] for path in authored}:
                raise ValueError(f"camera {args.camera!r} not found; authored cameras: {authored}")
            capture_scene = str(scene)
            if camera is None:
                ref = reference_shape(scene)
                scene_direction = explicit_view
                if scene_direction is None and "view_dir" in scene_options:
                    scene_direction = normalize(tuple(scene_options["view_dir"]))
                if "width_fraction" in scene_options or "height_fraction" in scene_options:
                    ref = {**(ref or {}), **{key: scene_options[key] for key in
                           ("ratio", "width_fraction", "height_fraction") if key in scene_options}}
                direction, view_info = infer_view(metadata.get("bounds"), metadata.get("up_axis", "Y"),
                                                  ref, scene_direction)
                mirror_root = artifacts / "_review-cameras"
                mirror_parent = mirror_asset_parent(scene, root, mirror_root)
                wrapper = mirror_parent / f"{uuid.uuid4().hex}.usda"
                camera_info = camera_layer(scene, wrapper, metadata.get("bounds"),
                                           metadata.get("up_axis", "Y"), direction, view_info,
                                           args.width, round(args.width * 0.75),
                                           scene_options.get("hide_prims", []))
                if camera_info:
                    capture_scene = str(wrapper)
                    camera = camera_info["path"]
                    entry["view"] = camera_info
                    if framing_prims:
                        camera_info["framing_prims"] = framing_prims
            else:
                entry["view"] = {"camera": camera, "source": "authored or command line"}
            if entry["view"] is None:
                entry["view"] = {"source": "renderer default; stage has no valid bounds"}
            samples = metadata["times"]
            if len(samples) == 6:
                frames = [{"label": label, "time": value}
                          for label, value in zip(FRAME_LABELS, samples)]
            else:
                frames = [{"label": "default/rest", "time": None}]
            entry["time_range"] = [metadata.get("start"), metadata.get("end")]
            entry["animated"] = bool(metadata.get("animated"))
        except Exception as error:
            entry["errors"].append(f"scene inspection: {error}")
            frames = [{"label": "default/rest", "time": None}]
            camera = args.camera
            capture_scene = str(scene)
            entry["view"] = {"source": "inspection failed; renderer defaults"}
            print(f"WARN {relative}: scene inspection failed: {error}", flush=True)

        for frame in frames:
            frame_entry = {**frame, "captures": [], "errors": []}
            lightusd_captures = set()
            # An authored chart can specify its camera aspect for LightUSD-only
            # runs. When usdrecord is available, its actual size takes precedence.
            capture_width = args.width
            capture_height = round(args.width / scene_options.get("camera_aspect", 4 / 3))
            # With --skip-openusd there are no profiles, but the LightUSD
            # captures still need one pass.
            for profile in (list(profiles) or [None]):
                shared = {"scene": str(scene), "capture_scene": capture_scene,
                          "camera": camera, "frame_label": frame["label"],
                          "width": args.width, "height": capture_height, "mode": "shaded",
                          "disable_camera_light": scene_options.get("disable_camera_light", False),
                          **({"dome_light_visible": scene_options["dome_light_visible"]}
                             if "dome_light_visible" in scene_options else {}),
                          **({"complexity": scene_options["complexity"]}
                             if "complexity" in scene_options else {}),
                          **({"background": scene_options["background"]}
                             if "background" in scene_options else {}),
                          **({"time": frame["time"]} if frame["time"] is not None else {})}
                if profile is not None and "usdrecord" in openusd_apps:
                    try:
                        reference = server.capture({**shared, "app": "usdrecord", "profile": profile,
                                                    "backend": args.openusd_backend})
                        frame_entry["captures"].append(reference["id"])
                        capture_width, capture_height = reference["settings"]["width"], reference["settings"]["height"]
                        print(f"OK {frame['label']} {profile}/usdrecord/{args.openusd_backend} {relative} "
                              f"{capture_width}x{capture_height} {reference['id']}", flush=True)
                    except Exception as error:
                        frame_entry["errors"].append(f"{profile}/usdrecord/{args.openusd_backend}: {error}")
                        print(f"FAIL {frame['label']} {profile}/usdrecord/{args.openusd_backend} {relative}: {error}", flush=True)
                if profile is not None and "usdview" in openusd_apps:
                    try:
                        view_capture = server.capture({**shared, "width": capture_width,
                                                       "height": capture_height,
                                                       "background": scene_options.get("background", [0.0, 0.0, 0.0]),
                                                       "app": "usdview", "profile": profile,
                                                       "backend": args.usdview_backend})
                        frame_entry["captures"].append(view_capture["id"])
                        print(f"OK {frame['label']} {profile}/usdview/{args.usdview_backend} {relative} "
                              f"{view_capture['id']}", flush=True)
                    except Exception as error:
                        frame_entry["errors"].append(f"{profile}/usdview/{args.usdview_backend}: {error}")
                        print(f"FAIL {frame['label']} {profile}/usdview/{args.usdview_backend} {relative}: {error}", flush=True)
                lightusd_variants = [
                    ("lusdrender", backend, mode, subsurface)
                    for backend in backends
                    for mode in (modes if backend == "vkraster" else [None])
                    for subsurface in (scene_options.get("cpu_subsurface_modes", [None])
                                       if backend == "cpu" else [None])
                ]
                if args.lusdview is not None:
                    lightusd_variants.extend(("lusdview", "vk", mode, None) for mode in modes)
                for app, backend, transmission_mode, cpu_subsurface in lightusd_variants:
                    variant = transmission_mode or cpu_subsurface or "default"
                    # OpenUSD profiles can derive different heights from the
                    # same camera. Render LightUSD once per distinct size.
                    capture_key = (app, backend, variant, capture_width, capture_height)
                    if capture_key in lightusd_captures:
                        continue
                    cpu_smooth = scene_options.get("smooth")
                    if (relative in {
                            "test_assets/USDZ/CesiumMan/CesiumMan.usdz",
                            "test_assets/USDZ/BrainStem/BrainStem.usdz",
                        } and args.enable_openusd_skinned_normals):
                        # Storm's opt-in normal computation skins authored
                        # normals; compare it with LightUSD's matching smooth
                        # interpolation instead of the default flat control.
                        cpu_smooth = True
                    try:
                        raster_options = {}
                        if transmission_mode is not None:
                            raster_options = {
                                "raster_transmission": transmission_mode,
                                "raster_transparency": scene_options.get("raster_transparency", "sorted"),
                            }
                        if app == "lusdview":
                            view_options = dict(shared)
                            if view_options.get("dome_light_visible") is not False:
                                view_options.pop("background", None)
                            view_options.pop("complexity", None)
                            capture = server.capture({**view_options, **raster_options,
                                "width": capture_width, "height": capture_height,
                                "app": app, "backend": backend})
                        else:
                            capture = server.capture({**shared, **raster_options, "width": capture_width,
                                "height": capture_height, "app": "lusdrender", "backend": backend,
                                "autoframe": False, "fit_scale": None,
                                **({"cpu_subsurface": cpu_subsurface} if cpu_subsurface else {}),
                                **({"subsurface_seed": scene_options.get("subsurface_seed", 1)}
                                   if cpu_subsurface == "random-walk" else {}),
                                **({"openusd_primitive_tessellation": True}
                                   if scene_options.get("openusd_primitive_tessellation") else {}),
                                **({"smooth": cpu_smooth}
                                   if cpu_smooth is not None and backend == "cpu" else {}),
                                **({"no_shadows": True}
                                   if scene_options.get("no_shadows") and backend == "cpu" else {}),
                                **({"samples": scene_options["samples"]}
                                   if "samples" in scene_options and backend == "cpu" else {}),
                                **({"material_shading": scene_options["material_shading"]}
                                   if "material_shading" in scene_options and backend == "cpu" else {}),
                                **({"path_trace_max_depth": scene_options["path_trace_max_depth"]}
                                   if "path_trace_max_depth" in scene_options and backend == "cpu" else {}),
                                **({"ambient": scene_options.get("ambient", USDRECORD_SCENE_AMBIENT)}
                                   if backend in ("cpu", "vkraster")
                                   and ("ambient" in scene_options or reference_camera_light
                                        or scene_options.get("reference_camera_light_add")) else {}),
                                **({"reference_camera_light": True}
                                   if reference_camera_light
                                   and backend in ("cpu", "vk", "vkr", "vkraster", "hip", "metal") else {}),
                                **({"reference_camera_light_add": True}
                                   if not reference_camera_light and scene_options.get("reference_camera_light_add")
                                   and backend in ("cpu", "vkr", "vkraster") else {}),
                                **({"exposure_stops": scene_options["exposure_stops"]}
                                   if "exposure_stops" in scene_options
                                   and backend == "vkraster" else {}),
                                **({"distant_solid_angle": True} if scene_options.get("distant_solid_angle")
                                   and backend in ("cpu", "vk", "vkr", "vkraster", "metal") else {}),
                                **({"display_transform": "srgb"} if backend == "cpu" else {})})
                        if expected_gpu and backend != "cpu" and (
                                expected_gpu.casefold() not in (capture.get("adapter") or "").casefold()):
                            raise ValueError(f"expected GPU {expected_gpu}, got {capture.get('adapter')}")
                        frame_entry["captures"].append(capture["id"])
                        lightusd_captures.add(capture_key)
                        print(f"OK {frame['label']} {app}/{backend}/{variant} {relative} {capture['id']}", flush=True)
                    except Exception as error:
                        frame_entry["errors"].append(f"{app}/{backend}/{variant}: {error}")
                        print(f"FAIL {frame['label']} {app}/{backend}/{variant} {relative}: {error}", flush=True)
            entry["frames"].append(frame_entry)
            entry["captures"].extend(frame_entry["captures"])
            entry["errors"].extend(frame_entry["errors"])
        publish_scene(artifacts, results, entry)

    results["finished_at"] = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
    write_results(artifacts, results)
    print(f"Completed: {results['capture_count']} captures, "
          f"{results['failure_count']} failures; report: "
          f"{artifacts / 'usd-assets-test-set-results.json'}", flush=True)
    return 0 if results["capture_count"] and not results["failure_count"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
