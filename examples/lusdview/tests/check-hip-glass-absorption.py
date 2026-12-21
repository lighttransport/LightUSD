#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0

"""Check Beer attenuation through a slab one absorption depth thick."""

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


def check_absorption(path):
    # The slab uses near-unity IOR and an emissive white backlight.
    image = read_exr_zip(path)
    center = image[16:48, 16:48]
    rgb = center.mean(axis=(0, 1))
    if not all(abs(actual - expected) < 0.01
               for actual, expected in zip(rgb, (0.25, 0.5, 1.0))):
        raise SystemExit(f"FAIL: Beer attenuation RGB {rgb}, expected (0.25, 0.5, 1)")
    print(f"PASS: Beer attenuation RGB {rgb}")


def main():
    viewer, root = sys.argv[1:]
    scene = Path(root) / "tests/usda/lusdview-hip-glass-absorption.usda"
    env = dict(os.environ)
    env.setdefault("HSA_CU_MASK", "0:0-31")
    with tempfile.TemporaryDirectory(prefix="lusdview-hip-absorption-") as directory:
        output = Path(directory) / "glass.exr"
        result = subprocess.run(
            [viewer, "--core", "--headless", "--hip", "--path-trace",
             "--pt-samples", "128", "--pt-max-depth", "8", "--pt-rr-depth", "8",
             "--pt-denoise", "off", "--pt-variance", "0", "--pt-firefly-clamp", "0",
             "--size", "64x64", "--camera", "Camera",
             "--screenshot", str(output.with_suffix(".ppm")),
             "--linear-output", str(output), str(scene)],
            env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
            timeout=240,
        )
        log = result.stdout
        if any(message in log for message in (
                "HIP runtime not available", "hiprtc not available", "no HIP device",
                "HIP ray tracing unavailable: hipInit",
                "HIP ray tracing unavailable: hipGetDeviceCount",
                # Current wording: "HIP ray tracing unavailable: HIP hipInit: ..."
                "HIP ray tracing unavailable: HIP hipInit",
                "HIP ray tracing unavailable: HIP hipGetDeviceCount")):
            print(log)
            return 77
        if result.returncode or "HIP path trace wrote linear EXR" not in log:
            print(log)
            return 1
        check_absorption(output)
    return 0


if __name__ == "__main__":
    sys.exit(main())
