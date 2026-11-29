#!/usr/bin/env python3
"""Detect isolated primary-ray holes in a refined Catmull–Clark cube."""
import argparse
from pathlib import Path
import subprocess
import tempfile

from check_lusdrender_smoke import read_png_rgba


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('renderer', type=Path)
    parser.add_argument('scene', type=Path, help='the usd-assets Catmull–Clark cube')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='lusdr-subdiv-cracks-') as tmp:
        root = Path(tmp)
        scene = args.scene.resolve()
        wrapper = root / 'camera.usda'
        wrapper.write_text(f'''#usda 1.0
( subLayers = [ @{scene.as_posix()}@ ] )
def Camera "Camera" {{
 float focalLength = 32.5918831
 float horizontalAperture = 36
 float verticalAperture = 27
 float2 clippingRange = (1.27063872, 2.31063872)
 matrix4d xformOp:transform = ((1,0,0,0),(0,1,0,0),(0,0,1,0),(0,0,1.79063871704,1))
 uniform token[] xformOpOrder = ["xformOp:transform"]
}}
''', encoding='utf-8')
        output = root / 'image.png'
        subprocess.run([str(args.renderer.resolve()), str(wrapper), str(output),
                        '-width', '640', '-height', '480', '-camera', '/Camera',
                        '-complexity', 'high', '-noShadows', '--displayTransform', 'srgb',
                        '-defaultTime'], check=True, timeout=120)
        width, height, pixels = read_png_rgba(output)
        assert (width, height) == (640, 480)
        def brightness(x, y):
            index = (y * width + x) * 4
            return max(pixels[index:index + 3])
        holes = [(x, y) for y in range(120, 360) for x in range(210, 430)
                 if brightness(x, y) < 20 and
                 min(brightness(x + dx, y + dy) for dx, dy in
                     ((1, 0), (-1, 0), (0, 1), (0, -1))) > 50]
        if holes:
            raise AssertionError(f'{len(holes)} isolated holes: {holes[:8]}')
        print('PASS: no isolated primary-ray holes in refined mesh')


if __name__ == '__main__':
    main()
