#!/usr/bin/env bash
# lusdview --ribbon-curves: closed (periodic) B-spline loops traced as
# analytic round ribbons must match a finely tessellated swept-tube mesh of
# the same curves (normals view), and the ribbons must actually be uploaded
# (so the comparison cannot pass on a fallback).
#
# RIBBON_BACKEND=vk (default): the Vulkan ray-query path; skips (77) without a
# hardware ray-query device. RIBBON_BACKEND=hip: the HIP path; skips without
# a HIP device.
# RIBBON_BACKEND=cuda: the CUDA path (shared kernels); skips without a CUDA
# device.
# RIBBON_MODE=tubes: render without --ribbon-curves (the triangle-tube RT
# proxy) against the same reference, so curves cannot go missing from RT.
# RIBBON_MODE=oriented: the loops carry authored normals, so --ribbon-curves
# traces them as flat oriented strips; the reference is a strip mesh.
# RIBBON_MODE=color: per-vertex displayColor along the loops (albedo view)
# against the tube mesh with the same interpolated colors.
# RIBBON_MODE=tiny: the ribbon scene at 1/1000 scale (hair in meters).
#
# Also run via ctest: `ctest -R 'lusdview-(vk|hip|cuda)-ribbon-curves'`.
set -uo pipefail
SKIP=77

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
LUSDVIEW="${LUSDVIEW:-$REPO_ROOT/build/lusdview}"
LUSDVIEW_RENDER_TIMEOUT="${LUSDVIEW_RENDER_TIMEOUT:-240s}"
RIBBON_BACKEND="${RIBBON_BACKEND:-vk}"
RIBBON_MODE="${RIBBON_MODE:-ribbon}"
case "$RIBBON_MODE" in
  ribbon|oriented|color|tiny) MODE_FLAGS=(--ribbon-curves) ;;
  tubes) MODE_FLAGS=() ;;
  *) echo "FAIL: RIBBON_MODE must be ribbon, oriented, color, tiny or tubes"; exit 1 ;;
esac
VIEW=normals
[ "$RIBBON_MODE" = color ] && VIEW=albedo
case "$RIBBON_BACKEND" in
  vk) BACKEND_FLAGS=(--rt) ;;
  hip) BACKEND_FLAGS=(--hip) ;;
  cuda) BACKEND_FLAGS=(--cuda) ;;
  *) echo "FAIL: RIBBON_BACKEND must be vk, hip or cuda"; exit 1 ;;
esac

if [ ! -x "$LUSDVIEW" ]; then
  echo "SKIP: lusdview binary not found at $LUSDVIEW (set LUSDVIEW=...)"
  exit $SKIP
fi
if ! command -v python3 >/dev/null 2>&1; then
  echo "SKIP: python3 is required to build the scenes and compare captures"
  exit $SKIP
fi

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

CONFIG="$TMP/config.json"
echo '{"window_size":{"width":320,"height":320}}' > "$CONFIG"

# Two periodic cubic B-spline loops (constant width 0.16): as BasisCurves, and
# as a swept-circle tube mesh sampled from the same spline with radial
# (exact) vertex normals.
python3 - "$TMP/curves.usda" "$TMP/tubes.usda" "$RIBBON_MODE" <<'PY'
import math, sys

ORIENTED = sys.argv[3] == "oriented"
COLOR = sys.argv[3] == "color"
SC = 1e-3 if sys.argv[3] == "tiny" else 1.0

R = 0.08
CAM = ('''def Camera "Cam"
{
    float focalLength = 35
    float horizontalAperture = 36
    float verticalAperture = 36
    float2 clippingRange = (%.9g, %.9g)
    matrix4d xformOp:transform = ( (1, 0, 0, 0), (0, 0.8660254, -0.5, 0), (0, 0.5, 0.8660254, 0), (0, %.9g, %.9g, 1) )
    uniform token[] xformOpOrder = ["xformOp:transform"]
}
''') % (0.01 * SC, 100 * SC, 2.0 * SC, 3.4641016 * SC)

def loop(k, cx, cy, cz, rad, amp, n=10):
    pts = []
    for i in range(n):
        a = 2 * math.pi * i / n
        pts.append((cx + rad * math.cos(a), cy + amp * math.sin(k * a), cz + rad * math.sin(a)))
    return pts

loops = [loop(3, 0.0, 0.25, 0.0, 1.0, 0.25), loop(2, 0.2, -0.35, 0.1, 0.6, 0.2, 8)]

def ctrl_normals(P):
    # Authored per-vertex normals: toward the camera (+y, +z), tilted outward
    # by a varying amount so the strip twists along each loop.
    out = []
    n = len(P)
    for i, p in enumerate(P):
        a = 2 * math.pi * i / n
        tilt = 0.6 * math.sin(2 * a)
        v = (tilt * math.cos(a), 1.0, 0.5 + tilt * math.sin(a))
        l = math.sqrt(sum(c * c for c in v))
        out.append(tuple(c / l for c in v))
    return out

