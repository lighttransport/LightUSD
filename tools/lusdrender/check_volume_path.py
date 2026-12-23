#!/usr/bin/env python3
"""lusdrender --volume-render path on the OpenVDB sample files.

LRT_VDB_SAMPLES=<folder with smoke.vdb and fire.vdb from https://www.openvdb.org/download/>
check_volume_path.py LUSDRENDER [--cuda]        (exit code 77: skipped)

- white furnace: smoke that only scatters, under a dome of 1, is invisible, also as an
  ordinary field in 16 and 8 bits;
- a LightVolume authored as a UsdShade network and the same as a MaterialX look are the same
  image; so are a scaled volume with thinner smoke and a camera moved back;
- a volume over a floor darkens it;
- the white furnace again with a lossless glass block and a perfect mirror in the smoke, and as
  seen by a camera that does not see the dome itself: they show the smoke;
- fire outside the picture lights a floor with little noise;
- --cuda: the CUDA path tracer against the CPU, smoke and fire, sun and dome, also with a floor, a
  mirror and glass; the light of a fire with --volume-lamp 0; and its memory.
With LRT_MTLXRENDER=<LightRT's mtlxrender>, smoke and fire also against its renders.
"""
import math, os, re, struct, subprocess, sys, tempfile, zlib
from concurrent.futures import ThreadPoolExecutor

SAMPLES = os.environ.get("LRT_VDB_SAMPLES", "")
if not os.path.exists(os.path.join(SAMPLES, "smoke.vdb")):
    print("SKIP: set LRT_VDB_SAMPLES to the folder of the OpenVDB sample files"); sys.exit(77)
BIN, CUDA = os.path.abspath(sys.argv[1]), "--cuda" in sys.argv[2:]
MTLX = os.environ.get("LRT_MTLXRENDER")
W = 72
tmp = tempfile.mkdtemp(prefix="lusdr-volume-")
bad = 0


