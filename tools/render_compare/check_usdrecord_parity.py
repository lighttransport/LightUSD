#!/usr/bin/env python3
"""Differential parity: usdrecord (Storm) vs lusdrender -usdrecordLook.

    check_usdrecord_parity.py --usdrecord-root ROOT --lusdrender EXE --out DIR
                              [--scene NAME ...] [--aov color,depth,Neye,primId]
                              [--width 256] [--limits FILE.json] [--ctest]

ROOT is an OpenUSD install whose usdrecord has the --captureAov extension
(color|depth|Neye|primId, raw .pfm for data AOVs). Each generated scene is
rendered by both tools; per AOV it reports:

  color   sRGB MAE / p99 over the union coverage mask, plus alpha IoU
  depth   median / p99 |window depth| error over pixels both tools cover
  Neye    mean / p99 angle (degrees) between eye-space normals
  primId  label agreement after the best one-to-one id matching (edges eroded)

Results go to DIR/results.json and DIR/index.html. With --limits, any metric
above its limit fails; with --ctest a missing reference exits 77 (skip).
"""
import argparse
import html
import json
import os
import subprocess
import sys
from pathlib import Path

try:
    import numpy as np
    from PIL import Image
except ImportError as e:  # reported as a skip in main()
    np = Image = None
    _IMPORT_ERROR = e
else:
    _IMPORT_ERROR = None

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from openusd_capture import environment  # noqa: E402

SKIP = 77

# --------------------------------------------------------------------------
# scenes

CAMERA = """def Camera "main_cam" {
  matrix4d xformOp:transform = ( (1, 0, 0, 0), (0, 1, 0, 0), (0, 0, 1, 0), (0.3, 0.2, 6, 1) )
  uniform token[] xformOpOrder = ["xformOp:transform"]
  float horizontalAperture = 20.955
  float verticalAperture = 15.2908
  float focalLength = 35
  float2 clippingRange = (0.5, 100)
}
"""


def stage(body, up="Y", camera=False):
    return (f'#usda 1.0\n(\n  upAxis = "{up}"\n  metersPerUnit = 1\n)\n'
            + (CAMERA if camera else "") + body)


def preview(name, inputs):
    lines = "\n".join(f"      {t} inputs:{k} = {v}" for k, t, v in inputs)
    return f"""def Material "{name}" {{
    token outputs:surface.connect = </{name}/S.outputs:surface>
    def Shader "S" {{
      uniform token info:id = "UsdPreviewSurface"
{lines}
      token outputs:surface
    }}
}}
"""


def bound(prim, material):
    return prim.replace("{", f"""(
    prepend apiSchemas = ["MaterialBindingAPI"]
) {{
  rel material:binding = </{material}>""", 1)


SPHERE = 'def Sphere "Ball" {\n  double radius = 1\n}\n'
QUAD = """def Mesh "Quad{n}" {{
  point3f[] points = [(-1, -1, {z}), (1, -1, {z}), (1, 1, {z}), (-1, 1, {z})]
  int[] faceVertexCounts = [4]
  int[] faceVertexIndices = [0, 1, 2, 3]
  uniform token subdivisionScheme = "none"
  uniform bool doubleSided = {ds}
  double3 xformOp:translate = ({x}, {y}, 0)
  uniform token[] xformOpOrder = ["xformOp:translate"]
  color3f[] primvars:displayColor = [{c}]
}}
"""