nloops = [ctrl_normals(P) for P in loops]

def ctrl_colors(P):
    # Strong variation from one control point to the next.
    n = len(P)
    return [(0.5 + 0.45 * math.cos(2 * math.pi * i / n), 0.5 + 0.45 * math.sin(4 * math.pi * i / n),
             0.9 if i % 2 else 0.1) for i in range(n)]

cloops = [ctrl_colors(P) for P in loops]

def bspline(P, s):
    # Uniform periodic cubic B-spline at s in [0, n).
    n = len(P)
    i = int(math.floor(s)) % n
    t = s - math.floor(s)
    w = ((1 - t) ** 3 / 6, (3 * t ** 3 - 6 * t ** 2 + 4) / 6,
         (-3 * t ** 3 + 3 * t ** 2 + 3 * t + 1) / 6, t ** 3 / 6)
    q = [P[(i - 1 + j) % n] for j in range(4)]
    return tuple(sum(w[j] * q[j][a] for j in range(4)) for a in range(3))

def sub(a, b): return (a[0] - b[0], a[1] - b[1], a[2] - b[2])
def cross(a, b): return (a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0])
def dot(a, b): return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]
def unit(a):
    l = math.sqrt(dot(a, a)); return (a[0] / l, a[1] / l, a[2] / l)

with open(sys.argv[1], "w") as f:
    f.write('#usda 1.0\n(\n    upAxis = "Y"\n)\n')
    f.write('def BasisCurves "Loops"\n{\n    uniform token type = "cubic"\n'
            '    uniform token basis = "bspline"\n    uniform token wrap = "periodic"\n')
    f.write('    int[] curveVertexCounts = [%s]\n' % ", ".join(str(len(l)) for l in loops))
    f.write('    point3f[] points = [%s]\n' % ", ".join(
        "(%.9g, %.9g, %.9g)" % tuple(SC * x for x in p) for l in loops for p in l))
    f.write('    float[] widths = [%.9g] (interpolation = "constant")\n' % (2 * R * SC))
    if COLOR:
        f.write('    color3f[] primvars:displayColor = [%s] (interpolation = "vertex")\n' % ", ".join(
            "(%.6f, %.6f, %.6f)" % p for l in cloops for p in l))
    if ORIENTED:
        f.write('    normal3f[] normals = [%s] (interpolation = "vertex")\n' % ", ".join(
            "(%.6f, %.6f, %.6f)" % p for l in nloops for p in l))
    f.write('}\n')
    f.write(CAM)

M, K = 64, 48  # samples per span, around the tube
pts, nrms, cols, counts, idx = [], [], [], [], []
for P, NP, CP in zip(loops, nloops, cloops):
    if ORIENTED:
        # Flat strip C(s) +- R b(s), b = normalize(N(s) x T(s)), N the
        # authored normals evaluated with the curve basis; shaded with the
        # strip normal T x b turned toward N (the camera side).
        n = len(P)
        N = n * M
        C = [bspline(P, n * j / N) for j in range(N)]
        base = len(pts)
        for j in range(N):
            T = unit(sub(C[(j + 1) % N], C[j - 1]))
            Nj = unit(bspline(NP, n * j / N))
            b = unit(cross(Nj, T))
            sn = unit(cross(T, b))
            if dot(sn, Nj) < 0:
                sn = (-sn[0], -sn[1], -sn[2])
            for e in (-1.0, 1.0):
                pts.append(tuple(C[j][x] + e * R * b[x] for x in range(3)))
                nrms.append(sn)
        for j in range(N):
            j1 = (j + 1) % N
            counts.append(4)
            idx += [base + 2 * j, base + 2 * j + 1, base + 2 * j1 + 1, base + 2 * j1]
        continue
    n = len(P)
    N = n * M
    C = [bspline(P, n * j / N) for j in range(N)]
    T = [unit(sub(C[(j + 1) % N], C[j - 1])) for j in range(N)]
    # Rotation-minimizing frames (closed loops: the twist only rotates the
    # ring's vertex order, the surface is the same).
    ref = (0.0, 1.0, 0.0) if abs(T[0][1]) < 0.9 else (1.0, 0.0, 0.0)
    b = unit(cross(T[0], ref))
    base = len(pts)
    for j in range(N):
        if j:
            b = sub(b, tuple(T[j][a] * dot(b, T[j]) for a in range(3)))
            b = unit(b)
        c = cross(T[j], b)
        col = bspline(CP, n * j / N)
        for k in range(K):
            a = 2 * math.pi * k / K
            d = tuple(math.cos(a) * b[x] + math.sin(a) * c[x] for x in range(3))
            pts.append(tuple(C[j][x] + R * d[x] for x in range(3)))
            nrms.append(d)
            cols.append(col)
    for j in range(N):
        for k in range(K):
            j1, k1 = (j + 1) % N, (k + 1) % K
            counts.append(4)
            idx += [base + j * K + k, base + j * K + k1, base + j1 * K + k1, base + j1 * K + k]

