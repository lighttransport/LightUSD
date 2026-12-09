#!/usr/bin/env bash
set -euo pipefail

demo_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
web_dir="$(dirname "$demo_dir")"
revision="$(tr -d '[:space:]' < "$web_dir/site/mujoco-revision.txt")"
output="$demo_dir/public/mujoco"

complete() {
  [[ -s "$1/mujoco.js" && -s "$1/mujoco.wasm" ]]
}

if [[ -n "${MUJOCO_WASM_DIST:-}" ]]; then
  product="$MUJOCO_WASM_DIST"
else
  for tool in emcc emcmake cmake ninja git; do
    command -v "$tool" >/dev/null || { echo "MuJoCo preparation requires $tool." >&2; exit 1; }
  done
  toolchain="$(emcc --version | sed -n '1p')"
  cache_id="$(printf '%s\n' "$revision" "$toolchain" | git hash-object --stdin)"
  cache_root="$web_dir/build_ninja/mujoco"
  product="$cache_root/$cache_id"
  if ! complete "$product"; then
    mkdir -p "$cache_root"
    work="$(mktemp -d "$cache_root/build.XXXXXX")"
    trap 'rm -rf "$work"' EXIT
    git init -q "$work/source"
    git -C "$work/source" fetch --depth=1 https://github.com/lighttransport/mujoco.git "$revision"
    git -C "$work/source" checkout --detach FETCH_HEAD
    export EM_CACHE="${EM_CACHE:-$web_dir/build_ninja/emscripten-cache}"
    mkdir -p "$EM_CACHE"
    emcmake cmake -S "$work/source" -B "$work/build" -G Ninja \
      -DCMAKE_BUILD_TYPE=Release -DMUJOCO_ENABLE_FETCHCONTENT=ON \
      -DMUJOCO_BUILD_PHYSICS_WASM=OFF -DMUJOCO_BUILD_TESTS_WASM=OFF
    cmake --build "$work/build" --target mujoco_wasm --parallel "${JOBS:-8}"
    mkdir -p "$product"
    cp "$work/source/wasm/dist/"{mujoco.js,mujoco.wasm} "$product/"
  fi
fi

complete "$product" || { echo "Missing full MuJoCo JS/WASM in $product" >&2; exit 1; }
mkdir -p "$output"
for file in mujoco.js mujoco.wasm; do
  if ! cmp -s "$product/$file" "$output/$file"; then
    cp "$product/$file" "$output/$file"
  fi
done
if [[ -n "${MUJOCO_WASM_CACHE_DIR:-}" && "$product" != "$MUJOCO_WASM_CACHE_DIR" ]]; then
  mkdir -p "$MUJOCO_WASM_CACHE_DIR"
  cp "$output/"{mujoco.js,mujoco.wasm} "$MUJOCO_WASM_CACHE_DIR/"
fi
echo "Full MuJoCo WASM is ready."