def scenes():
    s = {}
    s["sphere_default"] = stage(SPHERE)
    s["sphere_displayColor"] = stage(SPHERE.replace(
        "}", '  color3f[] primvars:displayColor = [(0.8, 0.25, 0.1)]\n}', 1))
    s["cube_zup"] = stage('def Cube "Box" {\n  double size = 2\n'
                          '  float3 xformOp:rotateXYZ = (20, 0, 35)\n'
                          '  uniform token[] xformOpOrder = ["xformOp:rotateXYZ"]\n}\n', up="Z")
    s["overlap_quads_camera"] = stage(
        QUAD.format(n=0, z=0, x=-0.4, y=0, ds="false", c="(0.2, 0.6, 0.9)")
        + QUAD.format(n=1, z=0.5, x=0.4, y=0.3, ds="true", c="(0.9, 0.7, 0.2)"),
        camera=True)
    s["preview_diffuse"] = stage(
        preview("M", [("diffuseColor", "color3f", "(0.8, 0.2, 0.2)"),
                      ("roughness", "float", "0.6")]) + bound(SPHERE, "M"))
    s["preview_metal"] = stage(
        preview("M", [("diffuseColor", "color3f", "(0.9, 0.7, 0.3)"),
                      ("metallic", "float", "1"), ("roughness", "float", "0.3")])
        + bound(SPHERE, "M"))
    s["preview_specular_wf"] = stage(
        preview("M", [("diffuseColor", "color3f", "(0.1, 0.3, 0.8)"),
                      ("useSpecularWorkflow", "int", "1"),
                      ("specularColor", "color3f", "(0.5, 0.5, 0.5)"),
                      ("roughness", "float", "0.25")]) + bound(SPHERE, "M"))
    s["preview_clearcoat"] = stage(
        preview("M", [("diffuseColor", "color3f", "(0.2, 0.7, 0.3)"),
                      ("clearcoat", "float", "1"), ("clearcoatRoughness", "float", "0.1")])
        + bound(SPHERE, "M"))
    # usdrecord renders default + proxy purposes, not render.
    s["purposes"] = stage(
        QUAD.format(n=0, z=0, x=-1.2, y=0, ds="true", c="(0.8, 0.8, 0.8)")
        + QUAD.format(n=1, z=0, x=1.2, y=0, ds="true", c="(0.2, 0.8, 0.2)").replace(
            "uniform bool doubleSided", 'uniform token purpose = "proxy"\n  uniform bool doubleSided')
        + QUAD.format(n=2, z=0, x=0, y=1.6, ds="true", c="(0.9, 0.1, 0.1)").replace(
            "uniform bool doubleSided", 'uniform token purpose = "render"\n  uniform bool doubleSided'))
    s["distant_light"] = stage(SPHERE + """def DistantLight "Sun" {
  float inputs:intensity = 2
  float3 xformOp:rotateXYZ = (-35, 25, 0)
  uniform token[] xformOpOrder = ["xformOp:rotateXYZ"]
}
""")
    s["dome_light"] = stage(SPHERE + """def DomeLight "Dome" {
  float inputs:intensity = 0.5
  color3f inputs:color = (0.6, 0.7, 1.0)
}
""")
    return s


# --------------------------------------------------------------------------
# dome-light (environment map) scenes

ENV_DIR = HERE.parents[1] / "models" / "textures" / "envs"


def write_exr(path, rgb):
    """Scanline float RGB OpenEXR, no compression (one line per block).
    Storm reads Radiance .hdr differently from EXR, so the synthetic maps use
    EXR, which both renderers read the same way."""
    import struct
    h, w, _ = rgb.shape
    def attr(name, typ, data):
        return name.encode() + b"\0" + typ.encode() + b"\0" + struct.pack("<i", len(data)) + data
    chans = b"".join(c + b"\0" + struct.pack("<iBBBBii", 2, 0, 0, 0, 0, 1, 1) for c in (b"B", b"G", b"R")) + b"\0"
    hdr = (b"\x76\x2f\x31\x01" + struct.pack("<i", 2)
           + attr("channels", "chlist", chans)
           + attr("compression", "compression", b"\0")
           + attr("dataWindow", "box2i", struct.pack("<iiii", 0, 0, w - 1, h - 1))
           + attr("displayWindow", "box2i", struct.pack("<iiii", 0, 0, w - 1, h - 1))
           + attr("lineOrder", "lineOrder", b"\0")
           + attr("pixelAspectRatio", "float", struct.pack("<f", 1.0))
           + attr("screenWindowCenter", "v2f", struct.pack("<ff", 0, 0))
           + attr("screenWindowWidth", "float", struct.pack("<f", 1.0)) + b"\0")
    line_bytes = w * 3 * 4
    table_start = len(hdr)
    first = table_start + 8 * h
    offsets = struct.pack(f"<{h}Q", *[first + y * (8 + line_bytes) for y in range(h)])
    data = np.asarray(rgb, np.float32)
    with open(path, "wb") as f:
        f.write(hdr); f.write(offsets)
        for y in range(h):
            f.write(struct.pack("<ii", y, line_bytes))
            for c in (2, 1, 0):  # channels in alphabetical order: B, G, R
                f.write(data[y, :, c].astype("<f4").tobytes())


