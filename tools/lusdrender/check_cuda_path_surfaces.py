#!/usr/bin/env python3
"""lusdrender -cuda --path-trace: light of an image dome, and opacity, against known values.

check_cuda_path_surfaces.py LUSDRENDER OUTDIR        (exit code 77: no CUDA, skipped)

- a matte floor under a small latlong image, over the same under a constant dome, is the
  image's irradiance, integrated here;
- so is the image turned until its bright patch crosses the seam;
- UsdPreviewSurface opacity: what a card shows is linear in the opacity, for matte and metal,
  "transparent" and "presence"; at opacity 0 presence is invisible and transparent metal is not;
- a floor under a see-through roof gets the light that the roof lets through;
- --pt-opacity glass still makes glass of it.
"""
import math, os, struct, subprocess, sys, zlib

BIN, OUT = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
os.makedirs(OUT, exist_ok=True)
N, bad, count = 48, 0, 0


def exr(path):  # an RGB(A) half or float scanline image, uncompressed or ZIP: rows of (r, g, b)
    d = open(path, "rb").read(); at = 8; head = {}
    while d[at]:
        e = d.index(0, at); name = d[at:e].decode(); t = d.index(0, e + 1); n, = struct.unpack_from("<i", d, t + 1)
        head[name] = d[t + 5:t + 5 + n]; at = t + 5 + n
    channels, q, c = [], 0, head["channels"]
    while c[q]:
        e = c.index(0, q); channels.append((c[q:e].decode(), struct.unpack_from("<i", c, e + 1)[0])); q = e + 17
    x0, y0, x1, y1 = struct.unpack("<4i", head["dataWindow"]); w, h = x1 - x0 + 1, y1 - y0 + 1
    comp = head["compression"][0]; lines = {0: 1, 2: 1, 3: 16}[comp]
    rows = [None] * h
    for o in struct.unpack_from("<%dQ" % ((h + lines - 1) // lines), d, at + 1):
        y, n = struct.unpack_from("<ii", d, o); raw = d[o + 8:o + 8 + n]; y -= y0
        k = min(lines, h - y); size = k * w * sum({1: 2, 2: 4}[t] for _, t in channels)
        if comp and n < size:
            b = bytearray(zlib.decompress(raw))
            for i in range(1, len(b)): b[i] = (b[i - 1] + b[i] - 128) & 255
            half = (len(b) + 1) // 2; raw = bytearray(len(b)); raw[0::2] = b[:half]; raw[1::2] = b[half:]
        q = 0
        for j in range(k):
            line = {}
            for name, t in channels:
                line[name] = struct.unpack_from("<%d%s" % (w, {1: "e", 2: "f"}[t]), raw, q); q += w * {1: 2, 2: 4}[t]
            rows[y + j] = list(zip(line["R"], line["G"], line["B"]))
    return rows


def check(what, got, want, limit):
    global bad
    ok = abs(got - want) <= limit; bad += not ok
    print("%-66s %.4f, want %.4f +- %.4f %s" % (what, got, want, limit, "ok" if ok else "FAIL"), flush=True)


W, H = 64, 32
def pixel(x, y):
    return (40, 30, 20) if 40 <= x < 44 and 8 <= y < 11 else (0.3 + 0.3 * y / H, 0.4, 0.6 - 0.3 * y / H)


def rgbe(c):
    m, e = math.frexp(max(c)); return bytes([min(255, int(v * m * 256 / max(c))) for v in c] + [e + 128])


def write(path, shift):
    with open(path, "wb") as f:
        f.write(b"#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y %d +X %d\n" % (H, W))
        for y in range(H):
            for x in range(W): f.write(rgbe(pixel((x + shift) % W, y)))


def irradiance(c):  # over that of a constant 1, of texels blended between their centres
    v = [[(lambda b: (b[c] + 0.5) * 2.0 ** (b[3] - 136))(rgbe(pixel(x, y))) for x in range(W)] for y in range(H)]
    row = [sum(r) / W for r in v]  # the azimuth does not matter to a floor
    e = z = 0; n = 64
    for j in range(H * n // 2):
        t = (j + 0.5) / n - 0.5; y = max(0, math.floor(t)); f = max(0, t - y); a = math.pi * (j + 0.5) / (H * n)
        k = math.sin(a) * math.cos(a); e += k * (row[y] * (1 - f) + row[min(y + 1, H - 1)] * f); z += k
    return e / z


def render(body, camera, *args, spp=1024):
    global count
    count += 1; name = os.path.join(OUT, "s%d" % count)
    open(name + ".usda", "w").write('''#usda 1.0
( defaultPrim = "W"
  upAxis = "Y" )
def Xform "W" {
%s
 def Camera "cam" { %s
  float focalLength = 50
  float horizontalAperture = 36
  float verticalAperture = 36
  float2 clippingRange = (0.01, 100000) }
}
''' % (body, camera))
    r = subprocess.run([BIN, name + ".usda", name + ".png", "-w", str(N), "-height", str(N), "-cuda", "--path-trace",
                        "--pt-samples", str(spp), "--pt-variance", "0", "-disableCameraLight",
                        "-camera", "/W/cam", "--linear-output", name + ".exr", *args],
                       capture_output=True, text=True, errors="replace")
    if r.returncode or not os.path.exists(name + ".exr"):
        if count == 1 and ("CUDA" in r.stderr or "cuda" in r.stderr):
            print("SKIP: no CUDA:", r.stderr[-300:]); sys.exit(77)
        raise SystemExit("FAIL: render %d\n%s" % (count, r.stderr[-1500:]))
    return exr(name + ".exr")


def mean(a, c=1, x=(20, 28), y=(20, 28)):
    return sum(a[j][i][c] for j in range(*y) for i in range(*x)) / ((x[1] - x[0]) * (y[1] - y[0]))


def dome(image=""):
    return ' def DomeLight "dome" { float inputs:intensity = 1\n%s }\n' % ('  asset inputs:texture:file = @%s@' % image if image else "")


def quad(name, points, material):
    return ''' def Mesh "%s" ( prepend apiSchemas = ["MaterialBindingAPI"] ) { int[] faceVertexCounts = [4]
  int[] faceVertexIndices = [0, 1, 2, 3]
  uniform bool doubleSided = 1
  uniform token subdivisionScheme = "none"
  point3f[] points = %s
  rel material:binding = </W/%s_m> }
 def Material "%s_m" { token outputs:surface.connect = </W/%s_m/S.outputs:surface>
  def Shader "S" { uniform token info:id = "UsdPreviewSurface"
%s
   token outputs:surface } }
''' % (name, points, name, name, name, material)


def paint(opacity, metal=0, mode="transparent", colour="(0.6, 0.3, 0.2)", extra=""):
    return '''   color3f inputs:diffuseColor = %s
   float inputs:roughness = 0.6
   float inputs:metallic = %g
   float inputs:opacity = %g
   token inputs:opacityMode = "%s"
%s''' % (colour, metal, opacity, mode, extra)


FLOOR = "[(-900, 0, -900), (-900, 0, 900), (900, 0, 900), (900, 0, -900)]"
matte = paint(1, colour="(0.5, 0.5, 0.5)", extra="   int inputs:useSpecularWorkflow = 1\n   color3f inputs:specularColor = (0, 0, 0)")
DOWN = '''double3 xformOp:translate = (0, 5, 0)
  double3 xformOp:rotateXYZ = (-90, 0, 0)
  uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:rotateXYZ"]'''
write(os.path.join(OUT, "sky.hdr"), 0); write(os.path.join(OUT, "seam.hdr"), 42)  # the patch in columns 62 to 1
ALL = dict(x=(0, N), y=(0, N))
one = render(dome() + quad("f", FLOOR, matte), DOWN)
for file in ("sky", "seam"):
    lit = render(dome(os.path.join(OUT, file + ".hdr")) + quad("f", FLOOR, matte), DOWN, spp=4096)
    for c in range(3): check("floor under an image dome, %s, channel %d" % (file, c), mean(lit, c, **ALL) / mean(one, c, **ALL), irradiance(c), 0.006)
CARD, AHEAD = "[(-3, -3, -5), (3, -3, -5), (3, 3, -5), (-3, 3, -5)]", ""
GLOW = quad("g", "[(-90, -90, -50), (90, -90, -50), (90, 90, -50), (-90, 90, -50)]", paint(1, colour="(0, 0, 0)", extra="   color3f inputs:emissiveColor = (1, 1, 1)"))  # the camera does not see the dome
glow = mean(render(dome() + GLOW, AHEAD))
for mode in ("transparent", "presence"):
    for metal in (0, 1):
        v = {o: mean(render(dome() + GLOW + quad("c", CARD, paint(o, metal, mode)), AHEAD)) for o in (0, 0.3, 0.7, 1)}
        what = "%s %s card, opacity " % (mode, "metal" if metal else "matte")
        for o in (0.3, 0.7): check(what + "%g" % o, v[o], v[0] + o * (v[1] - v[0]), 0.012)
        if mode == "presence": check(what + "0: what is behind", v[0], glow, 0.012)
        elif metal: check(what + "0: that and all of the reflection", v[0], glow + v[1], 0.012)

ROOF = "[(-900, 10, -900), (900, 10, -900), (900, 10, 900), (-900, 10, 900)]"
dark = matte.replace("(0.5, 0.5, 0.5)", "(0.05, 0.05, 0.05)")
roof = lambda o: mean(render(dome() + quad("f", FLOOR, dark) + quad("r", ROOF, paint(o, 0, "presence", "(0, 0, 0)")), DOWN, spp=4096), x=(0, N), y=(0, N))
v = {o: roof(o) for o in (0, 0.5, 1)}
check("floor under a half open roof, over an open one", v[0.5] / v[0], 0.5 * (1 + v[1] / v[0]), 0.015)

g = mean(render(dome() + quad("c", CARD, paint(0.5)), AHEAD, "--pt-opacity", "glass"))
check("--pt-opacity glass: a clear pane under an even sky", g, 1, 0.1)
print("FAILED: %d" % bad if bad else "all path-traced surface checks passed")
sys.exit(bad != 0)
