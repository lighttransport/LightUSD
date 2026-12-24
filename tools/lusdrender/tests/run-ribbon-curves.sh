#!/usr/bin/env bash
# Verify BasisCurves reach the analytic ruled-ribbon kernels: the oriented
# quadratic/cubic ribbons, the ray-facing ribbon, and the legacy flat path
# selected by -ribbonMode, plus the ribbon chunk statistics.
set -uo pipefail

SKIP=77
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
LUSDRENDER="${1:-${LUSDRENDER:-$REPO_ROOT/build/tools/lusdrender/lusdrender}}"
SYNTH="$REPO_ROOT/tests/usda/lusdrender-ribbon-synthetic.usda"

if [ ! -x "$LUSDRENDER" ]; then
  echo "SKIP: lusdrender binary not found at $LUSDRENDER"
  exit "$SKIP"
fi

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

# render <png> <log> <args...>: exit 77 when the backend is unavailable,
# otherwise fail unless the render succeeded and wrote a non-empty PNG.
render() {
  local png="$1" log="$2"
  shift 2
  "$LUSDRENDER" "$@" "$png" -w 64 -height 64 -autoframe -stats >"$log" 2>&1
  local rc=$?
  if [ "$rc" -ne 0 ]; then
    if grep -qiE "no vulkan|vulkan.*unavailable|requested gpu backend not built|backend not available" "$log"; then
      echo "SKIP: no usable LightRT backend"
      exit "$SKIP"
    fi
    cat "$log"
    echo "FAIL: render failed (rc=$rc): $*"
    exit 1
  fi
  if [ ! -s "$png" ]; then
    cat "$log"
    echo "FAIL: no PNG written: $*"
    exit 1
  fi
}

expect() {  # expect <log> <exact substring> <message>
  if ! grep -qF -- "$2" "$1"; then
    cat "$1"
    echo "FAIL: $3"
    exit 1
  fi
}

expect_absent() {  # expect_absent <log> <substring> <message>
  if grep -qF -- "$2" "$1"; then
    cat "$1"
    echo "FAIL: $3"
    exit 1
  fi
}

# 1. Synthetic fixture: quad splits cubic spans into quadratic ribbons.
render "$TMP/quad.png" "$TMP/quad.log" -ribbonMode quad "$SYNTH"
expect "$TMP/quad.log" "oriented ribbon 5 chunk(s)" \
  "quad mode did not build oriented ribbon chunks"
expect "$TMP/quad.log" "ribbon 5 (" "quad mode ribbon stats missing"

# 2. Cubic mode: one cubic ribbon per span (17 spans here, no quadratic split).
render "$TMP/cubic.png" "$TMP/cubic.log" -ribbonMode cubic "$SYNTH"
expect "$TMP/cubic.log" "oriented ribbon 5 chunk(s)" \
  "cubic mode did not build oriented ribbon chunks"
expect "$TMP/cubic.log" "ribbon 5 (17 segments)" \
  "cubic mode did not emit one cubic ribbon per span"

# 3. usdrecord look: unoriented curves become ray-facing ribbons.
render "$TMP/look.png" "$TMP/look.log" -usdrecordLook -ribbonMode quad "$SYNTH"
expect "$TMP/look.log" "ray-facing ribbon 2 chunk(s)" \
  "usdrecord look did not build ray-facing ribbons for unoriented curves"

# 4. Flat mode: the legacy path only, no ribbons.
render "$TMP/flat.png" "$TMP/flat.log" -ribbonMode flat "$SYNTH"
expect "$TMP/flat.log" "oriented ribbon 0 chunk(s)" \
  "flat mode still built oriented ribbon chunks"
expect_absent "$TMP/flat.log" "ribbon 5 (" "flat mode reported ribbon segments"

# 5. Existing curve fixtures keep rendering through the ribbon path.
for asset in lusdrender-flat-curve-only.usda lusdrender-mixed-flat-curve.usda \
             basiscurves-full-001.usda; do
  render "$TMP/${asset%.usda}.png" "$TMP/${asset%.usda}.log" \
    -ribbonMode quad "$REPO_ROOT/tests/usda/$asset"
  expect "$TMP/${asset%.usda}.log" "rt native curve chunks:" \
    "$asset did not report native curve chunks"
done

# 6. Shipped curve models in the usdrecord look (Storm's camera-facing style).
for model in hair.usda lusdview-curves-ribbons.usda; do
  if [ ! -f "$REPO_ROOT/models/$model" ]; then continue; fi
  render "$TMP/${model%.usda}.png" "$TMP/${model%.usda}.log" \
    -usdrecordLook -ribbonMode quad "$REPO_ROOT/models/$model"
  expect "$TMP/${model%.usda}.log" "rfribbon 1 (" \
    "$model did not build ray-facing ribbon segments"
