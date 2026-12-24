#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0

"""Probe texcoord transforms and UDIM tiles in the GPU path tracer.

tests/usda/lusdview-texcoord-udim.usda has four emissive cards, each 2x2
units, seen by a perspective camera 9 units away:

  A (-2.1,  1.1) MaterialX image, file tex.<UDIM>.png, uv 0..2
  B ( 2.1,  1.1) UsdPreviewSurface, UsdTransform2d (rotate 90, scale 2,
                 translate (0.25, 0)) on quad.png, uv 0..1
  C (-2.1, -1.1) MaterialX place2d (rotate 90, scale 0.5, offset (0.25, 0))
                 into image quad.png, uv 0..1
  D ( 2.1, -1.1) UsdPreviewSurface emissive UsdUVTexture tex.<UDIM>.png, uv 0..2

Tiles: 1001 red, 1002 green, 1011 blue, 1012 absent (black). quad.png's
quadrants in USD uv: top-left red, top-right green, bottom-left blue,
bottom-right yellow. The expected colors follow the specs, in USD's uv
(v up): UsdTransform2d is rotate(in * scale) + translation with the rotation
counterclockwise; MaterialX place2d (SRT) is rotate2d((in - pivot) / scale)
- offset + pivot with rotate2d's (c x + s y, -s x + c y).

Usage: check-texcoord-udim.py LUSDVIEW ROOT [--hip|--cuda]
"""

import math
import os
from pathlib import Path
import subprocess
import sys
import tempfile

try:
    from check_gsplat_mixed import read_exr_zip
except ModuleNotFoundError as err:
    if err.name != "numpy":
        raise
    sys.exit(77)

SIZE = 256
# Camera: z = 9, focal length 35 mm, 36 mm apertures: half extent at z = 0.
HALF = 9.0 * 18.0 / 35.0

# sRGB palette of the fixture textures, as linear RGB.
def _lin(c):
    c = c / 255.0
    return c / 12.92 if c <= 0.04045 else ((c + 0.055) / 1.055) ** 2.4


PALETTE = {
    "red": (220, 30, 30), "green": (30, 200, 30), "blue": (30, 60, 220),
    "qred": (230, 40, 40), "qgreen": (40, 200, 40), "qblue": (40, 60, 230),
    "qyellow": (240, 220, 40), "black": (0, 0, 0),
}
PALETTE = {k: tuple(_lin(x) for x in v) for k, v in PALETTE.items()}
SAME = {"qred": "red", "qgreen": "green", "qblue": "blue", "qyellow": "yellow"}


def quad(u, v):
    u, v = u - math.floor(u), v - math.floor(v)
    if v >= 0.5:
        return "red" if u < 0.5 else "green"
    return "blue" if u < 0.5 else "yellow"


def usd_transform2d(u, v):
    x, y = 2 * u, 2 * v                      # scale 2
    x, y = -y, x                             # rotate 90 counterclockwise
    return x + 0.25, y                       # translate (0.25, 0)


def place2d(u, v):
    x, y = u / 0.5, v / 0.5                  # (in - pivot 0) / scale 0.5
    x, y = y, -x                             # rotate2d 90: (c x + s y, -s x + c y)
    return x - 0.25, y                       # - offset (0.25, 0)


def probes():
    """(name, card center, card uv extent, uv, expected color)."""
    out = []
    tiles = {(0, 0): "red", (1, 0): "green", (0, 1): "blue", (1, 1): "black"}
    for card, center in (("A", (-2.1, 1.1)), ("D", (2.1, -1.1))):
        for (tu, tv), color in tiles.items():
            # Tile-local (0.6, 0.4): clear of the white top-left marker.
            out.append((f"{card} tile {1001 + tu + 10 * tv}", center, 2.0,
                        (tu + 0.6, tv + 0.4), color))
    for uv in ((0.1, 0.1), (0.3, 0.3), (0.6, 0.15), (0.35, 0.1)):
        out.append((f"B uv {uv}", (2.1, 1.1), 1.0, uv, quad(*usd_transform2d(*uv))))
    for uv in ((0.1, 0.1), (0.35, 0.1), (0.1, 0.35), (0.35, 0.35)):
        out.append((f"C uv {uv}", (-2.1, -1.1), 1.0, uv, quad(*place2d(*uv))))
    return out


def pixel(center, extent, uv):
    # Card corners (-1, -1)..(1, 1) carry uv (0, 0)..(extent, extent).
    x = center[0] - 1.0 + 2.0 * uv[0] / extent
    y = center[1] - 1.0 + 2.0 * uv[1] / extent
    px = (x / HALF * 0.5 + 0.5) * SIZE
    py = (0.5 - y / HALF * 0.5) * SIZE
    return int(py), int(px)


def classify(rgb):
    best, dist = None, None
    for name, ref in PALETTE.items():
        d = sum((a - b) ** 2 for a, b in zip(rgb, ref))
        if dist is None or d < dist:
            best, dist = name, d
    return SAME.get(best, best)


def check(image):
    failures = []
    for name, center, extent, uv, expected in probes():
        y, x = pixel(center, extent, uv)
        rgb = image[y - 1:y + 2, x - 1:x + 2, :3].mean(axis=(0, 1))
        got = classify(rgb)
        status = "ok" if got == expected else "FAIL"
        print(f"{status}: {name} at ({x},{y}) -> {got} (expected {expected}) rgb {rgb}")
        if got != expected:
            failures.append(name)
    if failures:
        raise SystemExit(f"FAIL: {len(failures)} probe(s): {', '.join(failures)}")
    print("PASS: texcoord transforms and UDIM tiles")


def main():
    viewer, root = sys.argv[1:3]
    backend = sys.argv[3] if len(sys.argv) > 3 else "--hip"
    scene = Path(root) / "tests/usda/lusdview-texcoord-udim.usda"
    env = dict(os.environ)
    env.setdefault("HSA_CU_MASK", "0:0-31")
    with tempfile.TemporaryDirectory(prefix="lusdview-texcoord-udim-") as directory:
        output = Path(directory) / "cards.exr"
        result = subprocess.run(
            [viewer, "--core", "--headless", backend, "--path-trace",
             "--pt-samples", "16", "--pt-max-depth", "4",
             "--pt-denoise", "off", "--pt-variance", "0", "--pt-firefly-clamp", "0",
             "--size", f"{SIZE}x{SIZE}", "--camera", "camera",
             "--screenshot", str(output.with_suffix(".ppm")),
             "--linear-output", str(output), str(scene)],
            env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
            timeout=600,
        )
        log = result.stdout
        if any(message in log for message in (
                "HIP runtime not available", "hiprtc not available", "no HIP device",
                "HIP ray tracing unavailable", "CUDA driver not available",
                "no CUDA device", "CUDA cuInit", "CUDA cuDeviceGetCount")):
            print(log)
            return 77
        if result.returncode or "path trace wrote linear EXR" not in log:
            print(log)
            return 1
        check(read_exr_zip(output))
    return 0


if __name__ == "__main__":
    sys.exit(main())
