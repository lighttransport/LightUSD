#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Generate visual OpenPBR optics controls alongside the energy furnace."""

import json
from pathlib import Path

from generate_scenes import INPUT_TYPES, fmt, usda_header, uv_sphere, write_rgb_png

HERE = Path(__file__).resolve().parent
OPTICS = Path("test_assets/openpbr-optics")


def write(relative, source):
    path = HERE / relative
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(source, encoding="utf-8")


def array(values):
    return "[" + ", ".join(fmt(value) for value in values) + "]"


def sphere_layer():
    points, faces, normals, _ = uv_sphere(48, 24, 1.0)
    return usda_header("Correctly capped sphere for visual optics comparisons") + f'''def Xform "World"
{{
    def Mesh "Sphere"
    {{
        uniform bool doubleSided = 1
        uniform token subdivisionScheme = "none"
        int[] faceVertexCounts = {array(map(len, faces))}
        int[] faceVertexIndices = {array(index for face in faces for index in face)}
        point3f[] points = {array(points)}
        normal3f[] normals = {array(normals)} (
            interpolation = "vertex"
        )
    }}
}}
'''


def write_environment():
    width, height, cell = 512, 256, 16
    colors = ((235, 223, 195), (24, 42, 68))
    accents = {(4, 6): (237, 98, 62), (19, 5): (76, 194, 171),
               (14, 7): (245, 179, 53), (18, 9): (87, 135, 232)}
    rows = []
    for y in range(height):
        row = bytearray()
        for x in range(width):
            col, band = ((x + 5) % width) // cell, min(height - 1, y + 3) // cell
            row.extend(accents.get((col, band), colors[(col + band) % 2]))
        rows.append(bytes(row))
    write_rgb_png(HERE / OPTICS / "_shared" / "checker_latlong.png", width, height, rows)


def checkerboard_layer():
    cell = 0.17
    colors = {"Light": (0.72, 0.76, 0.83), "Dark": (0.018, 0.025, 0.043),
              "Orange": (0.9, 0.22, 0.045), "Teal": (0.035, 0.65, 0.51)}
    tiles = {name: [] for name in colors}
    accents = {(-3, 1): "Orange", (2, -2): "Teal"}
    for y in range(-11, 11):
        for x in range(-14, 14):
            name = accents.get((x, y), "Light" if (x + y) % 2 else "Dark")
            x0, x1 = round(x * cell, 3), round((x + 1) * cell, 3)
            y0, y1 = round(y * cell, 3), round((y + 1) * cell, 3)
            tiles[name].extend(((x0, y0, -1.55), (x1, y0, -1.55),
                                (x1, y1, -1.55), (x0, y1, -1.55)))
    parts = [usda_header("Fixed emissive checkerboard with two alignment marks") + 'def Xform "World"\n{\n']
    for name, color in colors.items():
        points = tiles[name]
        parts.append(f'''    def Material "Board{name}"
    {{
        token outputs:surface.connect = </World/Board{name}/Surface.outputs:surface>
        def Shader "Surface"
        {{
            uniform token info:id = "UsdPreviewSurface"
            color3f inputs:diffuseColor = (0, 0, 0)
            float inputs:ior = 1
            color3f inputs:emissiveColor = {fmt(color)}
            token outputs:surface
        }}
    }}

    def Mesh "Tiles{name}" (
        prepend apiSchemas = ["MaterialBindingAPI"]
    )
    {{
        rel material:binding = </World/Board{name}>
        uniform token subdivisionScheme = "none"
        int[] faceVertexCounts = {array([4] * (len(points) // 4))}
        int[] faceVertexIndices = {array(range(len(points)))}
        point3f[] points = {array(points)}
    }}

''')
    return "".join(parts) + "}\n"


