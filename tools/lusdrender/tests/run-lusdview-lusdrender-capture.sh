#!/usr/bin/env bash
#
# lusdview --capture-backend lusdrender renders its headless --screenshot with
# lusdrender's CPU path, in process, from the viewer's scene, camera, time and
# size, and logs the equivalent lusdrender command line. The image must be
# byte-identical to that command run through the lusdrender CLI.
#
# Cases: a scene camera (--camera), the viewer's free orbit camera (passed as
# -lookAt/-fov), extra arguments (--lusdrender-arg -usdrecordLook), and an
# animated scene at a chosen time (--time).
#
# Exits 77 (skip) when a binary or a fixture is missing, or when lusdview
# cannot run headless here (no Vulkan device).
set -uo pipefail

SKIP=77
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
LUSDRENDER="${LUSDRENDER:-$REPO_ROOT/build/tools/lusdrender/lusdrender}"
LUSDVIEW="${LUSDVIEW:-$REPO_ROOT/build/lusdview}"

[ -x "$LUSDRENDER" ] || { echo "SKIP: lusdrender not found at $LUSDRENDER"; exit $SKIP; }
[ -x "$LUSDVIEW" ]   || { echo "SKIP: lusdview not found at $LUSDVIEW";     exit $SKIP; }

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

fail=0
run_case() {
  local name="$1" model="$2"; shift 2
  [ -f "$model" ] || { echo "SKIP: fixture $model missing"; exit $SKIP; }
  local shot="$TMP/$name.view.png" ref="$TMP/$name.cli.png" log="$TMP/$name.log"
  if ! timeout 600 "$LUSDVIEW" --headless --backend vk --core --frames 2 \
        --size 320x180 --capture-backend lusdrender \
        --screenshot "$shot" "$@" "$model" > "$log" 2>&1; then
    if grep -qiE "vulkan|no suitable|device" "$log" && [ ! -s "$shot" ]; then
      echo "SKIP: lusdview headless unavailable"; sed -n '1,15p' "$log"; exit $SKIP
    fi
    echo "FAIL [$name]: lusdview exited non-zero"; sed -n '1,40p' "$log"; fail=1; return
  fi
  [ -s "$shot" ] || { echo "FAIL [$name]: no screenshot"; fail=1; return; }
  local cmd
  cmd="$(grep -o 'lusdrender capture: .*' "$log" | head -1 | sed 's/^lusdrender capture: //')"
  [ -n "$cmd" ] || { echo "FAIL [$name]: capture command not logged"; fail=1; return; }
  # Re-run the logged command through the CLI, writing to $ref instead.
  # shellcheck disable=SC2206
  local argv=($cmd)
  argv[0]="$LUSDRENDER"
  argv[2]="$ref"
  if ! timeout 600 "${argv[@]}" > "$TMP/$name.cli.log" 2>&1; then
    echo "FAIL [$name]: lusdrender CLI failed: ${argv[*]}"; sed -n '1,30p' "$TMP/$name.cli.log"
    fail=1; return
  fi
  if cmp -s "$shot" "$ref"; then
    echo "ok   [$name] identical: ${cmd#lusdrender }"
  else
    echo "FAIL [$name]: lusdview capture differs from the lusdrender CLI"
    echo "     ${argv[*]}"; fail=1
  fi
  case "$name" in
    free*) grep -q -- ' -lookAt ' <<<"$cmd" || { echo "FAIL [$name]: free camera not passed"; fail=1; } ;;
    cam*)  grep -q -- ' -camera ' <<<"$cmd" || { echo "FAIL [$name]: scene camera not passed"; fail=1; } ;;
  esac
}

M="$REPO_ROOT/models"
run_case cam-scene    "$M/parity-material-uv-subset.usda" --camera Cam
run_case free-orbit   "$M/parity-material-uv-subset.usda"
run_case free-look    "$M/parity-material-uv-subset.usda" --lusdrender-arg -usdrecordLook
run_case free-anim    "$M/skintest-animated.usda" --time 5

exit $fail
