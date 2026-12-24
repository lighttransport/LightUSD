#!/usr/bin/env bash
# lusdview --moving-curves (CUDA): animated Points and BasisCurves, traced over a
# tree rebuilt on the GPU for each pose.
#  1. A pose between two time samples must match a mesh of the same balls and
#     tubes (normals view).
#     An invisible prim must not show.
#  2. Two shutter samples, the second of which only updates the curves, must
#     average to the two poses rendered on their own.
#     Once on time samples; once between them, with atoms, strands and a carrier
#     that needs the curve conversion (a strand of one point, widths per strand).
#  3. The primary ray programs must give the image of the preview program alone
#     (LUSDVIEW_CUDA_PRIMARY=0): with a mesh, without one, over shutter samples.
#     Curves whose material cuts holes must not use them.
#     Plain scenes shade in a lean build of the preview program, textured ones not.
#  4. Hardware swept spheres, where the GPU has them, change next to nothing.
# Skips (77) without a CUDA device. Also: `ctest -R lusdview-cuda-moving-curves`.
set -uo pipefail
SKIP=77
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
LUSDVIEW="${LUSDVIEW:-$SCRIPT_DIR/../../../build/lusdview}"
[ -x "$LUSDVIEW" ] || { echo "SKIP: lusdview binary not found at $LUSDVIEW"; exit $SKIP; }
command -v python3 >/dev/null 2>&1 || { echo "SKIP: python3 is required"; exit $SKIP; }
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
echo '{}' > "$TMP/config.json"

python3 - "$TMP" <<'PY'
import math, sys
out = sys.argv[1]

def balls(t):  # center, radius
    return [((-1.2 + 0.4 * i + 0.1 * t * (i % 3 - 1), 0.75 + 0.12 * t * (-1) ** i, 0.1 * (i % 2)),
             0.09 + 0.012 * i) for i in range(7)]

def strands(t):  # linear strands, a tapered one last
    s = [[(-1.3 + 0.3 * j, -0.2 - 0.35 * k + 0.2 * math.sin(j + 0.8 * t + k), 0.15 * math.cos(j + k)) for j in range(9 - k)]
         for k in range(3)]
    return s

RADII = [[0.05] * 9, [0.03] * 8, [0.02 + 0.01 * j for j in range(7)]]

def lerp(a, b, u):
    return tuple(x + (y - x) * u for x, y in zip(a, b))

def pose(t):  # what USD interpolates between whole time codes
    k, u = int(math.floor(t)), t - math.floor(t)
    return ([(lerp(a[0], b[0], u), a[1]) for a, b in zip(balls(k), balls(k + 1))],
            [[lerp(p, q, u) for p, q in zip(a, b)] for a, b in zip(strands(k), strands(k + 1))])

def vec(ps):
    return "[%s]" % ", ".join("(%.7g, %.7g, %.7g)" % tuple(p) for p in ps)

def head(shutter):
    return '''#usda 1.0
(
    upAxis = "Y"
    startTimeCode = 0
    endTimeCode = 6
)
def Camera "Cam"
{
    float focalLength = 35
    float horizontalAperture = 36
    float verticalAperture = 36
    float2 clippingRange = (0.01, 100)
    double shutter:open = %g
    double shutter:close = %g
    double3 xformOp:translate = (0, 0, 3.4)
    uniform token[] xformOpOrder = ["xformOp:translate"]
}
def Mesh "Back"  # one triangle: camera rays can slip through a seam
{
    uniform token subdivisionScheme = "none"
    int[] faceVertexCounts = [3]
    int[] faceVertexIndices = [0, 1, 2]
    point3f[] points = [(-9, -3, -1), (9, -3, -1), (0, 9, -1)]
    color3f[] primvars:displayColor = [(0.2, 0.3, 0.6)]
}
''' % shutter

def animated(shutter):
    samples = lambda f: "{ %s }" % ", ".join("%d: %s" % (t, vec(f(t))) for t in range(7))
    s = head(shutter)
    s += '''def Points "Balls"
{
    point3f[] points.timeSamples = %s
    float[] widths = [%s] (interpolation = "vertex")
    color3f[] primvars:displayColor = [(0.8, 0.2, 0.1)]
}
def BasisCurves "Strands"
{
    uniform token type = "linear"
    int[] curveVertexCounts = [9, 8, 7]
    point3f[] points.timeSamples = %s
    float[] widths = [%s] (interpolation = "vertex")
    color3f[] primvars:displayColor = [(0.1, 0.7, 0.2)]
}
''' % (samples(lambda t: [b[0] for b in balls(t)]), ", ".join("%.7g" % (2 * b[1]) for b in balls(0)),
       samples(lambda t: [p for s in strands(t) for p in s]),
       ", ".join("%.7g" % (2 * r) for s in RADII for r in s))
    s += '''def Xform "Hidden"
{
    token visibility = "invisible"
    def Points "Balls"
    {
        point3f[] points.timeSamples = { 0: [(0, 0, 1)], 6: [(0, 0.1, 1)] }
        float[] widths = [1] (interpolation = "constant")
    }
}
'''
    return s

