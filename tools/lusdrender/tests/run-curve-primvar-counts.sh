#!/usr/bin/env bash
# Curve widths and normals must land on the right curve and the right end, for
# every type / basis / wrap and for vertex and varying data. CPU only.
#
# Renders that must agree:
#   split    several curves in one prim vs. one prim per curve
#   reverse  every curve authored back to front
#   storm    pinned cubics: the n - 2 varying values Storm reads vs. the same
#            values written out to the n of the USD schema
#   inst     round curves as a PointInstancer prototype vs. drawn directly
#   const    one constant width vs. the same width on every point, also for
#            HermiteCurves, directly and instanced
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
KINDS = [("linear", "bezier", "nonperiodic"), ("linear", "bezier", "periodic"),
         ("cubic", "bezier", "nonperiodic"), ("cubic", "bezier", "periodic"),
         ("cubic", "bspline", "nonperiodic"), ("cubic", "bspline", "periodic"),
         ("cubic", "bspline", "pinned"), ("cubic", "catmullRom", "nonperiodic"),
         ("cubic", "catmullRom", "periodic"), ("cubic", "catmullRom", "pinned")]

def counts(kind):
    t, b, w = kind
    if t == "cubic" and b == "bezier":
        return [6, 9, 6] if w == "periodic" else [7, 4, 10]
    return [6, 4, 8]

def varying_count(kind, n):  # USD schema table
    t, b, w = kind
    if t == "linear": return n
    step = 3 if b == "bezier" else 1
    if w == "periodic": return n // step
    if w == "pinned": return n
    return (n - 4) // step + 2

def curve(kind, c, n):
    if kind[2] == "periodic":
        return [((c * 3.0) + math.cos(2 * math.pi * i / n), math.sin(2 * math.pi * i / n), 0.0)
                for i in range(n)]
    return [(c * 3.0 + 0.5 * math.sin(i * 1.3), -1.2 + 2.4 * i / (n - 1), 0.0) for i in range(n)]

def width(c, i, n): return 0.08 + 0.09 * c + 0.4 * (i / max(n - 1, 1)) ** 2
def normal(c, i, n):
    a = 0.3 * c + 1.1 * i / max(n - 1, 1)
    return (math.sin(a), 0.0, math.cos(a))

def reverse(kind, a, varying=False):
    if kind[2] != "periodic": return a[::-1]
    if varying and kind[0] == "cubic" and kind[1] != "bezier":
        # Span 0 runs from point 1 to point 2: value e belongs to point e + 1.
        return [a[(len(a) - 2 - e) % len(a)] for e in range(len(a))]
    return [a[0]] + a[:0:-1]

