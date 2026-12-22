#!/usr/bin/env bash
# Flat/ribbon curves must not disappear when a GPU render also contains meshes.
set -uo pipefail
SKIP=77
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
LUSDRENDER="${1:-${LUSDRENDER:-$ROOT/build/tools/lusdrender/lusdrender}}"
ASSET="$ROOT/tests/usda/lusdrender-mixed-flat-curve.usda"
PURE_ASSET="$ROOT/tests/usda/lusdrender-flat-curve-only.usda"
if [ ! -x "$LUSDRENDER" ]; then
  echo "SKIP: lusdrender binary not found at $LUSDRENDER"
  exit "$SKIP"
fi
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
"$LUSDRENDER" "$ASSET" "$TMP/mixed.png" -vkr -w 48 -height 48 \
  -autoframe -stats >"$TMP/mixed.log" 2>&1
rc=$?
if [ "$rc" -ne 0 ]; then
  if grep -qiE 'failed to create .*vulkan|no vulkan|vulkan.*unavailable|requested gpu backend not built' "$TMP/mixed.log"; then
    echo "SKIP: no usable Vulkan LightRT backend"
    exit "$SKIP"
  fi
  cat "$TMP/mixed.log"
  echo "FAIL: mixed flat-curve render failed"
  exit 1
fi
if ! grep -q 'GPU flat/ribbon curves: camera-facing triangle carrier' "$TMP/mixed.log"; then
  cat "$TMP/mixed.log"
  echo "FAIL: mixed flat curve did not reach the GPU carrier"
  exit 1
fi
if ! grep -q 'backend: LightRT VK' "$TMP/mixed.log" ||
   ! grep -q 'triangles: 17' "$TMP/mixed.log" || [ ! -s "$TMP/mixed.png" ]; then
  cat "$TMP/mixed.log"
  echo "FAIL: GPU flat curve carrier did not render with the mesh"
  exit 1
fi
echo "PASS: mixed flat curves reach the bounded GPU triangle carrier"

"$LUSDRENDER" "$PURE_ASSET" "$TMP/pure.png" -vkr -w 48 -height 48 \
  -autoframe -stats >"$TMP/pure.log" 2>&1
rc=$?
if [ "$rc" -ne 0 ]; then
  cat "$TMP/pure.log"
  echo "FAIL: flat-curve-only render failed"
  exit 1
fi
if ! grep -q 'GPU flat/ribbon curves: camera-facing triangle carrier' "$TMP/pure.log" ||
   ! grep -q 'triangles: 16' "$TMP/pure.log" || [ ! -s "$TMP/pure.png" ]; then
  cat "$TMP/pure.log"
  echo "FAIL: flat-curve-only scene was not framed/rendered"
  exit 1
fi
echo "PASS: flat-curve-only scene is framed and rendered on GPU"

# Cubic curves are refined on the way to the GPU: 6 points = 3 spans of 8
# segments, two triangles each.
cat > "$TMP/cubic.usda" <<'USDA'
#usda 1.0
( upAxis = "Y" )
def BasisCurves "C"
{
    uniform token type = "cubic"
    uniform token basis = "bspline"
    int[] curveVertexCounts = [6]
    point3f[] points = [(-2, 0, 0), (-1, 1, 0), (0, -1, 0), (1, 1, 0), (2, -1, 0), (3, 0, 0)]
    normal3f[] normals = [(0, 0, 1)] ( interpolation = "constant" )
    float[] widths = [0.2] ( interpolation = "constant" )
}
USDA
if ! "$LUSDRENDER" "$TMP/cubic.usda" "$TMP/cubic.png" -vkr -w 48 -height 48 \
     -autoframe -stats >"$TMP/cubic.log" 2>&1 ||
   ! grep -q 'triangles: 48$' "$TMP/cubic.log"; then
  cat "$TMP/cubic.log"
  echo "FAIL: cubic flat curve was not refined for the GPU"
  exit 1
fi
echo "PASS: cubic flat curves are refined for the GPU"
