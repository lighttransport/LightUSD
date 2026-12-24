#!/usr/bin/env bash
# Transparent curves of lusdview --cuda --moving-curves: a ray passes the outside of
# a tube twice, whatever its segments do inside. Counts the surfaces of zigzags,
# tight coils, rough strands, tubes cut by --curve-clip and many tubes in a row, and
# compares with an exact count, by the brightness of glowing flat quads. The path
# tracer has to agree on the mean, and --curve-color-by has to keep the opacity.
# Skips (77) without a CUDA device. Also: `ctest -R lusdview-cuda-curve-transparency`.
set -uo pipefail
SKIP=77
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
LUSDVIEW="${LUSDVIEW:-$SCRIPT_DIR/../../../build/lusdview}"
[ -x "$LUSDVIEW" ] || { echo "SKIP: lusdview binary not found at $LUSDVIEW"; exit $SKIP; }
command -v python3 >/dev/null 2>&1 && python3 -c "import numpy" 2>/dev/null || { echo "SKIP: python3 with numpy is required"; exit $SKIP; }
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
fail() { echo "FAIL: $1"; [ -n "${2:-}" ] && tail -15 "$TMP/$2.log" 2>/dev/null; exit 1; }
render() {  # $1 = image, $2 = scene
  local image="$1" scene="$2"; shift 2
  env -u DISPLAY -u WAYLAND_DISPLAY timeout 120 "$LUSDVIEW" --headless --cuda --moving-curves --frames 2 --no-grid \
    --size 160x160 --camera /Cam --screenshot "$TMP/$image" "$TMP/$scene" "$@" > "$TMP/$image.log" 2>&1 && [ -s "$TMP/$image" ]
}

python3 - "$TMP" <<'PY' || fail "scenes"
import math, sys
import numpy as np
out, N = sys.argv[1], 160
rng = np.random.default_rng(3)
arc = lambda n: [(.88 * math.cos(a), .7 * math.sin(a), .2 * math.sin(2 * a)) for a in np.linspace(.2, 3.4, n)]
KINDS = {  # strands of (points, radii)
    "zigzag": [([(-.9 + .09 * i, .12 * (-1) ** i, 0) for i in range(21)], [.2] * 21)],
    "coil": [([(-.8 + .02 * i, .12 * math.cos(.9 * i), .12 * math.sin(.9 * i)) for i in range(81)], [.15] * 81)],
    "rough": [(np.cumsum(rng.normal(size=(60, 3)) * .05 + np.array([.03, 0, 0]), 0) - np.array([.9, 0, 0]), rng.uniform(.1, .2, 60))],
    "taper": [([(-1 + .1 * i, .3 * math.sin(.4 * i), 0) for i in range(21)], [.05 + .012 * i for i in range(21)])],
    "cut": [([(-1, -.3, 0), (-.4, .4, .1), (.2, -.4, 0), (.9, .4, -.1)], [.22] * 4)],
    "cutfine": [(arc(40), [.2] * 40)],
    "row": [([(-1, .03 * k, -.35 * k), (0, .1 - .03 * k, -.35 * k), (1, .02 * k, -.35 * k)], [.12] * 3) for k in range(12)],
}
CLIP = {"cut": (.6, 2.3), "cutfine": (7.4, 30.7)}

def crossing(o, d, a, ra, b, rb):  # where rays enter and leave two balls and the cone between them
    lo = np.full(len(d), np.inf)
    hi = -lo
    def add(t, ok):
        nonlocal lo, hi
        lo, hi = np.where(ok, np.minimum(lo, t), lo), np.where(ok, np.maximum(hi, t), hi)
    for c, r in ((a, ra), (b, rb)):
        B = d @ (o - c)
        h = B * B - ((o - c) @ (o - c) - r * r)
        s = np.sqrt(np.maximum(h, 0))
        add(-B - s, h >= 0)
        add(-B + s, h >= 0)
    ba, oa, rr = b - a, o - a, ra - rb
    m0 = ba @ ba
    d2 = m0 - rr * rr
    if d2 > 0:
        m1, m2, m3, m5 = ba @ oa, d @ ba, d @ oa, oa @ oa
        k2, k1 = d2 - m2 * m2, d2 * m3 - m1 * m2 + m2 * rr * ra
        k0 = d2 * m5 - m1 * m1 + 2 * m1 * rr * ra - m0 * ra * ra
        h = k1 * k1 - k0 * k2
        for g in (-1, 1):
            t = (-k1 + g * np.sqrt(np.maximum(h, 0))) / k2
            y = m1 - ra * rr + t * m2
            add(t, (h >= 0) & (y > 0) & (y < d2))
    return lo, hi