def mesh(t):
    pts, nrm, idx = [], [], []
    def grid(rows, n):  # rows of rings
        base = len(pts)
        for row in rows:
            for p, d in row:
                pts.append(p); nrm.append(d)
        for i in range(len(rows) - 1):
            for k in range(n):
                a, b = base + i * n, base + (i + 1) * n
                idx.extend((a + k, a + (k + 1) % n, b + (k + 1) % n, b + k))
    def ball(c, r, n=48, m=24):
        grid([[(tuple(c[a] + r * d[a] for a in range(3)), d) for d in
               [(math.sin(th) * math.cos(ph), math.cos(th), math.sin(th) * math.sin(ph))
                for ph in [2 * math.pi * k / n for k in range(n)]]]
              for th in [math.pi * i / m for i in range(m + 1)]], n)
    def tube(p, r, q, s, n=48):  # touches both balls
        d = [q[a] - p[a] for a in range(3)]
        l = math.sqrt(sum(x * x for x in d)); d = [x / l for x in d]
        ref = (0, 1, 0) if abs(d[1]) < 0.9 else (1, 0, 0)
        e = [d[1] * ref[2] - d[2] * ref[1], d[2] * ref[0] - d[0] * ref[2], d[0] * ref[1] - d[1] * ref[0]]
        el = math.sqrt(sum(x * x for x in e)); e = [x / el for x in e]
        f = [d[1] * e[2] - d[2] * e[1], d[2] * e[0] - d[0] * e[2], d[0] * e[1] - d[1] * e[0]]
        sn = (r - s) / l; cs = math.sqrt(1 - sn * sn)
        ring = [tuple(cs * (math.cos(a) * e[x] + math.sin(a) * f[x]) + sn * d[x] for x in range(3))
                for a in [2 * math.pi * k / n for k in range(n)]]
        grid([[(tuple(c[x] + w * v[x] for x in range(3)), v) for v in ring] for c, w in ((p, r), (q, s))], n)
    bs, ss = pose(t)
    for c, r in bs: ball(c, r)
    for s, rad in zip(ss, RADII):
        for p, r in zip(s, rad): ball(p, r)
        for j in range(len(s) - 1): tube(s[j], rad[j], s[j + 1], rad[j + 1])
    return head((0, 0)) + '''def Mesh "Reference"
{
    uniform bool doubleSided = 1
    uniform token subdivisionScheme = "none"
    int[] faceVertexCounts = [%s]
    int[] faceVertexIndices = [%s]
    point3f[] points = %s
    normal3f[] normals = %s (interpolation = "vertex")
}
''' % (", ".join(["4"] * (len(idx) // 4)), ", ".join(map(str, idx)), vec(pts), vec(nrm))

open(out + "/still.usda", "w").write(animated((0, 0)))
open(out + "/blur.usda", "w").write(animated((0, 4)))
def odd(shutter):
    s = animated(shutter)
    poses = ["%d: %s" % (t, vec([(-1.3, 0.35, 0.3 + 0.02 * t), (0.1 * t - 0.3, 0.3, 0.3), (0.2, 0.3 + 0.05 * t, 0.4),
                                 (0.5, 0.35, 0.3), (1.3, 0.35 - 0.08 * t, 0.3)])) for t in range(7)]
    return s + '''def BasisCurves "Odd"
{
    uniform token type = "linear"
    int[] curveVertexCounts = [2, 1, 2]
    point3f[] points.timeSamples = { %s }
    float[] widths.timeSamples = { %s } (interpolation = "uniform")
    color3f[] primvars:displayColor = [(0.9, 0.8, 0.1)]
}
''' % (", ".join(poses), ", ".join("%d: [%g, 0.1, %g]" % (t, 0.06 + 0.01 * t, 0.14 - 0.01 * t) for t in range(7)))
open(out + "/odd.usda", "w").write(odd((0, 0)))
open(out + "/oddblur.usda", "w").write(odd((0, 3)))
only = animated((0, 0))
back = only.index('def Mesh "Back"')
open(out + "/only.usda", "w").write(only[:back] + only[only.index('def Points "Balls"', back):])
# The strands are cut away; the balls keep the default material.
open(out + "/cut.usda", "w").write(animated((0, 0)).replace(
    'def BasisCurves "Strands"\n{',
    '''def Material "Cut"
{
    token outputs:surface.connect = </Cut/S.outputs:surface>
    def Shader "S"
    {
        uniform token info:id = "UsdPreviewSurface"
        float inputs:opacity = 0.2
        float inputs:opacityThreshold = 0.5
        token outputs:surface
    }
}
def BasisCurves "Strands" (
    prepend apiSchemas = ["MaterialBindingAPI"]
)
{
    rel material:binding = </Cut>'''))
open(out + "/mesh.usda", "w").write(mesh(2.5))
# Shadows: of curves on the mesh and each other, and of a mesh on the curves.
LIGHTS = '''def DistantLight "Sun"
{
    float inputs:intensity = 2
    bool inputs:shadow:enable = 1
    double3 xformOp:rotateXYZ = (-50, 25, 0)
    uniform token[] xformOpOrder = ["xformOp:rotateXYZ"]
}
def SphereLight "Bulb"
{
    float inputs:radius = 0.05
    float inputs:intensity = 300
    bool inputs:shadow:enable = 1
    double3 xformOp:translate = (-1.5, 1, 2)
    uniform token[] xformOpOrder = ["xformOp:translate"]
}
def Mesh "Blocker"
{
    uniform token subdivisionScheme = "none"
    int[] faceVertexCounts = [3]
    int[] faceVertexIndices = [0, 1, 2]
    point3f[] points = [(-0.6, 0.7, 0.9), (0.3, 0.7, 0.9), (-0.2, 0.9, 0.2)]
}
'''
# Balls seen through a pane.
open(out + "/glass.usda", "w").write(animated((0, 0)) + '''def Material "Glass"
{
    token outputs:surface.connect = </Glass/S.outputs:surface>
    def Shader "S"
    {
        uniform token info:id = "UsdPreviewSurface"
        float inputs:opacity = 0.3
        token outputs:surface
    }
}
def Mesh "Pane" (
    prepend apiSchemas = ["MaterialBindingAPI"]
)
{
    uniform token subdivisionScheme = "none"
    int[] faceVertexCounts = [3]
    int[] faceVertexIndices = [0, 1, 2]
    point3f[] points = [(-0.8, -0.9, 1), (0.9, -0.9, 1), (0, 1.1, 1)]
    rel material:binding = </Glass>
}
''')
# A textured triangle: the lean programs know no textures.
import struct, zlib
def chunk(k, d): return struct.pack(">I", len(d)) + k + d + struct.pack(">I", zlib.crc32(k + d))
open(out + "/tex.png", "wb").write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 2, 2, 8, 2, 0, 0, 0)) +
    chunk(b"IDAT", zlib.compress(b"\0\xff\0\0\0\0\xff\0\0\0\xff\xff\xff\0")) + chunk(b"IEND", b""))
