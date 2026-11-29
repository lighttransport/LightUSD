#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
SITE_DIR="${REPO_ROOT}/web/site"
DEMO_DIR="${REPO_ROOT}/web/demo"
DIST_DIR="${SITE_DIR}/dist"
DEMO_DIST_DIR="${DEMO_DIR}/dist"

rm -rf "${DIST_DIR}"
mkdir -p "${DIST_DIR}"

cp "${SITE_DIR}/index.html" "${DIST_DIR}/index.html"

if [ -d "${REPO_ROOT}/doc/static" ]; then
  cp -R "${REPO_ROOT}/doc/static/." "${DIST_DIR}/"
fi

(
  cd "${DEMO_DIR}"
  bash scripts/prepare-local-lightusd.sh
  LIGHTUSD_PAGES_BUILD=1 bunx vite build
)

# MuJoCo's full bindings compile MJCF at runtime. Build from a pinned source
# checkout unless a previously built distribution was explicitly supplied.
MUJOCO_REV="$(tr -d '[:space:]' < "${SITE_DIR}/mujoco-revision.txt")"
if [[ -z "${MUJOCO_WASM_DIST:-}" ]]; then
  MUJOCO_TMP="$(mktemp -d)"
  trap 'rm -rf "${MUJOCO_TMP}"' EXIT
  git clone --filter=blob:none --no-checkout https://github.com/lighttransport/mujoco.git "${MUJOCO_TMP}/mujoco"
  git -C "${MUJOCO_TMP}/mujoco" checkout --detach "${MUJOCO_REV}"
  emcmake cmake -S "${MUJOCO_TMP}/mujoco" -B "${MUJOCO_TMP}/build" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release -DMUJOCO_ENABLE_FETCHCONTENT=ON -DMUJOCO_BUILD_PHYSICS_WASM=OFF -DMUJOCO_BUILD_TESTS_WASM=OFF
  cmake --build "${MUJOCO_TMP}/build" --target mujoco_wasm --parallel "${JOBS:-4}"
  MUJOCO_WASM_DIST="${MUJOCO_TMP}/mujoco/wasm/dist"
fi
if [[ -n "${MUJOCO_WASM_CACHE_DIR:-}" && "${MUJOCO_WASM_DIST}" != "${MUJOCO_WASM_CACHE_DIR}" ]]; then
  mkdir -p "${MUJOCO_WASM_CACHE_DIR}"
  cp "${MUJOCO_WASM_DIST}/mujoco.js" "${MUJOCO_WASM_DIST}/mujoco.wasm" "${MUJOCO_WASM_CACHE_DIR}/"
fi
for file in mujoco.js mujoco.wasm; do
  [[ -f "${MUJOCO_WASM_DIST}/${file}" ]] || { echo "Missing MuJoCo artifact: ${MUJOCO_WASM_DIST}/${file}" >&2; exit 1; }
done

mkdir -p "${DIST_DIR}/demos"
cp -R "${DEMO_DIST_DIR}/." "${DIST_DIR}/demos/"
rm -rf "${DIST_DIR}/demos/assets/openchess"
mkdir -p "${DIST_DIR}/demos/mujoco"
cp "${MUJOCO_WASM_DIST}/mujoco.js" "${MUJOCO_WASM_DIST}/mujoco.wasm" "${DIST_DIR}/demos/mujoco/"

echo "Staged GitHub Pages site at ${DIST_DIR}"