y, x = np.mgrid[0:N, 0:N]
D = np.stack([((x + .5) / N - .5) * .6, (.5 - (y + .5) / N) * .6, -np.ones((N, N))], -1).reshape(-1, 3)
D /= np.linalg.norm(D, axis=1)[:, None]
O = np.array([0, 0, 5.])

def scene(name, body, opacity):
    open("%s/%s.usda" % (out, name), "w").write('''#usda 1.0
def Material "M" {
  token outputs:surface.connect = </M/S.outputs:surface>
  def Shader "S" {
    uniform token info:id = "UsdPreviewSurface"
    color3f inputs:diffuseColor = (0, 0, 0)
    color3f inputs:emissiveColor = (0.5, 0.5, 0.5)
    color3f inputs:specularColor = (0, 0, 0)
    int inputs:useSpecularWorkflow = 1
    float inputs:roughness = 1
    float inputs:ior = 1
    float inputs:opacity = %g
    token outputs:surface
  }
}
def Camera "Cam" {
  float focalLength = 40
  float horizontalAperture = 24
  float verticalAperture = 24
  float2 clippingRange = (0.01, 100)
  double3 xformOp:translate = (0, 0, 5)
  uniform token[] xformOpOrder = ["xformOp:translate"]
}
''' % opacity + body)

for kind, strands in KINDS.items():
    count, unsure = np.zeros(N * N, int), np.zeros(N * N, bool)
    for p, r in strands:
        p, r, spans = np.array(p, float), np.array(r, float), []
        for j in range(len(p) - 1):
            u0, u1 = 0, 1
            if kind in CLIP:
                u0, u1 = max(CLIP[kind][0] - j, 0), min(CLIP[kind][1] - j, 1)
                if u0 >= u1: continue
            at = lambda u: (p[j] + u * (p[j + 1] - p[j]), r[j] + u * (r[j + 1] - r[j]))
            spans.append(crossing(O, D, *at(u0), *at(u1)))
        lo, hi = np.array([s[0] for s in spans]), np.array([s[1] for s in spans])
        order = np.argsort(lo, 0)
        end = np.full(N * N, -np.inf)
        for l, h in zip(np.take_along_axis(lo, order, 0), np.take_along_axis(hi, order, 0)):
            ok = np.isfinite(l)
            count += 2 * (ok & (l > end))
            unsure |= ok & ((h - l < .02) | (np.isfinite(end) & (abs(l - end) < 2e-3)))
            end = np.where(ok, np.maximum(end, h), end)
    np.save("%s/%s.npy" % (out, kind), np.where(unsure, -1, count).reshape(N, N))
    P = [q for p, _ in strands for q in p]
    scene(kind, '''def BasisCurves "C" (prepend apiSchemas = ["MaterialBindingAPI"]) {
  rel material:binding = </M>
  uniform token type = "linear"
  int[] curveVertexCounts = [%s]
  point3f[] points = [%s]
  float[] widths = [%s] (interpolation = "vertex")
  float[] primvars:s = [%s] (interpolation = "vertex")
}
''' % (", ".join(str(len(p)) for p, _ in strands), ", ".join("(%.7g, %.7g, %.7g)" % tuple(q) for q in P),
       ", ".join("%.7g" % (2 * v) for _, r in strands for v in r),
       ", ".join(str(i) for p, _ in strands for i in range(len(p)))), .05 if kind == "row" else .1)

