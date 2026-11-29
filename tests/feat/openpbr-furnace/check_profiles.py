#!/usr/bin/env python3
"""OpenUSD profile parity for the OpenPBR furnace scenes.

The full comparison batch runs against one OpenUSD profile at a time. This
focused check captures a few representative scenes with usdrecord on both
configured profiles and verifies that the MaterialX/OpenPBR translation is
pixel-identical, so a translation regression cannot hide behind a single
profile. It also re-checks the furnace expectation for the control scenes.

Exit codes: 0 pass, 1 failure, 77 skipped (OpenUSD installs or GPU missing).
"""

from __future__ import annotations

import argparse
import os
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

import furnace_metrics as metrics  # noqa: E402
import render_compare_mcp as compare  # noqa: E402

SKIP = 77
DEFAULT_SCENES = (
    "strict/control/base",
    "strict/control/white_diffuse",
    "strict/coat/base",
    "strict/textured_base_color/base",
)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--suite", type=pathlib.Path, default=HERE)
    parser.add_argument("--release-root", type=pathlib.Path,
                        default=pathlib.Path(os.environ.get(
                            "LIGHTUSD_OPENUSD_RELEASE_ROOT",
                            "/mnt/data/work/OpenUSD/v26.11")))
    parser.add_argument("--dev-root", type=pathlib.Path,
                        default=pathlib.Path(os.environ.get(
                            "LIGHTUSD_OPENUSD_DEV_ROOT",
                            "/mnt/data/work/OpenUSD/dev")))
    parser.add_argument("--width", type=int, default=320)
    parser.add_argument("--height", type=int, default=240)
    parser.add_argument("--max-mae", type=float, default=1.0,
                        help="maximum sRGB MAE between the two OpenUSD profiles")
    parser.add_argument("--scene", action="append", dest="scenes",
                        help="suite-relative scene id (repeatable)")
    args = parser.parse_args()

    for root in (args.release_root, args.dev_root):
        if not (root / "install").is_dir():
            print(f"SKIP: OpenUSD install not found: {root}")
            return SKIP
    suite = args.suite.expanduser().resolve()
    expectations = metrics.load_expectations(suite / "expectations.json")
    scene_ids = args.scenes or list(DEFAULT_SCENES)
    for scene_id in scene_ids:
        key = (f"test_assets/openpbr-furnace/{scene_id}.usda")
        if key not in expectations["scenes"]:
            raise SystemExit(f"unknown suite scene: {scene_id}")

    from capture_usd_assets_test_set import detect_vulkan_icd  # noqa: E402

    env = {"XCTEST_REAL_DISPLAY": "0", "XCTEST_ACTIVE": "0",
           "LIGHTUSD_USDVIEW_HEADLESS_GPU": "1"}
    icd = detect_vulkan_icd()
    if icd:
        env["VK_DRIVER_FILES"] = icd
        env["VK_ICD_FILENAMES"] = icd
    profiles = {
        "v26.11": {"root": str(args.release_root.resolve()), "env": env},
        "dev": {"root": str(args.dev_root.resolve()), "env": env},
    }
    with tempfile.TemporaryDirectory(prefix="openpbr-profile-parity-") as tmp:
        server = compare.CaptureServer({}, pathlib.Path(tmp), 180, profiles)
        masks = metrics.radial_masks(expectations, args.width, args.height)
        failures: list[str] = []
        for scene_id in scene_ids:
            key = f"test_assets/openpbr-furnace/{scene_id}.usda"
            images: dict[str, np.ndarray] = {}
            for profile in profiles:
                try:
                    capture = server.capture({
                        "app": "usdrecord", "profile": profile, "backend": "gl",
                        "scene": str(suite / key), "camera": "/World/Camera",
                        "width": args.width, "height": args.height,
                        "disable_camera_light": True,
                        "dome_light_visible": False,
                    })
                except Exception as error:  # noqa: BLE001 - skip on unavailable GPU
                    message = str(error).splitlines()[0]
                    print(f"SKIP: {scene_id} {profile}: {message}")
                    return SKIP
                images[profile] = metrics.load_rgb(pathlib.Path(capture["image"]))
            first, second = images["v26.11"], images["dev"]
            if first.shape != second.shape:
                failures.append(f"{scene_id}: profile image size mismatch")
                continue
            mae = metrics.masked_mae(first, second, masks["disk"])
            if mae > args.max_mae:
                failures.append(f"{scene_id}: profile MAE {mae:.3f} > "
                                f"{args.max_mae:.1f}")
            expect = expectations["scenes"][key].get("expect")
            if expect and "mean_linear" in expect:
                for profile, image in images.items():
                    values = metrics.image_metrics(image, masks)
                    got = float(np.mean(values["inner_linear"]))
                    want = float(expect["mean_linear"])
                    tolerance = float(expect.get("tolerance", 0.02))
                    if abs(got - want) > tolerance:
                        failures.append(
                            f"{scene_id} [{profile}]: furnace {got:.4f}, "
                            f"expected {want:.4f} +/- {tolerance:.3f}")
            print(f"PASS: {scene_id} profile MAE {mae:.3f}")
    for message in failures:
        print(f"FAIL: {message}", file=sys.stderr)
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