def scene(path, kind, interp, oriented, split=False, rev=False, storm=None, inst=False, wide=None):
    curves = []
    for c, n in enumerate(counts(kind)):
        m = n if interp == "vertex" else varying_count(kind, n)
        P = curve(kind, c, n)
        W = [width(c, i, m) for i in range(m)]
        N = [normal(c, i, m) for i in range(m)]
        if storm:
            k = max(n - 4, 0) + 2
            W, N = W[:k], N[:k]
            if storm == "schema":
                at = [min(max(i - 1, 0), k - 1) for i in range(n)]
                W, N = [W[i] for i in at], [N[i] for i in at]
        if rev:
            v = interp == "varying"
            P, W, N = reverse(kind, P), reverse(kind, W, v), reverse(kind, N, v)
        curves.append((P, W, N))
    groups = [[c] for c in curves] if split else [curves]
    v3 = lambda a: ", ".join("(%.7f, %.7f, %.7f)" % p for p in a)
    with open(path, "w") as f:
        f.write('#usda 1.0\n(\n    upAxis = "Y"\n)\n')
        if inst:
            f.write('def PointInstancer "I"\n{\n    point3f[] positions = [(0, 0, 0)]\n    int[] protoIndices = [0]\n'
                    '    rel prototypes = [</I/P>]\n    def Xform "P"\n    {\n')
        for g, cs in enumerate(groups):
            f.write('def %s "C%d"\n{\n' % ("HermiteCurves" if kind[0] == "hermite" else "BasisCurves", g))
            if kind[0] == "hermite":
                f.write("    vector3f[] tangents = [%s]\n" % v3([(-0.6, -0.5, 0.0) if rev else (0.6, 0.5, 0.0) for c in cs for p in c[0]]))
            else:
                f.write('    uniform token type = "%s"\n    uniform token basis = "%s"\n'
                        '    uniform token wrap = "%s"\n' % kind)
            f.write("    int[] curveVertexCounts = %s\n" % [len(c[0]) for c in cs])
            f.write("    point3f[] points = [%s]\n" % v3([p for c in cs for p in c[0]]))
            if wide:
                n = sum(len(c[0]) for c in cs)
                f.write('    float[] widths = [%s] ( interpolation = "%s" )\n' %
                        (", ".join(["0.25"] * (1 if wide == "constant" else n)), wide))
            else: f.write('    float[] widths = [%s] ( interpolation = "%s" )\n' %
                    (", ".join("%.7f" % w for c in cs for w in c[1]), interp))
            if oriented:
                f.write('    normal3f[] normals = [%s] ( interpolation = "%s" )\n' %
                        (v3([p for c in cs for p in c[2]]), interp))
            f.write("}\n")
        if inst: f.write("    }\n}\n")
        # Fixed view: auto-framing pads by each prim's widest curve.
        f.write('def Camera "Cam"\n{\n    float focalLength = 50\n    float horizontalAperture = 45\n'
                '    float verticalAperture = 18\n    float2 clippingRange = (0.1, 100)\n'
                '    double3 xformOp:translate = (3, 0, 12)\n'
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

def render(name, *a, **k):
    scene("%s/%s.usda" % (tmp, name), *a, **k)
    r = subprocess.run([exe, "-ribbonMode", "quad", "%s/%s.usda" % (tmp, name), "%s/%s.png" % (tmp, name),
                        "-w", "300", "-height", "120", "-camera", "/Cam"], capture_output=True, text=True)
    if r.returncode: raise SystemExit("FAIL: render %s\n%s" % (name, r.stderr[-1500:]))
    return read_png("%s/%s.png" % (tmp, name))

def case(job):
    kind, interp, oriented = job
    name = "-".join(kind) + "-" + interp + ("-normals" if oriented else "")
    ref = render(name, kind, interp, oriented)
    w, h, c, a = ref
    bg = a[:3]
    cover = sum(a[i:i + 3] != bg for i in range(0, len(a), c))
    def diff(b, a=a):
        return sum(max(abs(a[i + k] - b[3][i + k]) for k in range(3)) > 24 for i in range(0, len(a), c))
    res = {"split": diff(render(name + "-split", kind, interp, oriented, split=True)),
           "reverse": diff(render(name + "-rev", kind, interp, oriented, rev=True))}
    if not oriented:
        res["inst"] = diff(render(name + "-inst", kind, interp, oriented, inst=True))
    if not oriented and interp == "vertex":
        wide = [render(name + "-" + w + str(i), kind, interp, oriented, inst=i, wide=w)[3]
                for i in (False, True) for w in ("constant", "vertex")]
        res["const"] = diff((0, 0, 0, wide[0]), wide[1])
        res["const inst"] = max(diff((0, 0, 0, w), wide[1]) for w in wide[2:])
    if kind[2] == "pinned" and interp == "varying":
        s = render(name + "-storm", kind, interp, oriented, storm="storm")
        res["storm"] = diff(s, render(name + "-schema", kind, interp, oriented, storm="schema")[3])
    return name, cover, res

jobs = [(k, i, o) for k in KINDS for i in ("vertex", "varying") for o in (False, True)]
jobs.append((("hermite", "", ""), "vertex", False))
bad = 0
with ThreadPoolExecutor(4) as ex:
    for name, cover, res in ex.map(case, jobs):
        # Only isolated silhouette pixels may differ.
        fail = [k for k, v in res.items() if v > max(4, cover * 0.01)]
        if cover < 300: fail.append("coverage")
        if fail: bad += 1
        print("%-44s covered %5d  %s%s" % (name, cover, res, "  FAIL " + ",".join(fail) if fail else ""))
if bad: raise SystemExit("FAIL: %d of %d curve primvar cases" % (bad, len(jobs)))
print("PASS")
PY