def quads(name, n, opacity):
    scene(name, "".join('''def Mesh "Q%d" (prepend apiSchemas = ["MaterialBindingAPI"]) {
  rel material:binding = </M>
  int[] faceVertexCounts = [4]
  int[] faceVertexIndices = [0, 1, 2, 3]
  point3f[] points = [(-9, -9, %g), (9, -9, %g), (9, 9, %g), (-9, 9, %g)]
}
''' % ((k,) + (-.3 * k,) * 4) for k in range(n)), opacity)
quads("two", 2, .1)
quads("four", 4, .1)
quads("row2", 2, .05)
quads("row8", 8, .05)
quads("row24", 1, 1 - .95 ** 24)
# Strands crossing each other, coloured per point, by displayColor and by the material, under a light.
def bundle(name, seed, n, color):
    p, r = [], []
    for _ in range(n):
        a, b = rng.uniform(-1, 1, (2, 3))
        k = np.linspace(0, 1, 12)[:, None]
        p.append(a + (b - a) * k + .1 * np.sin(9 * k + rng.uniform(0, 6, 3)))
        r.append(np.full(12, rng.uniform(.02, .07)))
    P, R = np.concatenate(p), np.concatenate(r)
    return '''def BasisCurves "%s" (prepend apiSchemas = ["MaterialBindingAPI"]) {
  rel material:binding = </M>
  uniform token type = "linear"
  int[] curveVertexCounts = [%s]
  point3f[] points = [%s]
  float[] widths = [%s] (interpolation = "vertex")
  float[] primvars:s = [%s] (interpolation = "vertex")
%s}
''' % (name, ", ".join(["12"] * n), ", ".join("(%.5g, %.5g, %.5g)" % tuple(q) for q in P), ", ".join("%.5g" % (2 * v) for v in R), ", ".join(["1"] * n * 12), color(n * 12))
vertex = lambda n: "  color3f[] primvars:displayColor = [%s] (interpolation = \"vertex\")\n  float[] primvars:displayOpacity = [%s] (interpolation = \"vertex\")\n" % (
    ", ".join("(%.3f, %.3f, %.3f)" % tuple(c) for c in rng.uniform(0, 1, (n, 3))), ", ".join("%.3f" % v for v in rng.uniform(.3, 1, n)))
light = '''def DistantLight "L" {
  float inputs:intensity = 3
  float3 xformOp:rotateXYZ = (-40, 30, 0)
  uniform token[] xformOpOrder = ["xformOp:rotateXYZ"]
}
'''
curves = bundle("A", 1, 30, vertex) + bundle("B", 2, 30, lambda n: "  color3f[] primvars:displayColor = [(0.1, 0.8, 0.2)]\n") + bundle("C", 3, 20, lambda n: "") + light
scene("bundle", curves, .4)
# The same around and through meshes: a textured wall behind, a box among them, and with clear a pane in front.
import struct, zlib
chunk = lambda k, d: struct.pack(">I", len(d)) + k + d + struct.pack(">I", zlib.crc32(k + d))
rows = b"".join(b"\0" + b"".join(bytes((250, 40, 30) if (x + y) % 2 else (30, 60, 240)) for x in range(8)) for y in range(8))
open(out + "/checks.png", "wb").write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 8, 8, 8, 2, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))
surface = lambda name, inputs, more="": '''def Material "%s" {
  token outputs:surface.connect = </%s/S.outputs:surface>
  def Shader "S" {
    uniform token info:id = "UsdPreviewSurface"
%s    token outputs:surface
  }
%s}
''' % (name, name, inputs, more)
materials = surface("Checks", "    color3f inputs:diffuseColor.connect = </Checks/T.outputs:rgb>\n", '''  def Shader "T" {
    uniform token info:id = "UsdUVTexture"
    asset inputs:file = @./checks.png@
    float2 inputs:st.connect = </Checks/R.outputs:result>
    float3 outputs:rgb
  }
  def Shader "R" {
    uniform token info:id = "UsdPrimvarReader_float2"
    string inputs:varname = "st"
    float2 outputs:result
  }
''') + surface("Plain", "    color3f inputs:diffuseColor = (0.9, 0.5, 0.1)\n") + surface("Clear", "    color3f inputs:diffuseColor = (0.2, 0.7, 0.9)\n    float inputs:opacity = 0.3\n    float inputs:ior = 1\n")
quad = lambda name, material, points: '''def Mesh "%s" (prepend apiSchemas = ["MaterialBindingAPI"]) {
  rel material:binding = </%s>
  int[] faceVertexCounts = [4]
  int[] faceVertexIndices = [0, 1, 2, 3]
  point3f[] points = [%s]
  texCoord2f[] primvars:st = [(0, 0), (1, 0), (1, 1), (0, 1)] (interpolation = "vertex")
}
''' % (name, material, points)
meshes = materials + quad("Wall", "Checks", "(-1, -1, -0.6), (0.6, -1, -0.6), (0.6, 1, -0.6), (-1, 1, -0.6)") + quad("Slope", "Plain", "(-0.2, -0.7, 0.9), (0.9, -0.7, -0.9), (0.9, 0.3, -0.9), (-0.2, 0.3, 0.9)")
scene("meshes", curves + meshes, .4)
scene("wall", materials + quad("Pane", "Clear", "(-1, -1, 0.2), (1, -1, 0.2), (1, 1, 0.2), (-1, 1, 0.2)") + quad("Wall", "None", "(-1, -1, -0.6), (1, -1, -0.6), (1, 1, -0.6), (-1, 1, -0.6)").replace("  rel material:binding = </None>\n", "  color3f[] primvars:displayColor = [(1, 0.1, 0.1)]\n") + light, .4)
scene("pane", curves + meshes + quad("Pane", "Clear", "(-0.9, -0.9, 0.2), (0.9, -0.9, 0.2), (0.9, 0.9, 0.2), (-0.9, 0.9, 0.2)"), .4)
PY

