#!/usr/bin/env bash
# Compare LightUSD's layer stitch against pxr UsdUtilsStitchLayers using the
# pxr bundled with Blender. Skips (77) when Blender is unavailable.
# Usage: run_stitch_pxr.sh <test_lightusd_layer_edit> <blender> <work-dir>
set -euo pipefail
exe="$1"; blender="$2"; work="$3"
if [ ! -x "$blender" ]; then
  echo "SKIP: Blender not found at $blender"; exit 77
fi
mkdir -p "$work"
"$exe" "$work" --dump-stitch
here="$(cd "$(dirname "$0")" && pwd)"
out="$("$blender" -b --factory-startup --python "$here/stitch_pxr_compare.py" -- "$work" 2>&1)" || true
echo "$out" | grep -E "^(STITCH|SKIP|---|\+|-|@)" || true
if echo "$out" | grep -q "^STITCH-SKIP"; then exit 77; fi
echo "$out" | grep -q "^STITCH-MATCH"
