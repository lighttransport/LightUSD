#!/usr/bin/env python3
"""-frames renders equal per-frame -timecode renders, byte for byte.

    check_frames_update.py LUSDRENDER OUTDIR

-frames brings the scene to each time by re-streaming only the meshes that change and rebuilding
only the BVH chunks holding them; anything that update does not handle rebuilds the whole frame.
Each scene below renders a sequence with -frames and every frame alone with -timecode, and the
images must be identical. -stats reports which path each frame took, so the test also checks that
the update ran where it should (and fell back where it must):

- skinned: a skinned two-joint tube (deforming) beside a static ground and xform-animated cubes
  (cube edges are where a refit BVH would pick a different triangle on a tie); also with
  -triangleChunk so the update rebuilds some chunks and keeps others.
- visibility: a mesh toggles visibility (the mesh list changes: full rebuild that frame).
- topology: a mesh's face count changes over time (triangle counts change: full rebuild).
- inherited-primvar: displayColor animated on a parent Xform (the mesh under it is re-streamed).
- material: an animated material input (materials are kept across frames, so never updated).
"""
import math
import re
import subprocess
import sys
from pathlib import Path

BASE = ["-camera", "/Cam", "-w", "96", "-height", "64", "-rtPreview", "-usdrecordLook",
        "-referenceCameraLight", "-threads", "4"]
FRAMES = "1:6"
TIMES = range(1, 7)

HEADER = """#usda 1.0
(
  upAxis = "Y"
  startTimeCode = 1
  endTimeCode = 6
)
def Camera "Cam"
{
  double3 xformOp:translate = (0, 1.5, 9)
  uniform token[] xformOpOrder = ["xformOp:translate"]
}
"""


def fmt(points):
    return "[" + ", ".join(f"({x:.4f}, {y:.4f}, {z:.4f})" for x, y, z in points) + "]"


def ground(n=12, size=10.0):
    pts, idx, cnt = [], [], []
    for j in range(n + 1):
        for i in range(n + 1):
            x, z = (i / n - 0.5) * size, (j / n - 0.5) * size
            pts.append((x, -1.0 + 0.2 * math.sin(x) * math.cos(z), z))
    for j in range(n):
        for i in range(n):
            a = j * (n + 1) + i
            idx += [a, a + 1, a + n + 2, a + n + 1]
            cnt.append(4)
    return f"""def Mesh "Ground"
{{
  point3f[] points = {fmt(pts)}
  int[] faceVertexCounts = {cnt}
  int[] faceVertexIndices = {idx}
  uniform token subdivisionScheme = "none"
}}
"""


def skinned_tube(rings=16, sides=12):
    pts, idx, cnt, ji, jw = [], [], [], [], []
    for j in range(rings + 1):
        y = j / rings * 3.0 - 1.0
        for i in range(sides):
            a = i / sides * 2 * math.pi
            pts.append((0.4 * math.cos(a), y, 0.4 * math.sin(a)))
            w = min(1.0, max(0.0, (y - 0.2) / 1.2))
            ji += [0, 1]
            jw += [round(1 - w, 4), round(w, 4)]
    for j in range(rings):
        for i in range(sides):
            a, b = j * sides + i, j * sides + (i + 1) % sides
            idx += [a, b, b + sides, a + sides]
            cnt.append(4)
    rot = []
    for f in TIMES:
        ang = 0.7 * math.sin(f / 6 * 2 * math.pi)
        rot.append(f"{f}: [(1, 0, 0, 0), ({math.cos(ang / 2):.5f}, 0, 0, {math.sin(ang / 2):.5f})]")
    return f"""def SkelRoot "Char"
{{
  def Skeleton "Skel"
  {{
    uniform token[] joints = ["root", "root/tip"]
    uniform matrix4d[] bindTransforms = [((1,0,0,0),(0,1,0,0),(0,0,1,0),(0,-1,0,1)), ((1,0,0,0),(0,1,0,0),(0,0,1,0),(0,0.5,0,1))]
    uniform matrix4d[] restTransforms = [((1,0,0,0),(0,1,0,0),(0,0,1,0),(0,-1,0,1)), ((1,0,0,0),(0,1,0,0),(0,0,1,0),(0,1.5,0,1))]
    rel skel:animationSource = </Char/Skel/Anim>
    def SkelAnimation "Anim"
    {{
      uniform token[] joints = ["root", "root/tip"]
      float3[] translations = [(0, -1, 0), (0, 1.5, 0)]
      half3[] scales = [(1, 1, 1), (1, 1, 1)]
      quatf[] rotations.timeSamples = {{{", ".join(rot)}}}
    }}
  }}
  def Mesh "Tube" (prepend apiSchemas = ["SkelBindingAPI"])
  {{
    point3f[] points = {fmt(pts)}
    int[] faceVertexCounts = {cnt}
    int[] faceVertexIndices = {idx}
    uniform token subdivisionScheme = "none"
    int[] primvars:skel:jointIndices = {ji} (interpolation = "vertex", elementSize = 2)
    float[] primvars:skel:jointWeights = {jw} (interpolation = "vertex", elementSize = 2)
    rel skel:skeleton = </Char/Skel>
    color3f[] primvars:displayColor = [(0.8, 0.5, 0.4)]
  }}
}}
"""