render first.ppm two.usda --mode shaded || {
  grep -qE "CUDA ray tracing unavailable|no CUDA|CUDA .*not available" "$TMP/first.ppm.log" && { echo "SKIP: no CUDA device or runtime"; exit $SKIP; }
  fail "no image" first.ppm; }
for q in two four row2 row8 row24; do render $q.ppm $q.usda --mode shaded || fail "$q" $q.ppm; done
clip() { case "$1" in cut) echo 0.6,2.3;; cutfine) echo 7.4,30.7;; *) echo 0,1000;; esac; }
for hw in 0 1; do (
  export LUSDVIEW_CUDA_SWEPT_SPHERES=$hw
  for k in zigzag coil rough taper cut cutfine row; do
    render $k$hw.ppm $k.usda --curve-clip-by s --curve-clip "$(clip $k)" --mode shaded || exit 1
  done
  for k in zigzag coil rough; do render plain-$k$hw.ppm $k.usda --curve-clip-by s --mode shaded || exit 1; done
  for k in bundle meshes pane; do render $k$hw.ppm $k.usda --curve-clip-by s --mode shaded || exit 1; done ) &
  jobs[$hw]=$!
done
# Still curves are tubes of the curve tracer only with --curve-clip-by or --curve-color-by.
for hw in 0 1; do wait ${jobs[$hw]} || fail "an image, hardware=$hw"; done
grep -q "moving-curves: clip values" "$TMP/bundle0.ppm.log" || fail "the curves are not traced as curves" bundle0.ppm
if grep -q "shadow rays on hardware swept spheres" "$TMP/bundle1.ppm.log"; then
  for k in bundle meshes; do
    grep -q "through transparent curves on hardware" "$TMP/${k}1.ppm.log" || fail "the swept spheres do not trace the layers" ${k}1.ppm
  done
  grep -q "through transparent curves stay on CUDA: a transparent mesh" "$TMP/pane1.ppm.log" || fail "layers with a transparent mesh are for CUDA" pane1.ppm
fi
sed 's/(1, 0.1, 0.1)/(0.1, 0.1, 1)/' "$TMP/wall.usda" > "$TMP/wallblue.usda"
for k in wall wallblue; do render $k.ppm $k.usda --mode shaded || fail "$k" $k.ppm; done
for k in two zigzag cut; do
  render pt-$k.ppm $k.usda --curve-clip-by s --curve-clip "$(clip $k)" --path-trace --rt-samples 256 --pt-denoise off || fail "path traced $k" pt-$k.ppm
