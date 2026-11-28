#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Generate paired OpenPBR subsurface probes and the comparison manifest."""

import json
import math
from pathlib import Path

from generate_scenes import fmt, usda_header, write_rgb_png

HERE = Path(__file__).resolve().parent
SUITE = Path("test_assets/openpbr-subsurface")
PROBES = ("ThinDisc", "MediumDisc", "ThickDisc", "Wedge", "SteppedTablet")


def array(values):
    return "[" + ", ".join(map(fmt, values)) + "]"


def write(relative, source):
    path = HERE / relative
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text("\n".join(line.rstrip() for line in source.split("\n")), encoding="utf-8")


def mesh(name, points, faces, material=None):
    schema = ' (prepend apiSchemas = ["MaterialBindingAPI"])' if material else ""
    binding = f"rel material:binding = </World/{material}>" if material else ""
    return f'''
    def Mesh "{name}"{schema}
    {{
        {binding}
        uniform bool doubleSided = 1
        uniform token subdivisionScheme = "none"
        point3f[] points = {array(points)}
        int[] faceVertexCounts = {array(map(len, faces))}
        int[] faceVertexIndices = {array(i for face in faces for i in face)}
    }}
'''


def disc(depth):
    n = 48
    points = [(r * math.cos(i * math.tau / n), r * math.sin(i * math.tau / n), z)
              for r, z in ((0.336, 0), (0.36, -0.024),
                           (0.36, -depth + 0.024), (0.336, -depth))
              for i in range(n)]
    points += [(0, 0, 0), (0, 0, -depth)]
    faces = []
    for i in range(n):
        j = (i + 1) % n
        faces.extend(((4 * n, i, j), (4 * n + 1, 3 * n + j, 3 * n + i)))
        faces.extend((k * n + i, (k + 1) * n + i, (k + 1) * n + j, k * n + j)
                     for k in range(3))
    return points, faces


def extrude(profile, caps=None):
    """Sweep a counterclockwise X/Z cross section along Y."""
    n = len(profile)
    points = [(x, y, z) for y in (-0.34, 0.34) for x, z in profile]
    caps = caps or [tuple(range(n))]
    faces = list(caps) + [tuple(n + i for i in reversed(cap)) for cap in caps]
    faces.extend((i, n + i, n + (i + 1) % n, (i + 1) % n) for i in range(n))
    return points, faces


def chart():
    bodies = [disc(depth) for depth in (0.08, 0.18, 0.40)]
    bodies += [
        extrude([(-0.36, 0), (-0.36, -0.08), (0.36, -0.40), (0.36, 0)]),
        extrude([(-0.36, 0), (-0.36, -0.08), (0, -0.08), (0, -0.40),
                 (0.36, -0.40), (0.36, 0), (0, 0)],
                [(0, 1, 2, 6), (5, 6, 2, 3, 4)]),
    ]
    parts = [usda_header("Identical thickness specimens in each row"), 'def Xform "World"\n{\n']
    for row, y in (("Surface", 0.46), ("Subsurface", -0.46)):
        for i, (name, (points, faces)) in enumerate(zip(PROBES, bodies)):
            x = (i - 2) * 0.90
            parts.append(mesh(f"{row}_{name}", [(px + x, py + y, pz)
                                                for px, py, pz in points], faces, row))
    return "".join(parts) + "}\n"


def material(name, weight, radius, radius_scale):
    return f'''
    def Material "{name}"
    {{
        token outputs:surface.connect = </World/{name}/Shader.outputs:surface>
        token outputs:mtlx:surface.connect = </World/{name}/Shader.outputs:surface>
        def Shader "Shader"
        {{
            uniform token info:id = "ND_open_pbr_surface_surfaceshader"
            float inputs:base_weight = 1
            color3f inputs:base_color = (0.55, 0.55, 0.55)
            float inputs:base_metalness = 0
            float inputs:specular_weight = 0
            float inputs:specular_ior = 1
            float inputs:transmission_weight = 0
            float inputs:coat_weight = 0
            float inputs:fuzz_weight = 0
            float inputs:emission_luminance = 0
            float inputs:geometry_opacity = 1
            bool inputs:geometry_thin_walled = 0
            float inputs:subsurface_weight = {weight}
            color3f inputs:subsurface_color = (0.55, 0.55, 0.55)
            float inputs:subsurface_radius = {radius}
            color3f inputs:subsurface_radius_scale = {fmt(radius_scale)}
            float inputs:subsurface_scatter_anisotropy = 0
            token outputs:surface
        }}
    }}
'''