open(out + "/textured.usda", "w").write(animated((0, 0)) + '''def Material "Tex"
{
    token outputs:surface.connect = </Tex/S.outputs:surface>
    def Shader "S"
    {
        uniform token info:id = "UsdPreviewSurface"
        color3f inputs:diffuseColor.connect = </Tex/T.outputs:rgb>
        token outputs:surface
    }
    def Shader "T"
    {
        uniform token info:id = "UsdUVTexture"
        asset inputs:file = @./tex.png@
        float2 inputs:st = (0.25, 0.75)
        float3 outputs:rgb
    }
}
def Mesh "Card" (
    prepend apiSchemas = ["MaterialBindingAPI"]
)
{
    uniform token subdivisionScheme = "none"
    int[] faceVertexCounts = [3]
    int[] faceVertexIndices = [0, 1, 2]
    point3f[] points = [(-0.8, -0.9, 1), (0.9, -0.9, 1), (0, 1.1, 1)]
    texCoord2f[] primvars:st = [(0, 0), (1, 0), (0.5, 1)] (interpolation = "vertex")
    rel material:binding = </Tex>
}
''')
open(out + "/lit.usda", "w").write(animated((0, 0)) + LIGHTS)
open(out + "/litonly.usda", "w").write(only[:back] + LIGHTS[:LIGHTS.index("def Mesh")] +
                                      only[only.index('def Points "Balls"', back):])
PY

