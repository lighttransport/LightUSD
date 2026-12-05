#!/usr/bin/env python3
"""-usdrecordSidedness: usdrecord/Storm (UsdImagingGL default) sidedness on the CPU preview path.

    check_usdrecord_sidedness.py LUSDRENDER OUTDIR

A single-sided triangle seen from behind is culled by default but drawn with the option; a
front-facing single-sided triangle whose authored normal points away stays lit by default
(normals face the viewer) but turns dark with the option, as in Storm. Each case runs with one
mesh and with two meshes (separate material-table records); GPU backends reject the option.
"""
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_lusdrender_smoke import read_png_rgba  # noqa: E402

CAMERA = """def Camera "Cam" {
  matrix4d xformOp:transform = ( (1, 0, 0, 0), (0, 1, 0, 0), (0, 0, 1, 0), (0, 0, 5, 1) )
  uniform token[] xformOpOrder = ["xformOp:transform"]
  float horizontalAperture = 24
  float verticalAperture = 24
  float focalLength = 32
}
"""


def mesh(name, indices, normal, x=0.0):
    return f"""def Mesh "{name}" {{
  point3f[] points = [({x - 1}, -1, 0), ({x + 1}, -1, 0), ({x}, 1, 0)]
  int[] faceVertexCounts = [3]
  int[] faceVertexIndices = {indices}
  normal3f[] normals = [{normal}, {normal}, {normal}] (interpolation = "vertex")
  uniform token subdivisionScheme = "none"
  color3f[] primvars:displayColor = [(0.6, 0.6, 0.6)]
}}
"""


def scene(path, meshes):
    path.write_text("#usda 1.0\n(\n  upAxis = \"Y\"\n)\n" + CAMERA + "".join(meshes))


def center(exe, usda, png, flags):
    cmd = [exe, str(usda), str(png), "-camera", "/Cam", "-referenceCameraLight", "-w", "32",
           "-height", "32", "-bg", "1,0,1", "-threads", "2"] + flags
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
    if r.returncode != 0:
        raise RuntimeError(f"{' '.join(cmd)}: exit {r.returncode}\n{r.stderr[-1500:]}")
    w, h, px = read_png_rgba(png)
    i = ((h // 2) * w + w // 2) * 4
    return tuple(px[i:i + 3])


def main():
    exe, out = sys.argv[1], Path(sys.argv[2]) / "usdrecord-sidedness"
    out.mkdir(parents=True, exist_ok=True)
    back = mesh("Back", "[0, 2, 1]", "(0, 0, -1)")          # winding faces away from the camera
    away = mesh("Away", "[0, 1, 2]", "(0, 0, -1)")          # faces the camera, normal points away
    cases = {
        "back-one-mesh": [back], "back-two-meshes": [back, mesh("Other", "[0, 1, 2]", "(0, 0, 1)", 30.0)],
        "away-one-mesh": [away], "away-two-meshes": [away, mesh("Other", "[0, 1, 2]", "(0, 0, 1)", 30.0)],
    }
    failures = []
    for name, meshes in cases.items():
        usda = out / f"{name}.usda"
        scene(usda, meshes)
        default = center(exe, usda, out / f"{name}.default.png", [])
        storm = center(exe, usda, out / f"{name}.usdrecord.png", ["-usdrecordSidedness"])
        is_bg = lambda c: c[0] > c[1] + 100 and c[2] > c[1] + 100  # noqa: E731
        lit = lambda c: not is_bg(c) and c[0] > 40  # noqa: E731
        dark = lambda c: not is_bg(c) and c[0] <= 40  # noqa: E731
        if name.startswith("back"):
            ok = is_bg(default) and not is_bg(storm)
        else:
            ok = lit(default) and dark(storm)
        print(f"{name}: default {default} usdrecord {storm} {'ok' if ok else 'FAIL'}")
        if not ok:
            failures.append(name)
    r = subprocess.run([exe, str(out / "back-one-mesh.usda"), str(out / "gpu.png"), "-vk",
                        "-usdrecordSidedness"], capture_output=True, text=True, timeout=120)
    if r.returncode == 0 or "CPU preview renderer only" not in r.stderr:
        failures.append("gpu-rejects")
        print("FAIL: a GPU backend accepted -usdrecordSidedness")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