def exr(path):
    """Scanline EXR, uncompressed or ZIP, float or half: rows of r, g, b, ..."""
    b = open(path, "rb").read(); p = 8; ch = []; comp = 0
    while b[p]:
        e = b.index(0, p); name = b[p:e].decode(); p = b.index(0, e + 1) + 1
        n, = struct.unpack_from("<i", b, p); v = b[p + 4:p + 4 + n]; p += 4 + n
        if name == "channels":
            q = 0
            while v[q]:
                e = v.index(0, q); ch.append((v[q:e].decode(), struct.unpack_from("<i", v, e + 1)[0])); q = e + 17
        elif name == "compression": comp = v[0]
        elif name == "dataWindow": x0, y0, x1, y1 = struct.unpack("<4i", v)
    p += 1; w, h = x1 - x0 + 1, y1 - y0 + 1
    lines = {0: 1, 2: 1, 3: 16}[comp]
    out = {c: [None] * h for c, _ in ch}
    for off in struct.unpack_from("<%dQ" % ((h + lines - 1) // lines), b, p):
        y, n = struct.unpack_from("<ii", b, off); d = b[off + 8:off + 8 + n]; y -= y0
        rows = min(lines, h - y); size = sum(4 if t == 2 else 2 for _, t in ch) * w * rows
        if comp and n < size:
            a = bytearray(zlib.decompress(d))
            for k in range(1, len(a)): a[k] = (a[k - 1] + a[k] - 128) & 255
            m = (len(a) + 1) // 2; z = bytearray(len(a)); z[0::2] = a[:m]; z[1::2] = a[m:]; d = bytes(z)
        q = 0
        for r in range(rows):
            for c, t in ch:
                out[c][y + r] = struct.unpack_from("<%d%s" % (w, "f" if t == 2 else "e"), d, q); q += w * (4 if t == 2 else 2)
    return [[out[c][y][x] for x in range(w) for c in "RGB"] for y in range(h)]


def blocks(a, n=12):
    return [sum(a[y + v][3 * (x + u) + c] for v in range(n) for u in range(n)) / n ** 2
            for y in range(0, W, n) for x in range(0, W, n) for c in range(3)]


def rms(a, b):
    """Relative difference of block means; dark blocks count against a tenth of the mean."""
    A, B = blocks(a), blocks(b); k = 0.1 * sum(B) / len(B)
    return math.sqrt(sum(((x - y) / max(y, k)) ** 2 for x, y in zip(A, B)) / len(A))


def mean(a): return sum(map(sum, a)) / (3 * W * W)


def check(what, got, limit):
    global bad
    ok = got <= limit; bad += not ok
    print("%-66s %.4f <= %.4f %s" % (what, got, limit, "ok" if ok else "FAIL"), flush=True)


def scene(name, file, shader="", fields=("density",), sun=False, dome=1.0, back=220.0, volume="", extra=""):
    rel = "\n".join('  rel field:%s = </W/V/%s>' % (f, f) for f in fields)
    prims = "\n".join('  def OpenVDBAsset "%s" { asset filePath = @%s@\n token fieldName = "%s" }'
                      % (f, os.path.join(SAMPLES, file + ".vdb"), f) for f in fields)
    bind = "  rel material:binding = </W/M>" if shader else ""
    material = '''def Material "M" { token outputs:volume.connect = </W/M/S.outputs:out>
  def Shader "S" { uniform token info:id = "ND_light_volume_volumeshader"
%s
   token outputs:out }
  def NodeGraph "g" { float outputs:d.connect = </W/M/g/d.outputs:out>
   def Shader "d" { uniform token info:id = "ND_geompropvalue_float"
    string inputs:geomprop = "density"
    float outputs:out }
   def Shader "t" { uniform token info:id = "ND_geompropvalue_float"
    string inputs:geomprop = "temperature"
    float outputs:out }
   def Shader "k" { uniform token info:id = "ND_multiply_float"
    float inputs:in1.connect = </W/M/g/t.outputs:out>
    float inputs:in2 = 50
    float outputs:out } } }''' % shader if shader else ""
    light = '''def DistantLight "sun" { float inputs:intensity = 5
  float inputs:angle = 0
  double3 xformOp:rotateXYZ = (-45, 60, 0)
  uniform token[] xformOpOrder = ["xformOp:rotateXYZ"] }''' if sun else ""
    dome_light = 'def DomeLight "dome" { float inputs:intensity = %g }' % dome if dome else ""
    path = os.path.join(tmp, name + ".usda")
    open(path, "w").write('''#usda 1.0
( defaultPrim = "W"
  upAxis = "Y" )
def Xform "W" {
 def Volume "V" ( prepend apiSchemas = ["MaterialBindingAPI"] ) {
%s
%s
  %s
%s }
%s
%s
%s
%s
 def Camera "cam" { double3 xformOp:translate = (0, 40, %g)
  uniform token[] xformOpOrder = ["xformOp:translate"]
  float focalLength = 50
  float horizontalAperture = 36
  float verticalAperture = 36
  float2 clippingRange = (0.1, 100000) }
}
''' % (rel, bind, volume, prims, material, light, dome_light, extra, back))
    return path


count = [0]
def run(command):
    r = subprocess.run(list(map(str, command)), capture_output=True, text=True, errors="replace")
    if r.returncode: raise SystemExit("FAIL: %s\n%s" % (" ".join(map(str, command)), r.stderr[-1500:]))
    return r.stderr


def cpu(path, *args, spp=128):
    count[0] += 1; out = os.path.join(tmp, "c%d.exr" % count[0])
    log = run([BIN, path, out, "-w", W, "-height", W, "-samples", spp, "-threads", 4, "-camera", "/W/cam",
               "--volume-render", "path", *args])
    return exr(out), log


def cuda(path, *args, spp=1024):
    count[0] += 1; out = os.path.join(tmp, "g%d.exr" % count[0])
    log = run([BIN, path, out + ".png", "-w", W, "-height", W, "-cuda", "--path-trace", "--pt-samples", spp,
               "--pt-variance", 0, "-camera", "/W/cam", "--linear-output", out, *args])
    return exr(out), log


SMOKE = '''   float inputs:density.connect = </W/M/g.outputs:d>
   float inputs:extinction = %g
   color3f inputs:scattering_albedo = %s
   float inputs:anisotropy = 0.4'''
FIRE = SMOKE % (1, "(0.9, 0.9, 0.9)") + '''
   float inputs:soot.connect = </W/M/g/t.outputs:out>
   float inputs:temperature.connect = </W/M/g/k.outputs:out>
   float inputs:soot_absorption = 0.3
   float inputs:blackbody_intensity = 20'''
NODES = '''<geompropvalue name="d" type="float"><input name="geomprop" type="string" value="density"/></geompropvalue>
<geompropvalue name="t" type="float"><input name="geomprop" type="string" value="temperature"/></geompropvalue>
<multiply name="k" type="float"><input name="in1" type="float" nodename="t"/><input name="in2" type="float" value="50"/></multiply>
<light_volume name="s" type="volumeshader"><input name="density" type="float" nodename="d"/>
<input name="extinction" type="float" value="%g"/><input name="scattering_albedo" type="color3" value="%s"/>
<input name="anisotropy" type="float" value="0.4"/>%s</light_volume>
<volumematerial name="m" type="material"><input name="volumeshader" type="volumeshader" nodename="s"/></volumematerial>'''
SOOT = '''<input name="soot" type="float" nodename="t"/><input name="temperature" type="float" nodename="k"/>
<input name="soot_absorption" type="float" value="0.3"/><input name="blackbody_intensity" type="float" value="20"/>'''
LOOK = '<look name="L"><materialassign name="a" geom="/W/V" material="m"/></look>'


def document(name, nodes):
    path = os.path.join(tmp, name)
    open(path, "w").write('<?xml version="1.0"?>\n<materialx version="1.39">\n%s\n</materialx>\n' % nodes)
    return path


tint = "(0.9, 0.8, 0.6)"
white = scene("white", "smoke", SMOKE % (0.5, "(1, 1, 1)"))
smoke = scene("smoke", "smoke", SMOKE % (0.5, tint), sun=True)
fire = scene("fire", "fire", FIRE, fields=("density", "temperature"), dome=0.05)
bare = scene("bare", "smoke", sun=True)
twice = scene("twice", "smoke", SMOKE % (0.25, tint), sun=True, back=400, volume='''double3 xformOp:scale = (2, 2, 2)
  double3 xformOp:translate = (0, -20, 0)
  uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:scale"]''')
once = scene("once", "smoke", SMOKE % (0.5, tint), sun=True, back=200, volume='''double3 xformOp:translate = (0, 10, 0)
  uniform token[] xformOpOrder = ["xformOp:translate"]''')
floor = '''def Mesh "floor" { int[] faceVertexCounts = [4]
  int[] faceVertexIndices = [0, 1, 2, 3]
  point3f[] points = [(-90, -20, -90), (-90, -20, 90), (90, -20, 90), (90, -20, -90)]
  uniform token subdivisionScheme = "none" }'''
shade = scene("shade", "smoke", SMOKE % (2, tint), sun=True, dome=0, extra=floor)
clear = scene("clear", "smoke", SMOKE % (0, tint), sun=True, dome=0, extra=floor)
def surface(name, inputs):
    return '''def Material "%s" { token outputs:mtlx:surface.connect = </W/%s/S.outputs:out>
  def Shader "S" { uniform token info:id = "ND_open_pbr_surface_surfaceshader"
%s
   token outputs:out } }
''' % (name, name, inputs)


def block(name, lo, hi, material):
    points = ", ".join("(%g, %g, %g)" % (x, y, z) for z in (lo[2], hi[2])
                       for x, y in ((lo[0], lo[1]), (hi[0], lo[1]), (hi[0], hi[1]), (lo[0], hi[1])))
    return '''def Mesh "%s" ( prepend apiSchemas = ["MaterialBindingAPI"] ) { int[] faceVertexCounts = [4, 4, 4, 4, 4, 4]
  int[] faceVertexIndices = [0, 3, 2, 1, 4, 5, 6, 7, 0, 1, 5, 4, 3, 7, 6, 2, 0, 4, 7, 3, 1, 2, 6, 5]
  point3f[] points = [%s]
  uniform token subdivisionScheme = "none"
  rel material:binding = </W/%s> }
''' % (name, points, material)


glass = block("glass", (-60, -19, 50), (-15, 40, 65), "clear") + surface("clear", '''   float inputs:transmission_weight = 1
   float inputs:specular_roughness = 0''')
mirror = block("mirror", (-90, -20, -80), (90, 110, -70), "silver") + surface("silver", '''   color3f inputs:base_color = (%s)
   float inputs:base_metalness = 1
   float inputs:specular_roughness = 0.02''')
room = scene("room", "smoke", SMOKE % (0.5, "(1, 1, 1)"), extra=glass + mirror % "1, 1, 1")
mixed = floor + glass + mirror % "0.9, 0.8, 0.7"
smoke_room = scene("smoke_room", "smoke", SMOKE % (1, tint), extra=mixed)  # no sun: its caustics are too noisy
fire_room = scene("fire_room", "fire", FIRE, fields=("density", "temperature"), dome=0.02, extra=mixed)
aside = scene("aside", "fire", FIRE.replace("extinction = 1", "extinction = 0"), fields=("density", "temperature"),
              dome=1e-6, extra=floor, volume='''double3 xformOp:translate = (105, 0, 0)
  uniform token[] xformOpOrder = ["xformOp:translate"]''')
look = document("look.mtlx", NODES % (0.5, "0.9, 0.8, 0.6", "") + LOOK)

jobs = {
    "white": (white, "--volume-events", 256), "white16": (white, "--volume-events", 256, "--volume-budget-mb", 6),
    "smoke": (smoke,), "look": (bare, "--volume-mtlx", look, "--volume-mtlx-look", "L"),
    "once": (once,), "twice": (twice,), "shade": (shade,), "clear": (clear,),
    "room": (room, "--volume-events", 256, "--pt-max-depth", 32), "hidden": (room, "-hideDome", "--volume-events", 256, "--pt-max-depth", 32),
    "lamp": (aside,)}
with ThreadPoolExecutor(2) as pool:
    done = dict(zip(jobs, pool.map(lambda a: cpu(*a), jobs.values())))
check("furnace: mean", abs(mean(done["white"][0]) - 1), 0.005)
check("furnace, smaller values: mean", abs(mean(done["white16"][0]) - 1), 0.005)
check("the budget is kept (MB)", float(re.search(r"([\d.]+) MB of brick trees", done["white16"][1])[1]), 6)
check("UsdShade network and MaterialX look: largest difference",
      max(abs(x - y) for r, s in zip(done["smoke"][0], done["look"][0]) for x, y in zip(r, s)), 0)


def shifted():  # the camera of `twice` is twice as far from a volume twice as large, 40 above both origins
    a, b = scene("near", "smoke", SMOKE % (0.5, tint), sun=True, back=200), \
           scene("far", "smoke", SMOKE % (0.25, tint), sun=True, back=400, volume='''double3 xformOp:scale = (2, 2, 2)
  double3 xformOp:translate = (0, -40, 0)
  uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:scale"]''')
    return rms(cpu(a, spp=256)[0], cpu(b, spp=256)[0])


check("twice as large, half as dense, twice as far: blocks rms", shifted(), 0.02)
a, b = blocks(done["shade"][0]), blocks(done["clear"][0])
check("light left where the smoke shades the floor most",
      min(x / y for x, y in zip(a[-36:], b[-36:]) if y > 0.1 * max(b)), 0.7)
check("furnace with glass and a mirror: mean", abs(mean(done["room"][0]) - 1), 0.01)
# Rows 48 to 59 and columns 18 to 29 see the glass, columns 36 to 53 of rows 12 to 47 the mirror.
part = lambda a, x0, x1, y0, y1: [a[y][3 * x + c] for y in range(y0, y1) for x in range(x0, x1) for c in range(3)]
for name, where in (("the glass", (18, 28, 40, 58)), ("the mirror", (38, 54, 12, 40))):
    a = part(done["hidden"][0], *where)
    check("the same without the dome behind it: " + name, abs(sum(a) / len(a) - 1), 0.02)


def lit(a):  # the floor far from the fire: mean, its error and the noise of a pixel, both relative
    m = v = n = 0
    for y in range(56, 72, 4):
        for x in range(8, 44, 4):
            p = [a[y + j][3 * (x + i) + 1] for j in range(4) for i in range(4)]; q = sum(p) / 16
            m += q; v += sum((t - q) ** 2 for t in p) / 15; n += 1
    return m / n, math.sqrt(v / n / 16 / n) / (m / n), math.sqrt(v / n) / (m / n)


m1, _, noise = lit(done["lamp"][0])
check("light of the fire: noise per pixel, sampled", noise, 0.5)
if CUDA:
    noise = lit(cuda(aside)[0])
    check("CUDA against CPU, light of the fire: difference", abs(noise[0] / m1 - 1), 0.03)
    check("its noise per pixel on CUDA", noise[2], 0.25)
    chance = lit(cuda(aside, "--volume-lamp", 0, spp=8192)[0])
    check("CUDA, the same with --volume-lamp 0: difference", abs(chance[0] / noise[0] - 1), 0.1)
    print("  (error of that: %.4f; noise per pixel at the same samples: %.1f times)" % (chance[1], chance[2] * math.sqrt(8) / noise[2]))
    for name, path, limit in (("smoke", smoke, 0.02), ("fire", fire, 0.03), ("smoke in a room", smoke_room, 0.02), ("fire in a room", fire_room, 0.05)):
        a, log = cuda(path, "-hideDome", spp=2048)
        check("CUDA against CPU, %s: blocks rms" % name, rms(a, cpu(path, "-hideDome", spp=512)[0]), limit)  # fire: mostly noise
    used = float(re.search(r"VRAM: ([\d.]+) MiB used", log)[1])
    print("GPU memory in use, other programs included: %.0f MiB" % used)
if MTLX:
    for name, path, ext, soot, dome, sun in (("smoke", smoke, 0.5, "", 1, True), ("fire", fire, 1, SOOT, 0.05, False)):
        doc = document(name + ".mtlx", NODES % (ext, "0.9, 0.8, 0.6" if sun else "0.9, 0.9, 0.9", soot))
        out = os.path.join(tmp, "m_%s.exr" % name)
        run([MTLX, "--vdb", os.path.join(SAMPLES, name + ".vdb"), "--vdb-mtlx", doc, "--w", W, "--h", W, "--spp", 512, "--threads", 8,
             "--bounces", 64, "--env-intensity", dome, "--cam-eye", "0,40,220", "--cam-target", "0,40,0",
             "--cam-fov", 2 * math.degrees(math.atan(0.36)), "--out", out,
             *(["--sun", "--sun-az", 60, "--sun-el", 45, "--sun-intensity", 5] if sun else [])])
        a = cpu(path, spp=512)[0]
        check("CPU against mtlxrender, %s: blocks rms" % name, rms(a, exr(out)), 0.02)
print("FAILED: %d" % bad if bad else "all volume path checks passed")
sys.exit(bad != 0)