def latlong_dirs(w, h):
    """World directions of the texels of a lat-long map (+Y up), used only to
    place features in the synthetic maps."""
    u = (np.arange(w) + 0.5) / w
    v = (np.arange(h) + 0.5) / h
    phi = u[None, :] * 2 * np.pi
    theta = v[:, None] * np.pi
    x = -np.sin(theta) * np.sin(phi)
    y = np.cos(theta) * np.ones_like(phi)
    z = -np.sin(theta) * np.cos(phi)
    return x, y, z


def synthetic_sunsky(w=512, h=256):
    x, y, z = latlong_dirs(w, h)
    up = np.clip(y, 0, 1)
    zenith, horizon = np.array([0.25, 0.45, 1.0]), np.array([1.0, 1.05, 1.1])
    t = up ** 0.4
    sky = horizon * (1 - t)[..., None] + zenith * t[..., None]
    ground = np.array([0.25, 0.2, 0.15])
    img = np.where((y >= 0)[..., None], sky, ground * np.ones_like(sky))
    sun = np.array([0.5, 0.6, -0.62]); sun /= np.linalg.norm(sun)
    cosang = x * sun[0] + y * sun[1] + z * sun[2]
    disk = cosang > np.cos(np.radians(3.0))
    img[disk] = np.array([400.0, 360.0, 300.0])
    glow = np.exp((cosang - 1) * 40.0)[..., None] * np.array([3.0, 2.4, 1.6])
    return img + glow


def synthetic_studio(w=512, h=256):
    x, y, z = latlong_dirs(w, h)
    img = np.full((h, w, 3), 0.03)
    # Softboxes: key (front-left-up), fill (front-right), rim (back-up).
    for d, size, power in (((-0.6, 0.5, 0.62), 0.35, 30.0),
                           ((0.75, 0.15, 0.65), 0.45, 8.0),
                           ((0.0, 0.7, -0.7), 0.3, 20.0)):
        d = np.array(d) / np.linalg.norm(d)
        c = x * d[0] + y * d[1] + z * d[2]
        # Square-ish box in the tangent plane of d.
        right = np.cross([0, 1, 0], d); right /= np.linalg.norm(right)
        upv = np.cross(d, right)
        pr = (x * right[0] + y * right[1] + z * right[2])
        pu = (x * upv[0] + y * upv[1] + z * upv[2])
        box = (c > 0) & (np.abs(pr) < size * c) & (np.abs(pu) < size * 0.6 * c)
        img[box] = power
    return img


ENV_BALLS = "".join(
    preview(f"M{i}", inputs) for i, inputs in enumerate((
        [("diffuseColor", "color3f", "(0.8, 0.8, 0.8)"), ("roughness", "float", "0.7")],
        [("diffuseColor", "color3f", "(0.95, 0.75, 0.4)"), ("metallic", "float", "1"),
         ("roughness", "float", "0.3")],
        [("diffuseColor", "color3f", "(0.1, 0.2, 0.6)"), ("roughness", "float", "0.08")])))
for _i, _x in enumerate((-0.85, 0.3, 1.45)):
    ENV_BALLS += bound(f"""def Sphere "Ball{_i}" {{
  double radius = 0.5
  double3 xformOp:translate = ({_x}, 0.2, 0)
  uniform token[] xformOpOrder = ["xformOp:translate"]
}}
""", f"M{_i}")


def env_scenes(out, env_dir=ENV_DIR):
    """dome_<name>: three spheres (rough dielectric, rough metal, glossy) lit by
    a textured DomeLight: the repo's HDRIs plus synthetic sun/sky and studio."""
    s = {}
    envs = out / "envs"
    envs.mkdir(parents=True, exist_ok=True)
    maps = {}
    for name, fn in (("sunsky", synthetic_sunsky), ("studio_softbox", synthetic_studio)):
        path = envs / f"{name}.exr"
        if not path.is_file():
            write_exr(path, fn())
        maps[name] = path
    if env_dir and Path(env_dir).is_dir():
        for f in sorted(Path(env_dir).glob("*.exr")):
            maps[f.stem] = f.resolve()
    for name, path in maps.items():
        s[f"dome_{name}"] = stage(ENV_BALLS + f"""def DomeLight "Dome" {{
  asset inputs:texture:file = @{path}@
  float inputs:intensity = 1
}}
""", camera=True)
    return s


