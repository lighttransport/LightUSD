#!/usr/bin/env bash
# lusdview --subd-direct: a creased Catmull-Clark cube traced as its limit
# surface (Bezier patches) must match a fine uniform refinement (level 5) and
# must differ clearly from the control cage (level 0), so the comparison can
# tell a limit surface from a fallback to the cage.
#
# SUBD_BACKEND=vk (default): the Vulkan ray-query path; skips (77) without a
# hardware ray-query device. SUBD_BACKEND=hip / cuda: the HIP / CUDA shared kernels; SUBD_BACKEND=raster:
# the Vulkan raster pass (the per-patch limit-surface grid);
# skips without a HIP device.
#
# SUBD_SCENE=twist: a strip twisted by 80 degrees per row (its patches' control
# rows cross a ray in opposite directions) seen along its axis, instead of the
# cube. Besides matching level 5 it must have no holes.
#
# Also run via ctest: `ctest -R 'lusdview-(vk|hip|cuda)-subd-(direct|twist)'`.
set -uo pipefail
SKIP=77

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
LUSDVIEW="${LUSDVIEW:-$REPO_ROOT/build/lusdview}"
LUSDVIEW_RENDER_TIMEOUT="${LUSDVIEW_RENDER_TIMEOUT:-240s}"
SUBD_BACKEND="${SUBD_BACKEND:-vk}"
case "$SUBD_BACKEND" in
  vk) BACKEND_FLAGS=(--rt) ;;
  hip) BACKEND_FLAGS=(--hip) ;;
  cuda) BACKEND_FLAGS=(--cuda) ;;
  raster) BACKEND_FLAGS=() ;;
  *) echo "FAIL: SUBD_BACKEND must be vk, hip, cuda or raster"; exit 1 ;;
esac

if [ ! -x "$LUSDVIEW" ]; then
  echo "SKIP: lusdview binary not found at $LUSDVIEW (set LUSDVIEW=...)"
  exit $SKIP
fi
if ! command -v python3 >/dev/null 2>&1; then
  echo "SKIP: python3 is required to compare the captures"
  exit $SKIP
fi

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

CONFIG="$TMP/config.json"
echo '{"window_size":{"width":320,"height":320}}' > "$CONFIG"

ASSET="$TMP/subd_cube.usda"
cat > "$ASSET" <<'USD'
#usda 1.0
(
    upAxis = "Y"
)
def Mesh "Cube"
{
    int[] faceVertexCounts = [4, 4, 4, 4, 4, 4]
    int[] faceVertexIndices = [0, 1, 3, 2, 2, 3, 5, 4, 4, 5, 7, 6, 6, 7, 1, 0, 1, 7, 5, 3, 6, 0, 2, 4]
    point3f[] points = [(-0.5, -0.5, 0.5), (0.5, -0.5, 0.5), (-0.5, 0.5, 0.5), (0.5, 0.5, 0.5),
                        (-0.5, 0.5, -0.5), (0.5, 0.5, -0.5), (-0.5, -0.5, -0.5), (0.5, -0.5, -0.5)]
    int[] creaseIndices = [0, 1, 3, 2, 0]
    int[] creaseLengths = [5]
    float[] creaseSharpnesses = [2.5]
    int[] cornerIndices = [5]
    float[] cornerSharpnesses = [10]
    uniform token subdivisionScheme = "catmullClark"
}
def Camera "Cam"
{
    float focalLength = 35
    float horizontalAperture = 36
    float verticalAperture = 24
    float2 clippingRange = (0.01, 100)
    matrix4d xformOp:transform = ( (0.7071, 0, -0.7071, 0), (-0.3313, 0.8835, -0.3313, 0), (0.6247, 0.4685, 0.6247, 0), (1.8, 1.35, 1.8, 1) )
    uniform token[] xformOpOrder = ["xformOp:transform"]
}
USD

PATCHES=288
SUBD_SCENE="${SUBD_SCENE:-cube}"
if [ "$SUBD_SCENE" = twist ]; then
  python3 - "$ASSET" <<'PY'
import math, re, sys
src = open(sys.argv[1]).read()
cam = src[src.index("def Camera"):]
cam = re.sub(r"\( \(0.7071.*\) \)", "( (0.99, 0, -0.14, 0), (-0.02, 0.99, -0.139, 0), "
             "(0.1386, 0.1405, 0.9803, 0), (0.42, 0.42, 3.0, 1) )", cam)
R, C = 7, 4
pts = []
for r in range(R):
    a = math.radians(80) * r
    for c in range(C):
        x = -0.75 + 1.5 * c / (C - 1)
        pts.append((x * math.cos(a), x * math.sin(a), 0.9 - 0.3 * r))
idx = [i for r in range(R - 1) for c in range(C - 1)
       for i in (r * C + c, r * C + c + 1, (r + 1) * C + c + 1, (r + 1) * C + c)]
