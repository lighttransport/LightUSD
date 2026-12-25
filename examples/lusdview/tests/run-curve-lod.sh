#!/usr/bin/env bash
# lusdview --curve-lod (CUDA): curves with fewer points for the view must look like all
# of them: opaque, coloured and clipped by values, transparent, with shadows, in
# perspective and orthographic views; for CUDA's own tree and, where the GPU has
# them, for hardware swept spheres. The points themselves: lusdview_curve_lod.
# Skips (77) without a CUDA device. Also: `ctest -R lusdview-cuda-curve-lod`.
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
N, S = 500, 24
P, W, V = [], [], []
for s in range(S):
    for i in range(N):
        t = i / (N - 1)
        P.append((2.6 * t - 1.3, 1.25 - 0.11 * s + 0.12 * math.sin(9 * t + s), 0.4 * math.cos(7 * t + 2 * s) - 0.3))
        W.append(0.05 + 0.02 * math.sin(11 * t + s))
        V.append(3 + 3 * math.sin(5 * t + 0.7 * s))
vec = lambda ps: "[%s]" % ", ".join("(%.8g, %.8g, %.8g)" % p for p in ps)
num = lambda v: "[%s]" % ", ".join("%.8g" % x for x in v)
def scene(name, camera, opacity, moving=False, at="double3 xformOp:translate = (0, 0, 4)"):
    pts = "points.timeSamples = { 0: %s, 6: %s }" % (vec(P), vec(P)) if moving else "points = " + vec(P)
    open("%s/%s.usda" % (sys.argv[1], name), "w").write('''#usda 1.0
(
    upAxis = "Y"
    startTimeCode = 0
    endTimeCode = 6
)
def Camera "Cam"
{
%s
    float2 clippingRange = (0.01, 100)
    %s
    uniform token[] xformOpOrder = ["xformOp:translate"]
    double shutter:open = 0
    double shutter:close = 1
}
def DistantLight "Sun"
{
    float inputs:intensity = 2
    bool inputs:shadow:enable = 1
    double3 xformOp:rotateXYZ = (-35, 30, 0)
    uniform token[] xformOpOrder = ["xformOp:rotateXYZ"]
}
def BasisCurves "Strands"
{
    uniform token type = "linear"
    int[] curveVertexCounts = [%s]
    point3f[] %s
    float[] widths = %s (interpolation = "vertex")
    float[] primvars:speed = %s (interpolation = "vertex")
    float[] primvars:displayOpacity = [%g]
}
def Points "Balls"
{
    point3f[] points = [(-1.2, -1.45, 0.2), (0, -1.45, 0.2), (1.2, -1.45, 0.2)]
    float[] widths = [0.15, 0.2, 0.25] (interpolation = "vertex")
    float[] primvars:speed = [2, 3, 4] (interpolation = "vertex")
}
''' % (camera, at, ", ".join([str(N)] * S), pts, num(W), num(V), opacity))
persp = "    float focalLength = 35\n    float horizontalAperture = 36\n    float verticalAperture = 36"
ortho = '    token projection = "orthographic"\n    float horizontalAperture = 36\n    float verticalAperture = 36'
scene("solid", persp, 1)
scene("ortho", ortho, 1)
scene("clear", persp, 0.4)
scene("moving", persp, 1, True)
scene("dolly", persp, 0.4, at="double3 xformOp:translate.timeSamples = { 0: (0, 0, 24), 1: (0, 0, 3) }")
PY

render() {  # $1 = image, $2 = asset, rest = lusdview flags
  local image="$1" asset="$2"; shift 2
  timeout --kill-after=5s "${LUSDVIEW_RENDER_TIMEOUT:-240s}" env -u DISPLAY -u WAYLAND_DISPLAY \
    "$LUSDVIEW" --config "$TMP/config.json" --headless --cuda --frames 2 --size 320x320 --no-grid \
    --camera /Cam --moving-curves --mode shaded --rt-samples 16 "$@" --screenshot "$TMP/$image" "$TMP/$asset" > "$TMP/$image.log" 2>&1
}
fail() { grep -vE "^\s*$" "$TMP/$2.log" | tail -15; echo "FAIL: $1"; exit 1; }
near() {  # $1, $2 = images, $3 = name, $4 = pixels that may differ
  python3 - "$TMP/$1" "$TMP/$2" "$3" "$4" <<'PY'
import sys
a, b = (open(p, "rb").read()[-320 * 320 * 3:] for p in sys.argv[1:3])
d = [max(abs(a[i + k] - b[i + k]) for k in range(3)) for i in range(0, len(a), 3)]
n = sum(x > 64 for x in d)  # a fifth of a pixel at the edge of a curve is less: 51
seen = len(set(a[i:i + 3] for i in range(0, len(a), 3)))
print("%s: %d pixels differ (>64/255), mean %.2f" % (sys.argv[3], n, sum(d) / len(d)))
if n > int(sys.argv[4]) or seen < 50: raise SystemExit("too different: " + sys.argv[3])
PY
}
kept() { sed -n 's/.*--curve-lod: \([0-9]*\) of \([0-9]*\) segments.*/\1 \2/p' "$TMP/$1.log" | tail -1; }

