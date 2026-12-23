#!/usr/bin/env bash
# -memProfile must not change what curves look like, and -maxMem must stop a
# curve build that cannot fit. CPU only.
#
#   speed, balanced    the same image, byte for byte, in one chunk or in many
#                      (but for the seam of closed curves)
#   compact            the same image but for isolated silhouette pixels
#   colours            per-curve displayColor stays on its curve, next to curves
#                      too short to draw and for HermiteCurves
#   -maxMem            balanced stops and names compact, compact fits, auto
#                      takes compact
set -uo pipefail
SKIP=77
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
LUSDRENDER="${1:-${LUSDRENDER:-$REPO_ROOT/build/tools/lusdrender/lusdrender}}"
if [ ! -x "$LUSDRENDER" ]; then
  echo "SKIP: lusdrender binary not found at $LUSDRENDER"; exit "$SKIP"
fi
if ! command -v python3 >/dev/null 2>&1; then
  echo "SKIP: python3 is required"; exit "$SKIP"
fi
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
python3 - "$LUSDRENDER" "$TMP" <<'PY'
import math, struct, subprocess, sys, zlib
from concurrent.futures import ThreadPoolExecutor
exe, tmp = sys.argv[1:]
W, H = 240, 120
KINDS = [("bezier", "nonperiodic"), ("bezier", "periodic"), ("bspline", "nonperiodic"),
         ("bspline", "periodic"), ("bspline", "pinned"), ("catmullRom", "nonperiodic"),
         ("catmullRom", "periodic"), ("catmullRom", "pinned"), ("hermite", "")]
COLORS = [(0.9, 0.1, 0.1), (0.1, 0.8, 0.1), (0.1, 0.2, 0.9), (0.9, 0.8, 0.1), (0.8, 0.1, 0.8)]

def counts(kind, short):
    b, w = kind
    if b == "bezier": c = [6, 9, 6, 6, 9] if w == "periodic" else [7, 4, 10, 7, 4]
    else: c = [6, 4, 8, 5, 7]
    return c[:2] + [2] + c[2:] if short else c  # two points: no cubic span

def varying(kind, n):
    b, w = kind
    if w == "pinned": return n
    if w == "periodic": return n // (3 if b == "bezier" else 1)
    return 1 if n < 4 else (n - 4) // (3 if b == "bezier" else 1) + 2

def scene(path, kind, widths, colors, short=False, inst=False, split=False):
    cs, slot = counts(kind, short), 0
    curves = []
    for n in cs:
        drawn = not (short and n == 2)
        c = slot
        slot += drawn
        if kind[1] == "periodic":
            P = [(c * 2.4 + math.cos(2 * math.pi * i / n), math.sin(2 * math.pi * i / n), 0.1 * i) for i in range(n)]
        else:
            P = [(c * 2.4 + 0.6 * math.sin(i * 1.7), -1.2 + 2.4 * i / (n - 1), 0.3 * math.cos(i)) for i in range(n)]
        m = {"vertex": n, "varying": varying(kind, n), "constant": 1}[widths]
        wd = [0.08 + 0.05 * c + 0.12 * ((i * 7) % 3) for i in range(m)]
        curves.append((n, P, wd, COLORS[c] if drawn else (1, 1, 1)))
    v3 = lambda a: ", ".join("(%.6f, %.6f, %.6f)" % p for p in a)
    with open(path, "w") as f:
        f.write('#usda 1.0\n(\n    upAxis = "Y"\n)\n')
        if inst:
            f.write('def PointInstancer "I"\n{\n    point3f[] positions = [(0, 0, 0), (0.7, 2.6, -1)]\n'
                    '    int[] protoIndices = [0, 0]\n    rel prototypes = [</I/P>]\n    def Xform "P"\n    {\n')
        for g, group in enumerate([[c] for c in curves if not (short and c[0] == 2)] if split else [curves]):
            f.write('def %s "C%d"\n{\n' % ("HermiteCurves" if kind[0] == "hermite" else "BasisCurves", g))
            if kind[0] == "hermite":
                f.write("    vector3f[] tangents = [%s]\n" % v3([(0.6, 0.5, 0.2)] * sum(c[0] for c in group)))
            else:
                f.write('    uniform token type = "cubic"\n    uniform token basis = "%s"\n    uniform token wrap = "%s"\n' % kind)
            f.write("    int[] curveVertexCounts = %s\n    point3f[] points = [%s]\n" %
                    ([c[0] for c in group], v3([p for c in group for p in c[1]])))
            w = group[0][2] if widths == "constant" else [w for c in group for w in c[2]]
            f.write('    float[] widths = [%s] ( interpolation = "%s" )\n' % (", ".join("%.5f" % x for x in w), widths))
            col = {"constant": [COLORS[0]], "uniform": [c[3] for c in group],
                   "vertex": [c[3] for c in group for _ in range(c[0])]}[colors]
            f.write('    color3f[] primvars:displayColor = [%s] ( interpolation = "%s" )\n}\n' % (v3(col), colors))
        if inst: f.write("    }\n}\n")
        f.write('def Camera "Cam"\n{\n    float focalLength = 50\n    float horizontalAperture = 45\n'
                '    float verticalAperture = 22.5\n    float2 clippingRange = (0.1, 100)\n'
                '    double3 xformOp:translate = (4.8, 0.3, 14)\n'
                '    uniform token[] xformOpOrder = ["xformOp:translate"]\n}\n')

