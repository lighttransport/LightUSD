#!/usr/bin/env bash
# lusdview --curve-color-by, --curve-clip-by (CUDA): curves and points coloured and
# clipped by a primvar. The references are the same curves cut and coloured by
# hand, in many short pieces with displayColor, traced by plain --moving-curves.
# Each is compared for CUDA's own tree and, where the GPU has them, for
# hardware swept spheres; also the shadows of clipped curves.
# Skips (77) without a CUDA device. Also: `ctest -R lusdview-cuda-curve-scalars`.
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
nan = float("nan")
# x, y, z, radius, value. The value rises, falls, stays and is missing.
STRANDS = [[(-1.3 + 0.32 * j, 0.9 - 0.45 * k + 0.16 * math.sin(1.3 * j + k), 0.2 * math.cos(j + 2 * k),
             (0.08, 0.05 + 0.008 * j, 0.09 - 0.006 * j, 0.06, 0.05)[k],
             (j * 0.7, 6 - j * 0.9, 3 + 2.5 * math.sin(1.9 * j), 2.0, nan if 3 <= j <= 4 else j * 0.5)[k])
            for j in range(9)] for k in range(5)]
BALLS = [(-1.2 + 0.4 * i, -1.25, 0.3, 0.12, i * 0.8) for i in range(7)]
PLAIN = [(0.4 * i - 0.8, 1.3, 0.0, 0.07) for i in range(5)]  # without the primvar

def lin(v):
    return v / 12.92 if v <= 0.04045 else ((v + 0.055) / 1.055) ** 2.4
def color(v, lo, hi):  # the gray map: sRGB steps, linear between its 256 entries
    if math.isnan(v): return 0.2
    x = min(max((v - lo) / (hi - lo), 0), 1) * 255
    k = min(int(x), 254)
    s = [i / 255 for i in (0, 16, 32, 48, 64, 80, 96, 112, 128, 143, 159, 175, 191, 207, 223, 239, 255)]
    def entry(i):
        y = 16 * i / 255; j = min(int(y), 15)
        return lin(s[j] + (s[j + 1] - s[j]) * (y - j))
    return entry(k) + (entry(k + 1) - entry(k)) * (x - k)

HEAD = '''#usda 1.0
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
    double shutter:open = 0
    double shutter:close = 1
    double3 xformOp:translate = (0, 0, 3.4)
    uniform token[] xformOpOrder = ["xformOp:translate"]
}
def Mesh "Back"
{
    uniform token subdivisionScheme = "none"
    int[] faceVertexCounts = [3]
    int[] faceVertexIndices = [0, 1, 2]
    point3f[] points = [(-9, -3, -0.7), (9, -3, -0.7), (0, 9, -0.7)]
    color3f[] primvars:displayColor = [(0.3, 0.3, 0.3)]
}
'''
LIGHT = '''def DistantLight "Sun"
{
    float inputs:intensity = 2
    bool inputs:shadow:enable = 1
    double3 xformOp:rotateXYZ = (-35, 30, 0)
    uniform token[] xformOpOrder = ["xformOp:rotateXYZ"]
}
'''
def vec(ps): return "[%s]" % ", ".join("(%.8g, %.8g, %.8g)" % tuple(p[:3]) for p in ps)
def nums(v): return "[%s]" % ", ".join("%.8g" % x for x in v)
def curves(name, strands, extra, moving):
    p = [q for s in strands for q in s]
    at = "points.timeSamples = { 0: %s, 6: %s }" % (vec(p), vec(p)) if moving else "points = " + vec(p)
    return '''def BasisCurves "%s"
{
    uniform token type = "linear"
    int[] curveVertexCounts = [%s]
    point3f[] %s
    float[] widths = %s (interpolation = "vertex")
%s}
''' % (name, ", ".join(str(len(s)) for s in strands), at, nums([2 * q[3] for q in p]), extra)
def balls(name, b, extra, moving):
    at = "points.timeSamples = { 0: %s, 6: %s }" % (vec(b), vec(b)) if moving else "points = " + vec(b)
    return '''def Points "%s"
{
    point3f[] %s
    float[] widths = %s (interpolation = "vertex")
%s}
''' % (name, at, nums([2 * q[3] for q in b]), extra)
def values(v, kind="float"):
    return '    %s[] primvars:speed = %s (interpolation = "vertex")\n' % (kind, nums(v))
