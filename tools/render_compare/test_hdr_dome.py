#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check UsdLux latlong orientation and HDR radiance in a mirror."""

import argparse
import json
import os
from pathlib import Path
import subprocess
import tempfile

import numpy as np

SCENE = """#usda 1.0
(
    metersPerUnit = 1
    upAxis = "Y"
)
def Sphere "Mirror" (prepend apiSchemas = ["MaterialBindingAPI"])
{
    double radius = 1
    rel material:binding = </Metal>
}
def Camera "Camera"
{
    float focalLength = 50
    float horizontalAperture = 36
    float verticalAperture = 36
    float2 clippingRange = (0.1, 100)
    double3 xformOp:translate = (EYE)
    float xformOp:rotateY = ANGLE
    uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:rotateY"]
}
def DomeLight "Dome"
{
    asset inputs:texture:file = @bands.hdr@
    token inputs:texture:format = "latlong"
}
def Material "Metal"
{
    token outputs:mtlx:surface.connect = </Metal/Surface.outputs:out>
    def Shader "Surface"
    {
        uniform token info:id = "ND_open_pbr_surface_surfaceshader"
        color3f inputs:base_color = (0.96,0.96,0.96)
        float inputs:base_metalness = 1
        float inputs:specular_roughness = 0.03
        token outputs:out
    }
}
"""


def make_environment(path):
    # Longitude increases to the left. +Z is green, +X red and -X blue.
    colors = np.array([[4, 4, 0.2], [4, 0.2, 0.3], [0.2, 4, 0.3],
                       [0.2, 0.3, 4], [4, 4, 0.2]], dtype=np.float32)
    columns = np.searchsorted([8, 24, 40, 56], np.arange(64), side="right")
    rgb = np.tile(colors[columns], (32, 1, 1))
    _, exponent = np.frexp(rgb.max(axis=2))
    rgbe = np.empty((32, 64, 4), dtype=np.uint8)
    rgbe[:, :, :3] = rgb * np.ldexp(256.0, -exponent)[..., None]
    rgbe[:, :, 3] = exponent + 128
    path.write_bytes(b"#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 32 +X 64\n" + rgbe.tobytes())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--backend", choices=("vkr", "hip", "vksw"), required=True)
    parser.add_argument("--viewer", action="store_true")
    args = parser.parse_args()
    if args.backend == "vksw" and not args.viewer:
        parser.error("compute-BVH requires --viewer")
    environment = os.environ.copy()
    if args.viewer:
        environment["LUSDVIEW_RT_ALLOW_COLD_COMPILE"] = "1"
        environment["LUSDVIEW_RT_FORCE_SW"] = str(int(args.backend == "vksw"))
    with tempfile.TemporaryDirectory(prefix="lightusd-hdr-dome-") as directory:
        root = Path(directory)
        make_environment(root / "bands.hdr")
        for name, eye, angle, dominant in (
            ("plus-z", "0,0,4.4", 0, 1),
            ("plus-x", "4.4,0,0", 90, 0),
            ("minus-x", "-4.4,0,0", -90, 2),
        ):
            stage, png, exr = (root / f"{name}.{suffix}" for suffix in ("usda", "png", "exr"))
            stage.write_text(SCENE.replace("EYE", eye).replace("ANGLE", str(angle)), encoding="utf-8")
            if args.viewer:
                report_path = root / f"{name}.json"
                flags = [str(stage), "--headless", "--backend", "vk", "--size", "96x96",
                         "--camera", "/Camera", "--no-grid", "--capture-black-background",
                         "--pt-denoise", "off", "--screenshot", str(png),
                         "--render-report", str(report_path)]
                if args.backend == "hip":
                    flags.append("--hip")
            else:
                flags = [str(stage), str(png), "-" + args.backend, "-gpuShade", "preview",
                         "-width", "96", "-height", "96", "-camera", "/Camera",
                         "-bg", "0,0,0", "-ambient", "0"]
            result = subprocess.run(
                [str(args.binary.resolve()), *flags, "--path-trace", "--pt-samples", "48",
                 "--pt-max-depth", "4", "--pt-variance", "0", "--linear-output", str(exr)],
                capture_output=True, text=True, env=environment, timeout=480)
            if result.returncode or not exr.is_file():
                raise RuntimeError(result.stdout + result.stderr)
            if args.viewer:
                expected = {"hip": "HIP", "vkr": "Vulkan (ray query)",
                            "vksw": "Vulkan (compute BVH)"}[args.backend]
                report = json.loads(report_path.read_text())
                if report["backend"]["name"] != expected or report["render"]["integrator"] != "path":
                    raise RuntimeError("the requested production backend did not run")
            raw = subprocess.check_output([
                "ffmpeg", "-v", "error", "-threads", "1", "-i", str(exr), "-frames:v", "1",
                "-threads", "1", "-f", "rawvideo", "-pix_fmt", "gbrapf32le", "-"])
            pixels = np.frombuffer(raw, dtype="<f4").reshape(4, 96, 96)[[2, 0, 1]]
            center = pixels[:, 45:51, 45:51].mean(axis=(1, 2))
            print(f"{args.binary.name}/{args.backend} {name} RGB {center.round(3)}")
            if (not np.isfinite(center).all() or center.argmax() != dominant or
                    center[dominant] < 2.5 or np.delete(center, dominant).max() > 1.0):
                raise SystemExit("Expected the authored bright environment band in the reflection")


if __name__ == "__main__":
    main()