def stripe_blocker():
    # Parallel rays from the grazing key project the off-frame blinds down
    # the center of each row. The front faces are coplanar at z=0.
    z = 2.4
    offset = z * math.tan(math.radians(65))
    points = [(x + offset, y + dy, z) for y in (-0.46, 0.46)
              for x, dy in ((-2.3, -0.11), (2.3, -0.11), (2.3, 0.11), (-2.3, 0.11))]
    return mesh("StripeBlocker", points, [(0, 1, 2, 3), (4, 5, 6, 7)])


def backdrop():
    parts = []
    for parity, (name, color) in enumerate((("MatteLight", 0.22), ("MatteDark", 0.057))):
        points, faces = [], []
        for y in range(-5, 5):
            for x in range(-11, 11):
                if (x + y) % 2 != parity:
                    continue
                i = len(points)
                points.extend((0.24 * (x + u), 0.24 * (y + v), -0.68)
                              for u, v in ((0, 0), (1, 0), (1, 1), (0, 1)))
                faces.append((i, i + 1, i + 2, i + 3))
        parts.append(mesh(name + "Tiles", points, faces, name))
        parts.append(f'''
    def Material "{name}"
    {{
        token outputs:surface.connect = </World/{name}/Shader.outputs:surface>
        def Shader "Shader"
        {{
            uniform token info:id = "UsdPreviewSurface"
            color3f inputs:diffuseColor = {fmt((color, color, color))}
            float inputs:ior = 1
            token outputs:surface
        }}
    }}
''')
    return "".join(parts)


def scene(rig, radius=0.06, scale=(1, 1, 1), board=False):
    parts = [usda_header("OpenPBR subsurface thickness and lateral spread controls"), '''def Xform "World" (
    prepend references = @../_shared/chart.usda@
)
{
    def Camera "Camera"
    {
        token projection = "orthographic"
        float horizontalAperture = 49
        float verticalAperture = 21
        float2 clippingRange = (0.1, 30)
        double3 xformOp:translate = (0, 0, 5)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }
''', material("Surface", 0, radius, scale), material("Subsurface", 1, radius, scale)]
    if rig == "dome":
        parts.append('''
    def DomeLight "Dome"
    {
        float inputs:intensity = 0.7
        asset inputs:texture:file = @../_shared/neutral_dome.png@
        token inputs:texture:format = "latlong"
    }
''')
    else:
        angle, intensity = (155, 4) if rig == "rear" else (65, 3)
        parts.append(f'''
    def DistantLight "Key"
    {{
        float inputs:angle = 0.1
        bool inputs:normalize = 1
        float inputs:intensity = {intensity}
        float xformOp:rotateY = {angle}
        uniform token[] xformOpOrder = ["xformOp:rotateY"]
    }}
''')
    if rig == "stripe":
        parts.append(stripe_blocker())
    if board:
        parts.append(backdrop())
    return "".join(parts) + "}\n"


def main():
    write(SUITE / "_shared/chart.usda", chart())
    width, height = 128, 64
    rows = []
    for y in range(height):
        row = bytearray()
        for x in range(width):
            value = int(135 + 38 * math.sin(math.tau * x / width)
                        + 35 * math.cos(math.pi * y / height))
            row.extend((value, value, value))
        rows.append(bytes(row))
    write_rgb_png(HERE / SUITE / "_shared/neutral_dome.png",
                  width, height, rows)
    cases = {
        "01-Rear light/01-Thickness": ("rear", {}),
        "01-Rear light/02-RGB radius": ("rear", {"scale": (1.8, 1.0, 0.55)}),
        "02-Shadow stripe/01-Short radius": ("stripe", {"radius": 0.03}),
        "02-Shadow stripe/02-Long radius": ("stripe", {"radius": 0.11}),
        "03-Dome/01-Neutral environment": ("dome", {}),
        "03-Dome/02-Checkerboard background": ("dome", {"board": True}),
    }
    options = {}
    for label, (rig, kwargs) in cases.items():
        path = SUITE / (label + ".usda")
        write(path, scene(rig, **kwargs))
        options[path.as_posix()] = {
            "camera": "/World/Camera", "camera_aspect": 49 / 21, "background": [0, 0, 0], "ambient": 0,
            "disable_camera_light": True, "reference_camera_light": False,
            "dome_light_visible": False, "material_shading": "lightrt-bsdf",
            "cpu_subsurface_modes": ["surface", "random-walk"],
            "samples": 64, "subsurface_seed": 1,
        }
    write("subsurface-test-set.json", json.dumps({
        "name": "OpenPBR subsurface controls", "scenes": list(options),
        "scene_options": options,
    }, indent=2) + "\n")


if __name__ == "__main__":
    main()
