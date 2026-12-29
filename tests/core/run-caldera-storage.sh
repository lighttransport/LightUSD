#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Run against an extracted public Caldera dataset, leaving the source untouched.
set -euo pipefail
root=$(cd "${1:?usage: run-caldera-storage.sh CALDERA_ROOT [BENCHMARK]}" && pwd)
bench=${2:-build_ninja/src/bench_composed_storage}
command=("$bench")
if [[ $bench == *.js ]]; then command=(node "$bench"); fi
tiles="$root/map_source/prefabs/br/wz_vg/mp_wz_island/season_4"
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
{
  printf '#usda 1.0\n(\n subLayers = [\n'
  for tile in c d e h l; do
    path="$tiles/map_tile_$tile.usd"
    test -r "$path" || { echo "Missing $path" >&2; exit 1; }
    printf ' @%s@' "$path"
    if [[ $tile != l ]]; then printf ','; fi
    printf '\n'
  done
  printf ' ]\n)\n'
} > "$work/root.usda"
for mode in serial auto; do
  echo "$mode"
  "${command[@]}" "$work/root.usda" "$mode" "$work/$mode.usda"
done
cmp "$work/serial.usda" "$work/auto.usda"
echo "Serial and automatic composition produced identical USDA."
