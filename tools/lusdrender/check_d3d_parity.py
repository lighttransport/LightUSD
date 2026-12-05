#!/usr/bin/env python3
"""-d3d (Direct3D 11), -d3d12 and -vk (Vulkan compute) share one host path: the same camera rays,
chunked nearest-hit merge and shading. Their PNGs must be byte-identical, with one chunk and with
several (-gpuTriangleChunk), on a scene with more than one mesh.

    check_d3d_parity.py LUSDRENDER OUTDIR

Exit 77 (skip) when a backend has no device here.
"""
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_usdrecord_sidedness import mesh, scene  # noqa: E402

BACKENDS = {"d3d11": ["-d3d"], "d3d12": ["-d3d12"], "vk": ["-vk"]}


def main():
    exe, out = sys.argv[1], Path(sys.argv[2]) / "d3d-parity"
    out.mkdir(parents=True, exist_ok=True)
    usda = out / "two.usda"
    scene(usda, [mesh("A", "[0, 1, 2]", "(0, 0, 1)", -0.6), mesh("B", "[0, 1, 2]", "(0, 0, 1)", 0.6)])
    failures = 0
    for chunk in ([], ["-gpuTriangleChunk", "1"]):
        images = {}
        for name, flags in BACKENDS.items():
            png = out / f"{name}{'-chunked' if chunk else ''}.png"
            cmd = [exe, str(usda), str(png), "-camera", "/Cam", "-w", "64", "-height", "64"] + flags + chunk
            r = subprocess.run(cmd, capture_output=True, text=True, timeout=300)
            if r.returncode != 0:
                text = r.stderr.lower()
                if "failed to create" in text or "not built" in text or "built without" in text:
                    print(f"skip: {name} unavailable: {r.stderr.strip().splitlines()[-1]}")
                    return 77
                print(f"FAIL {name}: exit {r.returncode}\n{r.stderr[-1500:]}")
                return 1
            images[name] = png.read_bytes()
        same = len(set(images.values())) == 1
        print(f"{'chunked' if chunk else 'single chunk'}: {'identical' if same else 'DIFFER'}")
        failures += 0 if same else 1
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
