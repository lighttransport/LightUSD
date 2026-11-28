#!/usr/bin/env python3
"""Compare CPU and Vulkan mapped normals on the USD-WG normal-map asset."""
import argparse
import math
from pathlib import Path
import struct
import subprocess
import tempfile

from check_lusdrender_smoke import read_png_rgba


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('renderer', type=Path)
    parser.add_argument('asset', type=Path, help='NormalsTextureBiasAndScale.usdz')
    parser.add_argument('--vk-device', type=int)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='lusdr-normal-parity-') as tmp:
        cpu, gpu = Path(tmp) / 'normal.pfm', Path(tmp) / 'normal.png'
        common = [str(args.renderer.resolve()), str(args.asset.resolve())]
        view = ['-camera', '/NormalsTextureBiasAndScale/Camera', '-width', '640',
                '-height', '467']
        subprocess.run([*common, str(cpu), *view, '--aov', 'shadingNormal'],
                       check=True, timeout=120)
        gpu_command = [*common, str(gpu), *view, '-vkRaster', '-rtDebugAov', 'normal']
        if args.vk_device is not None:
            gpu_command += ['-vkDevice', str(args.vk_device)]
        subprocess.run(gpu_command, check=True, timeout=120)
        with cpu.open('rb') as f:
            if (f.readline().strip(), f.readline().strip(), f.readline().strip()) != (
                    b'PF', b'640 467', b'-1.0'):
                raise ValueError('unexpected CPU normal PFM header')
            raw = f.read()
        normals = struct.unpack('<' + str(640 * 467 * 3) + 'f', raw)
        width, height, rgba = read_png_rgba(gpu)
        if (width, height) != (640, 467):
            raise ValueError('unexpected raster normal dimensions')
        error, count = 0.0, 0
        for y in range(height):
            for x in range(width):
                ci = ((height - 1 - y) * width + x) * 3
                n = normals[ci:ci + 3]
                if sum(v * v for v in n) < 0.64:
                    continue
                gi = (y * width + x) * 4
                raster = [rgba[gi + c] / 127.5 - 1.0 for c in range(3)]
                error += math.sqrt(sum((n[c] - raster[c]) ** 2 for c in range(3)))
                count += 1
        if count < 10000 or error / count > 0.05:
            raise AssertionError(f'mapped normal mismatch: {count} pixels, mean {error / max(count, 1):.4f}')
        print(f'PASS: {count} mapped normals, mean vector difference {error / count:.4f}')


if __name__ == '__main__':
    main()
