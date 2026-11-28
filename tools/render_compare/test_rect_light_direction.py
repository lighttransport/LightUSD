#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Opt-in GPU regression for signed UsdLux area-light emission."""

import argparse
from pathlib import Path
import subprocess
import tempfile

import numpy as np
from PIL import Image

SCENE = """#usda 1.0
(
    upAxis = "Y"
    metersPerUnit = 1
)
def Xform "World"
{
    def Mesh "Receiver"
    {
        uniform token subdivisionScheme = "none"
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-1,-1,0), (1,-1,0), (1,1,0), (-1,1,0)]
        color3f[] primvars:displayColor = [(0.5,0.5,0.5)]
    }
    def Camera "Camera"
    {
        token projection = "orthographic"
        float horizontalAperture = 17
        float verticalAperture = 17
        float2 clippingRange = (0.1, 20)
        double3 xformOp:translate = (0,0,3)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }
    def LIGHT_TYPE "Key"
    {
        float inputs:intensity = POWER
        LIGHT_DIMENSIONS
        double3 xformOp:translate = (0,0,1)
        float xformOp:rotateY = ANGLE
        uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:rotateY"]
    }
}
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--backend", choices=("vkr", "hip"), required=True)
    parser.add_argument("--viewer", action="store_true")
    parser.add_argument("--light", choices=("RectLight", "DiskLight", "CylinderLight", "SphereLight"),
                        default="RectLight")
    checks = parser.add_mutually_exclusive_group()
    checks.add_argument("--check-roll", action="store_true",
                        help="verify that an elongated emitter follows its local X axis")
    checks.add_argument("--check-specular", action="store_true",
                        help="check near-mirror radiance from a wide rectangular light")
    checks.add_argument("--check-point", action="store_true",
                        help="verify that a SphereLight with treatAsPoint ignores its radius")
    args = parser.parse_args()
    if args.check_roll and args.light not in ("RectLight", "CylinderLight"):
        parser.error("--check-roll requires RectLight or CylinderLight")
    if args.check_specular and args.light != "RectLight":
        parser.error("--check-specular requires RectLight")
    if args.check_point != (args.light == "SphereLight"):
        parser.error("SphereLight requires --check-point and vice versa")
    if args.light == "CylinderLight" and not args.check_roll:
        parser.error("CylinderLight requires --check-roll")
    dimensions = {
        "RectLight": "float inputs:width = 1\n        float inputs:height = 1",
        "DiskLight": "float inputs:radius = 0.5",
        "CylinderLight": "float inputs:length = 1.4\n        float inputs:radius = 0.06",
        "SphereLight": ("float inputs:radius = RADIUS\n        bool treatAsPoint = POINT\n"
                        "        bool inputs:normalize = 1"),
    }
    template = SCENE.replace("LIGHT_TYPE", args.light).replace(
        "LIGHT_DIMENSIONS", dimensions[args.light])
    cases = (("front", 0, 12), ("back", 180, 12), ("off", 0, 0))
    if args.check_roll:
        template = (template.replace("inputs:width = 1", "inputs:width = 1.4")
                    .replace("inputs:height = 1", "inputs:height = 0.12")
                    .replace("(0,0,1)", "(0,0,0.25)")
                    .replace("rotateY", "rotateZ"))
        power = 4 if args.light == "RectLight" else 1
        cases = (("horizontal", 0, power), ("vertical", 90, power))
    if args.check_point:
        template = template.replace("(0,0,1)", "(0,0,0.6)")
        cases = (("point-small", 0, 0.2), ("point-large", 0, 0.2), ("sphere-large", 0, 0.2))
    if args.check_specular:
        template = (template.replace("inputs:width = 1", "inputs:width = 1.5")
                    .replace("inputs:height = 1", "inputs:height = 1.5")
                    .replace("(0,0,1)", "(0,0,0.3)")
                    .replace('def Mesh "Receiver"',
                             'def Mesh "Receiver" (prepend apiSchemas = ["MaterialBindingAPI"])')
                    .replace("color3f[] primvars:displayColor = [(0.5,0.5,0.5)]",
                             "rel material:binding = </World/Metal>"))
        material = """    def Material "Metal"
    {
        token outputs:mtlx:surface.connect = </World/Metal/Surface.outputs:out>
        def Shader "Surface"
        {
            uniform token info:id = "ND_open_pbr_surface_surfaceshader"
            color3f inputs:base_color = (0.9,0.9,0.9)
            float inputs:base_metalness = 1
            float inputs:specular_roughness = 0.16
            token outputs:out
        }
    }
