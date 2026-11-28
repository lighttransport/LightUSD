#!/usr/bin/env python3
"""Generate the OpenPBR white-furnace comparison scenes from matrix.json.

The suite renders one high-resolution shaded sphere under a uniform white
latlong dome. Every group changes a single OpenPBR input (or the dome
intensity) relative to its own baseline, so a response difference can be
attributed to that parameter.

Run without arguments to (re)write the committed fixtures:

    python3 tests/feat/openpbr-furnace/generate_scenes.py

Use --check to verify the committed scenes match matrix.json (CI drift gate).
"""

from __future__ import annotations

import argparse
import json
import math
import pathlib
import struct
import sys
import zlib

HERE = pathlib.Path(__file__).resolve().parent
SCENE_ROOT = pathlib.Path("test_assets") / "openpbr-furnace"
DOME_PIXEL_VALUE = 255  # uniform sRGB white: linear 1.0 in every renderer


def fail(message: str) -> None:
    print(f"error: {message}", file=sys.stderr)
    raise SystemExit(2)


def load_matrix(path: pathlib.Path) -> dict:
    try:
        matrix = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as error:
        fail(f"cannot read {path}: {error}")
    if not isinstance(matrix.get("groups"), list) or not matrix["groups"]:
        fail("matrix.json needs a non-empty groups array")
    return matrix


# ---------------------------------------------------------------------------
# Geometry / textures
# ---------------------------------------------------------------------------

def uv_sphere(segments: int, rings: int, radius: float, *, legacy_caps: bool = False):
    """Watertight-looking UV sphere with a duplicated seam and authored normals.

    Returns (points, faces, normals, uvs). Faces are wound outward.
    """
    if segments < 8 or rings < 4:
        fail("sphere segments/rings are too small")
    points = []
    normals = []
    uvs = []
    for j in range(1, rings):
        theta = math.pi * j / rings
        y = math.cos(theta)
        ring_radius = math.sin(theta)
        for i in range(segments + 1):
            phi = 2.0 * math.pi * i / segments
            direction = (ring_radius * math.cos(phi), y, ring_radius * math.sin(phi))
            normals.append(direction)
            points.append(tuple(radius * value for value in direction))
            uvs.append((i / segments, 1.0 - j / rings))
    south = len(points)
    points.append((0.0, -radius, 0.0))
    normals.append((0.0, -1.0, 0.0))
    uvs.append((0.5, 1.0))
    north = len(points)
    points.append((0.0, radius, 0.0))
    normals.append((0.0, 1.0, 0.0))
    uvs.append((0.5, 0.0))

    def ring(j: int) -> int:
        return j * (segments + 1)

    faces = []
    first_pole, last_pole = (south, north) if legacy_caps else (north, south)
    for i in range(segments):
        faces.append([first_pole, ring(0) + i, ring(0) + i + 1])
    for j in range(rings - 2):
        for i in range(segments):
            faces.append([ring(j) + i, ring(j + 1) + i,
                          ring(j + 1) + i + 1, ring(j) + i + 1])
    last = ring(rings - 2)
    for i in range(segments):
        faces.append([last + i, last_pole, last + i + 1])

    # USD/OpenGL winding is counter-clockwise when seen from outside. Fix any
    # face whose geometric normal points toward the sphere centre.
    oriented = []
    for face in faces:
        a, b, c = (points[face[0]], points[face[1]], points[face[2]])
        ux, uy, uz = (b[0] - a[0], b[1] - a[1], b[2] - a[2])
        vx, vy, vz = (c[0] - a[0], c[1] - a[1], c[2] - a[2])
        nx, ny, nz = (uy * vz - uz * vy, uz * vx - ux * vz, ux * vy - uy * vx)
        centroid = [sum(points[index][k] for index in face) / len(face)
                    for k in range(3)]
        if nx * centroid[0] + ny * centroid[1] + nz * centroid[2] < 0.0:
            face = list(reversed(face))
        oriented.append(face)
    return points, oriented, normals, uvs


def write_rgb_png(path: pathlib.Path, width: int, height: int,
                  rows: list[bytes]) -> None:
    """Write an 8-bit RGB PNG (one filter-0 byte followed by RGB rows)."""

    def chunk(kind: bytes, payload: bytes) -> bytes:
        return (struct.pack(">I", len(payload)) + kind + payload +
                struct.pack(">I", zlib.crc32(kind + payload) & 0xFFFFFFFF))

    raw = b"".join(b"\x00" + row for row in rows)
    header = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    path.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) +
                     chunk(b"IDAT", zlib.compress(raw, 9)) +
                     chunk(b"IEND", b""))


