#!/usr/bin/env python3
"""Check unbound displayColor is applied once in Vulkan raster albedo."""
import argparse
from pathlib import Path
import subprocess
import tempfile

from check_lusdrender_smoke import read_png_rgba


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('renderer', type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='lusdr-display-color-') as tmp:
        scene = Path(tmp) / 'scene.usda'
        scene.write_text('''#usda 1.0
def Cube "Box" {
    color3f[] primvars:displayColor = [(0.25, 0.5, 0.8)]
}
''')
        output = Path(tmp) / 'color.png'
        subprocess.run([str(args.renderer.resolve()), str(scene), str(output),
                        '-width', '128', '-height', '128', '-viewDir', '0,0,1',
                        '-vkRaster', '-rtDebugAov', 'base'], check=True, timeout=120)
        width, height, rgba = read_png_rgba(output)
        pixel = rgba[((height // 2) * width + width // 2) * 4:][:3]
        expected = (64, 128, 204)
        if any(abs(actual - target) > 2 for actual, target in zip(pixel, expected)):
            raise AssertionError(f'albedo {tuple(pixel)}; expected approximately {expected}')
        print(f'PASS: unbound displayColor albedo {tuple(pixel)}')


if __name__ == '__main__':
    main()