render() {  # $1 = image, $2 = asset, rest = lusdview flags
  local image="$1" asset="$2"; shift 2
  timeout --kill-after=5s "${LUSDVIEW_RENDER_TIMEOUT:-240s}" env -u DISPLAY -u WAYLAND_DISPLAY \
    "$LUSDVIEW" --config "$TMP/config.json" --headless --cuda --frames 2 --size 320x320 --no-grid \
    --camera /Cam --moving-curves "$@" --screenshot "$TMP/$image" "$TMP/$asset" > "$TMP/$image.log" 2>&1
}
fail() { grep -vE "^\s*$" "$TMP/$2.log" | tail -15; echo "FAIL: $1"; exit 1; }

render still.ppm still.usda --time 2.5 --mode normals
grep -q "CUDA RT wrote" "$TMP/still.ppm.log" || {
  ! grep -qi "compile failed" "$TMP/still.ppm.log" && grep -qE "CUDA ray tracing unavailable" "$TMP/still.ppm.log" && { echo "SKIP: no CUDA device or runtime"; exit $SKIP; }
  fail "no image" still.ppm; }
grep -q "CUDA --moving-curves: 28 segments" "$TMP/still.ppm.log" || fail "the carriers are not in the moving tree" still.ppm
render mesh.ppm mesh.usda --mode normals || fail "mesh reference" mesh.ppm
render blur.ppm blur.usda --time 1 --pt-motion-segments 2 --mode normals || fail "blur" blur.ppm
render at2.ppm still.usda --time 2 --mode normals || fail "pose at 2" at2.ppm
render at4.ppm still.usda --time 4 --mode normals || fail "pose at 4" at4.ppm
render oddblur.ppm oddblur.usda --time 1 --pt-motion-segments 2 --mode normals || fail "blur between samples" oddblur.ppm
render odd2.ppm odd.usda --time 1.75 --mode normals || fail "pose at 1.75" odd2.ppm
render odd4.ppm odd.usda --time 3.25 --mode normals || fail "pose at 3.25" odd4.ppm
for b in blur oddblur; do
  grep -q "new scene build" "$TMP/$b.ppm.log" && fail "the second pose was not an update" $b.ppm
done

same() {  # $1 = name, rest = asset and flags: with and without the primary programs
  local name="$1"; shift
  LUSDVIEW_CUDA_SWEPT_SPHERES=0 render "$name-new.ppm" "$@" || fail "$name" "$name-new.ppm"
  LUSDVIEW_CUDA_PRIMARY=0 render "$name-old.ppm" "$@" || fail "$name, preview program" "$name-old.ppm"
  grep -q "primary-curves program" "$TMP/$name-old.ppm.log" && fail "LUSDVIEW_CUDA_PRIMARY=0 is ignored" "$name-old.ppm"
  cmp -s "$TMP/$name-new.ppm" "$TMP/$name-old.ppm" || fail "$name: the primary programs change the image" "$name-new.ppm"
}
same mixed still.usda --time 2.5 --mode shaded
grep -q "primary-rest program" "$TMP/mixed-new.ppm.log" || fail "no primary-rest program" mixed-new.ppm
same only only.usda --time 2.5 --mode shaded
grep -q "primary-curves program" "$TMP/only-new.ppm.log" || fail "no primary-curves program" only-new.ppm
grep -q "primary-rest program" "$TMP/only-new.ppm.log" && fail "the scene has nothing for primary-rest" only-new.ppm
same shutter blur.usda --time 1 --pt-motion-segments 2 --mode shaded
same cut cut.usda --time 2.5 --mode shaded
grep -q "primary-curves program" "$TMP/cut-new.ppm.log" && fail "cut curves use the primary programs" cut-new.ppm
cmp -s "$TMP/cut-new.ppm" "$TMP/mixed-new.ppm" && fail "the strands are not cut away" cut-new.ppm
same textured textured.usda --time 2.5 --mode shaded
grep -q "preview-lean program" "$TMP/mixed-new.ppm.log" || fail "a plain scene has no lean program" mixed-new.ppm
grep -q "lean program" "$TMP/textured-new.ppm.log" && fail "a textured scene uses the lean program" textured-new.ppm
cmp -s "$TMP/textured-new.ppm" "$TMP/mixed-new.ppm" && fail "the textured card is not there" textured-new.ppm
same lights lit.usda --time 2.5 --mode shaded
same lights-only litonly.usda --time 2.5 --mode shaded
same occlusion still.usda --time 2.5 --mode ao
same glass glass.usda --time 2.5 --mode shaded
sed 's/shadow:enable = 1/shadow:enable = 0/' "$TMP/lit.usda" > "$TMP/unshadowed.usda"
render unshadowed.ppm unshadowed.usda --time 2.5 --mode shaded || fail "without shadows" unshadowed.ppm
cmp -s "$TMP/unshadowed.ppm" "$TMP/lights-new.ppm" && fail "the lights cast no shadows" lights-new.ppm
echo "primary programs: same images"

