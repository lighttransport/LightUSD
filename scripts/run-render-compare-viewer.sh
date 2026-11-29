#!/usr/bin/env bash
set -euo pipefail

repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
python_bin="${LIGHTUSD_PYTHON:-python3}"
port="${LIGHTUSD_COMPARE_PORT:-8787}"
host="${LIGHTUSD_COMPARE_HOST:-127.0.0.1}"
export LIGHTUSD_COMPARE_ARTIFACTS="${LIGHTUSD_COMPARE_ARTIFACTS:-${repo_root}/build_ninja/render-compare-usd-assets-linux}"
assets_root="${LIGHTUSD_COMPARE_ASSETS:-${USD_ASSETS_ROOT:-}}"
if [[ -z "${assets_root}" && -n "${LIGHTUSD_ASSETS_ROOT:-}" ]]; then
  assets_root="${LIGHTUSD_ASSETS_ROOT%/}/usd-wg/assets"
fi

# --assets-root DIR points the viewer at another suite's test_assets tree
# (for example tests/feat/openpbr-furnace) without setting an env var.
capture_dirs=()
while (($#)); do
  case "$1" in
    --assets-root)
      [[ $# -ge 2 ]] || { echo "error: --assets-root needs a directory" >&2; exit 2; }
      assets_root="$2"; shift 2 ;;
    --assets-root=*) assets_root="${1#*=}"; shift ;;
    *) capture_dirs+=("$1"); shift ;;
  esac
done
if ((${#capture_dirs[@]})); then
  set -- "${capture_dirs[@]}"
else
  set --
fi

if [[ "${1:-}" == "-h" || "${1:-}" == "--help" ]]; then
  cat <<'USAGE'
Launch the local LightUSD comparison viewer.

Usage:
  scripts/run-render-compare-viewer.sh [--assets-root DIR] [capture-directory ...]

With no directories, serves build_ninja/render-compare-usd-assets-linux.
Pass one or more roots to browse other capture sets together. --assets-root
selects the suite whose test_assets tree provides scene references (for
example tests/feat/openpbr-furnace).

Environment:
  LIGHTUSD_COMPARE_PORT       Listen port (default: 8787)
  LIGHTUSD_COMPARE_HOST       Listen/print hostname (default: 127.0.0.1).
                              Use a resolvable name or 0.0.0.0 for remote access;
                              with 0.0.0.0 connect using the server's IP address.
  LIGHTUSD_COMPARE_ARTIFACTS  Default capture directory
  LIGHTUSD_COMPARE_ASSETS     USD assets root for scene references
  USD_ASSETS_ROOT             Fallback USD assets root
  LIGHTUSD_ASSETS_ROOT        Fallback lightusd-assets checkout (uses usd-wg/assets)
  LIGHTUSD_PYTHON             Python interpreter (default: python3)
USAGE
  exit 0
fi

if (($# == 0)); then
  mkdir -p "${LIGHTUSD_COMPARE_ARTIFACTS}"
  set -- "${LIGHTUSD_COMPARE_ARTIFACTS}"
fi

args=(--port "${port}" --host "${host}")
if [[ -n "${assets_root}" && ( -d "${assets_root}/test_assets" || -d "${assets_root}/full_assets" ) ]]; then
  args+=(--assets-root "${assets_root}")
fi
exec "${python_bin}" "${repo_root}/tools/render_compare/serve_viewer.py" \
  "${args[@]}" "$@"
