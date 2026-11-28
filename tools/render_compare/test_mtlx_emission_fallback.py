#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check MaterialX image fallback and row order through OpenPBR emission."""

import argparse
from pathlib import Path
import subprocess
import tempfile

from PIL import Image


SCENE = """#usda 1.0
(
    upAxis = "Y"
    metersPerUnit = 1
)
def Xform "World"
{
    def Mesh "Card" ( prepend apiSchemas = ["MaterialBindingAPI"] )
    {
        uniform token subdivisionScheme = "none"
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-1,-1,0), (1,-1,0), (1,1,0), (-1,1,0)]
        texCoord2f[] primvars:st = [(0,0), (1,0), (1,1), (0,1)] (
            interpolation = "vertex"
        )
        rel material:binding = </World/Material>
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
    def Material "Material"
    {
        token outputs:mtlx:surface.connect = </World/Material/Surface.outputs:out>
        def Shader "Surface"
        {
            uniform token info:id = "ND_open_pbr_surface_surfaceshader"
            float inputs:base_weight = 0
            float inputs:specular_weight = 0
            EMISSION_COLOR
            EMISSION_LUMINANCE
            token outputs:out
        }
        def Shader "Color"
        {
            uniform token info:id = "ND_image_vector3"
            float2 inputs:texcoord = (0.8, 0.7)
            IMAGE_DEFAULT
            vector3f outputs:out
        }
        def Shader "EmissionColor"
        {
            uniform token info:id = "ND_convert_vector3_color3"
            vector3f inputs:in.connect = </World/Material/Color.outputs:out>
            color3f outputs:out
        }
        def Shader "Luminance"
        {
            uniform token info:id = "ND_extract_vector3"
            vector3f inputs:in.connect = </World/Material/Color.outputs:out>
            int inputs:index = 0
            float outputs:out
        }
    }
}
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--backend", choices=("vkr", "hip"), required=True)
    parser.add_argument("--viewer", action="store_true")
    args = parser.parse_args()
    color = "color3f inputs:emission_color"
    luminance = "float inputs:emission_luminance"
    connected = (SCENE.replace("EMISSION_COLOR", color + ".connect = </World/Material/EmissionColor.outputs:out>")
                 .replace("EMISSION_LUMINANCE", luminance + ".connect = </World/Material/Luminance.outputs:out>"))
    authored_default = "vector3f inputs:default = (0.5, 0.25, 0.125)"
    scenes = {
        "unset": connected.replace("IMAGE_DEFAULT", ""),
        "authored": connected.replace("IMAGE_DEFAULT", authored_default),
        "missing": connected.replace("IMAGE_DEFAULT", authored_default +
                                     '\n            asset inputs:file = @missing-image.exr@'),
        "constant": (SCENE.replace("IMAGE_DEFAULT", "")
                     .replace("EMISSION_COLOR", color + " = (0.5, 0.25, 0.125)")
                     .replace("EMISSION_LUMINANCE", luminance + " = 0.5")),
    }
    # A color image connected directly to the terminal must also retain its
    # original channels for the separate luminance route.
    scenes["direct"] = (scenes["authored"]
                        .replace("/EmissionColor.outputs:out>", "/Color.outputs:out>")
                        .replace("ND_image_vector3", "ND_image_color3")
                        .replace("ND_extract_vector3", "ND_extract_color3")
                        .replace("vector3f", "color3f"))
    scenes["rows"] = (scenes["direct"]
                      .replace("float2 inputs:texcoord = (0.8, 0.7)", "")
                      .replace("color3f inputs:default = (0.5, 0.25, 0.125)",
                               "asset inputs:file = @rows.png@")
                      .replace(luminance + ".connect = </World/Material/Luminance.outputs:out>",
                               luminance + " = 1"))
    pixels = {}
    with tempfile.TemporaryDirectory(prefix="lightusd-emission-fallback-") as directory:
        image = Image.new("RGB", (16, 16), (0, 0, 255))
        image.paste((255, 0, 0), (0, 0, 16, 8))
        image.save(Path(directory) / "rows.png")
        for name, scene in scenes.items():
            usd = Path(directory) / f"{name}.usda"
            png = Path(directory) / f"{name}-capture.png"
            usd.write_text(scene, encoding="utf-8")
            if args.viewer:
                flags = ["--headless", "--backend", "vk", "--size", "64x64",
                         "--camera", "/World/Camera", "--no-grid", "--pt-denoise", "off",
                         "--screenshot", str(png)]
                if args.backend == "hip":
                    flags.append("--hip")
            else:
                flags = [str(png), "-" + args.backend, "-gpuShade", "preview",
                         "-width", "64", "-height", "64", "-camera", "/World/Camera",
                         "-bg", "0,0,0", "-ambient", "0"]
            command = [str(args.binary.resolve()), str(usd), *flags, "--path-trace",
                       "--pt-samples", "4", "--pt-max-depth", "1", "--pt-variance", "0"]
            result = subprocess.run(command, capture_output=True, text=True, timeout=180)
            if result.returncode or not png.is_file():
                raise RuntimeError(result.stdout + result.stderr)
            with Image.open(png) as image:
                rgb = image.convert("RGB")
                if name == "rows":
                    top, bottom = rgb.getpixel((32, 16)), rgb.getpixel((32, 48))
                    if top[0] < top[2] + 80 or bottom[2] < bottom[0] + 80:
                        raise SystemExit(f"MaterialX image rows are reversed: {top=}, {bottom=}")
                else:
                    pixels[name] = rgb.getpixel((32, 32))
    print(pixels)
    expected = pixels["constant"]
    if max(pixels["unset"]) > 2 or expected[0] < 30 or not expected[0] > expected[1] > expected[2]:
        raise SystemExit("Expected black with no default and colored emission in the constant control")
    for name in ("authored", "missing", "direct"):
        if any(abs(actual - target) > 4 for actual, target in zip(pixels[name], expected)):
            raise SystemExit(f"{name} image fallback did not match the constant emission control")


if __name__ == "__main__":
    main()
