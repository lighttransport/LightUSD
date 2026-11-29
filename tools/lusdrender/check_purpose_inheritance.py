#!/usr/bin/env python3
"""Check authored, inherited, and unrecognized purposes on CPU and Vulkan."""
import argparse
from pathlib import Path
import subprocess
import tempfile

from check_lusdrender_smoke import read_png_rgba


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('renderer', type=Path)
    args = parser.parse_args()
    scene = Path(__file__).resolve().parents[2] / 'tests/usda/render-purpose-inheritance.usda'
    with tempfile.TemporaryDirectory(prefix='lusdr-purpose-') as tmp:
        for backend in ('cpu', 'vkraster'):
            output = Path(tmp) / f'{backend}.png'
            flags = [] if backend == 'cpu' else ['-vkRaster']
            subprocess.run([str(args.renderer.resolve()), str(scene), str(output),
                            '-width', '480', '-height', '160', '-viewDir', '0,0,1',
                            '-purpose', 'default,proxy', '-noShadows', *flags],
                           check=True, timeout=120)
            _, _, rgba = read_png_rgba(output)
            counts = {'green': 0, 'cyan': 0, 'red': 0, 'blue': 0, 'yellow': 0}
            for i in range(0, len(rgba), 4):
                r, g, b = rgba[i:i + 3]
                if max(r, g, b) < 30:
                    continue
                key = ('yellow' if r > 30 and g > 30 and b < 20 else
                       'cyan' if g > 30 and b > 30 and r < 20 else
                       'red' if r > 30 and g < 20 and b < 20 else
                       'green' if g > 30 and r < 20 and b < 20 else
                       'blue' if b > 30 and r < 20 and g < 20 else None)
                if key:
                    counts[key] += 1
            if counts['green'] < 100 or counts['cyan'] < 100 or any(
                    counts[key] > 10 for key in ('red', 'blue', 'yellow')):
                raise AssertionError(f'{backend}: {counts}')
            print(f'{backend}: {counts}')


if __name__ == '__main__':
    main()
