#!/usr/bin/env python3
"""usdrecord conventions in lusdrender, without an OpenUSD install.

    check_usdrecord_aovs.py LUSDRENDER OUTDIR

Covers what -usdrecordLook / -autoframe promise to match usdrecord on:
  * camera: no -camera -> a prim named main_cam (UsdUtilsGetPrimaryCameraName)
    is used; height = trunc(width / aspect), as UsdAppUtilsFrameRecorder;
  * depth AOV: -aovDepthMode eyeZ is planar eye depth, window is OpenGL window
    depth from the camera clipping range (1.0 on misses), the look's default;
  * eyeNormal AOV (Storm Neye): a quad facing the camera is (0, 0, 1);
  * purposes: the look renders default + proxy, never render;
  * materialId AOV: ids name the bound material (GeomSubsets included) and
    the .ids.json map resolves them; unbound prims share "<fallback>".
The live comparison against usdrecord is check_usdrecord_parity.py.
"""
import json
import math
import struct
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_lusdrender_smoke import read_png_rgba  # noqa: E402

NEAR, FAR = 0.5, 100.0
SCENE = f"""#usda 1.0
(
  upAxis = "Y"
)
def Camera "main_cam" {{
  matrix4d xformOp:transform = ( (1, 0, 0, 0), (0, 1, 0, 0), (0, 0, 1, 0), (0, 0, 6, 1) )
  uniform token[] xformOpOrder = ["xformOp:transform"]
  float horizontalAperture = 20.955
  float verticalAperture = 15.2908
  float focalLength = 35
  float2 clippingRange = ({NEAR}, {FAR})
}}
def Mesh "Front" {{
  point3f[] points = [(-3, -3, 0.5), (3, -3, 0.5), (3, 3, 0.5), (-3, 3, 0.5)]
  int[] faceVertexCounts = [4]
  int[] faceVertexIndices = [0, 1, 2, 3]
  uniform token subdivisionScheme = "none"
  color3f[] primvars:displayColor = [(0.5, 0.5, 0.5)]
}}
def Mesh "RenderOnly" {{
  uniform token purpose = "render"
  point3f[] points = [(-3, -3, 1), (3, -3, 1), (3, 3, 1), (-3, 3, 1)]
  int[] faceVertexCounts = [4]
  int[] faceVertexIndices = [0, 1, 2, 3]
  uniform token subdivisionScheme = "none"
  color3f[] primvars:displayColor = [(1, 0, 0)]
}}
"""


MATERIAL_SCENE = """#usda 1.0
(
  upAxis = "Y"
)
def Camera "main_cam" {
  matrix4d xformOp:transform = ( (1, 0, 0, 0), (0, 1, 0, 0), (0, 0, 1, 0), (0, 0, 6, 1) )
  uniform token[] xformOpOrder = ["xformOp:transform"]
  float horizontalAperture = 20.955
  float verticalAperture = 15.2908
  float focalLength = 35
}
def Scope "Looks" {
  def Material "A" {}
  def Material "B" {}
}
def Mesh "Left" (prepend apiSchemas = ["MaterialBindingAPI"]) {
  rel material:binding = </Looks/A>
  point3f[] points = [(-2, -1, 0), (-1, -1, 0), (0, -1, 0), (0, 1, 0), (-1, 1, 0), (-2, 1, 0)]
  int[] faceVertexCounts = [4, 4]
  int[] faceVertexIndices = [0, 1, 4, 5, 1, 2, 3, 4]
  uniform token subdivisionScheme = "none"
  def GeomSubset "Half" (prepend apiSchemas = ["MaterialBindingAPI"]) {
    uniform token elementType = "face"
    uniform token familyName = "materialBind"
    int[] indices = [1]
    rel material:binding = </Looks/B>
  }
}
def Mesh "Right" {
  point3f[] points = [(0.5, -1, 0), (2, -1, 0), (2, 1, 0), (0.5, 1, 0)]
  int[] faceVertexCounts = [4]
  int[] faceVertexIndices = [0, 1, 2, 3]
  uniform token subdivisionScheme = "none"
}
"""


