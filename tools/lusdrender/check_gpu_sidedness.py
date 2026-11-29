#!/usr/bin/env python3
"""Check single- and double-sided USD meshes in CPU and Vulkan raster."""
import argparse
from pathlib import Path
import subprocess
import tempfile

from check_lusdrender_smoke import read_png_rgba


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('renderer', type=Path)
    args = parser.parse_args()
    scene = Path(__file__).resolve().parents[2] / 'tests/usda/gpu-sidedness.usda'
    with tempfile.TemporaryDirectory(prefix='lusdr-sidedness-') as tmp:
        for backend in ('cpu', 'vkraster'):
            for camera in ('C', 'Front'):
                output = Path(tmp) / f'{backend}-{camera}.png'
                flags = ['--displayTransform', 'srgb'] if backend == 'cpu' else ['-vkRaster']
                subprocess.run([str(args.renderer.resolve()), str(scene), str(output),
                                '-width', '192', '-height', '96', '-camera', '/' + camera,
                                '-noShadows', *flags], check=True, timeout=120)
                width, height, rgba = read_png_rgba(output)
                assert (width, height) == (192, 96)
                red = green = 0
                for index in range(0, len(rgba), 4):
                    r, g, b = rgba[index:index + 3]
                    red += r > 40 and r > g * 2 and r > b * 2
                    green += g > 40 and g > r * 2 and g > b * 2
                if green < 500 or (camera == 'C' and red != 0) or (camera == 'Front' and red < 500):
                    raise AssertionError(f'{backend}/{camera}: red={red}, green={green}')
                print(f'{backend}/{camera}: red={red}, green={green}')


if __name__ == '__main__':
    main()
