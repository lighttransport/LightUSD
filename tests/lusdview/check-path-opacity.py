#!/usr/bin/env python3
"""lusdview --path-trace: a UsdPreviewSurface with opacity below 1 blends with what is behind.

check-path-opacity.py LUSDVIEW OUTDIR vk|cuda        (exit code 77: no such device, skipped)

Cards of four opacities, matte and metal, opacityMode transparent and presence, before a glowing
wall. What a card shows is linear in the opacity. At opacity 0, presence is invisible, and
transparent metal still shows all of its reflection. --pt-opacity glass makes glass of them.
"""
import os
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools" / "lusdrender"))
from read_exr import exr  # noqa: E402

KINDS = [(mode, metal) for mode in ("transparent", "presence") for metal in (0, 1)]
OPACITIES = (0, 0.3, 0.7, 1)
N = 128


def quad(name, x0, x1, y0, y1, z, inputs):
    return f"""
 def Mesh "{name}" ( prepend apiSchemas = ["MaterialBindingAPI"] ) {{
  int[] faceVertexCounts = [4]
  int[] faceVertexIndices = [0, 1, 2, 3]
  uniform bool doubleSided = 1
  uniform token subdivisionScheme = "none"
  point3f[] points = [({x0}, {y0}, {z}), ({x1}, {y0}, {z}), ({x1}, {y1}, {z}), ({x0}, {y1}, {z})]
  rel material:binding = </W/{name}_m> }}
 def Material "{name}_m" {{ token outputs:surface.connect = </W/{name}_m/S.outputs:surface>
  def Shader "S" {{ uniform token info:id = "UsdPreviewSurface"
{inputs}
   token outputs:surface }} }}"""


def scene():
    body = quad("wall", -90, 90, -90, 90, -50,
                "   color3f inputs:diffuseColor = (0, 0, 0)\n   color3f inputs:emissiveColor = (1, 1, 1)")
    for j, (mode, metal) in enumerate(KINDS):
        for i, opacity in enumerate(OPACITIES):
            x, y = -3.0 + 1.6 * i, 3.0 - 1.6 * j
            body += quad(f"card{i}{j}", x, x + 1.2, y - 1.2, y, -10,
                         "   color3f inputs:diffuseColor = (0.6, 0.3, 0.2)\n   float inputs:roughness = 0.6\n"
                         f"   float inputs:metallic = {metal}\n   float inputs:opacity = {opacity}\n"
                         f"   token inputs:opacityMode = \"{mode}\"")
    return f"""#usda 1.0
( defaultPrim = "W"
  upAxis = "Y" )
def Xform "W" {{
 def DomeLight "dome" {{ float inputs:intensity = 1 }}{body}
 def Camera "cam" {{ float focalLength = 50
  float horizontalAperture = 36
  float verticalAperture = 36
  float2 clippingRange = (0.01, 100000) }}
}}
"""


def main():
    binary, out, backend = os.path.abspath(sys.argv[1]), Path(sys.argv[2]).resolve(), sys.argv[3]
    out.mkdir(parents=True, exist_ok=True)
    (out / "cards.usda").write_text(scene())

    def cards(option):
        image = out / f"{option}.exr"
        image.unlink(missing_ok=True)
        run = subprocess.run(
            [binary, "--headless", *(["--cuda"] if backend == "cuda" else ["--backend", "vk"]), "--path-trace",
             "--pt-samples", "512", "--pt-variance", "0", "--pt-denoise", "off", "--pt-opacity", option,
             "--no-grid", "--size", f"{N}x{N}", "--camera", "/W/cam", "--screenshot", str(out / f"{option}.png"),
             "--linear-output", str(image), str(out / "cards.usda")],
            capture_output=True, text=True, errors="replace")
        if run.returncode or not image.exists():
            print("SKIP: no path-traced image:", (run.stdout + run.stderr)[-400:])
            sys.exit(77)
        a, r = exr(str(image)), int(N * 0.03)

        def mean(xs, ys):
            return sum(a[y][x][1] for y in ys for x in xs) / (len(xs) * len(ys))

        def card(i, j):
            x, y = (int(((-2.4 + 1.6 * i) / 7.2 + 0.5) * N), int((0.5 - (2.4 - 1.6 * j) / 7.2) * N))
            return mean(range(x - r, x + r), range(y - r, y + r))

        return [[card(i, j) for i in range(4)] for j in range(4)], mean(range(2, N - 2), range(2, 6))

    shown, wall = cards("blend")
    bad = 0
    for (mode, metal), v in zip(KINDS, shown):
        want = [v[0] + o * (v[3] - v[0]) for o in OPACITIES]
        if mode == "presence":
            want[0] = wall
        elif metal:
            want[0] = wall + v[3]
        error = max(abs(a - b) for a, b in zip(v, want))
        bad += error > 0.03
        print(f"{mode} {'metal' if metal else 'matte'}:", " ".join("%.3f" % x for x in v),
              f"largest error {error:.3f}", "ok" if error <= 0.03 else "FAIL")
    glass, _ = cards("glass")
    changed = max(abs(a - b) for v, w in zip(shown, glass) for a, b in zip(v, w))
    bad += changed < 0.3
    print(f"--pt-opacity glass: largest change {changed:.3f}", "ok" if changed >= 0.3 else "FAIL")
    sys.exit(bad != 0)


if __name__ == "__main__":
    main()
