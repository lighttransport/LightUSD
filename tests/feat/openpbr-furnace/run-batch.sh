#!/usr/bin/env bash
# Capture and verify the OpenPBR white-furnace set with usdrecord, usdview and
# lusdrender (CPU + Vulkan raster), then run the cross-renderer verifier.
#
# Usage:
#   tests/feat/openpbr-furnace/run-batch.sh [options] [capture args...]
#
# Options:
#   --lusdrender PATH     lusdrender binary (default: $LUSDRENDER or build_ninja)
#   --artifacts DIR       capture directory (default: $LIGHTUSD_FURNACE_ARTIFACTS)
#   --suite core|all|transmission|transmission-native (extended is also accepted)
#   --update-baseline     replace baseline.json from this run
#   --capture-only        skip verify.py
#   --ctest               return 77 when OpenUSD/GPU prerequisites are missing
#   --skip-openusd        LightUSD-only capture (no OpenUSD installs required)
#
# Any other argument is forwarded to capture_usd_assets_test_set.py, e.g.
#   --scene test_assets/openpbr-furnace/strict/control/base.usda
#   --openusd-profiles dev --openusd-apps usdrecord
set -uo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/../../.." && pwd)"
PYTHON="${LIGHTUSD_PYTHON:-python3}"
SKIP=77

LUSDRENDER="${LUSDRENDER:-$REPO/build_ninja/lusdview_lightrt_c_build/lusdrender}"
ARTIFACTS="${LIGHTUSD_FURNACE_ARTIFACTS:-$REPO/build_ninja/render-compare-openpbr-furnace}"
CTEST=0
CAPTURE_ONLY=0
UPDATE_BASELINE=0
SUITE="all"
PASSTHROUGH=()

while (($#)); do
  case "$1" in
    --lusdrender) LUSDRENDER="$2"; shift 2 ;;
    --artifacts) ARTIFACTS="$2"; shift 2 ;;
    --suite) SUITE="$2"; shift 2 ;;
    --update-baseline) UPDATE_BASELINE=1; shift ;;
    --capture-only) CAPTURE_ONLY=1; shift ;;
    --ctest) CTEST=1; shift ;;
    *) PASSTHROUGH+=("$1"); shift ;;
  esac
done

case "$SUITE" in
  core|all|extended) ;;
  transmission)
    PASSTHROUGH+=(--lusdview "$REPO/build_ninja/lusdview"
                  --raster-transmission-modes native,storm-opacity)
    ;;
  transmission-native)
    PASSTHROUGH+=(--skip-openusd --lightusd-backends vkraster
                  --lusdview "$REPO/build_ninja/lusdview")
    ;;
  *) echo "Unknown furnace suite: $SUITE" >&2; exit 2 ;;
esac

if [[ ! -x "$LUSDRENDER" ]]; then
  echo "SKIP: lusdrender not found: $LUSDRENDER"
  [[ "$CTEST" == 1 ]] && exit "$SKIP"
  exit 2
fi

skip_openusd=0
for arg in "${PASSTHROUGH[@]:-}"; do
  [[ "$arg" == "--skip-openusd" ]] && skip_openusd=1
done
if [[ "$skip_openusd" == 0 ]]; then
  for root in "${LIGHTUSD_OPENUSD_RELEASE_ROOT:-/mnt/data/work/OpenUSD/v26.11}" \
              "${LIGHTUSD_OPENUSD_DEV_ROOT:-/mnt/data/work/OpenUSD/dev}"; do
    if [[ ! -d "$root/install" ]]; then
      echo "SKIP: OpenUSD install not found: $root (use --skip-openusd for LightUSD only)"
      [[ "$CTEST" == 1 ]] && exit "$SKIP"
      exit 2
    fi
  done
fi

if [[ "$CTEST" == 1 ]] && ! compgen -G '/dev/dri/renderD*' >/dev/null; then
  echo "SKIP: no GPU render device is visible"
  exit "$SKIP"
fi

