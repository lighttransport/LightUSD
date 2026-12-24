#!/usr/bin/env python3
"""CPU: native instances show the same sides of a mesh as plain meshes do.

check_instanced_back_faces.py LUSDRENDER OUTDIR

One row of emissive cards as plain meshes, one as native instances. The camera looks through the
back of a single-sided card, also when a transform mirrors it; a card with a back material shows
that; and of two single-sided cards in one plane, the one that faces the camera shows.
"""
import os
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from check_lusdrender_smoke import read_png_rgba  # noqa: E402

FRONT, BACK = "[0, 1, 2, 3]", "[3, 2, 1, 0]"
RED, GREEN, NONE = (1, 0, 0), (0, 1, 0), (0, 0, 0)
# winding, scale in x, doubleSided, back material, what the camera sees
CARDS = [
    (FRONT, 1, 0, 0, RED), (FRONT, 1, 1, 0, RED), (BACK, 1, 0, 0, NONE), (BACK, 1, 1, 0, RED),
    (FRONT, -1, 0, 0, RED), (BACK, -1, 0, 0, NONE),
    (FRONT, 1, 0, 1, RED), (BACK, 1, 0, 1, GREEN), (FRONT, -1, 0, 1, RED), (BACK, -1, 0, 1, GREEN),
    ("pair", 1, 0, 0, RED), ("pair", -1, 0, 0, RED),
]
N = len(CARDS)


def mesh(name, winding, sides, back, material="red"):
    behind = "\n  rel material:binding:back = </W/green>" if back else ""
    return f"""
 def Mesh "{name}" ( prepend apiSchemas = ["MaterialBindingAPI"] ) {{
  uniform bool doubleSided = {sides}
  uniform token subdivisionScheme = "none"
  int[] faceVertexCounts = [4]
  int[] faceVertexIndices = {winding}
  point3f[] points = [(-0.4, -0.4, 0), (0.4, -0.4, 0), (0.4, 0.4, 0), (-0.4, 0.4, 0)]
  rel material:binding = </W/{material}>{behind} }}"""


def body(card):
    winding, _, sides, back, _ = card
    if winding == "pair":  # the green one faces away
        return mesh("away", BACK, 0, 0, "green") + mesh("towards", FRONT, 0, 0)
    return mesh("card", winding, sides, back)


def place(k, y):
    return f"""
  double3 xformOp:translate = ({k - (N - 1) / 2}, {y}, -20)
  double3 xformOp:scale = ({CARDS[k][1]}, 1, 1)
  uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:scale"]"""


def material(name, colour):
    return f"""
 def Material "{name}" {{ token outputs:surface.connect = </W/{name}/S.outputs:surface>
  def Shader "S" {{ uniform token info:id = "UsdPreviewSurface"
   color3f inputs:diffuseColor = (0, 0, 0)
   color3f inputs:emissiveColor = {colour}
   token outputs:surface }} }}"""


def main():
    binary, out = os.path.abspath(sys.argv[1]), Path(sys.argv[2]).resolve()
    out.mkdir(parents=True, exist_ok=True)
    head = f"""#usda 1.0
( defaultPrim = "W"
  upAxis = "Y" )
def Xform "W" {{
 def Camera "cam" {{ float focalLength = 50
  float horizontalAperture = {(N + 1) * 2.5}
  float verticalAperture = {(N + 1) * 2.5}
  float2 clippingRange = (0.1, 1000) }}""" + material("red", RED) + material("green", GREEN)
    plain = "".join(f'\n def Xform "M{k}" {{{place(k, 0)}{body(c)} }}' for k, c in enumerate(CARDS))
    shared = "".join(f'\n class Xform "P{k}" {{{body(c)} }}'
                     + "".join(f'\n def Xform "I{k}_{y}" ( instanceable = true'
                               f'\n  prepend references = </W/P{k}> ) {{{place(k, y)} }}' for y in (0, 2))
                     for k, c in enumerate(CARDS))  # twice: a single use is drawn as a plain mesh
    bad = 0
    for name, scene in (("plain", plain), ("instanced", shared)):
        usd, png = out / f"{name}.usda", out / f"{name}.png"
        usd.write_text(head + scene + "\n}\n")
        png.unlink(missing_ok=True)
        size = (N + 1) * 12
        run = subprocess.run([binary, str(usd), str(png), "-camera", "/W/cam", "-w", str(size), "-height", str(size)],
                             capture_output=True, text=True, errors="replace")
        if run.returncode or not png.exists():
            sys.exit(f"{name}: no image\n{run.stderr[-600:]}")
        w, h, pixels = read_png_rgba(png)
        for k, card in enumerate(CARDS):
            at = (h // 2 * w + int((k + 1) / (N + 1) * w)) * 4
            seen = tuple(int(v > 100) for v in pixels[at:at + 3])
            bad += seen != card[4]
            if seen != card[4]:
                print(f"FAIL {name} card {k} {card[:4]}: saw {seen}, want {card[4]}")
    print("FAILED" if bad else "plain and instanced cards show the right sides")
    sys.exit(bad != 0)


if __name__ == "__main__":
    main()