def write_png(path: pathlib.Path, width: int, height: int, value: int) -> None:
    """Write a uniform 8-bit RGB PNG without requiring Pillow."""
    write_rgb_png(path, width, height,
                  [bytes([value, value, value]) * width for _ in range(height)])


def srgb_byte(linear: float) -> int:
    v = max(0.0, min(1.0, linear))
    out = v * 12.92 if v <= 0.0031308 else 1.055 * v ** (1.0 / 2.4) - 0.055
    return int(round(out * 255.0))


def write_checker(path: pathlib.Path, cells: int, size: int,
                  colors: list[tuple[float, float, float]],
                  srgb: bool) -> None:
    """Alternating two-color checker; `colors` are scene-linear unless raw."""
    cell = max(1, size // cells)
    rows = []
    for y in range(size):
        row = bytearray()
        for x in range(size):
            color = colors[((x // cell) + (y // cell)) % 2]
            if srgb:
                row.extend(srgb_byte(channel) for channel in color)
            else:
                row.extend(int(round(max(0.0, min(1.0, channel)) * 255.0))
                           for channel in color)
        rows.append(bytes(row))
    write_rgb_png(path, size, size, rows)


def fmt(value) -> str:
    if isinstance(value, bool):
        return "1" if value else "0"
    if isinstance(value, (list, tuple)):
        return "(" + ", ".join(fmt(item) for item in value) + ")"
    if isinstance(value, float):
        if value == int(value):
            return str(int(value))
        return f"{value:.9g}"
    return str(value)


INPUT_TYPES = {
    "base_weight": "float",
    "base_color": "color3f",
    "base_diffuse_roughness": "float",
    "base_metalness": "float",
    "specular_weight": "float",
    "specular_color": "color3f",
    "specular_roughness": "float",
    "specular_ior": "float",
    "specular_roughness_anisotropy": "float",
    "transmission_weight": "float",
    "transmission_color": "color3f",
    "transmission_depth": "float",
    "transmission_scatter": "color3f",
    "transmission_scatter_anisotropy": "float",
    "transmission_dispersion_scale": "float",
    "subsurface_weight": "float",
    "subsurface_color": "color3f",
    "subsurface_radius": "float",
    "subsurface_radius_scale": "color3f",
    "subsurface_scatter_anisotropy": "float",
    "fuzz_weight": "float",
    "fuzz_color": "color3f",
    "fuzz_roughness": "float",
    "coat_weight": "float",
    "coat_color": "color3f",
    "coat_roughness": "float",
    "coat_roughness_anisotropy": "float",
    "coat_ior": "float",
    "coat_darkening": "float",
    "thin_film_weight": "float",
    "thin_film_thickness": "float",
    "thin_film_ior": "float",
    "emission_luminance": "float",
    "emission_color": "color3f",
    "geometry_opacity": "float",
    "geometry_thin_walled": "bool",
    "geometry_normal": "float3",
}

CROSS_CHECK_TYPES = {
    "ND_standard_surface_surfaceshader": {
        "base": "float", "base_color": "color3f", "diffuse_roughness": "float",
        "metalness": "float", "specular": "float", "specular_color": "color3f",
        "specular_roughness": "float", "specular_IOR": "float",
        "coat": "float", "coat_color": "color3f", "coat_roughness": "float",
        "coat_IOR": "float", "sheen": "float", "sheen_color": "color3f",
        "sheen_roughness": "float", "emission": "float",
        "emission_color": "color3f", "opacity": "color3f",
    },
    "UsdPreviewSurface": {
        "diffuseColor": "color3f", "roughness": "float", "metallic": "float",
        "ior": "float", "clearcoat": "float", "clearcoatRoughness": "float",
        "opacity": "float", "emissiveColor": "color3f",
    },
}


def usda_header(doc: str) -> str:
    return ("#usda 1.0\n"
            "(\n"
            '    defaultPrim = "World"\n'
            "    metersPerUnit = 1\n"
            '    upAxis = "Y"\n'
            f'    doc = "{doc}"\n'
            ")\n\n")


def scene_text(matrix: dict, node: str, inputs: dict, light: dict,
               doc: str, input_types: dict | None = None,
               graph: dict | None = None) -> str:
    camera = matrix["camera"]
    dome_texture = light.get("texture", matrix["dome"]["texture"])
    lines = [usda_header(doc)]
    lines.append('def Xform "World" (\n'
                 "    references = @../../_shared/sphere.usda@\n"
                 ")\n"
                 "{\n")
    # Hydra's material binding resolution requires MaterialBindingAPI on the
    # bound prim; LightUSD also accepts a bare relationship, but Storm does not.
    lines.append('    over "Sphere" (\n'
                 '        prepend apiSchemas = ["MaterialBindingAPI"]\n'
                 "    )\n"
                 "    {\n"
                 "        rel material:binding = </World/Material>\n"
                 "    }\n\n")
    lines.append('    def Camera "Camera"\n'
                 "    {\n"
                 f"        float2 clippingRange = {fmt(camera['clipping_range'])}\n"
                 f"        float focalLength = {fmt(camera['focal_length'])}\n"
                 f"        float horizontalAperture = {fmt(camera['horizontal_aperture'])}\n"
                 f"        float verticalAperture = {fmt(camera['vertical_aperture'])}\n"
                 "        float fStop = 0\n"
                 f"        double3 xformOp:translate = {fmt(camera['translate'])}\n"
                 '        uniform token[] xformOpOrder = ["xformOp:translate"]\n'
                 "    }\n\n")
    if light.get("mode", "dome") == "distant":
        rotate = light.get("rotate", [0.0, 0.0, 0.0])
        lines.append('    def DistantLight "Key"\n'
                     "    {\n"
                     f"        float inputs:intensity = {fmt(light['intensity'])}\n"
                     f"        float inputs:angle = {fmt(light.get('angle', 1.0))}\n"
                     f"        float3 xformOp:rotateXYZ = {fmt(rotate)}\n"
                     '        uniform token[] xformOpOrder = ["xformOp:rotateXYZ"]\n'
                     "    }\n\n")
    else:
        lines.append('    def DomeLight "Dome"\n'
                     "    {\n"
                     f"        float inputs:intensity = {fmt(light['intensity'])}\n"
                     f"        asset inputs:texture:file = @../../_shared/{dome_texture}@\n"
                     '        token inputs:texture:format = "latlong"\n'
                     "    }\n\n")
    lines.append('    def Material "Material" (\n'
                 '        prepend apiSchemas = ["MaterialXConfigAPI"]\n'
                 "    )\n"
                 "    {\n"
                 "        token outputs:surface.connect = </World/Material/Surface.outputs:surface>\n"
                 "        token outputs:mtlx:surface.connect = </World/Material/Surface.outputs:surface>\n\n"
                 '        def Shader "Surface"\n'
                 "        {\n"
                 f'            uniform token info:id = "{node}"\n')
    types = input_types if input_types is not None else INPUT_TYPES
    normalmap = bool(graph and graph.get("normalmap"))
    for name, value in inputs.items():
        if "texture" in light and name == "geometry_normal":
            continue
        if name not in types:
            fail(f"{node} input {name!r} has no declared type")
        if graph and name == graph["target"]:
            if normalmap:
                lines.append("            float3 inputs:geometry_normal.connect = "
                             "</World/Material/NormalGraph.outputs:normal_out>\n")
                lines.append("            float3 inputs:geometry_tangent.connect = "
                             "</World/Material/NormalGraph.outputs:tangent_out>\n")
            else:
                lines.append(f"            {types[name]} inputs:{name}.connect = "
                             "</World/Material/Image.outputs:out>\n")
            continue
        lines.append(f"            {types[name]} "
                     f"inputs:{name} = {fmt(value)}\n")
    lines.append("            token outputs:surface\n"
                 "        }\n")
    if graph:
        lines.append("\n")
        base = "/World/Material/NormalGraph" if normalmap else "/World/Material"
        ind = "            " if normalmap else "        "

        def node(name: str, body: list[str]) -> None:
            lines.append(f'{ind}def Shader "{name}"\n{ind}{{\n')
            for item in body:
                lines.append(f"{ind}    {item}\n")
            lines.append(f"{ind}}}\n")

        if normalmap:
            lines.append('        def NodeGraph "NormalGraph"\n'
                         "        {\n"
                         f"            float3 outputs:normal_out.connect = "
                         f"<{base}/NormalMap.outputs:out>\n"
                         f"            float3 outputs:tangent_out.connect = "
                         f"<{base}/TangentNormalize.outputs:out>\n")
        uv_scale = float(graph.get("uv_scale", 1.0))
        node("UV", ['uniform token info:id = "ND_texcoord_vector2"',
                    "int inputs:index = 0", "float2 outputs:out"])
        texcoord = "UV"
        if uv_scale != 1.0:
            node("Scale", ['uniform token info:id = "ND_multiply_vector2FA"',
                           f"float2 inputs:in1.connect = <{base}/UV.outputs:out>",
                           f"float inputs:in2 = {fmt(uv_scale)}",
                           "float2 outputs:out"])
            texcoord = "Scale"
        uv_offset = graph.get("uv_offset")
        if uv_offset and any(float(v) != 0.0 for v in uv_offset):
            node("Offset", ['uniform token info:id = "ND_add_vector2"',
                            f"float2 inputs:in1.connect = <{base}/{texcoord}.outputs:out>",
                            f"float2 inputs:in2 = {fmt(uv_offset)}",
                            "float2 outputs:out"])
            texcoord = "Offset"
        image_node = graph["node"]
        out_type = ("float" if image_node == "ND_image_float" else
                    "float3" if normalmap else "color3f")
        colorspace = graph.get(
            "colorspace",
            "raw" if out_type == "float" or normalmap else "srgb_texture")
        node("Image", [f'uniform token info:id = "{image_node}"',
                       f'token inputs:colorspace = "{colorspace}"',
                       f"asset inputs:file = @../../_shared/{graph['file']}@ (",
                       f'    colorSpace = "{colorspace}"',
                       ")",
                       f"float2 inputs:texcoord.connect = <{base}/{texcoord}.outputs:out>",
                       f"{out_type} outputs:out"])
        if normalmap:
            node("NormalMap", ['uniform token info:id = "ND_normalmap_float"',
                               f"float3 inputs:in.connect = <{base}/Image.outputs:out>",
                               "float inputs:scale = 1",
                               "float3 outputs:out"])
            node("Tangent", ['uniform token info:id = "ND_tangent_vector3"',
                             'string inputs:space = "world"',
                             "float3 outputs:out"])
            node("TangentNormalize",
                 ['uniform token info:id = "ND_normalize_vector3"',
                  f"float3 inputs:in.connect = <{base}/Tangent.outputs:out>",
                  "float3 outputs:out"])
            lines.append("        }\n")
    lines.append("    }\n"
                 "}\n")
    return "".join(lines)


def cross_scene_text(matrix: dict, node: str, inputs: dict) -> str:
    typed = CROSS_CHECK_TYPES[node]
    unknown = sorted(set(inputs) - set(typed))
    if unknown:
        fail(f"cross-check {node} has unknown input(s): {unknown}")
    return scene_text(matrix, node, inputs,
                      {"mode": "dome", "intensity": matrix["dome"]["intensity"]},
                      f"OpenPBR furnace cross-check: {node}", typed)


# ---------------------------------------------------------------------------
# Case expansion / validation
# ---------------------------------------------------------------------------

def scene_key(tier: str, group: str, case: str) -> str:
    return (SCENE_ROOT / tier / group / f"{case}.usda").as_posix()


def expand(matrix: dict):
    defaults = matrix["material"]["defaults"]
    unknown_defaults = sorted(set(defaults) - set(INPUT_TYPES))
    if unknown_defaults:
        fail(f"matrix defaults contain unknown inputs: {unknown_defaults}")
    tier_names = {"strict", "diagnostic"}
    scene_ids = set()
    cases = []
    for group in matrix["groups"]:
        group_id = group.get("id")
        tier = group.get("tier")
        if not group_id or not group_id.replace("_", "").isalnum():
            fail(f"invalid group id: {group_id!r}")
        if tier not in tier_names:
            fail(f"group {group_id}: tier must be strict or diagnostic")
        baseline = dict(defaults)
        baseline.update(group.get("baseline", {}))
        single = group.get("single", True)
        group_light = group.get("light", {})
        for case in group["cases"]:
            case_id = case.get("id")
            if not case_id or not case_id.replace("_", "").replace("p", "").isalnum():
                fail(f"group {group_id}: invalid case id {case_id!r}")
            changes = case.get("changes", {})
            unknown = sorted(set(changes) - set(INPUT_TYPES))
            if unknown:
                fail(f"group {group_id}/{case_id}: unknown inputs {unknown}")
            variations = len(changes) + (1 if case.get("graph") else 0)
            if single and case_id != "base" and variations != 1:
                fail(f"group {group_id}/{case_id}: expected exactly one change, "
                     f"got {sorted(changes)}")
            material = dict(baseline)
            material.update(changes)
            if group.get("lighting") == "distant":
                light = {"mode": "distant", **matrix["direct_light"]}
            else:
                light_intensity = float(group_light.get(
                    "intensity", matrix["dome"]["intensity"]))
                light = {"mode": "dome",
                         **({"texture": group_light["texture"]} if "texture" in group_light else {}),
                         "intensity": float(case.get("light", {}).get(
                             "intensity", light_intensity))}
            render = dict(matrix["render"])
            render.update(group.get("render", {}))
            render.update(case.get("render", {}))
            key = scene_key(tier, group_id, case_id)
            if key in scene_ids:
                fail(f"duplicate scene {key}")
            scene_ids.add(key)
            cases.append({
                "scene": key,
                "tier": tier,
                "group": group_id,
                "case": case_id,
                "node": matrix["material"]["node"],
                "inputs": material,
                "light": light,
                "render": render,
                "graph": case.get("graph"),
                "expect": case.get("expect"),
            })
    relative_ids = {f"{case['tier']}/{case['group']}/{case['case']}"
                    for case in cases}
    for case in cases:
        expect = case.get("expect")
        if not expect:
            continue
        relative = expect.get("relative_to")
        if relative and relative not in relative_ids:
            fail(f"{case['scene']}: relative_to {relative!r} is not a scene")
    for entry in matrix.get("cross_check", []):
        ident = entry["id"].replace("/", "_")
        node = entry["node"]
        if node not in CROSS_CHECK_TYPES:
            fail(f"cross-check {entry['id']}: unsupported node {node}")
        key = scene_key("diagnostic", "cross_check", ident)
        if key in scene_ids:
            fail(f"duplicate scene {key}")
        scene_ids.add(key)
        render = dict(matrix["render"])
        cases.append({
            "scene": key,
            "tier": "diagnostic",
            "group": "cross_check",
            "case": entry["id"],
            "node": node,
            "inputs": entry["inputs"],
            "light": {"mode": "dome",
                      "intensity": float(matrix["dome"]["intensity"])},
            "render": render,
            "expect": None,
        })
    return cases


def expected_files(matrix: dict, cases: list) -> dict[pathlib.Path, str]:
    files: dict[pathlib.Path, str] = {}
    sphere = matrix["sphere"]
    points, faces, normals, uvs = uv_sphere(
        int(sphere["segments"]), int(sphere["rings"]), float(sphere["radius"]),
        legacy_caps=True)
    mesh = ["#usda 1.0\n(\n"
            '    defaultPrim = "World"\n'
            "    metersPerUnit = 1\n"
            '    upAxis = "Y"\n'
            '    doc = "OpenPBR furnace shared sphere (generated by '
            'generate_scenes.py)"\n'
            ")\n\n"
            'def Xform "World"\n'
            "{\n"
            '    def Mesh "Sphere"\n'
            "    {\n"
            "        uniform bool doubleSided = 1\n"
            f"        int[] faceVertexCounts = [{', '.join(str(len(f)) for f in faces)}]\n"]
    indices = [str(index) for face in faces for index in face]
    mesh.append(f"        int[] faceVertexIndices = [{', '.join(indices)}]\n")
    mesh.append("        point3f[] points = ["
                + ", ".join(fmt(list(point)) for point in points) + "]\n")
    mesh.append('        normal3f[] normals = ['
                + ", ".join(fmt(list(normal)) for normal in normals)
                + '] (\n            interpolation = "vertex"\n        )\n')
    mesh.append('        texCoord2f[] primvars:st = ['
                + ", ".join(fmt(list(uv)) for uv in uvs)
                + '] (\n            interpolation = "vertex"\n        )\n')
    mesh.append("        uniform token subdivisionScheme = \"none\"\n")
    radius = float(sphere["radius"])
    mesh.append(f"        float3[] extent = [({-radius}, {-radius}, {-radius}), "
                f"({radius}, {radius}, {radius})]\n")
    mesh.append("    }\n}\n")
    files[SCENE_ROOT / "_shared" / "sphere.usda"] = "".join(mesh)

    for case in cases:
        if case["group"] == "cross_check":
            text = cross_scene_text(matrix, case["node"], case["inputs"])
        else:
            text = scene_text(matrix, case["node"], case["inputs"],
                              case["light"],
                              f"OpenPBR furnace {case['group']}/{case['case']}",
                              graph=case.get("graph"))
        files[pathlib.Path(case["scene"])] = text

    # test-set.json consumed by tools/render_compare/capture_usd_assets_test_set.py
    scenes = [case["scene"] for case in cases]
    options = {}
    for case in cases:
        options[case["scene"]] = {
            "camera": "/World/Camera",
            "disable_camera_light": True,
            **({"dome_light_visible": False}
               if case["light"]["mode"] == "dome" else
               {"distant_solid_angle": True}),
            "background": [0.0, 0.0, 0.0],
            "ambient": 0,
            "material_shading": "lightrt-bsdf",
            "samples": int(case["render"]["samples"]),
            "path_trace_max_depth": int(case["render"]["path_trace_max_depth"]),
        }
    test_set = {
        "name": matrix["name"],
        "scenes": scenes,
        "scene_options": options,
    }
    files[pathlib.Path("test-set.json")] = json.dumps(test_set, indent=2) + "\n"

    expectations = {
        "name": matrix["name"],
        "camera": matrix["camera"],
        "sphere": matrix["sphere"],
        "dome": matrix["dome"],
        "scenes": {
            case["scene"]: {
                "tier": case["tier"],
                "group": case["group"],
                "case": case["case"],
                "node": case["node"],
                "inputs": case["inputs"],
                "light": case["light"],
                "render": case["render"],
                "graph": case.get("graph"),
                "expect": case["expect"],
            }
            for case in cases
        },
    }
    files[pathlib.Path("expectations.json")] = json.dumps(expectations, indent=2) + "\n"
    return files


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--matrix", type=pathlib.Path, default=HERE / "matrix.json")
    parser.add_argument("--out", type=pathlib.Path, default=HERE,
                        help="suite root (default: this directory)")
    parser.add_argument("--check", action="store_true",
                        help="fail instead of writing when the fixtures differ")
    args = parser.parse_args()
    matrix = load_matrix(args.matrix)
    cases = expand(matrix)
    files = expected_files(matrix, cases)
    out = args.out.resolve()
    changed = []
    for relative, text in sorted(files.items()):
        target = out / relative
        if target.is_file() and target.read_text(encoding="utf-8") == text:
            continue
        changed.append(target)
        if not args.check:
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text(text, encoding="utf-8")
    # Remove generated scenes that are no longer in matrix.json.
    expected = {str(path) for path in files}
    stale = [path for path in (out / SCENE_ROOT).rglob("*.usda")
             if str(path.relative_to(out)) not in expected]
    for path in stale:
        changed.append(path)
        if not args.check:
            path.unlink()
    shared = out / SCENE_ROOT / "_shared"
    expected_textures = {matrix["dome"]["texture"], "checker_color.png",
                         "checker_rough.png", "env_transmission_pattern.png"}
    for path in shared.glob("*.png"):
        if path.name in expected_textures:
            continue
        changed.append(path)
        if not args.check:
            path.unlink()
    texture = shared / matrix["dome"]["texture"]
    if args.check:
        for name in sorted(expected_textures):
            if not (shared / name).is_file():
                changed.append(shared / name)
    else:
        texture.parent.mkdir(parents=True, exist_ok=True)
        write_png(texture, 512, 256, DOME_PIXEL_VALUE)
        write_checker(shared / "checker_color.png", 8, 128,
                      [(0.8, 0.15, 0.05), (0.05, 0.35, 0.8)], srgb=True)
        # Azimuthal bars show a measurable displacement through a thick sphere.
        bands = ((235, 55, 20), (40, 210, 65), (35, 65, 240), (230, 210, 45))
        row = b"".join(bytes(bands[(x // 8) % len(bands)]) for x in range(512))
        write_rgb_png(shared / "env_transmission_pattern.png", 512, 256, [row] * 256)
        write_checker(shared / "checker_rough.png", 8, 128,
                      [(0.0, 0.0, 0.0), (1.0, 1.0, 1.0)], srgb=False)
    if args.check and changed:
        print("generated fixtures are stale; run generate_scenes.py:", file=sys.stderr)
        for target in changed[:10]:
            print(f"  {target}", file=sys.stderr)
        if len(changed) > 10:
            print(f"  ... and {len(changed) - 10} more", file=sys.stderr)
        return 1
    if not args.check:
        print(f"wrote {len(files)} scene files and {texture.name} under {out}")
        print(f"cases: {len(cases)}")
    else:
        print(f"fixtures up to date: {len(cases)} cases")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