# Hardware swept spheres, where the GPU has them, against those programs. The
# two intersections round differently, so a pixel on an outline may differ.
near() {
  local name="$1"; shift
  render "$name-hw.ppm" "$@" || fail "$name, swept spheres" "$name-hw.ppm"
  grep -q "rays on hardware swept spheres" "$TMP/$name-hw.ppm.log" ||
    fail "$name: the swept spheres went away" "$name-hw.ppm"
  case "$name" in lights*) grep -qE "shadow-rays(-lean)? program" "$TMP/$name-hw.ppm.log" || fail "$name: CUDA traced the shadow rays" "$name-hw.ppm";; esac
  grep -q "CUDA traces the rays" "$TMP/$name-hw.ppm.log" && fail "$name: swept spheres gave up" "$name-hw.ppm"
  python3 - "$TMP/$name-hw.ppm" "$TMP/$name-new.ppm" "$name" <<'PY' || exit 1
import sys
a, b = (open(p, "rb").read()[-320 * 320 * 3:] for p in sys.argv[1:3])
diff = sum(max(abs(a[i + k] - b[i + k]) for k in range(3)) > 24 for i in range(0, len(a), 3))
print("swept spheres, %s: %d pixels differ (>24/255)" % (sys.argv[3], diff))
if diff > 2: raise SystemExit("FAIL: swept spheres change the image")
PY
}
if grep -q "rays on hardware swept spheres" "$TMP/still.ppm.log"; then
  near mixed still.usda --time 2.5 --mode shaded
  near only only.usda --time 2.5 --mode shaded
  near shutter blur.usda --time 1 --pt-motion-segments 2 --mode shaded
  near lights lit.usda --time 2.5 --mode shaded
  near lights-only litonly.usda --time 2.5 --mode shaded
  LUSDVIEW_CUDA_LEAN=0 render full.ppm litonly.usda --time 2.5 --mode shaded || fail "without lean programs" full.ppm
  grep -q "shadow-rays program" "$TMP/full.ppm.log" || fail "without lean programs, no shadow-rays" full.ppm
  python3 - "$TMP/lights-only-hw.ppm" "$TMP/full.ppm" <<'PY' || exit 1
import sys
a, b = (open(p, "rb").read()[-320 * 320 * 3:] for p in sys.argv[1:3])
diff = max(abs(x - y) for x, y in zip(a, b))
print("lean programs: at most %d/255 apart" % diff)
if diff > 1: raise SystemExit("FAIL: the lean programs change the image")
PY
  near occlusion still.usda --time 2.5 --mode ao  # rays that need the curves' own tree
  near glass glass.usda --time 2.5 --mode shaded
else
  echo "swept spheres: not on this GPU, skipped"
fi

python3 - "$TMP" <<'PY'
import sys
def ppm(name):
    data = open(sys.argv[1] + "/" + name, "rb").read()
    parts = data.split(None, 4)
    if parts[0] != b"P6": raise SystemExit("FAIL: %s is not a binary PPM" % name)
    return data[-int(parts[1]) * int(parts[2]) * 3:]

a, b = ppm("still.ppm"), ppm("mesh.ppm")
px = range(0, len(a), 3)
bg = b[0:3]
covered = sum(b[i:i + 3] != bg for i in px)
diff = sum(max(abs(a[i + k] - b[i + k]) for k in range(3)) > 24 for i in px)
print("pose vs mesh: %d of %d covered pixels differ (>24/255)" % (diff, covered))
if covered < 8000 or diff > 0.03 * covered: raise SystemExit("FAIL: the pose does not match the mesh")

def lin(v):
    v /= 255.0
    return v / 12.92 if v <= 0.04045 else ((v + 0.055) / 1.055) ** 2.4
def enc(v):
    return 255.0 * (12.92 * v if v <= 0.0031308 else 1.055 * v ** (1 / 2.4) - 0.055)
for what, names in (("on samples", ("blur", "at2", "at4")), ("between samples", ("oddblur", "odd2", "odd4"))):
    m, p, q = (ppm(n + ".ppm") for n in names)
    moved = sum(p[i:i + 3] != q[i:i + 3] for i in px)
    bad = sum(any(abs(enc(0.5 * (lin(p[i + k]) + lin(q[i + k]))) - m[i + k]) > 2 for k in range(3)) for i in px)
    print("shutter %s: %d pixels moved, %d are not the mean of the two poses" % (what, moved, bad))
    if moved < 5000 or bad > 20: raise SystemExit("FAIL: the updated pose does not match its own render")
print("PASS")
PY
