#!/usr/bin/env python3
"""Native instances show the same sides of a mesh as plain meshes do.

check_instanced_back_faces.py LUSDRENDER OUTDIR [vulkan]

On the CPU, or in the Vulkan modes that shade on the host (exit code 77 without such a device).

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
MODES = {"cpu": []}
VULKAN = {
    "compute": ["-vk"], "compute chunks": ["-vk", "-gpuTriangleChunk", "4"],
    "preview": ["-vkr"], "path tracer": ["-vkr", "--path-trace"],
    "chunks": ["-vkr", "-gpuTriangleChunk", "4"], "fallback": ["-vkr", "-forceVkrFallback"],
    "instanced": ["-vkInstanced"], "wide": ["-vkInstanced", "-forceWide"],
    "split prototypes": ["-vkInstanced", "-instChunkTris", "1"], "stream": ["-vkInstancedStream"],
}


def mesh(name, winding, sides, back, material="red"):
    behind = "\n  rel material:binding:back = </W/green>" if back else ""
    return f"""
 def Mesh "{name}" ( prepend apiSchemas = ["MaterialBindingAPI"] ) {{
  uniform bool doubleSided = {sides}
  uniform token subdivisionScheme = "none"
  int[] faceVertexCounts = [4]
  int[] faceVertexIndices = {winding}
  color3f[] primvars:displayColor = [{RED if material == "red" else GREEN}]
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


def scenes(projection="perspective"):
    """The cards as plain meshes and as native instances: name, text of the stage."""
    plain = "".join(f'\n def Xform "M{k}" {{{place(k, 0)}{body(c)} }}' for k, c in enumerate(CARDS))
    shared = "".join(f'\n class Xform "P{k}" {{{body(c)} }}'
                     + "".join(f'\n def Xform "I{k}_{y}" ( instanceable = true'
                               f'\n  prepend references = </W/P{k}> ) {{{place(k, y)} }}' for y in (0, 2))
                     for k, c in enumerate(CARDS))  # twice: a single use is drawn as a plain mesh
    # The same view: USD apertures of an orthographic camera are tenths of a scene unit.
    aperture = (N + 1) * (2.5 if projection == "perspective" else 10)
    head = f"""#usda 1.0
( defaultPrim = "W"
  upAxis = "Y" )
def Xform "W" {{
 def Camera "cam" {{ token projection = "{projection}"
  float focalLength = 50
  float horizontalAperture = {aperture}
  float verticalAperture = {aperture}
  float2 clippingRange = (0.1, 1000) }}""" + material("red", RED) + material("green", GREEN)
    return [(name, head + body + "\n}\n") for name, body in (("plain", plain), ("instanced", shared))]


def shown(png):
    """Which colour each card shows."""
    w, h, pixels = read_png_rgba(png)
    for k in range(N):
        at = (h // 2 * w + int((k + 1) / (N + 1) * w)) * 4
        # Lit with a colour of its own: the background and the shading are grey at most.
        red, green = pixels[at], pixels[at + 1]
        yield RED if red > green + 40 else GREEN if green > red + 40 else NONE


def main():
    binary, out = os.path.abspath(sys.argv[1]), Path(sys.argv[2]).resolve()
    out.mkdir(parents=True, exist_ok=True)
    vulkan = sys.argv[3:] == ["vulkan"]
    bad = 0
    for projection in ("perspective", "orthographic"):
        for name, scene in scenes(projection):
            usd = out / f"{name}-{projection}.usda"
            usd.write_text(scene)
            for mode, flags in (VULKAN if vulkan else MODES).items():
                label = f"{mode}, {name}, {projection}"
                png = out / f"{name}-{projection}-{mode.replace(' ', '-')}.png"
                png.unlink(missing_ok=True)
                size = (N + 1) * 12
                run = subprocess.run([binary, str(usd), str(png), "-camera", "/W/cam", "-w", str(size),
                                      "-height", str(size)] + flags,
                                     capture_output=True, text=True, errors="replace")
                if run.returncode or not png.exists():
                    if vulkan and ("Vulkan engine" in run.stderr or "not built" in run.stderr
                                   or "needs ray query" in run.stderr):
                        print("SKIP: no Vulkan device with ray query")
                        sys.exit(77)
                    sys.exit(f"{label}: no image\n{run.stderr[-600:]}")
                for k, (card, seen) in enumerate(zip(CARDS, shown(png))):
                    if seen != card[4]:
                        bad += 1
                        print(f"FAIL {label}: card {k} {card[:4]} shows {seen}, not {card[4]}")
    print("FAILED" if bad else "plain and instanced cards show the right sides")
    sys.exit(bad != 0)


if __name__ == "__main__":
    main()