def read_png(path):
    d = open(path, "rb").read(); pos, idat = 8, b""
    while pos < len(d):
        n, t = struct.unpack(">I4s", d[pos:pos + 8]); body = d[pos + 8:pos + 8 + n]; pos += n + 12
        if t == b"IHDR": w, h, depth, ct = struct.unpack(">IIBB", body[:10])
        if t == b"IDAT": idat += body
    assert depth == 8
    c = {2: 3, 6: 4, 0: 1}[ct]; raw = zlib.decompress(idat); st = w * c; prev = bytearray(st); rows = []
    for y in range(h):
        ft = raw[y * (st + 1)]; r = bytearray(raw[y * (st + 1) + 1:(y + 1) * (st + 1)])
        for i in range(st):
            a = r[i - c] if i >= c else 0; b = prev[i]; q = prev[i - c] if i >= c else 0
            if ft == 1: r[i] = (r[i] + a) & 255
            elif ft == 2: r[i] = (r[i] + b) & 255
            elif ft == 3: r[i] = (r[i] + (a + b) // 2) & 255
            elif ft == 4:
                p = a + b - q; pa, pb, pc = abs(p - a), abs(p - b), abs(p - q)
                r[i] = (r[i] + (a if pa <= pb and pa <= pc else b if pb <= pc else q)) & 255
        prev = r; rows.append(bytes(r))
    return w, h, c, b"".join(rows)

def run(usd, out, *args):
    return subprocess.run([exe, usd, out, "-w", str(W), "-height", str(H), "-camera", "/Cam", "-rtPreview", *args],
                          capture_output=True, text=True)

def render(usd, tag, *args):
    out = "%s.%s.png" % (usd[:-5], tag)
    r = run(usd, out, *args)
    if r.returncode: raise SystemExit("FAIL: render %s %s\n%s" % (usd, args, r.stderr[-1500:]))
    w, h, c, px = read_png(out)
    assert (w, h) == (W, H)
    return px if c == 3 else bytes(b for i, b in enumerate(px) if i % 4 != 3)

def diff(a, b, tol=16): return sum(max(abs(a[i + k] - b[i + k]) for k in range(3)) > tol for i in range(0, len(a), 3))

def case(job):
    kind, widths, colors, short, inst = job
    name = "-".join([*kind, widths, colors] + ["short"] * short + ["inst"] * inst)
    usd = "%s/%s.usda" % (tmp, name)
    scene(usd, kind, widths, colors, short, inst)
    ref = render(usd, "ref", "-memProfile", "balanced")
    cover = sum(ref[i:i + 3] != ref[:3] for i in range(0, len(ref), 3))
    bad = [] if cover > 200 else ["coverage"]
    chunks = render(usd, "chunks", "-memProfile", "balanced", "-curveChunk", "1")
    if render(usd, "speed", "-memProfile", "speed") != ref: bad.append("speed")
    if render(usd, "speed-chunks", "-memProfile", "speed", "-curveChunk", "1") != chunks: bad.append("speed-chunks")
    # The two ends of a closed curve are hit at the same distance: which one wins
    # depends on the tree.
    if chunks != ref and (kind[1] != "periodic" or diff(ref, chunks, 0) > 5): bad.append("chunks")
    limit = max(3, cover // 200)
    d = [diff(ref, render(usd, "compact%d" % i, "-memProfile", "compact", *a))
         for i, a in enumerate(([], ["-curveChunk", "1"]))]
    if max(d) > limit: bad.append("compact")
    if colors != "constant" and not inst and widths != "constant":
        # one prim per curve has nothing to misplace
        one = usd[:-5] + "-one.usda"
        scene(one, kind, widths, colors, short, inst, split=True)
        d.append(diff(ref, render(one, "ref", "-memProfile", "balanced")))
        if d[-1] > limit: bad.append("colours")
    return name, cover, d, bad

jobs = [(k, w, c, False, False) for k in KINDS for w, c in
        (("vertex", "uniform"), ("varying", "vertex"), ("constant", "constant")) if not (k[0] == "hermite" and w == "varying")]
jobs += [(k, "vertex", "uniform", True, False) for k in KINDS if k[0] != "hermite" and k[1] == "nonperiodic"]
jobs += [(k, w, "constant", False, True) for k in KINDS for w in ("vertex", "constant")]
failed = 0
with ThreadPoolExecutor(4) as ex:
    for name, cover, d, bad in ex.map(case, jobs):
        failed += bool(bad)
        print("%-48s covered %5d differ %s%s" % (name, cover, d, "  FAIL " + ",".join(bad) if bad else ""))

# 5000 spans of 1024 segments: over 0.5 GiB stored, far less as control points.
big = tmp + "/big.usda"
with open(big, "w") as f:
    n = 5003
    f.write('#usda 1.0\ndef BasisCurves "C"\n{\n    uniform token type = "cubic"\n    uniform token basis = "bspline"\n'
            '    int[] curveVertexCounts = [%d]\n    float[] widths = [0.02] ( interpolation = "constant" )\n    point3f[] points = [%s]\n}\n'
            'def Camera "Cam"\n{\n    double3 xformOp:translate = (0, 0, 10)\n    uniform token[] xformOpOrder = ["xformOp:translate"]\n}\n' %
            (n, ", ".join("(%.5f, %.5f, 0)" % (2 * math.sin(i * 0.37), 2 * math.cos(i * 0.053)) for i in range(n))))
def cap(profile): return run(big, tmp + "/big-%s.png" % profile, "-hermiteSegments", "1024", "-stats", "-maxMem", "0.45", "-memProfile", profile)
r = run(big, tmp + "/default.png", "-stats")
if r.returncode or "memory profile: compact," not in r.stderr:
    failed += 1; print("FAIL: the default is not compact\n" + r.stderr[-800:])
for profile, ok, words in (("balanced", False, "use -memProfile compact"), ("speed", False, "use -memProfile balanced"),
                           ("compact", True, "memory profile: compact,"), ("auto", True, "memory profile: compact (auto)")):
    r = cap(profile)
    good = (r.returncode == 0) == ok and words in r.stderr
    failed += not good
    print("-maxMem with %-9s %s%s" % (profile, "renders" if r.returncode == 0 else "stops", "" if good else "  FAIL\n" + r.stderr[-800:]))
# The same curve, only in a prototype nested in another prototype.
nested = tmp + "/nested.usda"
with open(big) as f: text = f.read()
curve, camera = text[len("#usda 1.0\n"):].split("def Camera", 1)
inst = ('def PointInstancer "%s"\n{\n    point3f[] positions = [(0, 0, 0)]\n    int[] protoIndices = [0]\n'
        '    rel prototypes = [<%s>]\n    def Xform "P"\n    {\n%s    }\n}\n')
with open(nested, "w") as f:
    f.write("#usda 1.0\n" + inst % ("Outer", "/Outer/P", inst % ("Inner", "/Outer/P/Inner/P", curve)) +
            "def Camera" + camera)
r = run(nested, tmp + "/nested.png", "-hermiteSegments", "1024", "-stats", "-maxMem", "0.45", "-memProfile", "auto")
if r.returncode or "memory profile: compact (auto), 5120000 curve" not in r.stderr:
    failed += 1; print("FAIL: auto misses nested curves\n" + r.stderr[-800:])
if run(big, tmp + "/x.png", "-memProfile", "tiny").returncode == 0:
    failed += 1; print("FAIL: accepted an unknown profile")
if failed: raise SystemExit("FAIL: %d case(s)" % failed)
print("PASS")
PY
