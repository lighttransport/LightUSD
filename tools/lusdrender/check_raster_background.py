#!/usr/bin/env python3
"""Check linear background encoding in CPU and Vulkan raster PNGs."""
import argparse
from pathlib import Path
import subprocess
import tempfile

from check_lusdrender_smoke import read_png_rgba


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('renderer', type=Path)
    parser.add_argument('scene', type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='lusdr-background-') as tmp:
        colors = []
        for backend in ('cpu', 'vkraster'):
            output = Path(tmp) / (backend + '.png')
            flags = ['--displayTransform', 'srgb'] if backend == 'cpu' else ['-vkRaster']
            subprocess.run([str(args.renderer.resolve()), str(args.scene.resolve()), str(output),
                            '-width', '128', '-height', '96', '-bg', '0.07074,0.18,0.5',
                            *flags], check=True, timeout=120)
            _, _, rgba = read_png_rgba(output)
            colors.append(tuple(rgba[:3]))
        if max(abs(a-b) for a, b in zip(*colors)) > 1:
            raise AssertionError(f'background RGB differs: {colors}')
        if not (70 <= colors[0][0] <= 80 and 110 <= colors[0][1] <= 125 and
                180 <= colors[0][2] <= 195):
            raise AssertionError(f'background is not sRGB encoded: {colors}')
        print(f'PASS: CPU and Vulkan background RGB {colors}')


if __name__ == '__main__':
    main()