if [[ ! -f "$HERE/expectations.json" || ! -d "$HERE/test_assets" ]]; then
  echo "==> generating scenes"
  "$PYTHON" "$HERE/generate_scenes.py" || exit 1
fi
"$PYTHON" "$HERE/generate_scenes.py" --check || exit 1

# A render device can be visible while OpenGL still runs in software. Try one
# usdrecord capture before the whole set.
if [[ "$CTEST" == 1 && "$skip_openusd" == 0 ]]; then
  probe_dir="$(mktemp -d)"
  probe_log="$("$PYTHON" "$REPO/tools/render_compare/capture_usd_assets_test_set.py" \
    --lusdrender "$LUSDRENDER" --artifacts "$probe_dir" \
    --assets-root "$HERE" --test-set "$HERE/test-set.json" \
    --display-mode headless-gpu \
    --openusd-release "${LIGHTUSD_OPENUSD_RELEASE_ROOT:-/mnt/data/work/OpenUSD/v26.11}" \
    --openusd-dev "${LIGHTUSD_OPENUSD_DEV_ROOT:-/mnt/data/work/OpenUSD/dev}" \
    --openusd-profiles dev --openusd-apps usdrecord --lightusd-backends cpu \
    --scene test_assets/openpbr-furnace/strict/control/base.usda 2>&1)"
  rm -rf "${probe_dir:?}"
  if grep -q 'GPU capture requires a hardware OpenGL device' <<<"$probe_log"; then
    echo "SKIP: usdrecord has no hardware OpenGL device"
    grep -m1 'GPU capture requires a hardware OpenGL device' <<<"$probe_log"
    exit "$SKIP"
  fi
fi

if [[ "$SUITE" != "all" && "$SUITE" != "extended" ]]; then
  scenes=()
  while IFS= read -r scene; do
    scenes+=(--scene "$scene")
  done < <("$PYTHON" - "$HERE/expectations.json" "$SUITE" <<'PY_SELECT'
import json
import sys
with open(sys.argv[1]) as source:
    scenes = json.load(source)["scenes"]
for path, scene in scenes.items():
    if (sys.argv[2] == "core" and scene["tier"] == "strict" or
            sys.argv[2] == "transmission" and scene["group"] == "transmission" or
            sys.argv[2] == "transmission-native" and scene["group"] in
            ("transmission_energy", "transmission_pattern")):
        print(path)
PY_SELECT
)
  PASSTHROUGH+=("${scenes[@]}")
fi

mkdir -p "$ARTIFACTS"
echo "==> capturing into $ARTIFACTS"
capture_args=(
  --lusdrender "$LUSDRENDER"
  --artifacts "$ARTIFACTS"
  --assets-root "$HERE"
  --test-set "$HERE/test-set.json"
  --display-mode headless-gpu
  --openusd-release "${LIGHTUSD_OPENUSD_RELEASE_ROOT:-/mnt/data/work/OpenUSD/v26.11}"
  --openusd-dev "${LIGHTUSD_OPENUSD_DEV_ROOT:-/mnt/data/work/OpenUSD/dev}"
)
if ((${#PASSTHROUGH[@]})); then
  capture_args+=("${PASSTHROUGH[@]}")
fi
"$PYTHON" "$REPO/tools/render_compare/capture_usd_assets_test_set.py" "${capture_args[@]}"
capture_status=$?

if [[ "$CAPTURE_ONLY" == 1 ]]; then
  exit "$capture_status"
fi

verify_args=(--results "$ARTIFACTS" --suite "$HERE" --tier strict)
if [[ "$SUITE" != "core" && "$SUITE" != "extended" ]]; then
  verify_args=(--results "$ARTIFACTS" --suite "$HERE" --tier all)
fi
if [[ "$UPDATE_BASELINE" == 1 ]]; then
  verify_args+=(--write-baseline)
elif [[ -f "$HERE/baseline.json" ]]; then
  verify_args+=(--baseline "$HERE/baseline.json")
fi
"$PYTHON" "$HERE/verify.py" "${verify_args[@]}"
verify_status=$?

[[ "$capture_status" == 0 && "$verify_status" == 0 ]]