def grey(c):
    return '    color3f[] primvars:displayColor = [%s] (interpolation = "vertex")\n' % ", ".join("(%.8g, %.8g, %.8g)" % (x, x, x) for x in c)
RED = '    color3f[] primvars:displayColor = [(0.8, 0.1, 0.1)]\n'

def scene(moving):  # with the primvar
    return (curves("Strands", STRANDS, values([q[4] for s in STRANDS for q in s]), moving) +
            balls("Balls", BALLS, values([b[4] for b in BALLS], "double"), moving) +
            balls("Plain", PLAIN, RED, True))
def reference(lo, hi, clip):
    pieces, n = [], 24
    for s in STRANDS:
        run = []
        for a, b in zip(s, s[1:]):
            u0, u1 = 0.0, 1.0
            if clip:
                if math.isnan(a[4] + b[4]): run = []; continue
                if a[4] == b[4]: ok = clip[0] <= a[4] <= clip[1]
                else:
                    e = sorted((c - a[4]) / (b[4] - a[4]) for c in clip)
                    u0, u1 = max(e[0], 0.0), min(e[1], 1.0)
                    ok = u0 < u1
                if not ok: run = []; continue
            if u0 > 0: run = []
            if not run: pieces.append(run); run.append(tuple(x + (y - x) * u0 for x, y in zip(a, b)))
            for i in range(1, n + 1):
                u = u0 + (u1 - u0) * i / n
                q = tuple(x + (y - x) * u for x, y in zip(a, b))
                run.append(q)
            if u1 < 1: run = []
    b = [q for q in BALLS if not clip or clip[0] <= q[4] <= clip[1]]
    c = lambda qs: grey([color(q[4], lo, hi) for q in qs])
    return (curves("Strands", pieces, c([q for s in pieces for q in s]), True) + balls("Balls", b, c(b), True) +
            balls("Plain", PLAIN, RED, True))

for name, body in (("still", scene(False)), ("moving", scene(True)), ("ref", reference(-1, 6, None)),
                   ("refclip", reference(-1, 6, (1.3, 4.1)))):
    open("%s/%s.usda" % (out, name), "w").write(HEAD + body)
    open("%s/%s-lit.usda" % (out, name), "w").write(HEAD + LIGHT + body)
PY

render() {  # $1 = image, $2 = asset, rest = lusdview flags
  local image="$1" asset="$2"; shift 2
  timeout --kill-after=5s "${LUSDVIEW_RENDER_TIMEOUT:-240s}" env -u DISPLAY -u WAYLAND_DISPLAY \
    "$LUSDVIEW" --config "$TMP/config.json" --headless --cuda --frames 2 --size 320x320 --no-grid \
    --camera /Cam --moving-curves "$@" --screenshot "$TMP/$image" "$TMP/$asset" > "$TMP/$image.log" 2>&1
}
fail() { grep -vE "^\s*$" "$TMP/$2.log" | tail -15; echo "FAIL: $1"; exit 1; }
near() {  # $1, $2 = images, $3 = name, $4 = pixels that may differ
  python3 - "$TMP/$1" "$TMP/$2" "$3" "$4" <<'PY' || exit 1
import sys
a, b = (open(p, "rb").read()[-320 * 320 * 3:] for p in sys.argv[1:3])
d = [max(abs(a[i + k] - b[i + k]) for k in range(3)) for i in range(0, len(a), 3)]
n = sum(x > 12 for x in d)
print("%s: %d pixels differ (>12/255)" % (sys.argv[3], n))
if n > int(sys.argv[4]): raise SystemExit("FAIL: " + sys.argv[3])
PY
}
BY="--curve-color-by speed --curve-range -1,6 --curve-colormap gray"

render first.ppm still.usda $BY --mode shaded
grep -q "CUDA RT wrote" "$TMP/first.ppm.log" || {
  ! grep -qiE "compile failed|failed to compile" "$TMP/first.ppm.log" && grep -qE "CUDA ray tracing unavailable" "$TMP/first.ppm.log" && { echo "SKIP: no CUDA device or runtime"; exit $SKIP; }
  fail "no image" first.ppm; }
WAYS="0"
if grep -q "rays on hardware swept spheres" "$TMP/first.ppm.log"; then WAYS="0 1"; else echo "swept spheres: not on this GPU, skipped"; fi

