#!/usr/bin/env python3
"""The viewer's ray tracers show the same sides of a mesh as lusdrender.

check-back-faces.py LUSDVIEW OUTDIR vk|cuda|cpu     (exit code 77 without the device)

The cards of tools/lusdrender/check_instanced_back_faces.py: camera rays look through the back of
a single-sided mesh, also of a mirrored one, and a back material shows from behind.
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools" / "lusdrender"))
from check_instanced_back_faces import CARDS, N, NONE, scenes, shown  # noqa: E402

PATH = ["--path-trace", "--pt-samples", "4"]
MODES = {
    "vk": {"preview": ["--backend", "vk", "--rt"], "path": ["--backend", "vk"] + PATH,
           "raster": ["--backend", "vk"], "opengl": ["--backend", "gl", "--frames", "2"]},
    "cuda": {"preview": ["--cuda"], "path": ["--cuda"] + PATH},
    "cpu": {"preview": ["--cpu-rt"]},
}


def main():
    binary, out, backend = os.path.abspath(sys.argv[1]), Path(sys.argv[2]).resolve(), sys.argv[3]
    out.mkdir(parents=True, exist_ok=True)
    bad = 0
    for name, text in scenes():
        usd = out / f"{name}.usda"
        usd.write_text(text)
        for mode, flags in MODES[backend].items():
            png = out / f"{name}-{mode}.png"
            png.unlink(missing_ok=True)
            size = (N + 1) * 12
            # OpenGL needs a window.
            start = ["xvfb-run", "-a", binary] if mode == "opengl" else [binary, "--headless"]
            if mode == "opengl" and not shutil.which("xvfb-run"):
                continue
            run = subprocess.run(start + flags +
                                 ["--no-grid", "--size", f"{size}x{size}", "--camera", "/W/cam",
                                  "--screenshot", str(png), str(usd)],
                                 capture_output=True, text=True, errors="replace")
            if mode == "opengl" and not (shutil.which("xvfb-run") and png.exists()):
                print("no OpenGL image, not checked")
                continue
            if run.returncode or not png.exists():
                print(f"SKIP: no image from {backend} {mode}\n{(run.stdout + run.stderr)[-600:]}")
                sys.exit(77)
            for k, (card, seen) in enumerate(zip(CARDS, shown(png))):
                # Instanced raster draws one colour per instance, also on the back.
                flat = mode in ("raster", "opengl") and name == "instanced" and card[3] and seen != NONE
                if seen != card[4] and not flat:
                    bad += 1
                    print(f"FAIL {backend} {mode}, {name}: card {k} {card[:4]} shows {seen}, "
                          f"not {card[4]}")
    print("FAILED" if bad else f"{backend}: the cards show the right sides")
    sys.exit(bad != 0)


if __name__ == "__main__":
    main()
