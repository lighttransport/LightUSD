#!/usr/bin/env bash
set -euo pipefail

repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
python_bin="${LIGHTUSD_PYTHON:-python3}"
port="${LIGHTUSD_COMPARE_PORT:-8787}"
host="${LIGHTUSD_COMPARE_HOST:-127.0.0.1}"
export LIGHTUSD_COMPARE_ARTIFACTS="${LIGHTUSD_COMPARE_ARTIFACTS:-${repo_root}/build_ninja/render-compare-usd-assets-linux}"
assets_root="${LIGHTUSD_COMPARE_ASSETS:-${USD_ASSETS_ROOT:-/path/to/usd-wg-assets}}"

if [[ "${1:-}" == "-h" || "${1:-}" == "--help" ]]; then
  cat <<'USAGE'
Launch the local LightUSD comparison viewer.

Usage:
  scripts/run-render-compare-viewer.sh [capture-directory ...]

With no directories, serves build_ninja/render-compare-usd-assets-linux.
Pass one or more roots to browse other capture sets together.

Environment:
  LIGHTUSD_COMPARE_PORT       Listen port (default: 8787)
  LIGHTUSD_COMPARE_HOST       Listen/print hostname (default: 127.0.0.1).
                              Use a resolvable name or 0.0.0.0 for remote access.
  LIGHTUSD_COMPARE_ARTIFACTS  Default capture directory
  LIGHTUSD_COMPARE_ASSETS    USD assets root for scene references (default: USD_ASSETS_ROOT or /path/to/usd-wg-assets)
  LIGHTUSD_PYTHON             Python interpreter (default: python3)
USAGE
  exit 0
fi

if (($# == 0)); then
  mkdir -p "${LIGHTUSD_COMPARE_ARTIFACTS}"
  set -- "${LIGHTUSD_COMPARE_ARTIFACTS}"
fi

args=(--port "${port}" --host "${host}")
if [[ -d "${assets_root}/test_assets" ]]; then
  args+=(--assets-root "${assets_root}")
fi
exec "${python_bin}" "${repo_root}/tools/render_compare/serve_viewer.py" \
  "${args[@]}" "$@"