def check_material_id(exe, outdir):
    usda = outdir / "usdrecord_aovs.materials.usda"
    usda.write_text(MATERIAL_SCENE)
    pfm = outdir / "usdrecord_aovs.materialId.pfm"
    render(exe, usda, pfm, "--aov", "materialId")
    names = {e["id"]: e["materialPath"] for e in
             json.loads(Path(str(pfm) + ".ids.json").read_text())["materials"]}
    pw, ph, px = read_pfm(pfm)
    # Columns through the A face, the B subset face and the unbound quad
    # (main_cam at z=6 spans about x in [-1.8, 1.8] at z=0).
    def at(x_world):
        x = int((x_world / 1.796 * 0.5 + 0.5) * pw)
        return names.get(int(px[(ph // 2 * pw + x) * 3]), "?")
    got = (at(-1.5), at(-0.5), at(1.2))
    if got != ("/Looks/A", "/Looks/B", "<fallback>"):
        raise RuntimeError(f"materialId at A / subset B / unbound: {got}")
    if int(px[0]) != 0:
        raise RuntimeError(f"materialId background is {px[0]}, expected 0")


def read_pfm(path):
    data = Path(path).read_bytes()
    lines = data.split(b"\n", 3)
    w, h = map(int, lines[1].split())
    floats = struct.unpack("<" + "f" * (w * h * 3), lines[3][: w * h * 12])
    return w, h, floats


def render(exe, usda, out, *flags):
    proc = subprocess.run([exe, str(usda), str(out), "-w", "128", "-usdrecordLook",
                           "-autoframe", *flags], capture_output=True, text=True)
    if proc.returncode != 0:
        raise RuntimeError(f"lusdrender {' '.join(flags)} failed:\n{proc.stderr}")


def main():
    exe, outdir = sys.argv[1], Path(sys.argv[2])
    outdir.mkdir(parents=True, exist_ok=True)
    usda = outdir / "usdrecord_aovs.usda"
    usda.write_text(SCENE)

    # Camera + purposes: main_cam frames the grey proxy-free default quad and
    # the red render-purpose quad stays hidden.
    png = outdir / "usdrecord_aovs.png"
    render(exe, usda, png)
    w, h, rgba = read_png_rgba(png)
    expect_h = int(128 / (20.955 / 15.2908))
    if (w, h) != (128, expect_h):
        raise RuntimeError(f"main_cam framing: got {w}x{h}, expected 128x{expect_h}")
    c = rgba[(h // 2 * w + w // 2) * 4:(h // 2 * w + w // 2) * 4 + 4]
    if not (abs(c[0] - c[1]) <= 2 and abs(c[1] - c[2]) <= 2 and c[3] == 255):
        raise RuntimeError(f"render-purpose prim visible or quad missing: centre {c}")

    # Depth: the facing quad sits at eye depth 5.5 everywhere.
    z_eye = 6.0 - 0.5
    window = FAR * (z_eye - NEAR) / ((FAR - NEAR) * z_eye)
    for mode, expect in (("eyeZ", z_eye), ("window", window)):
        pfm = outdir / f"usdrecord_aovs.depth.{mode}.pfm"
        render(exe, usda, pfm, "--aov", "depth", "-aovDepthMode", mode)
        pw, ph, px = read_pfm(pfm)
        for x, y in ((pw // 2, ph // 2), (pw // 8, ph // 2), (pw // 2, ph // 8)):
            v = px[(y * pw + x) * 3]
            if not math.isclose(v, expect, rel_tol=1e-4, abs_tol=1e-5):
                raise RuntimeError(f"depth {mode} at ({x},{y}): {v} != {expect}")
    pfm = outdir / "usdrecord_aovs.depth.default.pfm"
    render(exe, usda, pfm, "--aov", "depth")  # the look selects window depth
    pw, ph, px = read_pfm(pfm)
    if not math.isclose(px[(ph // 2 * pw + pw // 2) * 3], window, rel_tol=1e-4):
        raise RuntimeError("-usdrecordLook did not default the depth AOV to window depth")

    # Neye: the quad faces the camera.
    pfm = outdir / "usdrecord_aovs.neye.pfm"
    render(exe, usda, pfm, "--aov", "eyeNormal")
    pw, ph, px = read_pfm(pfm)
    n = px[(ph // 2 * pw + pw // 2) * 3:(ph // 2 * pw + pw // 2) * 3 + 3]
    if max(abs(n[0]), abs(n[1]), abs(n[2] - 1.0)) > 1e-4:
        raise RuntimeError(f"eyeNormal of a camera-facing quad: {n}")
    check_material_id(exe, outdir)
    print("usdrecord AOV conventions: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
