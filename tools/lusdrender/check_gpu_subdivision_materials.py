#!/usr/bin/env python3
"""Check face-varying UVs and per-face materials after GPU subdivision."""
import argparse
from pathlib import Path
import subprocess
import tempfile

from check_lusdrender_smoke import read_png_rgba


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('renderer', type=Path)
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[2]
    samples = [(45, 40), (78, 40), (45, 84), (78, 84), (125, 64)]
    with tempfile.TemporaryDirectory(prefix='lusdr-subdiv-materials-') as tmp:
        for fixture, reversed_uv in (('subdivision-subset-texture.usda', False),
                                     ('subdivision-subset-secondary-uv.usda', True),
                                     ('subdivision-subset-custom-uv.usda', False)):
            scene = root / 'tests/usda' / fixture
            for backend, complexity in (('cpu', 'high'), ('vkraster', 'high'),
                                        ('vkraster', 'low'), ('vkr', 'high')):
                output = Path(tmp) / (backend + '-' + complexity + '.png')
                flags = (['--displayTransform', 'srgb'] if backend == 'cpu' else
                         ['-vkRaster'] if backend == 'vkraster' else ['-vkr', '-gpuShade', 'preview'])
                subprocess.run([str(args.renderer.resolve()), str(scene), str(output),
                                '-width', '192', '-height', '128', '-camera', '/C',
                                '-complexity', complexity, *flags], check=True, timeout=120)
                width, height, pixels = read_png_rgba(output)
                assert (width, height) == (192, 128)
                colors = []
                for x, y in samples:
                    index = (y * width + x) * 4
                    colors.append(pixels[index:index + 3])
                if reversed_uv:
                    green, red, yellow, blue, subset = colors
                else:
                    red, green, blue, yellow, subset = colors
                assert red[0] > max(red[1:]) + 40, (backend, colors)
                assert green[1] > max(green[0], green[2]) + 40, (backend, colors)
                assert blue[2] > max(blue[:2]) + 40, (backend, colors)
                assert min(yellow[:2]) > yellow[2] + 40, (backend, colors)
                assert subset[1] > max(subset[0], subset[2]) + 100, (backend, colors)
                print(f'{fixture} {backend}/{complexity}: texture quadrants and second subset passed')


if __name__ == '__main__':
    main()
