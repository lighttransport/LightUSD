#!/usr/bin/env bash
# -curveFilter: one filtered sample must be much nearer to a many-sample render
# than one plain sample, not darker or brighter, the same for every
# -memProfile, and right against a mesh and on a transparent background. CPU.
set -uo pipefail
SKIP=77
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
LUSDRENDER="${1:-${LUSDRENDER:-$REPO_ROOT/build/tools/lusdrender/lusdrender}}"
if [ ! -x "$LUSDRENDER" ]; then
  echo "SKIP: lusdrender binary not found at $LUSDRENDER"; exit "$SKIP"
fi
if ! command -v python3 >/dev/null 2>&1; then
  echo "SKIP: python3 is required"; exit "$SKIP"
fi
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
python3 - "$LUSDRENDER" "$TMP" <<'PY'
import math, random, struct, subprocess, sys, zlib
exe, tmp = sys.argv[1:]
W = 96

def png(path):
    b = open(path, "rb").read(); i, z = 8, b""
    while i < len(b):
        n, tag = struct.unpack(">I4s", b[i:i + 8]); d = b[i + 8:i + 8 + n]
        if tag == b"IHDR": w, h, _, kind = struct.unpack(">IIBB", d[:10])
        elif tag == b"IDAT": z += d
        i += 12 + n
    c = 4 if kind == 6 else 3; r = zlib.decompress(z); s = w * c; out = []; up = [0] * s
    for y in range(h):
        f = r[y * (s + 1)]; x = list(r[y * (s + 1) + 1:(y + 1) * (s + 1)])
        for k in range(s):
            a = x[k - c] if k >= c else 0; q = up[k - c] if k >= c else 0; u = up[k]
            pa, pb, pc = abs(u - q), abs(a - q), abs(a + u - 2 * q)
            x[k] = (x[k] + (0, a, u, (a + u) // 2,
                            a if pa <= pb and pa <= pc else u if pb <= pc else q)[f]) & 255
        out += x; up = x
    lin = [v / 255 / 12.92 if v <= 10 else ((v / 255 + 0.055) / 1.055) ** 2.4 for v in range(256)]
    return [v / 255 if c == 4 and k % 4 == 3 else lin[v] for k, v in enumerate(out)], c

random.seed(3)
pts, cols = [], []
for k in range(500):
    x, y, z = random.uniform(-1.1, 1.1), -1.2, random.uniform(-0.6, 0.6)
    a, b = random.uniform(-0.3, 0.3), random.uniform(0, 6)
    pts += ["(%.4f,%.4f,%.4f)" % (x + a * i / 9 + 0.08 * math.sin(b + i), y + 2.2 * i / 9, z) for i in range(10)]
    cols.append("(%.2f,%.2f,%.2f)" % (random.uniform(.2, .9), random.uniform(.2, .6), .2))
open(tmp + "/s.usda", "w").write('''#usda 1.0
def Camera "Cam" {
    float focalLength = 40
    float horizontalAperture = 24
    float verticalAperture = 24
    float2 clippingRange = (0.01, 100)
    double3 xformOp:translate = (0, 0, 5)
    uniform token[] xformOpOrder = ["xformOp:translate"]
}
def DistantLight "L" {
    float inputs:intensity = 2.5
    float3 xformOp:rotateXYZ = (-40, 35, 0)
    uniform token[] xformOpOrder = ["xformOp:rotateXYZ"]
}
def Mesh "Card" {
    int[] faceVertexCounts = [4]
    int[] faceVertexIndices = [0, 1, 2, 3]
    point3f[] points = [(-0.5,-0.5,0.1), (0.5,-0.5,0.1), (0.5,0.5,0.1), (-0.5,0.5,0.1)]
    color3f[] primvars:displayColor = [(0.1,0.3,0.8)]
}
def BasisCurves "H" {
    uniform token type = "cubic"
    uniform token basis = "catmullRom"
    uniform token wrap = "pinned"
    int[] curveVertexCounts = [%s]
    point3f[] points = [%s]
    float[] widths = [0.006] (interpolation = "constant")
    color3f[] primvars:displayColor = [%s] (interpolation = "uniform")
}
''' % (", ".join(["10"] * 500), ", ".join(pts), ", ".join(cols)))

def render(name, *args):
    out = f"{tmp}/{name}.png"
    p = subprocess.run([exe, tmp + "/s.usda", out, "-rtPreview", "-camera", "Cam", "-width", str(W),
                        "-height", str(W), "-threads", "4", *args], capture_output=True, text=True)
    if p.returncode: sys.exit(f"{name}: exit {p.returncode}\n{p.stderr[-2000:]}")
    return png(out)

bad = 0
def check(ok, text):
    global bad
    print(("ok    " if ok else "FAIL  ") + text); bad += not ok
def rms(a, b): return math.sqrt(sum((x - y) ** 2 for x, y in zip(a, b)) / len(a))
def mean(a, b): return sum(x - y for x, y in zip(a, b)) / len(a)

for label, extra in (("opaque", []), ("transparent", ["-transparentBackground"])):
    ref, c = render("ref", "-samples", "256", *extra)
    plain, _ = render("plain", "-samples", "1", *extra)
    one, _ = render("one", "-samples", "1", "-curveFilter", *extra)
    many, _ = render("many", "-samples", "64", "-curveFilter", *extra)
    e = [rms(i, ref) for i in (plain, one, many)]
    check(e[1] < 0.4 * e[0], f"{label}: 1 filtered sample {e[1]:.4f}, 1 plain {e[0]:.4f}")
    check(e[2] < 0.6 * e[1], f"{label}: 64 filtered samples {e[2]:.4f}")
    check(abs(mean(one, ref)) < 0.006, f"{label}: mean {mean(one, ref):+.4f}")
    if extra: check(rms(one[3::4], ref[3::4]) < 0.4 * rms(plain[3::4], ref[3::4]), f"{label}: alpha")
one, _ = render("one", "-samples", "1", "-curveFilter")
for p in ("speed", "balanced"):
    x, _ = render(p, "-samples", "1", "-curveFilter", "-memProfile", p)
    check(rms(x, one) < 0.004, f"-memProfile {p}: {rms(x, one):.5f} from compact")
sys.exit(bad != 0)
PY