done

# 7. A wide ribbon bent into a quarter ring, face on: the pieces must share their
# end tangents, or it cracks open at the joints and covers less than the ring.
if command -v python3 >/dev/null 2>&1; then
  python3 - "$TMP/ring.usda" <<'EOF'
import sys
k = 0.5522847
open(sys.argv[1], "w").write(f"""#usda 1.0
(
    defaultPrim = "W"
)
def Xform "W" {{
    def Camera "Cam" {{
        token projection = "orthographic"
        float horizontalAperture = 20
        float verticalAperture = 20
        float2 clippingRange = (0.1, 100)
        double3 xformOp:translate = (0.8, 0.8, 5)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }}
    def BasisCurves "Ring" {{
        uniform token type = "cubic"
        uniform token basis = "bezier"
        int[] curveVertexCounts = [4]
        point3f[] points = [(1, 0, 0), (1, {k}, 0), ({k}, 1, 0), (0, 1, 0)]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1)] (interpolation = "varying")
        float[] widths = [0.8] (interpolation = "constant")
        color3f[] primvars:displayColor = [(1, 1, 1)] (interpolation = "constant")
    }}
}}
""")
EOF
  # Not cubic mode: it keeps one piece per span, however bent.
  for mode in quad; do
    "$LUSDRENDER" "$TMP/ring.usda" "$TMP/ring-$mode.png" -rtPreview -camera Cam \
      -width 400 -height 400 -samples 1 -ribbonMode $mode >"$TMP/ring.log" 2>&1 || {
      cat "$TMP/ring.log"; echo "FAIL: ring render"; exit 1; }
    python3 - "$REPO_ROOT/tools/lusdrender" "$TMP/ring-$mode.png" $mode <<'EOF' || exit 1
import math, sys
sys.path.insert(0, sys.argv[1])
from check_lusdrender_smoke import read_png_rgba  # no numpy: CI lacks it
_, _, rgba = read_png_rgba(sys.argv[2])
covered = sum(1 for i in range(0, len(rgba), 4) if any(rgba[i:i + 3]))
ring = math.pi / 4 * (1.4 ** 2 - 0.6 ** 2) * 200 ** 2
part = covered / ring
print(f"ring, {sys.argv[3]}: {100 * part:.2f}% of the exact area")
if not 0.99 < part < 1.01:
    sys.exit("FAIL: the ribbon does not cover the ring")
EOF
  done
fi

# 8. Short wide ribbons far from the origin: split pieces must not shrink to a
# point there (no direction, so a NaN width and no scene).
if command -v python3 >/dev/null 2>&1; then
  python3 - "$TMP/far.usda" <<'EOF'
import math, sys
points, count = [], 200
for i in range(count):
    s = 0.0005 * (1 + i % 20)
    a, x, y = i * 0.7, 5000 + 0.1 * (i % 20), 5000 + 0.1 * (i // 20)
    for u, v in ((1, 0), (1, 0.5523), (0.5523, 1), (0, 1)):
        points.append((x + s * (u * math.cos(a) - v * math.sin(a)),
                       y + s * (u * math.sin(a) + v * math.cos(a)), 0))
points += [(5001, 5002, 0)] * 4  # a curve without length covers nothing
open(sys.argv[1], "w").write(f"""#usda 1.0
def Camera "Cam" {{
    token projection = "orthographic"
    float horizontalAperture = 20
    float verticalAperture = 20
    float2 clippingRange = (0.1, 100)
    double3 xformOp:translate = (5001, 5000.5, 5)
    uniform token[] xformOpOrder = ["xformOp:translate"]
}}
def BasisCurves "Far" {{
    uniform token type = "cubic"
    uniform token basis = "bezier"
    int[] curveVertexCounts = {[4] * (count + 1)}
    point3f[] points = {points}
    normal3f[] normals = [(0, 0, 1)] (interpolation = "constant")
    float[] widths = [0.05] (interpolation = "constant")
}}
""")
EOF
  "$LUSDRENDER" "$TMP/far.usda" "$TMP/far.png" -rtPreview -camera Cam -width 200 -height 200 \
    -samples 1 -ribbonMode quad >"$TMP/far.log" 2>&1 || {
    cat "$TMP/far.log"; echo "FAIL: short ribbons far from the origin"; exit 1; }
fi

echo "PASS: BasisCurves reach the analytic ruled-ribbon kernels"
