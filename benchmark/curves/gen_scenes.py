#!/usr/bin/env python3
"""Curve scenes for bench.py: hair on a ball, and streamlines of a vortex flow.

  gen_scenes.py OUT_DIR [--hair 60000] [--segments 1000000] [--lusdcat PATH]

Writes hair.usda (cameras /Near, /Mid, /Far) and streamlines-<N>.usda (camera
/Cam). With --lusdcat the streamlines are also written as .usdc. numpy only.
"""
import argparse
import math
import os
import subprocess

import numpy as np


def rows(a, fmt):
    return ", ".join(("(" + fmt + ")") % tuple(r) for r in a.tolist())


def camera(name, dist, focal, height=0.0, clip=1e5):
    return f'''def Camera "{name}" {{
    float focalLength = {focal}
    float horizontalAperture = 24
    float verticalAperture = 24
    float2 clippingRange = (0.01, {clip})
    double3 xformOp:translate = (0, {height}, {dist})
    uniform token[] xformOpOrder = ["xformOp:translate"]
}}
'''


HEAD = '''#usda 1.0
(
    upAxis = "Y"
    metersPerUnit = 0.01
)
def DistantLight "Key" {
    float inputs:intensity = 2.5
    float3 xformOp:rotateXYZ = (-40, 35, 0)
    uniform token[] xformOpOrder = ["xformOp:rotateXYZ"]
}
'''


def curves(f, name, pts, count, width, colors, kind):
    """pts: (strands, count, 3); one colour per strand."""
    f.write(f'def BasisCurves "{name}" {{\n    uniform token type = "{kind}"\n')
    if kind == "cubic":
        f.write('    uniform token basis = "catmullRom"\n    uniform token wrap = "pinned"\n')
    f.write("    int[] curveVertexCounts = [" + ", ".join([str(count)] * len(pts)) + "]\n    point3f[] points = [")
    for i in range(0, len(pts), 20000):
        f.write((", " if i else "") + rows(pts[i:i + 20000].reshape(-1, 3), "%.5g,%.5g,%.5g"))
    f.write(f']\n    float[] widths = [{width}] (interpolation = "constant")\n')
    f.write("    color3f[] primvars:displayColor = [" + rows(colors, "%.3g,%.3g,%.3g") +
            '] (interpolation = "uniform")\n}\n')


def hair(path, n, rng):
    """Wavy strands of 70 um on a head of 10 cm radius, in clumps."""
    k = 12
    v = rng.normal(size=(n, 3))
    v[:, 1] = np.abs(v[:, 1])
    v /= np.linalg.norm(v, axis=1, keepdims=True)
    clump = rng.normal(size=(400, 3))
    clump /= np.linalg.norm(clump, axis=1, keepdims=True)
    own = np.argmax(v @ clump.T, axis=1)
    lean = clump[own] - v
    s = np.linspace(0, 1, k)[None, :, None]
    phase = rng.uniform(0, 6.283, 400)[own][:, None, None] + rng.uniform(-0.6, 0.6, (n, 1, 1))
    side = np.cross(v, [0.3, 0.2, 0.9])[:, None, :]
    length = rng.uniform(6, 9, (n, 1, 1))
    p = 10 * v[:, None, :] + length * s * (v[:, None, :] * (1 - 0.6 * s) + lean[:, None, :] * s)
    p = p + 0.35 * s * np.sin(phase + 14 * s) * side
    p[:, :, 1] -= (length * 0.8 * s * s)[:, :, 0]
    base = np.array([0.42, 0.25, 0.12])
    with open(path, "w") as f:
        f.write(HEAD + camera("Near", 32, 60) + camera("Mid", 110, 50) + camera("Far", 700, 50))
        f.write('def Sphere "Head" {\n    double radius = 9.95\n'
                '    color3f[] primvars:displayColor = [(0.7,0.5,0.4)]\n}\n')
        curves(f, "Hair", p.astype(np.float32), k, 0.007, base * rng.uniform(0.5, 1.6, (n, 1)), "cubic")


def streamlines(path, segments, rng):
    """Lines of an ABC flow in a box, coloured by speed where they start."""
    count = 256
    n = max(1, round(segments / (count - 1)))
    p = rng.uniform(0, 2 * math.pi, (n, 3)).astype(np.float32)

    def flow(q):
        x, y, z = q.T
        return np.stack([np.sin(z) + 0.7 * np.cos(y), 0.8 * np.sin(x) + np.cos(z),
                         0.7 * np.sin(y) + 0.8 * np.cos(x)], 1)
    speed = np.linalg.norm(flow(p), axis=1)
    out = np.empty((n, count, 3), np.float32)
    for i in range(count):
        out[:, i] = p
        h = 0.03
        p = p + h * flow(p + 0.5 * h * flow(p))
    out = (out - math.pi) * 3
    u = np.clip(speed / 2.4, 0, 1)[:, None]
    col = (1 - u) * np.array([0.1, 0.25, 0.8]) + u * np.array([0.9, 0.35, 0.1])
    with open(path, "w") as f:
        f.write(HEAD + camera("Cam", 60, 40, clip=1e4))
        curves(f, "Lines", out, count, 0.02, col, "linear")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("out")
    ap.add_argument("--hair", type=int, default=60000)
    ap.add_argument("--segments", type=int, nargs="*", default=[1000000])
    ap.add_argument("--lusdcat")
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    if a.hair:
        hair(os.path.join(a.out, "hair.usda"), a.hair, np.random.default_rng(1))
    for n in a.segments:
        path = os.path.join(a.out, f"streamlines-{n}.usda")
        streamlines(path, n, np.random.default_rng(2))
        if a.lusdcat:
            subprocess.run([a.lusdcat, path, "-o", path[:-1] + "c"], check=True)


if __name__ == "__main__":
    main()
