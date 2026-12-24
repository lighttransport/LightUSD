#!/usr/bin/env bash
#
# Run test: the OpenCL path tracer (--opencl-rt: the HIP kernel translated by
# opencl/opencl_hip_shim.cc) must compile its kernel and render a non-blank
# frame on an OpenCL GPU.
#
# The shim rewrites the shared HIP kernel source, so changes to the trace
# entry point, the camera block size or the hiprtc -D options can break it
# silently; this test catches that wherever an OpenCL GPU exists.
#
# SKIP (exit 77) only when the shim reports no ICD loader or no GPU device.
# Anything else (kernel not found, build error, launch failure, missing or
# blank screenshot) is a FAIL.
#
# Exit codes: 0 = pass, 1 = fail, 77 = skip.
# Overrides: LUSDVIEW=<binary>  ASSET=<usd file>
# Also run via ctest: `ctest -R lusdview-opencl-render`.
set -uo pipefail
SKIP=77

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
LUSDVIEW="${LUSDVIEW:-$REPO_ROOT/build/lusdview}"
ASSET="${ASSET:-$REPO_ROOT/models/suzanne-pbr.usda}"

if [ ! -x "$LUSDVIEW" ]; then
  echo "SKIP: lusdview binary not found at $LUSDVIEW (set LUSDVIEW=...)"
  exit $SKIP
fi
if [ ! -f "$ASSET" ]; then
  echo "SKIP: asset not found at $ASSET (set ASSET=...)"
  exit $SKIP
fi

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

# Assert a screenshot has more than one distinct pixel (i.e. is not a flat blank
# clear). PPM (binary P6) is trivial to parse without external packages; fall
# back to a size>header sanity check if python3 is unavailable.
nonblank() {
  local img="$1"
  if command -v python3 >/dev/null 2>&1; then
    python3 - "$img" <<'PY'
import sys
data = open(sys.argv[1], "rb").read()
if not data.startswith(b"P6"):
    print("not-ppm"); sys.exit(2)
tok, i, vals = [], 2, []
while len(vals) < 3 and i < len(data):
    c = data[i:i+1]
    if c.isspace():
        if tok: vals.append(b"".join(tok)); tok = []
    elif c == b"#":
        while i < len(data) and data[i:i+1] != b"\n": i += 1
    else:
        tok.append(c)
    i += 1
w, h, mx = (int(v) for v in vals)
px = data[i+1:]
stride = 3
distinct = {px[p:p+stride] for p in range(0, min(len(px), w*h*3), stride)}
sys.exit(0 if len(distinct) > 1 else 1)
PY
    return $?
  fi
  [ "$(wc -c < "$img")" -gt 64 ]
}

OUT="$TMP/opencl.ppm"
echo "=== lusdview OpenCL pass ==="
log="$("$LUSDVIEW" --headless --opencl-rt --frames 4 --screenshot "$OUT" "$ASSET" 2>&1)"
echo "$log"

if echo "$log" | grep -qE "\[opencl\] (no OpenCL GPU device|OpenCL ICD loader not found)"; then
  echo "SKIP: no OpenCL GPU in this environment"
  exit $SKIP
fi
if ! echo "$log" | grep -q "HIP RT wrote" || [ ! -s "$OUT" ]; then
  echo "FAIL: the OpenCL path tracer did not render"
  exit 1
fi
if ! nonblank "$OUT"; then
  echo "FAIL: OpenCL screenshot is blank"
  exit 1
fi

echo "PASS: OpenCL path tracer renders a non-blank frame"
exit 0
