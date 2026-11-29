#!/usr/bin/env python3
"""LightUSD-only analytic check for the OpenPBR white-furnace scenes.

Renders the strict-tier sphere cases with lusdrender CPU and Vulkan raster and
checks the absolute furnace response (a white Lambertian sphere under a uniform
white dome must return 1.0), the dome-intensity controls, the hidden dome
background, and CPU/raster agreement. No OpenUSD install is required.

Exit codes: 0 pass, 1 failure, 77 skipped (no usable backend).
"""

from __future__ import annotations

import argparse
import pathlib
import sys
import tempfile

try:
    import numpy as np
    import PIL  # noqa: F401 - furnace_metrics reads images through Pillow
except ModuleNotFoundError as error:
    if error.name not in ("numpy", "PIL"):
        raise
    print(f"SKIP: optional Python dependency {error.name} is unavailable")
    sys.exit(77)

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parents[2]
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(REPO / "tools" / "render_compare"))

from verify import NATIVE_TRANSMISSION_GROUPS, check_native_transmission
import furnace_metrics as metrics  # noqa: E402
import render_compare_mcp as compare  # noqa: E402

SKIP = 77
BACKENDS = ("vkraster", "cpu")
# Known CPU/raster residuals measured on 2026-11-27 (sRGB MAE over the sphere).
# These are visible in verify.py reports; the ctest gate only rejects a
# regression beyond the recorded value. Groups not listed use the default.
RASTER_MAE_LIMITS = {
    "base_diffuse_roughness": 11.0,
    "coat": 26.0,
    "fuzz": 12.0,
    "specular_ior": 14.0,
    # Diagnostic tier (used by --all); known model gaps, still regression-gated.
    "cross_check": 30.0,
    "geometry_opacity": 25.0,
    "subsurface": 20.0,
    "thin_film": 22.0,
    "transmission": 180.0,
}


def fail(message: str) -> None:
    print(f"FAIL: {message}", file=sys.stderr)


