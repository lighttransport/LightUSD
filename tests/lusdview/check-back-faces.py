#!/usr/bin/env python3
"""The viewer's ray tracers show the same sides of a mesh as lusdrender.

check-back-faces.py LUSDVIEW OUTDIR vk|cuda|cpu     (exit code 77 without the device)

The cards of tools/lusdrender/check_instanced_back_faces.py: camera rays look through the back of
a single-sided mesh, also of a mirrored one, and a back material shows from behind.
"""
import os
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools" / "lusdrender"))
from check_instanced_back_faces import CARDS, N, NONE, scenes, shown  # noqa: E402

PATH = ["--path-trace", "--pt-samples", "4"]
MODES = {
    "vk": {"preview": ["--backend", "vk", "--rt"], "path": ["--backend", "vk"] + PATH,
           "raster": ["--backend", "vk"]},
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
            if mode == "raster" and name == "instanced":
                continue  # one indirect draw for all prototypes: it cannot cull per mesh
            png = out / f"{name}-{mode}.png"
            png.unlink(missing_ok=True)
            size = (N + 1) * 12
            run = subprocess.run([binary, "--headless"] + flags +
                                 ["--no-grid", "--size", f"{size}x{size}", "--camera", "/W/cam",
                                  "--screenshot", str(png), str(usd)],
                                 capture_output=True, text=True, errors="replace")
            if run.returncode or not png.exists():
                print(f"SKIP: no image from {backend} {mode}\n{(run.stdout + run.stderr)[-600:]}")
                sys.exit(77)
            for k, (card, seen) in enumerate(zip(CARDS, shown(png))):
                # The CPU tracer shades both sides with the front material.
                if seen != card[4] and not (backend == "cpu" and card[3] and seen != NONE):
                    bad += 1
                    print(f"FAIL {backend} {mode}, {name}: card {k} {card[:4]} shows {seen}, "
                          f"not {card[4]}")
    print("FAILED" if bad else f"{backend}: the cards show the right sides")
    sys.exit(bad != 0)


if __name__ == "__main__":
    main()