with open(sys.argv[1], "w") as f:
    f.write('#usda 1.0\n(\n    upAxis = "Y"\n)\ndef Mesh "Twist"\n{\n')
    f.write("    int[] faceVertexCounts = %s\n" % ([4] * (len(idx) // 4)))
    f.write("    int[] faceVertexIndices = %s\n" % idx)
    f.write("    point3f[] points = [%s]\n" % ", ".join("(%.6f, %.6f, %.6f)" % p for p in pts))
    f.write('    bool doubleSided = true\n    uniform token subdivisionScheme = "catmullClark"\n}\n' + cam)
PY
  PATCHES='[0-9]*'
fi

render() {
  # $1 = output, rest = lusdview flags
  local out="$1"; shift
  timeout --kill-after=5s "$LUSDVIEW_RENDER_TIMEOUT" env -u DISPLAY -u WAYLAND_DISPLAY \
    LUSDVIEW_RT_ALLOW_COLD_COMPILE=1 \
    "$LUSDVIEW" --config "$CONFIG" --headless "${BACKEND_FLAGS[@]}" --frames 2 --size 320x200 \
    --no-grid --camera /Cam --mode normals "$@" --screenshot "$out" "$ASSET" 2>&1
}

log="$(render "$TMP/direct.ppm" --subd-direct)"
echo "$log" | grep -E "caps:|subd-direct|HIP|CUDA|error" | sort -u
if [ "$SUBD_BACKEND" = vk ]; then
  if ! grep -Eq "caps: v1 .*rt=hardware" <<< "$log"; then
    echo "SKIP: no hardware Vulkan ray query in this environment"
    exit $SKIP
  fi
  uploaded="vk: --subd-direct: $PATCHES patches"
elif [ "$SUBD_BACKEND" = raster ]; then
  if [ ! -s "$TMP/direct.ppm" ]; then
    echo "SKIP: no Vulkan device in this environment"
    exit $SKIP
  fi
  uploaded="vk: --subd-direct: '[^']*' raster grid [0-9]* triangles"
elif [ "$SUBD_BACKEND" = cuda ]; then
  if ! grep -q "CUDA RT wrote" <<< "$log"; then
    echo "SKIP: no CUDA device or runtime in this environment"
    exit $SKIP
  fi
  uploaded="CUDA --subd-direct: 1 meshes, $PATCHES patch boxes"
else
  if ! grep -q "HIP RT wrote" <<< "$log"; then
    echo "SKIP: no HIP device or runtime in this environment"
    exit $SKIP
  fi
  uploaded="HIP --subd-direct: 1 meshes, $PATCHES patch boxes"
fi
if ! grep -q "$uploaded" <<< "$log"; then
  echo "FAIL: the limit-surface patches were not uploaded"
  exit 1
fi
for level in 5 0; do
  if ! render "$TMP/level$level.ppm" --subdivision-level "$level" > "$TMP/level$level.log"; then
    cat "$TMP/level$level.log"
    echo "FAIL: level-$level reference render failed"
    exit 1
  fi
done

python3 - "$TMP/direct.ppm" "$TMP/level5.ppm" "$TMP/level0.ppm" "$SUBD_SCENE" <<'PY'
import sys

def read_ppm(path):
    data = open(path, "rb").read()
    fields, pos = [], 0
    while len(fields) < 4:
        while data[pos:pos + 1].isspace():
            pos += 1
        if data[pos:pos + 1] == b"#":
            pos = data.index(b"\n", pos)
            continue
        end = pos
        while not data[end:end + 1].isspace():
            end += 1
        fields.append(data[pos:end])
        pos = end
    pos += 1
    if fields[0] != b"P6":
        raise SystemExit("FAIL: %s is not a binary PPM" % path)
    w, h = int(fields[1]), int(fields[2])
    return w, h, data[pos:pos + w * h * 3]

def differing(a, b):
    # Pixels whose largest channel difference exceeds 32 of 255.
    n = 0
    for i in range(0, len(a), 3):
        if max(abs(a[i] - b[i]), abs(a[i + 1] - b[i + 1]), abs(a[i + 2] - b[i + 2])) > 32:
            n += 1
    return n

w, h, direct = read_ppm(sys.argv[1])
_, _, ref = read_ppm(sys.argv[2])
_, _, cage = read_ppm(sys.argv[3])
total = w * h
d_ref, d_cage = differing(direct, ref), differing(cage, ref)
print("direct vs level 5: %d of %d pixels differ; cage vs level 5: %d" %
      (d_ref, total, d_cage))
# Holes: background where the reference is covered in a 3x3 neighbourhood.
bg = ref[0:3]
def at(im, x, y): return im[3 * (y * w + x):3 * (y * w + x) + 3]
holes = sum(1 for y in range(1, h - 1) for x in range(1, w - 1)
            if at(direct, x, y) == bg and
            all(at(ref, x + i, y + j) != bg for i in (-1, 0, 1) for j in (-1, 0, 1)))
print("holes: %d" % holes)
if holes:
    raise SystemExit("FAIL: the direct surface has holes")
# The limit surface and a level-5 refinement differ only along silhouettes.
if d_ref > total * 0.005:
    raise SystemExit("FAIL: direct limit surface does not match level 5")
# Guard the comparison itself: the cage must be clearly distinguishable.
if d_cage < total * 0.05 or d_cage < 10 * max(d_ref, 1):
    raise SystemExit("FAIL: the cage is not distinguishable from level 5")
print("PASS")
PY
