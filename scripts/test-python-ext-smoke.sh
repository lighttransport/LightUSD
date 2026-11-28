#!/usr/bin/env bash
# Self-contained CPython extension build/import/runtime smoke test.
# Needs no pip/venv: compiles src/python/py-*.c against liblightusd_c.so.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PY="${PYTHON:-$(command -v python3.11 || command -v python3)}"
LIB="${LIGHTUSD_C_SHARED:-$ROOT/build_ninja/src/liblightusd_c.so}"
LIB_DIR="$(cd "$(dirname "$LIB")" && pwd)"
PYINC="$("$PY" -c 'import sysconfig; print(sysconfig.get_paths()["include"])')"
EXT="$("$PY" -c 'import sysconfig; print(sysconfig.get_config_var("EXT_SUFFIX"))')"
OUT="${1:-$ROOT/build_ninja/python-ext-smoke}"
mkdir -p "$OUT"
CC="${CC:-cc}"
"$CC" -shared -fPIC -O2 -std=c11 -D_GNU_SOURCE \
  -I"$ROOT/src/c-api" -I"$ROOT/src/python" -I"$ROOT/src" -I"$PYINC" \
  "$ROOT"/src/python/py-*.c \
  -L"$LIB_DIR" -Wl,-rpath,"$LIB_DIR" -l:liblightusd_c.so \
  -o "$OUT/_core$EXT"
export PYTHONPATH="$OUT"
export LD_LIBRARY_PATH="$LIB_DIR${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
"$PY" - <<'PY'
import _core
SRC = '''#usda 1.0
def Mesh "M" {
  point3f[] points = [(0,0,0),(1,0,0),(0,1,0)]
  int[] faceVertexCounts = [3]
  int[] faceVertexIndices = [0,1,2]
  float3[] extent = [(0,0,0),(1,1,0)]
}
'''
stage = _core.loads(SRC)
assert stage is not None
scene = _core.to_render_scene(stage, load_textures=False)
report = scene.validate()
assert report["valid"] is True, report
assert report["issue_count"] == 0, report
mesh = scene.meshes[0]
mr = mesh.validate()
assert mr["valid"] is True and mr["issue_count"] == 0, mr
print("CPython extension runtime OK", len(scene.meshes), report)
PY
