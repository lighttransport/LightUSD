#!/usr/bin/env bash
# Open the OpenPBR white-furnace captures in the comparison viewer.
#
#   tests/feat/openpbr-furnace/run-view.sh [CAPTURE_DIR]
#
# The viewer defaults to the suite's capture directory. Set
# LIGHTUSD_COMPARE_PORT / LIGHTUSD_COMPARE_HOST as for
# scripts/run-render-compare-viewer.sh.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/../../.." && pwd)"
ARTIFACTS="${1:-${LIGHTUSD_FURNACE_ARTIFACTS:-$REPO/build_ninja/render-compare-openpbr-furnace}}"

LIGHTUSD_COMPARE_ARTIFACTS="$ARTIFACTS" \
LIGHTUSD_COMPARE_ASSETS="${LIGHTUSD_COMPARE_ASSETS:-$HERE}" \
  exec "$REPO/scripts/run-render-compare-viewer.sh" "$ARTIFACTS"
