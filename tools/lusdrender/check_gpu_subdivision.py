#!/usr/bin/env python3
"""Check that GPU subdivision changes the cage and agrees with CPU geometry."""
import argparse
from pathlib import Path
import subprocess
import tempfile

from check_lusdrender_smoke import read_png_rgba


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('renderer', type=Path)
    parser.add_argument('scene', type=Path, help='closed subdivision test mesh')
    args = parser.parse_args()
    renderer, scene = args.renderer.resolve(), args.scene.resolve()
    with tempfile.TemporaryDirectory(prefix='lusdr-subdivision-') as tmp:
        masks = []
        for name, flags in [('cpu', ['-complexity', 'high']),
                            ('gpu-refined', ['-vkRaster', '-complexity', 'high']),
                            ('gpu-cage', ['-vkRaster', '-complexity', 'low'])]:
            path = Path(tmp) / (name + '.png')
            subprocess.run([str(renderer), str(scene), str(path), '-width', '256',
                            '-height', '256', '-viewDir', '0,0,1', '-fitScale', '0.75',
                            *flags], check=True, timeout=120)
            width, height, rgba = read_png_rgba(path)
            assert (width, height) == (256, 256)
            masks.append([max(rgba[i:i+3]) > 8 for i in range(0, len(rgba), 4)])
        cpu, gpu, cage = masks
        union = sum(a or b for a, b in zip(cpu, gpu))
        error = sum(a != b for a, b in zip(cpu, gpu)) / max(union, 1)
        change = sum(a != b for a, b in zip(gpu, cage)) / max(union, 1)
        if union < 1000 or error > 0.05 or change < 0.10:
            raise AssertionError(f'geometry masks: union={union}, CPU/GPU error={error:.3f}, '
                                 f'cage change={change:.3f}')
        print(f'PASS: CPU/GPU silhouette error={error:.3f}; subdivision changed {change:.3f}')


if __name__ == '__main__':
    main()