def scene_layer(description, inputs, *, board=False, white_dome=False):
    references = []
    if inputs is not None:
        references.append("@../_shared/sphere.usda@")
    if board:
        references.append("@../_shared/checkerboard.usda@")
    parts = [usda_header(description) + f'''def Xform "World" (
    references = [{", ".join(references)}]
)
{{
    def Camera "Camera"
    {{
        float2 clippingRange = (0.1, 100)
        float focalLength = 50
        float horizontalAperture = 36
        float verticalAperture = 27
        float fStop = 0
        double3 xformOp:translate = (0, 0, 4.4)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }}
''']
    if inputs is not None:
        texture = ("../../openpbr-furnace/_shared/env_white_furnace.png"
                   if board or white_dome else "../_shared/checker_latlong.png")
        intensity = 0.12 if board else 1.0
        parts.append(f'''
    def DomeLight "Dome"
    {{
        float inputs:intensity = {intensity}
        asset inputs:texture:file = @{texture}@
        token inputs:texture:format = "latlong"
    }}

    over "Sphere" (
        prepend apiSchemas = ["MaterialBindingAPI"]
    )
    {{
        rel material:binding = </World/Material>
    }}

    def Material "Material"
    {{
        token outputs:surface.connect = </World/Material/Surface.outputs:surface>
        token outputs:mtlx:surface.connect = </World/Material/Surface.outputs:surface>
        def Shader "Surface"
        {{
            uniform token info:id = "ND_open_pbr_surface_surfaceshader"
''')
        parts.extend(f"            {INPUT_TYPES[name]} inputs:{name} = {fmt(value)}\n"
                     for name, value in inputs.items())
        parts.append("            token outputs:surface\n        }\n    }\n")
    return "".join(parts) + "}\n"


def main():
    write(OPTICS / "_shared/sphere.usda", sphere_layer())
    write(OPTICS / "_shared/checkerboard.usda", checkerboard_layer())
    write_environment()
    mirror = {"base_color": [0.96, 0.96, 0.96], "base_metalness": 1.0,
              "specular_roughness": 0.03}
    glass = {"base_color": [0.0, 0.0, 0.0], "transmission_weight": 1.0,
             "specular_roughness": 0.03, "specular_ior": 1.5,
             "geometry_thin_walled": False}
    dark_base = {"base_color": [0.08, 0.08, 0.08], "specular_weight": 0.0,
                 "coat_weight": 0.0, "coat_roughness": 0.03}
    cases = {
        "Coat/01-Dark base": ("Uncoated dark diffuse substrate under a uniform dome", dark_base),
        "Coat/02-Clear coat": ("Only coat weight changes, revealing its grazing highlight",
                               {**dark_base, "coat_weight": 1.0}),
        "Reflection/01-Sharp mirror": ("Sharp reflection of the colored checker dome", mirror),
        "Reflection/02-Rough mirror": ("Only roughness changes from the sharp mirror",
                                       {**mirror, "specular_roughness": 0.28}),
        "Environment refraction/01-IOR one": ("Straight-ray reference through the sphere",
                                              {**glass, "specular_ior": 1.0}),
        "Environment refraction/02-Thick glass": ("IOR 1.5 bends the checker dome", glass),
        "Environment refraction/03-Thin wall": ("Thin-walled transmission keeps the straight ray",
                                                 {**glass, "geometry_thin_walled": True}),
        "Environment refraction/04-Blue glass": ("Transmission tint on the same thick sphere",
                                                  {**glass, "transmission_color": [0.24, 0.52, 1.0]}),
        "Through glass/01-Checkerboard only": ("Undistorted screen-space reference", None),
        "Through glass/02-Thin wall": ("Straight-through glass over the same checkerboard",
                                        {**glass, "geometry_thin_walled": True}),
        "Through glass/03-Thick glass": ("Thick glass over the same checkerboard", glass),
    }
    settings = {}
    for name, (description, inputs) in cases.items():
        board = name.startswith("Through glass/")
        scene = OPTICS / (name + ".usda")
        write(scene, scene_layer(description, inputs, board=board,
                                 white_dome=name.startswith("Coat/")))
        settings[scene.as_posix()] = {
            "camera": "/World/Camera", "disable_camera_light": True,
            "dome_light_visible": False, "background": [0, 0, 0], "ambient": 0,
            "material_shading": "lightrt-bsdf", "samples": 32, "path_trace_max_depth": 8,
            "raster_transparency": "weighted" if board else "sorted",
        }
    write("optics-test-set.json", json.dumps({
        "name": "OpenPBR visual optics controls", "scenes": list(settings),
        "scene_options": settings,
    }, indent=2) + "\n")


if __name__ == "__main__":
    main()
