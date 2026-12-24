#!/usr/bin/env python3
"""lusdrender --path-trace on a GPU: domes, opacity and back faces against known values.

check_gpu_path_surfaces.py LUSDRENDER OUTDIR -cuda|-vkr      (exit code 77: no such device, skipped)

- a matte floor under a small latlong image, over the same under a constant dome, is the
  image's irradiance, integrated here;
- so is the image turned until its bright patch crosses the seam;
- UsdPreviewSurface opacity: what a card shows is linear in the opacity, for matte and metal,
  "transparent" and "presence"; at opacity 0 presence is invisible and transparent metal is not;
- a floor under a see-through roof gets the light that the roof lets through;
- the camera sees the dome with -enableDomeLightVisibility, right way round, and not without;
- the camera looks through back faces of a single-sided mesh, light does not;
- -cuda --pt-opacity glass still makes glass of it.
"""
import math, os, subprocess, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from read_exr import exr  # noqa: E402

BIN, OUT, GPU = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2]), sys.argv[3]
os.makedirs(OUT, exist_ok=True)
N, bad, count = 48, 0, 0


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
    r = subprocess.run([BIN, name + ".usda", name + ".png", "-w", str(N), "-height", str(N), GPU, "--path-trace",
                        "--pt-samples", str(spp), "--pt-variance", "0", "-disableCameraLight",
                        "-camera", "/W/cam", "--linear-output", name + ".exr", *args],
                       capture_output=True, text=True, errors="replace")
    if r.returncode or not os.path.exists(name + ".exr"):
        if count == 1:
            print("SKIP: no %s:" % GPU, r.stderr[-300:]); sys.exit(77)
        raise SystemExit("FAIL: render %d\n%s" % (count, r.stderr[-1500:]))
    return exr(name + ".exr")


def mean(a, c=1, x=(20, 28), y=(20, 28)):
    return sum(a[j][i][c] for j in range(*y) for i in range(*x)) / ((x[1] - x[0]) * (y[1] - y[0]))


def dome(image=""):
    return ' def DomeLight "dome" { float inputs:intensity = 1\n%s }\n' % ('  asset inputs:texture:file = @%s@' % image if image else "")


def quad(name, points, material, sides=1):
    return ''' def Mesh "%s" ( prepend apiSchemas = ["MaterialBindingAPI"] ) { int[] faceVertexCounts = [4]
  int[] faceVertexIndices = [0, 1, 2, 3]
  uniform bool doubleSided = %d
  uniform token subdivisionScheme = "none"
  point3f[] points = %s
  rel material:binding = </W/%s_m> }
 def Material "%s_m" { token outputs:surface.connect = </W/%s_m/S.outputs:surface>
  def Shader "S" { uniform token info:id = "UsdPreviewSurface"
%s
   token outputs:surface } }
''' % (name, sides, points, name, name, name, material)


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

SPECK = quad("c", "[(-9, -9, 9), (-8, -9, 9), (-8, -8, 9), (-9, -8, 9)]", matte)  # behind the camera
check("the dome, not asked for", mean(render(dome() + SPECK, AHEAD)), 0, 0.001)
check("the dome, asked for", mean(render(dome() + SPECK, AHEAD, "-enableDomeLightVisibility")), 1, 0.005)
check("the dome, asked for and hidden", mean(render(dome() + SPECK, AHEAD, "-enableDomeLightVisibility", "-hideDome")), 0, 0.001)
with open(os.path.join(OUT, "ramp.hdr"), "wb") as f:  # red grows to the right, green downwards
    f.write(b"#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y %d +X %d\n" % (H, W))
    for y in range(H):
        for x in range(W): f.write(rgbe((0.2 + 0.6 * x / W, 0.2 + 0.6 * y / H, 0.9)))
TURN = "double xformOp:rotateY = 90\n  uniform token[] xformOpOrder = [\"xformOp:rotateY\"]"  # towards -X
SPECK = quad("c", "[(9, -9, 9), (9, -8, 9), (9, -8, 8), (9, -9, 8)]", matte)
a = render(dome(os.path.join(OUT, "ramp.hdr")) + SPECK, TURN, "-enableDomeLightVisibility", spp=256)
for name, i, j in (("left", 4, 24), ("right", 43, 24), ("top", 24, 4), ("bottom", 24, 43)):
    x, y = ((i + 0.5) / N - 0.5) * 0.72, (0.5 - (j + 0.5) / N) * 0.72; n = math.sqrt(x * x + y * y + 1)
    u, v = 0.5 - math.atan2(-1 / n, -x / n) / (2 * math.pi), math.acos(y / n) / math.pi
    check("image dome behind the scene, %s, across" % name, a[j][i][0], 0.2 + 0.6 * (u * W - 0.5) / W, 0.008)
    check("image dome behind the scene, %s, down" % name, a[j][i][1], 0.2 + 0.6 * (v * H - 0.5) / H, 0.008)

BACK = "[(-3, 3, -5), (3, 3, -5), (3, -3, -5), (-3, -3, -5)]"
red = paint(1, colour="(0, 0, 0)", extra="   color3f inputs:emissiveColor = (0.2, 0.2, 0.2)")
see = lambda points, sides: mean(render(dome() + GLOW + quad("c", points, red, sides), AHEAD))
front, through = see(CARD, 1), see(BACK, 0)
check("single-sided card from the front", see(CARD, 0), front, 0.01)
check("double-sided card from the back", see(BACK, 1), front, 0.01)
check("single-sided card from the back: what is behind", through, glow, 0.01)
MIRROR = "double3 xformOp:scale = (-1, 1, 1)\n  uniform token[] xformOpOrder = [\"xformOp:scale\"]\n  uniform bool doubleSided"
def turned(points, extra):
    card = quad("c", points, red, 0).replace("uniform bool doubleSided", extra)
    return mean(render(dome() + GLOW + card, AHEAD))
LEFT = "uniform token orientation = \"leftHanded\"\n  uniform bool doubleSided"
for what, extra, points, want in (("mirrored", MIRROR, CARD, front), ("mirrored, from the back", MIRROR, BACK, glow),
                                  ("left-handed", LEFT, BACK, front), ("left-handed, from the back", LEFT, CARD, glow)):
    check("single-sided card, " + what, turned(points, extra), want, 0.01)
roof = lambda points, sides: mean(render(dome() + quad("f", FLOOR, dark) + quad("r", points, paint(1, colour="(0, 0, 0)"), sides), DOWN, spp=256), **ALL)
LID = "[(-900, 10, -900), (900, 10, -900), (900, 10, 900), (-900, 10, 900)]"; DIL = "[(-900, 10, 900), (900, 10, 900), (900, 10, -900), (-900, 10, -900)]"
for points in (LID, DIL): check("a single-sided lid keeps light out", roof(points, 0), roof(points, 1), 0.002)
if GPU == "-cuda":
    g = mean(render(dome() + quad("c", CARD, paint(0.5)), AHEAD, "--pt-opacity", "glass"))
    check("--pt-opacity glass: a clear pane under an even sky", g, 1, 0.1)
print("FAILED: %d" % bad if bad else "all path-traced surface checks passed")
sys.exit(bad != 0)