"""
        template = template.replace('    def Camera "Camera"', material + '    def Camera "Camera"')
        cases = (("mirror", 0, 0.4),)
    with tempfile.TemporaryDirectory(prefix="lightusd-area-light-") as directory:
        root = Path(directory)
        means = []
        point_images = {}
        for name, angle, power in cases:
            usd, png = root / f"{name}.usda", root / f"{name}.png"
            source = template.replace("ANGLE", str(angle)).replace("POWER", str(power))
            if args.check_point:
                source = (source.replace("RADIUS", "0.15" if name.endswith("small") else "0.45")
                          .replace("POINT", "1" if name.startswith("point") else "0"))
            usd.write_text(source, encoding="utf-8")
            common = ["--path-trace", "--pt-samples",
                      "128" if args.check_roll else "32", "--pt-variance", "0"]
            if args.check_specular:
                linear = root / "linear.exr"
                common = ["--path-trace", "--pt-samples", "512", "--pt-variance", "0",
                          "--pt-max-depth", "1", "--linear-output", str(linear)]
            if args.viewer:
                flags = [str(usd), "--headless", "--backend", "vk", "--size", "96x96",
                         "--camera", "/World/Camera", "--no-grid",
                         "--pt-denoise", "off", "--screenshot", str(png)]
                if args.backend == "hip":
                    flags.append("--hip")
            else:
                flags = [str(usd), str(png), "-" + args.backend, "-gpuShade", "preview",
                         "-width", "96", "-height", "96", "-camera", "/World/Camera",
                         "-bg", "0,0,0", "-ambient", "0"]
            result = subprocess.run([str(args.binary.resolve()), *flags, *common],
                                    capture_output=True, text=True, timeout=300)
            if result.returncode or not png.is_file():
                raise RuntimeError(result.stdout + result.stderr)
            if args.check_specular:
                raw = subprocess.check_output([
                    "ffmpeg", "-v", "error", "-threads", "1", "-i", str(linear),
                    "-frames:v", "1", "-threads", "1", "-f", "rawvideo",
                    "-pix_fmt", "gbrpf32le", "-"])
                pixels = np.frombuffer(raw, dtype="<f4").reshape(3, 96, 96)
                radiance = float(pixels[:, 36:60, 36:60].mean())
                print(f"{args.binary.name}/{args.backend}: glossy center {radiance:.4f}")
                if not 0.20 < radiance < 0.42:
                    raise SystemExit("Expected a strong, bounded rectangular-light reflection")
                return
            with Image.open(png) as image:
                pixels = np.asarray(image.convert("RGB"))
                if args.check_roll:
                    side = (pixels[44:52, 13:22].mean() + pixels[44:52, 74:83].mean()) / 2
                    end = (pixels[13:22, 44:52].mean() + pixels[74:83, 44:52].mean()) / 2
                    means.append(float(side - end))
                elif args.check_point:
                    point_images[name] = pixels.astype(np.float32)
                else:
                    means.append(float(pixels[32:64, 32:64].mean()))
        if args.check_roll:
            horizontal, vertical = means
            print(f"{args.binary.name}/{args.backend}: "
                  f"horizontal side minus end {horizontal:.2f}, vertical {vertical:.2f}")
            if horizontal < 10.0 or vertical > -10.0:
                raise SystemExit(f"{args.light} orientation did not follow the authored roll")
            return
        if args.check_point:
            point = point_images["point-large"]
            radius_error = float(np.abs(point - point_images["point-small"]).mean())
            area_change = float(np.abs(point - point_images["sphere-large"]).mean())
            print(f"{args.binary.name}/{args.backend}: point radius change {radius_error:.2f}, "
                  f"finite sphere change {area_change:.2f}")
            if radius_error > 0.05 or area_change < 3.0:
                raise SystemExit("SphereLight did not switch to a radius-independent point")
            return
        front, back, off = means
        print(f"{args.light} {args.binary.name}/{args.backend}: "
              f"front {front:.2f}, back {back:.2f}, off {off:.2f}")
        if front < off + 25.0 or abs(back - off) > 2.0:
            raise SystemExit(f"Expected the receiver to be lit only from the front of the {args.light}")


if __name__ == "__main__":
    main()