def render(server, scene: pathlib.Path, backend: str, width: int, height: int,
           samples: int, distant: bool = False) -> tuple[dict | None, str]:
    request = {
        "app": "lusdrender",
        "backend": backend,
        "scene": str(scene),
        "width": width,
        "height": height,
        "camera": "/World/Camera",
        "background": [0.0, 0.0, 0.0],
        "ambient": 0,
        "dome_light_visible": False,
        "disable_camera_light": True,
    }
    if backend == "cpu":
        request["display_transform"] = "srgb"
        request["samples"] = samples
        request["path_trace_max_depth"] = 4
        request["material_shading"] = "lightrt-bsdf"
    try:
        capture = server.capture(request)
    except Exception as error:  # noqa: BLE001 - backend availability is reported
        return None, str(error)
    return capture, ""


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--lusdrender", type=pathlib.Path, required=True)
    parser.add_argument("--suite", type=pathlib.Path, default=HERE)
    parser.add_argument("--artifacts", type=pathlib.Path,
                        help="capture directory (default: a temporary directory)")
    parser.add_argument("--width", type=int, default=320)
    parser.add_argument("--height", type=int, default=240)
    parser.add_argument("--samples", type=int, default=16)
    parser.add_argument("--all", action="store_true",
                        help="also check the diagnostic tier")
    parser.add_argument("--require-gpu", action="store_true",
                        help="return 77 instead of passing when Vulkan raster is unavailable")
    parser.add_argument("--raster-mae", type=float, default=8.0,
                        help="maximum allowed CPU/raster foreground sRGB MAE")
    args = parser.parse_args()

    binary = args.lusdrender.expanduser().resolve()
    if not binary.is_file():
        print(f"SKIP: lusdrender not found: {binary}")
        return SKIP
    suite = args.suite.expanduser().resolve()
    expectations = metrics.load_expectations(suite / "expectations.json")
    scenes = expectations["scenes"]

    scratch = None
    if args.artifacts:
        artifacts = args.artifacts.expanduser().resolve()
        artifacts.mkdir(parents=True, exist_ok=True)
    else:
        scratch = tempfile.TemporaryDirectory(prefix="openpbr-furnace-")
        artifacts = pathlib.Path(scratch.name)
    server = compare.CaptureServer({"lusdrender": binary}, artifacts, 120, {})
    masks = metrics.radial_masks(expectations, args.width, args.height)
    disk = masks["disk"]

    captured: dict[tuple[str, str], tuple[dict, np.ndarray]] = {}
    failures: list[str] = []
    gpu_available = True
    for key, entry in scenes.items():
        native_control = entry["group"] in NATIVE_TRANSMISSION_GROUPS
        if entry["tier"] != "strict" and not (args.all or native_control):
            continue
        scene = suite / key
        if not scene.is_file():
            failures.append(f"{key}: scene file is missing (run generate_scenes.py)")
            continue
        for backend in (("vkraster",) if native_control else BACKENDS):
            capture, error = render(
                server, scene, backend, args.width, args.height, args.samples,
                entry.get("light", {}).get("mode") == "distant")
            if capture is None:
                if backend == "vkraster":
                    gpu_available = False
                    print(f"SKIP: vkraster unavailable ({error.splitlines()[0]})")
                    continue
                failures.append(f"{key} cpu: {error}")
                continue
            rgb = metrics.load_rgb(pathlib.Path(capture["image"]))
            captured[(key, backend)] = (capture, rgb)

    if args.require_gpu and not gpu_available:
        print("SKIP: Vulkan raster is required but unavailable")
        return SKIP

    checked = 0
    for (key, backend), (capture, rgb) in sorted(captured.items()):
        entry = scenes[key]
        values = metrics.image_metrics(rgb, masks)
        checked += 1
        label = f"{entry['tier']}/{entry['group']}/{entry['case']} [{backend}]"
        if values["background_max"] > 2.0:
            failures.append(f"{label}: dome painted the background "
                            f"(max {values['background_max']:.1f} sRGB)")
        if (backend == "cpu" and entry["group"] == "coat" and
                entry["case"] == "base" and values["limb_ratio"] < 1.025):
            failures.append(f"{label}: missing grazing coat reflection "
                            f"(limb/inner {values['limb_ratio']:.4f} < 1.025)")
        expect = entry.get("expect")
        if expect:
            if "mean_linear" in expect:
                got = float(np.mean(values["inner_linear"]))
                want = float(expect["mean_linear"])
                tolerance = float(expect.get("tolerance", 0.02))
                if abs(got - want) > tolerance:
                    failures.append(f"{label}: furnace {got:.4f}, expected "
                                    f"{want:.4f} +/- {tolerance:.3f}")
                if expect.get("uniform"):
                    inner = max(1.0e-6, float(np.mean(values["inner_linear"])))
                    mid = float(np.mean(values["mid_linear"]))
                    if abs(mid / inner - 1.0) > 0.02:
                        failures.append(f"{label}: mid/inner ratio "
                                        f"{mid / inner:.4f}, expected 1.0")
            different = expect.get("different_from")
            if different:
                other_key = (f"test_assets/openpbr-furnace/{different}.usda",
                             backend)
                other = captured.get(other_key)
                if other is None:
                    failures.append(f"{label}: missing different_from reference "
                                    f"{different}")
                else:
                    delta = metrics.masked_mae(rgb, other[1], disk)
                    minimum = float(expect.get("min_mae", 1.0))
                    if delta < minimum:
                        failures.append(
                            f"{label}: no visible change vs {different} "
                            f"(MAE {delta:.2f} < {minimum:.1f})")
            relative = expect.get("relative_to")
            if relative is not None:
                other_key = (f"test_assets/openpbr-furnace/{relative}.usda",
                             backend)
                other = captured.get(other_key)
                if other is None:
                    failures.append(f"{label}: missing relative reference {relative}")
                else:
                    base = metrics.image_metrics(other[1], masks)
                    ratio = (float(np.mean(values["inner_linear"])) /
                             max(float(np.mean(base["inner_linear"])), 1.0e-6))
                    want = float(expect["factor"])
                    tolerance = float(expect.get("tolerance", 0.01))
                    if abs(ratio - want) > tolerance:
                        failures.append(f"{label}: dome ratio {ratio:.4f}, "
                                        f"expected {want:.3f} +/- {tolerance:.3f}")
        if (entry["tier"] == "strict" and not expect and
                entry["group"] not in
                ("transmission", "subsurface", "thin_film", "emission",
                 "geometry_opacity")):
            if values["luminance"] > 1.05:
                failures.append(f"{label}: energy {values['luminance']:.4f} > 1.05")

    for key, entry in sorted(scenes.items()):
        cpu = captured.get((key, "cpu"))
        raster = captured.get((key, "vkraster"))
        if cpu is None or raster is None:
            continue
        if cpu[1].shape != raster[1].shape:
            failures.append(f"{key}: CPU/raster size mismatch")
            continue
        mae = metrics.masked_mae(cpu[1], raster[1], disk)
        limit = RASTER_MAE_LIMITS.get(entry["group"], args.raster_mae)
        if mae > limit:
            failures.append(f"{entry['group']}/{entry['case']}: CPU/raster MAE "
                            f"{mae:.3f} > {limit:.1f}")

    native_controls = {
        (key, "lusdrender", None, backend, "native"):
        {"metrics": metrics.image_metrics(rgb, masks), "rgb": rgb}
        for (key, backend), (_, rgb) in captured.items()
        if scenes[key]["group"] in NATIVE_TRANSMISSION_GROUPS
    }
    check_native_transmission(native_controls, disk, failures)

    print(f"checked {checked} captures, {len(failures)} failure(s); "
          f"artifacts: {artifacts}")
    for message in failures:
        fail(message)
    if scratch is not None:
        scratch.cleanup()
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
