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

echo "PASS: BasisCurves reach the analytic ruled-ribbon kernels"