# --------------------------------------------------------------------------
# image I/O

def read_pfm(path):
    with open(path, "rb") as f:
        kind = f.readline().strip()
        w, h = map(int, f.readline().split())
        scale = float(f.readline())
        ch = 3 if kind == b"PF" else 1
        data = np.frombuffer(f.read(), dtype="<f4" if scale < 0 else ">f4")
    img = data.reshape(h, w, ch)
    return np.flipud(img).astype(np.float64)  # PFM is bottom row first


def read_png(path):
    return np.asarray(Image.open(path).convert("RGBA")).astype(np.float64)


# --------------------------------------------------------------------------
# runs

def run(cmd, env, log):
    with open(log, "wb") as out:
        return subprocess.run(cmd, env=env, stdout=out, stderr=subprocess.STDOUT,
                              stdin=subprocess.DEVNULL, timeout=600).returncode


def scene_frame(text):
    """The time to render: layer customLayerData usdrecordParityFrame, else
    None (usdrecord's default time)."""
    import re
    m = re.search(r"usdrecordParityFrame\s*=\s*([-0-9.eE+]+)", text)
    return m.group(1) if m else None


def scene_complexity(text):
    """Layer customLayerData usdrecordParityComplexity (low..veryhigh)."""
    import re
    m = re.search(r'usdrecordParityComplexity\s*=\s*"(\w+)"', text)
    return m.group(1) if m else None


def usdrecord(root, scene, aov, out, width, log, frame=None):
    # Storm has no material AOV: materialId is checked against its primId.
    aov = {"materialId": "primId"}.get(aov, aov)
    env = environment({}, root)
    # Dependency libraries (tbb, OpenSubdiv, ...) may live in a sibling
    # install the reference was built against.
    extra = os.environ.get("LIGHTUSD_OPENUSD_EXTRA_LIBS")
    if extra:
        # Windows finds DLLs through PATH.
        key = "PATH" if os.name == "nt" else "LD_LIBRARY_PATH"
        env[key] = env.get(key, "") + os.pathsep + extra
    python = os.environ.get("LIGHTUSD_OPENUSD_PYTHON", sys.executable)
    cmd = [python, str(root / "bin/usdrecord"), "-r", "GL", "-w", str(width)]
    # Headless EGL context (Linux). On Windows usdrecord makes its GL context
    # through Qt, which needs an interactive desktop session.
    if os.name != "nt":
        cmd.insert(2, "--egl")
    if aov != "color":
        cmd += ["--captureAov", aov]
    complexity = scene_complexity(Path(scene).read_text())
    if complexity:
        cmd += ["--complexity", complexity]
    if frame is None:
        return run(cmd + [str(scene), str(out)], env, log)
    # With --frames usdrecord needs a frame placeholder in the output name.
    out = Path(out)
    pattern = out.with_name(out.stem + ".####" + out.suffix)
    rc = run(cmd + ["--frames", frame, str(scene), str(pattern)], env, log)
    written = out.with_name(f"{out.stem}.{int(float(frame)):04d}{out.suffix}")
    if rc == 0 and written.exists():
        written.replace(out)
    return rc


def lusdrender(exe, scene, aov, out, width, has_camera, has_lights, log, extra=()):
    # -usdrecordLook carries usdrecord's defaults (camera light added to the
    # scene lights, default+proxy purposes, dome hidden from the camera).
    cmd = [str(exe), str(scene), str(out), "-w", str(width), "-usdrecordLook",
           "-openusdPrimitives"]
    frame = scene_frame(Path(scene).read_text())
    if frame is not None:
        cmd += ["-timecode", frame]
    complexity = scene_complexity(Path(scene).read_text())
    if complexity:
        cmd += ["-complexity", complexity]
    # -autoframe is usdrecord's camera resolution: main_cam, else free camera.
    cmd.append("-autoframe")
    cmd += list(extra)
    if aov != "color":
        cmd += ["--aov", {"Neye": "eyeNormal"}.get(aov, aov)]
    return run(cmd, None, log)