for hw in $WAYS; do
  export LUSDVIEW_CUDA_SWEPT_SPHERES=$hw
  for lit in "" -lit; do
    w="$hw$lit"
    render "ref$w.ppm" ref$lit.usda --mode shaded || fail "reference" "ref$w.ppm"
    render "refclip$w.ppm" refclip$lit.usda --mode shaded || fail "clipped reference" "refclip$w.ppm"
    render "still$w.ppm" still$lit.usda $BY --mode shaded || fail "coloured" "still$w.ppm"
    render "clip$w.ppm" still$lit.usda $BY --curve-clip 1.3,4.1 --mode shaded || fail "clipped" "clip$w.ppm"
    near "still$w.ppm" "ref$w.ppm" "colours, hardware=$w" 12
    near "clip$w.ppm" "refclip$w.ppm" "clip, hardware=$w" 12
    cmp -s "$TMP/still$w.ppm" "$TMP/clip$w.ppm" && fail "the clip changes nothing" "clip$w.ppm"
    [ "$hw" = 1 ] && grep -q "CUDA traces the rays" "$TMP/clip$w.ppm.log" && fail "swept spheres gave up" "clip$w.ppm"
  done
done
render moving.ppm moving.usda $BY --curve-clip 1.3,4.1 --mode shaded || fail "moving carriers" moving.ppm
render again.ppm still.usda $BY --curve-clip 1.3,4.1 --mode shaded || fail "still carriers" again.ppm
cmp -s "$TMP/moving.ppm" "$TMP/again.ppm" || fail "still and moving carriers differ" moving.ppm

# Hardware trees of 3 segments each, instead of one for all.
if [ "$WAYS" = "0 1" ]; then
  for c in "" "--curve-clip 1.3,4.1"; do
    render one.ppm still-lit.usda $BY $c --mode shaded || fail "one tree" one.ppm
    LUSDVIEW_CUDA_SWEPT_SPHERES_CHUNK=3 render chunks.ppm still-lit.usda $BY $c --mode shaded || fail "several trees" chunks.ppm
    grep -q "CUDA traces the rays" "$TMP/chunks.ppm.log" && fail "several trees gave up" chunks.ppm
    near chunks.ppm one.ppm "trees of 3 segments $c" 4
  done
fi

# A trail is a clip that follows the time code, without new trees.
for a in still moving; do sed 's/shutter:close = 1/shutter:close = 0/' "$TMP/$a.usda" > "$TMP/$a-shut.usda"; done
render trail.ppm still-shut.usda $BY --time 4 --curve-trail 2.5 --mode shaded || fail "trail" trail.ppm
render window.ppm still-shut.usda $BY --time 4 --curve-clip 1.5,4 --mode shaded || fail "window" window.ppm
cmp -s "$TMP/trail.ppm" "$TMP/window.ppm" || fail "the trail is not the values from 1.5 to 4" trail.ppm
render before.ppm moving-shut.usda $BY --time 3 --curve-trail 1 --mode shaded || fail "trail" before.ppm
render sweep.ppm moving.usda $BY --time 3 --curve-trail 1 --pt-motion-segments 2 --mode shaded || fail "trail over a shutter" sweep.ppm
[ "$(grep -c "CUDA --moving-curves: .* segments," "$TMP/sweep.ppm.log")" = 1 ] || fail "the trail rebuilt the scene" sweep.ppm
cmp -s "$TMP/before.ppm" "$TMP/sweep.ppm" && fail "the trail does not move during the shutter" sweep.ppm

# The path tracer sees the same surfaces and colours.
render pt.ppm still-lit.usda $BY --curve-clip 1.3,4.1 --path-trace --rt-samples 16 || fail "path tracer" pt.ppm
render ptref.ppm refclip-lit.usda --path-trace --rt-samples 16 || fail "path traced reference" ptref.ppm
near pt.ppm ptref.ppm "path tracer" 40

render none.ppm still.usda --curve-color-by sped --mode shaded || fail "unknown primvar" none.ppm
grep -q "have the primvar" "$TMP/none.ppm.log" || fail "no warning for an unknown primvar" none.ppm
render bad.ppm still.usda --curve-color-by speed --curve-range 3 && fail "a bad range is accepted" bad.ppm
render bad.ppm still.usda --curve-color-by speed --curve-colormap nope && fail "a bad colormap is accepted" bad.ppm
echo PASS