def moving_cubes(n=4):
    out = []
    for k in range(n):
        ts = ", ".join(f"{f}: ({-3 + k * 1.7 + 0.13 * f:.3f}, {0.5 * math.sin(f + k):.4f}, 1)" for f in TIMES)
        out.append(f"""def Xform "Box{k}"
{{
  double3 xformOp:translate.timeSamples = {{{ts}}}
  float3 xformOp:rotateXYZ = (20, {15 * k}, 0)
  uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:rotateXYZ"]
  def Cube "C" {{ double size = 0.7 }}
}}
""")
    return "".join(out)


def tri_mesh(name, verts_ts=None, counts_ts=None, extra=""):
    pts = "[(-1, -0.5, 0), (1, -0.5, 0), (1, 1, 0), (-1, 1, 0)]"
    body = f'  point3f[] points = {pts}\n'
    if counts_ts:
        body += f"  int[] faceVertexCounts.timeSamples = {counts_ts}\n"
        body += "  int[] faceVertexIndices.timeSamples = {1: [0, 1, 2, 3], 4: [0, 1, 2, 0, 2, 3]}\n"
    else:
        body += "  int[] faceVertexCounts = [4]\n  int[] faceVertexIndices = [0, 1, 2, 3]\n"
    return f"""def Mesh "{name}"
{{
{body}  uniform token subdivisionScheme = "none"
{extra}}}
"""


SCENES = {
    "skinned": (ground() + skinned_tube() + moving_cubes(), [], "updated"),
    "skinned-chunks": (ground() + skinned_tube() + moving_cubes(), ["-triangleChunk", "64"], "updated"),
    "visibility": (ground() + moving_cubes(2) + """def Xform "Blink"
{
  double3 xformOp:translate = (2, 0, 0)
  uniform token[] xformOpOrder = ["xformOp:translate"]
  token visibility.timeSamples = {1: "inherited", 3: "invisible", 5: "inherited"}
  def Sphere "S" { double radius = 0.6 }
}
def Sphere "Blink2"
{
  double radius = 0.4
  double3 xformOp:translate = (-2, 0.5, 0)
  uniform token[] xformOpOrder = ["xformOp:translate"]
  token visibility.timeSamples = {1: "invisible", 2: "inherited"}
}
""", [], "both"),
    "topology": (ground() + moving_cubes(2) + tri_mesh("Topo", counts_ts="{1: [4], 4: [3, 3]}"), [], "both"),
    "inherited-primvar": (ground() + moving_cubes(2) + """def Xform "Tint"
{
  color3f[] primvars:displayColor.timeSamples = {1: [(0.9, 0.2, 0.1)], 6: [(0.1, 0.3, 0.9)]}
  def Sphere "Ball" { double radius = 0.8 }
}
""", [], "updated-after-first"),
    "material": (ground() + moving_cubes(2) + """def Material "Mat"
{
  token outputs:surface.connect = </Mat/S.outputs:surface>
  def Shader "S"
  {
    uniform token info:id = "UsdPreviewSurface"
    color3f inputs:diffuseColor.timeSamples = {1: (0.9, 0.1, 0.1), 6: (0.1, 0.1, 0.9)}
    token outputs:surface
  }
}
def Sphere "Ball" (prepend apiSchemas = ["MaterialBindingAPI"])
{
  double radius = 0.8
  rel material:binding = </Mat>
}
""", [], "rebuilt"),
}


def run(cmd):
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=300)
    if r.returncode != 0:
        raise RuntimeError(f"{' '.join(map(str, cmd))}: exit {r.returncode}\n{r.stderr[-1500:]}")
    return r.stderr


def main():
    exe, out = sys.argv[1], Path(sys.argv[2]) / "frames-update"
    out.mkdir(parents=True, exist_ok=True)
    failures = []
    for name, (body, flags, expect) in SCENES.items():
        usda = out / f"{name}.usda"
        usda.write_text(HEADER + body)
        log = run([exe, str(usda), str(out / f"{name}.seq.####.png")] + BASE + flags +
                  ["-frames", FRAMES, "-stats"])
        paths = re.findall(r"^frame \S+: (updated|rebuilt)", log, re.M)
        bad = []
        for t in TIMES:
            single = out / f"{name}.t{t}.png"
            run([exe, str(usda), str(single)] + BASE + flags + ["-timecode", str(t)])
            if single.read_bytes() != (out / f"{name}.seq.{t:04d}.png").read_bytes():
                bad.append(t)
        kinds = set(paths)
        if expect == "updated-after-first":
            path_ok = paths[1:] and set(paths[1:]) == {"updated"}
        elif expect == "both":
            path_ok = kinds == {"updated", "rebuilt"}
        else:
            path_ok = kinds == {expect}
        ok = not bad and path_ok and len(paths) == len(TIMES)
        print(f"{name}: {'ok' if ok else 'FAIL'} (frames differing: {bad or 'none'}; "
              f"paths {' '.join(p[0] for p in paths)}, expected {expect})")
        if not ok:
            failures.append(name)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