# --------------------------------------------------------------------------
# metrics

def erode(mask):
    m = mask.copy()
    m[1:, :] &= mask[:-1, :]; m[:-1, :] &= mask[1:, :]
    m[:, 1:] &= mask[:, :-1]; m[:, :-1] &= mask[:, 1:]
    return m


def color_metrics(ref, got):
    ra, ga = ref[..., 3] > 0, got[..., 3] > 0
    union = ra | ga
    inter = ra & ga
    iou = float(inter.sum() / max(1, union.sum()))
    diff = np.abs(ref[..., :3] - got[..., :3]).mean(axis=2)[union]
    return {"mae": float(diff.mean()) if diff.size else 0.0,
            "p99": float(np.percentile(diff, 99)) if diff.size else 0.0,
            "alphaIoU": iou}


def depth_metrics(ref, got):
    r, g = ref[..., 0], got[..., 0]
    both = erode((r < 1.0) & (g < 1.0))
    cover = float(((r < 1.0) == (g < 1.0)).mean())
    d = np.abs(r - g)[both]
    return {"median": float(np.median(d)) if d.size else 0.0,
            "p99": float(np.percentile(d, 99)) if d.size else 0.0,
            "coverageAgree": cover}


def neye_metrics(ref, got):
    # Stock usdrecord writes Neye to Storm's UNorm8 buffer (negative components
    # clamped to 0, 1/255 steps), and lusdrender -usdrecordLook reproduces that.
    # A float Neye (an AOV-capable usdrecord) keeps the negatives: bring it to
    # the same UNorm8 form so either reference compares like for like.
    if (ref < -1e-6).any():
        ref = np.round(np.clip(ref, 0.0, 1.0) * 255.0) / 255.0
    rn = np.linalg.norm(ref, axis=2)
    gn = np.linalg.norm(got, axis=2)
    both = erode((rn > 0.5) & (gn > 0.5))
    if not both.any():
        return {"meanDeg": 0.0, "p99Deg": 0.0}
    cos = (ref[both] * got[both]).sum(axis=1) / (rn[both] * gn[both])
    ang = np.degrees(np.arccos(np.clip(cos, -1, 1)))
    return {"meanDeg": float(ang.mean()), "p99Deg": float(np.percentile(ang, 99))}


def primid_metrics(ref, got, ref_bg=-1.0, got_bg=0.0):
    r = np.rint(ref[..., 0]).astype(np.int64)
    g = np.rint(got[..., 0]).astype(np.int64)
    # Interior pixels only: a pixel and its 4 neighbours share a label in both.
    def interior(lbl):
        m = np.ones(lbl.shape, bool)
        m[1:, :] &= lbl[1:, :] == lbl[:-1, :]; m[:-1, :] &= lbl[:-1, :] == lbl[1:, :]
        m[:, 1:] &= lbl[:, 1:] == lbl[:, :-1]; m[:, :-1] &= lbl[:, :-1] == lbl[:, 1:]
        return m
    keep = interior(r) & interior(g)
    rv, gv = r[keep], g[keep]
    # Background maps to background; others by greedy best overlap (1:1).
    pairs = {}
    for a, b in zip(rv.tolist(), gv.tolist()):
        pairs[(a, b)] = pairs.get((a, b), 0) + 1
    mapping, used = {int(ref_bg): int(got_bg)}, {int(got_bg)}
    for (a, b), _ in sorted(pairs.items(), key=lambda kv: -kv[1]):
        if a in mapping or b in used:
            continue
        mapping[a] = b; used.add(b)
    agree = sum(n for (a, b), n in pairs.items() if mapping.get(a) == b)
    return {"agree": float(agree / max(1, rv.size)),
            "refLabels": int(len(set(rv.tolist()))), "gotLabels": int(len(set(gv.tolist())))}


