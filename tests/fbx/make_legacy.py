# SPDX-License-Identifier: Apache-2.0
"""Write the FBX 6.1 fixtures (no third-party code; Blender cannot export 6.x):

  python3 tests/fbx/make_legacy.py OUTDIR

  legacy61.fbx      ASCII FBX 6.1
  legacy61_bin.fbx  the same scene as binary FBX 6.1 (32-bit records)

Scene (Z-up, meters): a Null "group" rotated 90 degrees about Z with a mesh
child "tri" at (1, 2, 3) (two UV-less triangles, two materials by polygon),
a camera (FocalLength 35) and a point light (Intensity 200), a skinned
"strip" with one cluster bound to a LimbNode "bone", and a take (FBX 6.x
take animation is reported as unsupported).
"""
import struct
import sys


def name(cls, n, binary):
    return (n + "\x00\x01" + cls) if binary else (cls + "::" + n)


def scene(binary):
    def N(cls, n):
        return ("S", name(cls, n, binary))

    def P(pname, ptype, *values):
        props = [("S", pname), ("S", ptype), ("S", "")]
        for v in values:
            props.append(("D", float(v)) if isinstance(v, float) else
                         ("I", v) if isinstance(v, int) else ("S", v))
        return ("Property", props, [])

    ident = [1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0]
    objects = [
        ("Model", [N("Model", "group"), ("S", "Null")], [
            ("Version", [("I", 232)], []),
            ("Properties60", [], [
                P("Lcl Translation", "Lcl Translation", 0.0, 0.0, 0.0),
                P("Lcl Rotation", "Lcl Rotation", 0.0, 0.0, 90.0),
                P("Lcl Scaling", "Lcl Scaling", 1.0, 1.0, 1.0),
            ]),
        ]),
        ("Model", [N("Model", "tri"), ("S", "Mesh")], [
            ("Version", [("I", 232)], []),
            ("Properties60", [], [
                P("Lcl Translation", "Lcl Translation", 1.0, 2.0, 3.0),
            ]),
            ("Vertices", [("d", [0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 1.0, 1.0, 0.0])], []),
            ("PolygonVertexIndex", [("i", [0, 1, -3, 1, 3, -3])], []),
            ("LayerElementMaterial", [("I", 0)], [
                ("MappingInformationType", [("S", "ByPolygon")], []),
                ("ReferenceInformationType", [("S", "IndexToDirect")], []),
                ("Materials", [("i", [0, 1])], []),
            ]),
        ]),
        ("Model", [N("Model", "cam"), ("S", "Camera")], [
            ("Properties60", [], [
                P("Lcl Translation", "Lcl Translation", 0.0, -5.0, 0.0),
                P("FocalLength", "Number", 35.0),
            ]),
        ]),
        ("Model", [N("Model", "lamp"), ("S", "Light")], [
            ("Properties60", [], [
                P("Lcl Translation", "Lcl Translation", 0.0, 0.0, 4.0),
                P("LightType", "enum", 0),
                P("Intensity", "Number", 200.0),
            ]),
        ]),
        ("Model", [N("Model", "bone"), ("S", "LimbNode")], [
            ("Properties60", [], [
                P("Lcl Translation", "Lcl Translation", 0.0, 0.0, 1.0),
            ]),
        ]),
        ("Model", [N("Model", "strip"), ("S", "Mesh")], [
            ("Vertices", [("d", [0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 2.0])], []),
            ("PolygonVertexIndex", [("i", [0, 1, -3])], []),
        ]),
        ("Deformer", [N("Deformer", "Skin strip"), ("S", "Skin")], []),
        ("Deformer", [N("SubDeformer", "Cluster bone"), ("S", "Cluster")], [
            ("Indexes", [("i", [0, 1, 2])], []),
            ("Weights", [("d", [1.0, 1.0, 0.5])], []),
            ("Transform", [("d", ident[:12] + [0.0, 0.0, -1.0, 1.0])], []),
            ("TransformLink", [("d", ident[:12] + [0.0, 0.0, 1.0, 1.0])], []),
        ]),
        ("Material", [N("Material", "red"), ("S", "")], [
            ("ShadingModel", [("S", "lambert")], []),
            ("Properties60", [], [P("DiffuseColor", "ColorRGB", 0.8, 0.1, 0.1)]),
        ]),
        ("Material", [N("Material", "blue"), ("S", "")], [
            ("ShadingModel", [("S", "lambert")], []),
            ("Properties60", [], [P("DiffuseColor", "ColorRGB", 0.1, 0.1, 0.8)]),
        ]),
        ("GlobalSettings", [], [
            ("Version", [("I", 1000)], []),
            ("Properties60", [], [
                P("UpAxis", "int", 2), P("UpAxisSign", "int", 1),
                P("FrontAxis", "int", 1), P("FrontAxisSign", "int", -1),
                P("CoordAxis", "int", 0), P("CoordAxisSign", "int", 1),
                P("UnitScaleFactor", "double", 100.0),
            ]),
        ]),
    ]

    def C(a, b):
        return ("Connect", [("S", "OO"), a, b], [])

    root = N("Model", "Scene")
    conns = [
        C(N("Model", "group"), root), C(N("Model", "tri"), N("Model", "group")),
        C(N("Material", "red"), N("Model", "tri")), C(N("Material", "blue"), N("Model", "tri")),
        C(N("Model", "cam"), root), C(N("Model", "lamp"), root),
        C(N("Model", "bone"), root), C(N("Model", "strip"), root),
        C(N("Deformer", "Skin strip"), N("Model", "strip")),
        C(N("SubDeformer", "Cluster bone"), N("Deformer", "Skin strip")),
        C(N("Model", "bone"), N("SubDeformer", "Cluster bone")),
    ]
    return [
        ("FBXHeaderExtension", [], [
            ("FBXHeaderVersion", [("I", 1003)], []),
            ("FBXVersion", [("I", 6100)], []),
            ("Creator", [("S", "LightUSD make_legacy.py")], []),
        ]),
        ("Objects", [], objects),
        ("Connections", [], conns),
        ("Takes", [], [("Current", [("S", "Take 001")], []),
                       ("Take", [("S", "Take 001")], [("LocalTime", [("L", 0), ("L", 46186158000)], [])])]),
    ]


