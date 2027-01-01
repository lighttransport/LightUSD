#!/usr/bin/env bash
# Verify Vulkan raster keeps native Points/Curves visible through the dedicated
# camera-facing triangle-list carrier path.
set -uo pipefail
LUSDVIEW="${1:?usage: $0 /path/to/lusdview /repo/root}"
ROOT="${2:?usage: $0 /path/to/lusdview /repo/root}"
SKIP=77
TMP="$(mktemp -d /tmp/lusdview-vk-nonmesh.XXXXXX)"
trap 'rm -rf "$TMP"' EXIT

render_case() {
  local output="$1"
  local scene="${2}"
  shift 2
  local log
  log="$(timeout 60s "$@" "$LUSDVIEW" --headless --backend vk --frames 2 \
    --no-grid --no-axes --curve-preview-prims 8 --screenshot "$output" \
    "$scene" 2>&1)"
  local rc=$?
  if [ "$rc" -ne 0 ]; then
    if grep -Eqi 'Vulkan.*(unavailable|failed)|no Vulkan|renderer init failed' <<<"$log"; then
      echo "SKIP: Vulkan backend unavailable"
      exit "$SKIP"
    fi
    echo "$log"
    echo "FAIL: Vulkan non-mesh render failed"
    exit 1
  fi
}

fixture="$ROOT/tests/usda/lusdview-nonmesh-points-curves.usda"
render_case "$TMP/nonmesh.ppm" "$fixture" env
render_case "$TMP/nonmesh-cpu.ppm" "$fixture" env LUSDVIEW_VK_CPU_CARRIERS=1

# A subpixel diagonal must cover every column even as its pixel phase changes.
cat > "$TMP/thin.usda" <<'USD'
#usda 1.0
(
    upAxis = "Y"
)
def BasisCurves "Strand"
{
    uniform token type = "linear"
    int[] curveVertexCounts = [2]
    point3f[] points = [(-1, -0.23, 0), (1, 0.23, 0)]
    float[] widths = [0.0005]
    color3f[] primvars:displayColor = [(1, 0, 0)]
}
USD
render_case "$TMP/thin.ppm" "$TMP/thin.usda" env

python3 - "$TMP/thin.ppm" "$TMP/nonmesh.ppm" "$TMP/nonmesh-cpu.ppm" <<'PY'
import sys
for path in sys.argv[1:]:
    with open(path, "rb") as f:
        if f.readline().strip() != b"P6":
            raise SystemExit("FAIL: expected binary PPM")
        width, height = map(int, f.readline().split())
        if int(f.readline()) != 255:
            raise SystemExit("FAIL: unexpected PPM range")
        pixels = f.read()
    if len(pixels) != width * height * 3:
        raise SystemExit("FAIL: truncated Vulkan screenshot")
    if path == sys.argv[1]:
        columns = {i // 3 % width for i in range(0, len(pixels), 3)
                   if pixels[i] - max(pixels[i+1], pixels[i+2]) > 25}
        if len(columns) < width // 4 or max(columns) - min(columns) + 1 > len(columns) + 2:
            raise SystemExit(f"FAIL: missing or discontinuous thin ribbon ({len(columns)} columns)")
        print(f"PASS: continuous subpixel ribbon ({len(columns)} columns)")
        continue
    colored = sum(
        max(pixels[i:i + 3]) > 80 and
        max(pixels[i:i + 3]) - min(pixels[i:i + 3]) > 50
        for i in range(0, len(pixels), 3))
    if colored < 800:
        raise SystemExit(
            f"FAIL: Vulkan non-mesh carriers absent in {path} "
            f"({colored} colored pixels)")
    print(f"PASS: Vulkan non-mesh carriers rendered in {path} "
          f"({colored} colored pixels)")
PY