done
sed 's/float inputs:opacity = .*/float inputs:opacity = 1/' "$TMP/zigzag.usda" > "$TMP/solid.usda"
sed 's/^  uniform token type = "linear"/&\n  float[] primvars:displayOpacity = [0.1] (interpolation = "constant")/' "$TMP/solid.usda" > "$TMP/display.usda"
for k in zigzag solid display; do render value-$k.ppm $k.usda --curve-color-by s --mode shaded || fail "$k by value" value-$k.ppm; done

python3 - "$TMP" <<'PY'
import sys
import numpy as np
tmp, bad = sys.argv[1], []
image = lambda f: np.frombuffer(open("%s/%s.ppm" % (tmp, f), "rb").read()[-160 * 160 * 3:], np.uint8).reshape(160, 160, 3).astype(int)
level = lambda f: int(np.median(image(f)[..., 0]))
empty = image("zigzag0")[0, 0, 0]
for hw in "01":
    for kind in ("zigzag", "coil", "rough", "taper", "cut", "cutfine", "row"):
        want = {0: empty, 2: level("row2"), 8: level("row8"), 24: level("row24")} if kind == "row" else {0: empty, 2: level("two"), 4: level("four")}
        red, n = image(kind + hw)[..., 0], np.load("%s/%s.npy" % (tmp, kind))
        seen = sum(int((n == c).sum()) for c in want if c)
        wrong = sum(int((abs(red[n == c] - v) > 2).sum()) for c, v in want.items())
        if kind in ("zigzag", "coil", "rough"):  # and without a clip
            wrong = max(wrong, sum(int((abs(image("plain-" + kind + hw)[..., 0][n == c] - v) > 2).sum()) for c, v in want.items()))
        print("%s, hardware=%s: %d of %d pixels with another number of surfaces" % (kind, hw, wrong, seen))
        if seen < 500 or wrong > .006 * seen: bad.append(kind)
for k in ("bundle", "meshes", "pane"):
    a, b = image(k + "0"), image(k + "1")
    d, seen = abs(a - b).max(2), int((abs(a - a[0, 0]).max(2) > 4).sum())
    print("%s, coloured and lit: %d of %d pixels differ between CUDA and the hardware, by %d at most" % (k, (d > 4).sum(), seen, d.max()))
    if seen < 4000 or (d > 4).sum() > .01 * seen: bad.append(k)
if abs(image("meshes1") - image("bundle1")).max(2).mean() < 5: bad.append("no meshes")
# A red and a blue wall by displayColor alone, through a clear pane.
wall = image("wall")[80, 80] - image("wallblue")[80, 80]
print("displayColor through a pane, red minus blue wall: %s" % wall)
if wall[0] < 15 or wall[2] > -15: bad.append("displayColor behind")
def light(f, where):
    v = image(f)[..., 0][where] / 255
    return np.where(v <= .04045, v / 12.92, ((v + .055) / 1.055) ** 2.4).mean()
for kind in ("zigzag", "cut"):
    n = np.load("%s/%s.npy" % (tmp, kind)) == 2
    for _ in range(2):  # not at the edges of the tube
        n = n & np.roll(n, 1, 0) & np.roll(n, -1, 0) & np.roll(n, 1, 1) & np.roll(n, -1, 1)
    a, b = light("pt-" + kind, n), light("pt-two", n)
    print("path traced %s: %.4f, two quads %.4f" % (kind, a, b))
    if abs(a / b - 1) > .03: bad.append("path traced " + kind)
n = np.load(tmp + "/zigzag.npy") == 2
solid, clear, display = (image("value-" + k)[n] for k in ("solid", "zigzag", "display"))
print("by value: %.0f/255 from the empty image when solid, %.0f clear, %.0f with displayOpacity" % tuple(abs(i - image("zigzag0")[0, 0]).mean() for i in (solid, clear, display)))
if abs(clear - display).max() > 2 or abs(clear - image("zigzag0")[0, 0]).mean() > .5 * abs(solid - image("zigzag0")[0, 0]).mean(): bad.append("opacity with --curve-color-by")
if bad: raise SystemExit("FAIL: " + ", ".join(sorted(set(bad))))
print("PASS")
PY