def ascii_value(p):
    t, v = p
    if t == "S":
        return '"' + v + '"'
    if t in ("d", "i"):
        return ",".join(repr(x) if isinstance(x, float) else str(x) for x in v)
    return repr(v) if isinstance(v, float) else str(v)


def write_ascii(nodes, depth=0):
    out = []
    for n, props, children in nodes:
        line = "\t" * depth + n + ": " + ", ".join(ascii_value(p) for p in props)
        if children or n in ("Properties60", "Objects", "Connections", "Takes", "FBXHeaderExtension"):
            out.append(line + " {")
            out += write_ascii(children, depth + 1)
            out.append("\t" * depth + "}")
        else:
            out.append(line)
    return out


def bin_prop(p):
    t, v = p
    if t == "S":
        b = v.encode("latin-1")
        return b"S" + struct.pack("<I", len(b)) + b
    if t == "I":
        return b"I" + struct.pack("<i", v)
    if t == "L":
        return b"L" + struct.pack("<q", v)
    if t == "D":
        return b"D" + struct.pack("<d", v)
    if t == "d":
        data = struct.pack("<%dd" % len(v), *v)
        return b"d" + struct.pack("<III", len(v), 0, len(data)) + data
    if t == "i":
        data = struct.pack("<%di" % len(v), *v)
        return b"i" + struct.pack("<III", len(v), 0, len(data)) + data
    raise ValueError(t)


def write_binary_nodes(nodes, offset):
    out = b""
    for n, props, children in nodes:
        plist = b"".join(bin_prop(p) for p in props)
        name_b = n.encode()
        head = 13 + len(name_b) + len(plist)
        body = b""
        if children:
            body = write_binary_nodes(children, offset + head)
            body += b"\x00" * 13
        end = offset + head + len(body)
        out += struct.pack("<III", end, len(props), len(plist)) + bytes([len(name_b)]) + name_b + plist + body
        offset = end
    return out


def main():
    out = sys.argv[1]
    text = ["; FBX 6.1.0 project file",
            "; Written by tests/fbx/make_legacy.py (LightUSD, Apache-2.0)",
            "; ----------------------------------------------------", ""]
    text += write_ascii(scene(False))
    with open(out + "/legacy61.fbx", "w") as f:
        f.write("\n".join(text) + "\n")
    header = b"Kaydara FBX Binary  \x00\x1a\x00" + struct.pack("<I", 6100)
    body = write_binary_nodes(scene(True), len(header))
    with open(out + "/legacy61_bin.fbx", "wb") as f:
        f.write(header + body + b"\x00" * 13)


main()
