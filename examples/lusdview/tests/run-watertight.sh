#!/usr/bin/env bash
# lusdview ray tracing: no camera ray may slip through the edges and vertices shared
# by the triangles of a mesh. The walls below fill the view, with edges placed
# exactly on the rays through the pixel centers, so the background must not show.
# WATERTIGHT_BACKEND: cuda (default), hip, metal, opencl, or swbvh, Vulkan's
# compute-BVH tracer. hip: LUSDVIEW_HIP_HWBVH=8 tests triangles in hardware
# (RDNA4), 4 only boxes, 0 nothing. metal/opencl use the HIP host path with
# the Metal/OpenCL shim. Skips (77) without the device. Also: `ctest -R watertight`.
set -uo pipefail
SKIP=77
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
LUSDVIEW="${LUSDVIEW:-$SCRIPT_DIR/../../../build/lusdview}"
[ -x "$LUSDVIEW" ] || { echo "SKIP: lusdview binary not found at $LUSDVIEW"; exit $SKIP; }
command -v python3 >/dev/null 2>&1 || { echo "SKIP: python3 is required"; exit $SKIP; }
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
echo '{}' > "$TMP/config.json"
case "${WATERTIGHT_BACKEND:-cuda}" in
  cuda) ARGS=(--cuda); DONE="CUDA RT wrote"; NONE="CUDA ray tracing unavailable" ;;
  hip) ARGS=(--hip); DONE="HIP RT wrote"; NONE="HIP ray tracing unavailable" ;;
  metal) ARGS=(--metal-rt); DONE="HIP RT wrote"; NONE="HIP ray tracing unavailable" ;;
  opencl) ARGS=(--opencl-rt); DONE="HIP RT wrote"; NONE="HIP ray tracing unavailable" ;;
  swbvh) ARGS=(--backend vk --rt); DONE="renderer: Vulkan (compute BVH)"; NONE="."
         export LUSDVIEW_RT_FORCE_SW=1 ;;
  *) echo "FAIL: unknown WATERTIGHT_BACKEND"; exit 1 ;;
esac

python3 - "$TMP" <<'PY'
import math, random, sys
SIZE, DIST = 256, 3.4  # pixels; the wall's distance

def scene(points, tris, xform=""):
    return '''#usda 1.0
(
    upAxis = "Y"
)
def Camera "Cam"
{
    float focalLength = 36
    float horizontalAperture = 36
    float verticalAperture = 36
    float2 clippingRange = (0.01, 100)
}
def Mesh "Wall"
{
    uniform token subdivisionScheme = "none"
    uniform bool doubleSided = 1
    int[] faceVertexCounts = [%s]
    int[] faceVertexIndices = [%s]
    point3f[] points = [%s]
    normal3f[] normals = [%s] (
        interpolation = "vertex"
    )
    color3f[] primvars:displayColor = [(1, 1, 1)]
%s}
''' % (", ".join(["3"] * len(tris)), ", ".join("%d, %d, %d" % t for t in tris),
       ", ".join("(%.9g, %.9g, %.9g)" % p for p in points), ", ".join(["(0, 0, 1)"] * len(points)), xform)

def grid(n, place):  # n x n quads, the diagonals alternating
    pts = [place(i, j) for j in range(n + 1) for i in range(n + 1)]
    tris = []
    for j in range(n):
        for i in range(n):
            a, b, c, d = j * (n + 1) + i, j * (n + 1) + i + 1, (j + 1) * (n + 1) + i + 1, (j + 1) * (n + 1) + i
            tris += [(a, b, c), (a, c, d)] if (i + j) % 2 else [(a, b, d), (b, c, d)]
    return pts, tris

pixel = DIST / SIZE  # on the wall
def write(name, *args):
    open(sys.argv[1] + "/" + name + ".usda", "w").write(scene(*args))

write("quad", [(-3, -3, -DIST), (3, -3, -DIST), (3, 3, -DIST), (-3, 3, -DIST)], [(0, 1, 2), (0, 2, 3)])
# Vertices on the rays of every fourth pixel center, and past the view's border.
at = lambda i: (4 * i - SIZE / 2 - 32 + 0.5) * pixel
write("aligned", *grid(80, lambda i, j: (at(i), at(j), -DIST)))
# The same rays, but every vertex at a depth of its own.
r = random.Random(5)
def bumpy(i, j):
    s = r.uniform(0.7, 1.4)
    return (at(i) * s, at(j) * s, -DIST * s)
write("bumpy", *grid(80, bumpy))
# Through a transform, off the pixel grid, small triangles.
turned = '''    double3 xformOp:translate = (0.3, -0.2, -103.4)
    double3 xformOp:rotateXYZ = (21, 33, 45)
    uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:rotateXYZ"]
'''
write("turned", *(grid(200, lambda i, j: ((i - 100) * 2.0, (j - 100) * 2.0, 0.3 * math.sin(i) * math.cos(j))) + (turned,)))
PY

status=0
for scene in quad aligned bumpy turned; do
  timeout --kill-after=5s "${LUSDVIEW_RENDER_TIMEOUT:-240s}" env -u DISPLAY -u WAYLAND_DISPLAY \
    "$LUSDVIEW" --config "$TMP/config.json" --headless "${ARGS[@]}" --frames 2 --size 256x256 --no-grid \
    --camera /Cam --mode albedo --screenshot "$TMP/$scene.ppm" "$TMP/$scene.usda" > "$TMP/$scene.log" 2>&1
  grep -qF "$DONE" "$TMP/$scene.log" && [ -s "$TMP/$scene.ppm" ] || {
    ! grep -qi "compile failed" "$TMP/$scene.log" && ! grep -qF "$DONE" "$TMP/$scene.log" && grep -qF "$NONE" "$TMP/$scene.log" && { echo "SKIP: backend unavailable"; exit $SKIP; }
    tail -15 "$TMP/$scene.log"; echo "FAIL: no image of $scene"; exit 1; }
  python3 - "$TMP/$scene.ppm" "$scene" <<'PY' || status=1
import sys
N = 256
data = open(sys.argv[1], "rb").read()[-N * N * 3:]
px = [max(data[i:i + 3]) for i in range(0, len(data), 3)]
# The shading is smooth, so a hole stands out from the pixels around it.
holes = 0
for y in range(N):
    for x in range(N):
        near = sorted(px[b * N + a] for b in range(max(y - 2, 0), min(y + 3, N))
                      for a in range(max(x - 2, 0), min(x + 3, N)))
        holes += abs(px[y * N + x] - near[len(near) // 2]) > 12
print("%s: %d of %d camera rays slip through" % (sys.argv[2], holes, len(px)))
if sorted(px)[len(px) // 2] < 96: raise SystemExit("FAIL: the wall does not fill the view")
sys.exit(holes > 0)
PY
done
[ $status = 0 ] && echo PASS || echo "FAIL: the mesh is not watertight"
exit $status