with open(sys.argv[2], "w") as f:
    f.write('#usda 1.0\n(\n    upAxis = "Y"\n)\n')
    f.write('def Mesh "Tubes"\n{\n    uniform token subdivisionScheme = "none"\n    uniform bool doubleSided = 1\n')
    f.write('    int[] faceVertexCounts = [%s]\n' % ", ".join(map(str, counts)))
    f.write('    int[] faceVertexIndices = [%s]\n' % ", ".join(map(str, idx)))
    f.write('    point3f[] points = [%s]\n' % ", ".join(
        "(%.9g, %.9g, %.9g)" % tuple(SC * x for x in p) for p in pts))
    if COLOR:
        f.write('    color3f[] primvars:displayColor = [%s] (interpolation = "vertex")\n' % ", ".join(
            "(%.6f, %.6f, %.6f)" % p for p in cols))
    f.write('    normal3f[] normals = [%s] (interpolation = "vertex")\n}\n' % ", ".join(
        "(%.6f, %.6f, %.6f)" % p for p in nrms))
    f.write(CAM)
PY

render() {
  # $1 = output, $2 = asset, rest = lusdview flags
  local out="$1" asset="$2"; shift 2
  timeout --kill-after=5s "$LUSDVIEW_RENDER_TIMEOUT" env -u DISPLAY -u WAYLAND_DISPLAY \
    LUSDVIEW_RT_ALLOW_COLD_COMPILE=1 \
    "$LUSDVIEW" --config "$CONFIG" --headless "${BACKEND_FLAGS[@]}" --frames 2 --size 320x320 \
    --no-grid --camera /Cam --mode "$VIEW" "$@" --screenshot "$out" "$asset" 2>&1
}

log="$(render "$TMP/ribbon.ppm" "$TMP/curves.usda" "${MODE_FLAGS[@]}")"
echo "$log" | grep -E "caps:|ribbon|tube|HIP RT wrote|CUDA RT wrote|error" | sort -u
if [ "$RIBBON_BACKEND" = vk ]; then
  if ! grep -Eq "caps: v1 .*rt=hardware" <<< "$log"; then
    echo "SKIP: no hardware Vulkan ray query in this environment"
    exit $SKIP
  fi
  uploaded="vk: --ribbon-curves: '/Loops'"
  [ "$RIBBON_MODE" = oriented ] && uploaded="vk: --ribbon-curves: '/Loops' [0-9]* oriented segments"
elif [ "$RIBBON_BACKEND" = cuda ]; then
  if ! grep -q "CUDA RT wrote" <<< "$log"; then
    echo "SKIP: no CUDA device or runtime in this environment"
    exit $SKIP
  fi
  uploaded="CUDA --ribbon-curves: "
else
  if ! grep -q "HIP RT wrote" <<< "$log"; then
    echo "SKIP: no HIP device or runtime in this environment"
    exit $SKIP
  fi
  uploaded="analytic ribbon segments (--ribbon-curves)"
fi
if [ "$RIBBON_MODE" != tubes ] && ! grep -q "$uploaded" <<< "$log"; then
  echo "FAIL: the loops were not uploaded as analytic ribbons"
  exit 1
fi
if ! render "$TMP/tubes.ppm" "$TMP/tubes.usda" > "$TMP/tubes.log"; then
  cat "$TMP/tubes.log"
  echo "FAIL: tube-mesh reference render failed"
  exit 1
fi

python3 - "$TMP/ribbon.ppm" "$TMP/tubes.ppm" <<'PY'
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

w, h, rib = read_ppm(sys.argv[1])
_, _, ref = read_ppm(sys.argv[2])
bg = tuple(ref[0:3])
covered = sum(1 for i in range(0, len(ref), 3) if tuple(ref[i:i + 3]) != bg)
diff = sum(1 for i in range(0, len(rib), 3)
           if max(abs(rib[i] - ref[i]), abs(rib[i + 1] - ref[i + 1]),
                  abs(rib[i + 2] - ref[i + 2])) > 32)
print("curves vs tube mesh: %d of %d covered pixels differ (>32/255)" % (diff, covered))
if covered < 3000:
    raise SystemExit("FAIL: the reference tubes cover too little of the frame (%d px)" % covered)
# Silhouette anti-aliasing and the tube's 48-gon facets account for a thin
# outline; a wrong surface (flat strip, flipped or missing pieces) differs
# over a large part of the tubes.
if diff > 0.08 * covered:
    raise SystemExit("FAIL: ribbons do not match the swept-tube reference")
print("PASS")
PY
