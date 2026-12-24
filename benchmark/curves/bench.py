#!/usr/bin/env python3
"""lusdrender -curveFilter against plain supersampling: error for the work done.

  bench.py LUSDRENDER SCENE.usd --camera Far [--ref 1024] [--size 384]

The error is the RMS difference in linear light from a many-sample unfiltered
render. The work is user-space instructions of the whole run less those of an
8x8 render (loading), so other jobs on the machine do not disturb it; without
`perf` it is CPU seconds. Needs numpy.
"""
import argparse
import os
import resource
import subprocess
import tempfile

import numpy as np

import imageio_png


def run(exe, scene, cam, size, spp, flt, out):
    cmd = [exe, scene, out, "-rtPreview", "-camera", cam, "-width", str(size),
           "-height", str(size), "-samples", str(spp)] + (["-curveFilter"] if flt else [])
    log = out + ".perf"
    perf = ["perf", "stat", "-x,", "-e", "instructions:u", "-o", log]
    before = resource.getrusage(resource.RUSAGE_CHILDREN).ru_utime
    subprocess.run((perf if PERF else []) + cmd, check=True, stdout=subprocess.DEVNULL,
                   stderr=subprocess.DEVNULL)
    if PERF:
        # one line per core type on hybrid machines
        return sum(float(l.split(",")[0]) for l in open(log)
                   if "instructions" in l and l[0].isdigit()) / 1e9
    return resource.getrusage(resource.RUSAGE_CHILDREN).ru_utime - before


def linear(path):
    v = imageio_png.read(path)[..., :3].astype(np.float64) / 255
    return np.where(v <= 0.04045, v / 12.92, ((v + 0.055) / 1.055) ** 2.4)


def main():
    global PERF
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("exe")
    ap.add_argument("scene")
    ap.add_argument("--camera", default="Cam")
    ap.add_argument("--size", type=int, default=384)
    ap.add_argument("--ref", type=int, default=1024)
    ap.add_argument("--plain", type=int, nargs="*", default=[1, 4, 16, 64])
    ap.add_argument("--filter", type=int, nargs="*", default=[1, 4])
    ap.add_argument("--keep", help="keep the images here")
    a = ap.parse_args()
    PERF = subprocess.run(["perf", "stat", "-e", "instructions:u", "true"],
                          capture_output=True).returncode == 0
    with tempfile.TemporaryDirectory() as tmp:
        d = a.keep or tmp
        os.makedirs(d, exist_ok=True)
        name = lambda spp, f: os.path.join(d, f"{a.camera}-{'filter' if f else 'plain'}-{spp}.png")
        run(a.exe, a.scene, a.camera, a.size, a.ref, False, name(a.ref, False))
        ref = linear(name(a.ref, False))
        load = run(a.exe, a.scene, a.camera, 8, 1, False, os.path.join(d, "load.png"))
        print(f"{'':10}{'spp':>5}{'G instr' if PERF else 'CPU s':>10}{'RMS':>10}{'mean':>10}")
        for f, spps in ((False, a.plain), (True, a.filter)):
            for spp in spps:
                work = run(a.exe, a.scene, a.camera, a.size, spp, f, name(spp, f)) - load
                e = linear(name(spp, f)) - ref
                print(f"{'filter' if f else 'plain':10}{spp:5}{work:10.2f}"
                      f"{np.sqrt((e * e).mean()):10.5f}{e.mean():+10.5f}")


if __name__ == "__main__":
    main()
