#!/usr/bin/env python3
"""lusdrender host API: a translated asset renders exactly like the same USD.

    check_host_translator.py HOST_EXE LUSDRENDER_EXE OUTDIR

HOST_EXE is lusdrender with a translator for ".lusdrtri" (tests/host_translator_main.cc).
Renders (1) a .lusdrtri root, (2) a .usda referencing it, through the host, and
(3) the equivalent plain .usda through lusdrender; all three PNGs must be equal
and not blank. Without the translator, plain lusdrender must refuse the file.
"""
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_lusdrender_smoke import read_png_rgba  # noqa: E402

TRI = "-1 -1 0  1 -1 0  0 1 0\n"
USDA_TRI = """#usda 1.0
(
  defaultPrim = "Tri"
  upAxis = "Y"
)
def Mesh "Tri" {
  point3f[] points = [(-1, -1, 0), (1, -1, 0), (0, 1, 0)]
  int[] faceVertexCounts = [3]
  int[] faceVertexIndices = [0, 1, 2]
  uniform token subdivisionScheme = "none"
}
"""
SCENE = """#usda 1.0
(
  upAxis = "Y"
)
def "Tri" (prepend references = @./tri.lusdrtri@) {}
"""


def render(exe, src, png):
    args = [exe, str(src), str(png), "-w", "64", "-height", "64", "-autoframe", "-threads", "2"]
    return subprocess.run(args, capture_output=True, text=True, timeout=120)


def main():
    host, plain, out = sys.argv[1], sys.argv[2], Path(sys.argv[3]) / "host-translator"
    out.mkdir(parents=True, exist_ok=True)
    (out / "tri.lusdrtri").write_text(TRI)
    (out / "tri.usda").write_text(USDA_TRI)
    (out / "scene.usda").write_text(SCENE)
    runs = {"root": (host, out / "tri.lusdrtri"), "reference": (host, out / "scene.usda"),
            "plain": (plain, out / "tri.usda")}
    images = {}
    for name, (exe, src) in runs.items():
        png = out / f"{name}.png"
        r = render(exe, src, png)
        if r.returncode != 0 or not png.exists():
            print(f"FAIL {name}: exit {r.returncode}\n{r.stderr[-2000:]}")
            return 1
        images[name] = read_png_rgba(png)
    w, h, px = images["plain"]
    if len(set(px)) < 2:
        print("FAIL: plain render is blank")
        return 1
    for name in ("root", "reference"):
        if images[name] != images["plain"]:
            print(f"FAIL: {name} render differs from the plain USD render")
            return 1
    r = render(plain, out / "tri.lusdrtri", out / "refused.png")
    if r.returncode == 0:
        print("FAIL: plain lusdrender accepted a file it cannot read")
        return 1
    print("host translator: root, reference and plain renders are identical")
    return 0


if __name__ == "__main__":
    sys.exit(main())
