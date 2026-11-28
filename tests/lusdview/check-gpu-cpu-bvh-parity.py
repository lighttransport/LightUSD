#!/usr/bin/env python3
"""Vulkan compute-BVH (GPU) vs CPU prototype BVH corpus parity.

For every corpus fixture that has renderable geometry, run

  * `--backend vk --rt` -> Vulkan compute-BVH/hardware-RT path consuming the
    canonicalized HostScene BLAS/TLAS upload (lusdview logs
    "canonical HostScene: N world triangles, P prototypes"), and
  * `--cpu-rt` -> LightRT CPU prototype-BVH tracer (logs "CPU RT ... N tris").

Mesh fixtures must trace exactly the same canonical world-triangle count on
both paths. Points/curves/gaussian fixtures expand carriers differently in each
backend, so for those only successful non-empty renders are required.

Skips (77) when lusdview is missing or no Vulkan RT backend is available.

Usage: check-gpu-cpu-bvh-parity.py <lusdview> <usda_dir> <work_dir>
"""
import os
import re
import subprocess
import sys

from gpu_backend import detect_gpu, vk_device_args

SKIP = 77

FIXTURES = [
    "cube.usda",
    "instancing-001.usda",
    "usdskel-001.usda",
    "skelanimation-full-001.usda",
    "blendshape-full-001.usda",
    "ue-skinned-blendshape.usda",
    "pointinstancer-full-001.usda",
    "pointinstancer-expand-001.usda",
    "points-full-001.usda",
    "lusdview-gaussian-points.usda",
    "curves.usda",
    "primvar-interpolation-001.usda",
    "usdlux_advanced_features.usda",
    "lusdrender-backplate-001.usda",
    "lusdview-raster-shadow.usda",
]

# Backend-specific carrier expansion counts (GPU canvas / CPU proxy triangles).
# Pure-mesh fixtures use exact canonical equality instead.
CARRIER_EXPECT = {
    # 55 loaded point samples -> CPU octahedron proxy emits 440 triangles.
    "points-full-001.usda": {"samples": 55, "cpu_tris": 440},
    # 2 visible gaussian splats -> CPU proxy emits 32 triangles.
    "lusdview-gaussian-points.usda": {"samples": 4, "cpu_tris": 32},
    # GPU tessellates curve carriers to 55298 canonical triangles; CPU 27650.
    "curves.usda": {"gpu_canon": 55298, "cpu_tris": 27650},
    # Mixed points+curves scene: GPU 624 canonical triangles; CPU 400.
    "primvar-interpolation-001.usda": {"gpu_canon": 624, "cpu_tris": 400},
}

# Fixtures whose GPU/CPU triangle expansion is identical canonical mesh data.
MESH_PARITY = {
    "cube.usda",
    "instancing-001.usda",
    "usdskel-001.usda",
    "skelanimation-full-001.usda",
    "blendshape-full-001.usda",
    "ue-skinned-blendshape.usda",
    "pointinstancer-full-001.usda",
    "pointinstancer-expand-001.usda",
    "usdlux_advanced_features.usda",
    "lusdrender-backplate-001.usda",
    "lusdview-raster-shadow.usda",
}


def run(cmd):
    env = dict(os.environ)
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                       env=env, timeout=300)
    return r.returncode, r.stdout.decode(errors="replace")


def ppm_stats(path):
    with open(path, "rb") as f:
        data = f.read()
    if not data.startswith(b"P6"):
        raise RuntimeError("not a P6 PPM")
    fields = []
    i = 2
    while len(fields) < 3:
        while i < len(data) and data[i] in b" \t\r\n":
            i += 1
        if data[i:i + 1] == b"#":
            while i < len(data) and data[i] not in b"\r\n":
                i += 1
            continue
        j = i
        while j < len(data) and data[j] not in b" \t\r\n":
            j += 1
        fields.append(int(data[i:j]))
        i = j
    while i < len(data) and data[i] in b" \t\r\n":
        i += 1
    w, h, _ = fields
    pix = data[i:]
    if len(pix) < w * h * 3:
        raise RuntimeError("truncated PPM")
    bg = pix[0:3]
    non_bg = sum(1 for p in range(0, w * h * 3, 3)
                 if pix[p:p + 3] != bg)
    return w, h, non_bg