def materialid_metrics(ref, got):
    """Storm primId vs lusdrender materialId: every Storm prim must map to one
    material (many-to-one, majority vote over interior pixels)."""
    r = np.rint(ref[..., 0]).astype(np.int64)
    g = np.rint(got[..., 0]).astype(np.int64)
    def interior(lbl):
        m = np.ones(lbl.shape, bool)
        m[1:, :] &= lbl[1:, :] == lbl[:-1, :]; m[:-1, :] &= lbl[:-1, :] == lbl[1:, :]
        m[:, 1:] &= lbl[:, 1:] == lbl[:, :-1]; m[:, :-1] &= lbl[:, :-1] == lbl[:, 1:]
        return m
    keep = interior(r) & interior(g)
    rv, gv = r[keep], g[keep]
    pairs = {}
    for a, b in zip(rv.tolist(), gv.tolist()):
        pairs[(a, b)] = pairs.get((a, b), 0) + 1
    best = {-1: (0, 0)}
    for (a, b), n in pairs.items():
        if a != -1 and n > best.get(a, (None, -1))[1]:
            best[a] = (b, n)
    agree = sum(n for (a, b), n in pairs.items() if best.get(a, (None,))[0] == b)
    return {"agree": float(agree / max(1, rv.size)),
            "refLabels": int(len(set(rv.tolist()))), "gotLabels": int(len(set(gv.tolist())))}


METRICS = {"color": color_metrics, "depth": depth_metrics,
           "Neye": neye_metrics, "primId": primid_metrics,
           "materialId": materialid_metrics}


def to_png(img, path, kind):
    if kind == "color":
        Image.fromarray(img.astype(np.uint8), "RGBA").save(path); return
    if kind == "depth":
        v = img[..., 0]; fg = v < 1.0
        out = np.zeros(v.shape)
        if fg.any():
            lo, hi = v[fg].min(), v[fg].max()
            out[fg] = 1.0 - (v[fg] - lo) / max(1e-12, hi - lo) * 0.8
        rgb = np.repeat(out[..., None], 3, axis=2)
    elif kind == "Neye":
        rgb = np.clip(img * 0.5 + 0.5, 0, 1) * (np.linalg.norm(img, axis=2) > 0.5)[..., None]
    else:
        ids = np.rint(img[..., 0]).astype(np.int64)
        rng = (ids * 2654435761) & 0xFFFFFF
        rgb = np.stack([(rng >> 16) & 255, (rng >> 8) & 255, rng & 255], axis=2) / 255.0
        rgb[(ids == -1) | (ids == 0)] = 0
    Image.fromarray((np.clip(rgb, 0, 1) * 255).astype(np.uint8), "RGB").save(path)


# --------------------------------------------------------------------------

