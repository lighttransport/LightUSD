#!/usr/bin/env bash
# Run the full CPython extension pytest suite without a pre-existing venv.
#
# Builds `lightusd/_core` from src/python/py-*.c against liblightusd_c.so,
# assembles an importable package in a scratch dir, then runs python/tests with
# pytest. pytest is installed with `pip --target` when it is not already
# importable (PYTEST_LIBS caches it; set LIGHTUSD_PYTEST_NO_INSTALL=1 to fail
# instead of downloading).
#
# Environment:
#   PYTHON                 interpreter to use (default: python3.12 if present,
#                          else python3). Must match the built extension ABI.
#   PYTEST_LIBS            pytest install/cache dir (default build_ninja/pytest-libs)
#   LIGHTUSD_C_SHARED      liblightusd_c.so (default build_ninja/src/liblightusd_c.so)
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

if [[ -z "${PYTHON:-}" ]]; then
  if command -v python3.12 >/dev/null 2>&1; then
    PYTHON=python3.12
  else
    PYTHON=python3
  fi
fi
PY_BIN="$(command -v "$PYTHON")"
LIBS="${PYTEST_LIBS:-$ROOT/build_ninja/pytest-libs}"
WORK="${LIGHTUSD_PYTEST_WORK:-$ROOT/build_ninja/pytest-run}"
PKG="$WORK/pkg"
EXT="$WORK/ext"
BIN="$WORK/bin"

mkdir -p "$LIBS" "$PKG" "$EXT" "$BIN"

if ! PYTHONPATH="$LIBS" "$PY_BIN" -c 'import pytest' >/dev/null 2>&1; then
  if [[ "${LIGHTUSD_PYTEST_NO_INSTALL:-0}" == "1" ]]; then
    echo "pytest not importable and LIGHTUSD_PYTEST_NO_INSTALL=1" >&2
    exit 1
  fi
  "$PY_BIN" -m pip install --disable-pip-version-check --target "$LIBS" pytest
fi

rm -rf "$PKG/lightusd"
cp -r "$ROOT/python/lightusd" "$PKG/lightusd"
PYTHON="$PY_BIN" LIGHTUSD_C_SHARED="${LIGHTUSD_C_SHARED:-$ROOT/build_ninja/src/liblightusd_c.so}" \
  "$ROOT/scripts/test-python-ext-smoke.sh" "$EXT"
cp "$EXT"/_core*.so "$PKG/lightusd/"

# Tests such as test_p3_cgroup spawn `python3`; keep subprocesses on the same
# interpreter + package so they can import the extension.
ln -sf "$PY_BIN" "$BIN/python3"
ln -sf "$PY_BIN" "$BIN/python"

cd "$ROOT"
PATH="$BIN:$PATH" \
PYTHONPATH="$PKG:$LIBS" \
  "$PY_BIN" -m pytest python/tests -q --no-header -p no:cacheprovider "$@"