def main():
    if len(sys.argv) < 4:
        print("usage: check-gpu-cpu-bvh-parity.py <lusdview> <usda_dir> <work>")
        return SKIP
    binary, usda_dir, work = sys.argv[1:4]
    if not os.path.isfile(binary):
        print("lusdview binary missing")
        return SKIP
    os.makedirs(work, exist_ok=True)

    checked = 0
    for name in FIXTURES:
        scene = os.path.join(usda_dir, name)
        if not os.path.isfile(scene):
            print(f"{name}: fixture missing")
            return SKIP
        stem = name.replace(".usda", "")
        vk_img = os.path.join(work, stem + "_vk.ppm")
        cpu_img = os.path.join(work, stem + "_cpu.ppm")

        vk_rc, vk_log = run([binary, *vk_device_args("vk"), "--headless",
                             "--rt", "--size", "64x36", "--frames", "1",
                             "--screenshot", vk_img, scene])
        if vk_rc != 0:
            print(f"{name}: Vulkan RT failed\n{vk_log[-1500:]}")
            return 1
        if ("using compute-BVH fallback" not in vk_log and
                "hardware ray query" not in vk_log):
            print("Vulkan RT did not report an RT path; skipping")
            return SKIP
        if "Vulkan ray tracing enabled" not in vk_log:
            print(f"{name}: Vulkan RT not enabled\n{vk_log[-1500:]}")
            return 1

        cpu_rc, cpu_log = run([binary, "--headless", "--cpu-rt", "--size",
                               "64x36", "--frames", "1", "--screenshot",
                               cpu_img, scene])
        if cpu_rc != 0:
            print(f"{name}: CPU RT failed\n{cpu_log[-1500:]}")
            return 1

        m = re.search(r"CPU RT wrote .*?\((\d+)x(\d+), (\d+) tris", cpu_log)
        if not m:
            print(f"{name}: CPU RT missing triangle count\n{cpu_log[-1500:]}")
            return 1
        cpu_tris = int(m.group(3))
        _, _, vk_non_bg = ppm_stats(vk_img)
        _, _, cpu_non_bg = ppm_stats(cpu_img)
        if vk_non_bg == 0 or cpu_non_bg == 0:
            print(f"{name}: empty silhouette vk={vk_non_bg} cpu={cpu_non_bg}")
            return 1

        if name in MESH_PARITY:
            m = re.search(r"canonical HostScene: (\d+) world triangles, "
                          r"(\d+) prototypes", vk_log)
            if not m:
                print(f"{name}: missing canonical HostScene log")
                return 1
            gpu_tris = int(m.group(1))
            if gpu_tris != cpu_tris or gpu_tris == 0:
                print(f"{name}: triangle count mismatch "
                      f"gpu={gpu_tris} cpu={cpu_tris}")
                return 1
        elif name in CARRIER_EXPECT:
            e = CARRIER_EXPECT[name]
            if "gpu_canon" in e:
                m = re.search(r"canonical HostScene: (\d+) world triangles",
                              vk_log)
                if not m or int(m.group(1)) != e["gpu_canon"]:
                    print(f"{name}: GPU canonical curve expansion mismatch: "
                          f"{m.group(1) if m else 'missing'} != "
                          f"{e['gpu_canon']}")
                    return 1
            if "samples" in e:
                m = re.search(r"retained \d+ Points prim\(s\) / (\d+) samples",
                              vk_log)
                if not m or int(m.group(1)) != e["samples"]:
                    print(f"{name}: carrier sample mismatch: "
                          f"{m.group(1) if m else 'missing'} != {e['samples']}")
                    return 1
            if cpu_tris != e["cpu_tris"]:
                print(f"{name}: CPU proxy expansion mismatch: "
                      f"{cpu_tris} != {e['cpu_tris']}")
                return 1
        checked += 1

    if checked != len(FIXTURES):
        print(f"checked {checked}/{len(FIXTURES)}")
        return 1
    print(f"GPU/CPU BVH corpus parity OK: {checked} fixtures, "
          f"gpu={detect_gpu()}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