def main():
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("--usdrecord-root", type=Path,
                   default=os.environ.get("LIGHTUSD_USDRECORD_AOV_ROOT"))
    p.add_argument("--lusdrender", type=Path, required=True)
    p.add_argument("--out", type=Path, required=True)
    p.add_argument("--scene", action="append")
    p.add_argument("--scene-dir", action="append", type=Path, default=[],
                   help="also render every *.usda here, in place (e.g. "
                        "lightusd-assets/lightusd/usdrecord-parity/scenes)")
    p.add_argument("--assets-root", type=Path,
                   default=os.environ.get("LIGHTUSD_ASSETS_ROOT"),
                   help="lightusd-assets checkout; adds its "
                        "lightusd/usdrecord-parity/scenes corpus")
    p.add_argument("--envs", action="store_true",
                   help="add dome_* scenes: models/textures/envs HDRIs plus "
                        "synthetic sun/sky and studio maps")
    p.add_argument("--env-dir", type=Path, default=ENV_DIR)
    p.add_argument("--no-builtin", action="store_true",
                   help="skip the generated built-in scenes")
    p.add_argument("--aov", default="color,depth,Neye,primId")
    p.add_argument("--width", type=int, default=256)
    p.add_argument("--limits", type=Path)
    p.add_argument("--ctest", action="store_true")
    p.add_argument("--lusdrender-arg", action="append", default=[],
                   help="extra lusdrender argument (repeatable)")
    a = p.parse_args()

    if _IMPORT_ERROR is not None:
        print(f"SKIP: {_IMPORT_ERROR} (numpy and Pillow are required)")
        return SKIP if a.ctest else 2
    root = a.usdrecord_root
    if not root or not (Path(root) / "bin/usdrecord").is_file():
        print(f"SKIP: usdrecord install not found: {root}")
        return SKIP if a.ctest else 2
    root = Path(root).resolve()
    if b"captureAov" not in (root / "bin/usdrecord").read_bytes():
        print("SKIP: usdrecord lacks the --captureAov extension")
        return SKIP if a.ctest else 2

    aovs = [x for x in a.aov.split(",") if x]
    all_scenes = {} if a.no_builtin else scenes()
    if a.envs:
        all_scenes.update(env_scenes(a.out, a.env_dir))
    files = {}
    if a.assets_root:
        corpus = Path(a.assets_root) / "lightusd" / "usdrecord-parity" / "scenes"
        if corpus.is_dir():
            a.scene_dir.append(corpus)
    for d in a.scene_dir:
        for f in sorted(Path(d).glob("*.usda")):
            files[f.stem] = f.resolve()
    names = a.scene or (list(all_scenes) + list(files))
    a.out.mkdir(parents=True, exist_ok=True)
    results, failures = {}, []
    limits = json.loads(a.limits.read_text()) if a.limits else {}
    for name in names:
        d = a.out / name
        d.mkdir(exist_ok=True)
        if name in files:
            usda = files[name]
            text = usda.read_text()
        else:
            usda = d / "scene.usda"
            text = all_scenes[name]
            usda.write_text(text)
        # usdrecord only picks up the pipeline primary camera by itself.
        has_camera = 'def Camera "main_cam"' in text
        has_lights = "Light " in text
        results[name] = {}
        for aov in aovs:
            ext = ".png" if aov == "color" else ".pfm"
            ref, got = d / f"usdrecord.{aov}{ext}", d / f"lusdrender.{aov}{ext}"
            rc1 = usdrecord(root, usda, aov, ref, a.width, d / f"usdrecord.{aov}.log",
                            frame=scene_frame(text))
            rc2 = lusdrender(a.lusdrender, usda, aov, got, a.width, has_camera,
                             has_lights, d / f"lusdrender.{aov}.log",
                             a.lusdrender_arg)
            if rc1 or rc2 or not ref.is_file() or not got.is_file():
                results[name][aov] = {"error": f"usdrecord={rc1} lusdrender={rc2}"}
                failures.append(f"{name}/{aov}: capture failed"); continue
            read = read_png if aov == "color" else read_pfm
            ri, gi = read(ref), read(got)
            if ri.shape[:2] != gi.shape[:2]:
                results[name][aov] = {"error": f"size {ri.shape[:2]} vs {gi.shape[:2]}"}
                failures.append(f"{name}/{aov}: size mismatch"); continue
            m = METRICS[aov](ri, gi)
            results[name][aov] = m
            to_png(ri, d / f"usdrecord.{aov}.vis.png", aov)
            to_png(gi, d / f"lusdrender.{aov}.vis.png", aov)
            # "scenes": {name: {aov: {...}}} overrides; a string value marks the
            # AOV as a known, documented difference (reported, not gated).
            override = limits.get("scenes", {}).get(name, {}).get(aov)
            if isinstance(override, dict):
                override = {k: v for k, v in override.items() if not k.startswith("_")}
            if isinstance(override, str):
                m["known"] = override
                continue
            for key, limit in {**limits.get(aov, {}), **(override or {})}.items():
                if key.startswith("_"):
                    continue
                value = m.get(key)
                bad = value is not None and (
                    value < limit if key in ("alphaIoU", "agree", "coverageAgree") else value > limit)
                if bad:
                    failures.append(f"{name}/{aov}: {key}={value:.4g} vs limit {limit}")
        print(name, json.dumps(results[name]))

    (a.out / "results.json").write_text(json.dumps(results, indent=2))
    rows = []
    for name, per in results.items():
        for aov, m in per.items():
            cells = (f'<td><img src="{name}/usdrecord.{aov}.vis.png"></td>'
                     f'<td><img src="{name}/lusdrender.{aov}.vis.png"></td>')
            rows.append(f"<tr><td>{html.escape(name)}<br>{aov}</td>{cells}"
                        f"<td><pre>{html.escape(json.dumps(m, indent=1))}</pre></td></tr>")
    (a.out / "index.html").write_text(
        "<!doctype html><title>usdrecord parity</title><table border=1>"
        "<tr><th>case</th><th>usdrecord</th><th>lusdrender</th><th>metrics</th></tr>"
        + "".join(rows) + "</table>\n")
    for f in failures:
        print("FAIL", f)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