render first.ppm solid.usda --curve-lod 0.2
grep -q "CUDA RT wrote" "$TMP/first.ppm.log" || {
  ! grep -qiE "compile failed|failed to compile" "$TMP/first.ppm.log" && grep -qE "CUDA ray tracing unavailable" "$TMP/first.ppm.log" && { echo "SKIP: no CUDA device or runtime"; exit $SKIP; }
  fail "no image" first.ppm; }
WAYS="0"
if grep -q "rays on hardware swept spheres" "$TMP/first.ppm.log"; then WAYS="0 1"; else echo "swept spheres: not on this GPU, skipped"; fi

BY="--curve-color-by speed --curve-colormap turbo"
for hw in $WAYS; do
  export LUSDVIEW_CUDA_SWEPT_SPHERES=$hw
  while IFS='|' read -r name asset flags most; do
    # Without values and --curve-lod these curves are ordinary meshes and discs.
    ref=""; [ -n "$flags" ] || ref="--curve-lod 0.0001"
    render all.ppm $asset.usda $flags $ref || fail "$name" all.ppm
    render lod.ppm $asset.usda $flags --curve-lod 0.2 || fail "$name, fewer points" lod.ppm
    set -- $(kept lod.ppm)
    [ "$#" = 2 ] && [ "$(($1 * 100))" -lt "$(($2 * most))" ] || fail "$name: kept ${1:-?} of ${2:-?} segments, not less than $most%" lod.ppm
    grep -q "CUDA traces the rays" "$TMP/lod.ppm.log" && fail "swept spheres gave up" lod.ppm
    near lod.ppm all.ppm "$name, hardware=$hw ($1 of $2 segments)" 20 || fail "$name" lod.ppm
  done <<CASES
no values|solid||40
colours|solid|$BY|40
clip|solid|$BY --curve-clip 1.5,4.5|60
transparent|clear|$BY|40
transparent, clip|clear|$BY --curve-clip 1.5,4.5|60
orthographic|ortho|$BY|40
CASES
done
# The camera comes nearer during the exposure: new points for each of its views.
export LUSDVIEW_CUDA_SWEPT_SPHERES=
for hw in $WAYS; do
  LUSDVIEW_CUDA_SWEPT_SPHERES=$hw
  render all.ppm dolly.usda $BY --time 0 --pt-motion-segments 4 || fail "moving camera" all.ppm
  render lod.ppm dolly.usda $BY --time 0 --pt-motion-segments 4 --curve-lod 0.2 || fail "moving camera, fewer points" lod.ppm
  views=$(grep -c "for this view" "$TMP/lod.ppm.log")
  [ "$(grep -c "until the camera is known" "$TMP/lod.ppm.log")" = 1 ] || fail "the moving camera rebuilt the scene" lod.ppm
  [ "$views" -ge 2 ] || fail "points for $views views only" lod.ppm
  near lod.ppm all.ppm "moving camera, $views views, hardware=$hw" 20 || fail "moving camera" lod.ppm
done
# Close to the limit of no change at all.
render exact.ppm solid.usda $BY --curve-lod 0.0001 || fail "hardly any room" exact.ppm
render all.ppm solid.usda $BY || fail "all points" all.ppm
near exact.ppm all.ppm "hardly any room ($(kept exact.ppm))" 0 || fail "hardly any room" exact.ppm
render coarse.ppm solid.usda $BY --curve-lod 6 || fail "coarse" coarse.ppm
near coarse.ppm all.ppm "6 pixels, which must show" 20 && fail "this test sees no difference" coarse.ppm
render moving.ppm moving.usda --curve-lod 0.2 || fail "moving curves" moving.ppm
grep -q "only for curves that do not move" "$TMP/moving.ppm.log" || fail "moving curves: no word that nothing changes" moving.ppm
echo PASS
