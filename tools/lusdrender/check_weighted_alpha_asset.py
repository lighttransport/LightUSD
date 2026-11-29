#!/usr/bin/env python3
"""Compare sorted and weighted Vulkan blending with CPU on a shadow asset."""
import argparse
from pathlib import Path
import subprocess
import tempfile

from check_lusdrender_smoke import read_png_rgba


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('renderer', type=Path)
    parser.add_argument('scene', type=Path, help='AlphaBlendSortTest.usda')
    args = parser.parse_args()
    scene = args.scene.resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix='lusdr-weighted-alpha-') as tmp:
        root = Path(tmp)
        wrapper = root / 'camera.usda'
        wrapper.write_text(f'''#usda 1.0
(subLayers = [ @{scene.as_posix()}@ ])
def Camera "Camera" {{
 float focalLength = 32.5918831
 float horizontalAperture = 36
 float verticalAperture = 27
 float2 clippingRange = (2.58988729, 3.40334805)
 matrix4d xformOp:transform = ((1,0,0,0),(0,0.819152044289,-0.573576436351,0),
  (0,0.573576436351,0.819152044289,0),(0.00821418703196,1.71626415943,2.4524609531,1))
 uniform token[] xformOpOrder = ["xformOp:transform"]
}}
''', encoding='utf-8')
        images = []
        for name, flags in [('cpu', ['--displayTransform', 'srgb']),
                            ('sorted', ['-vkRaster']),
                            ('weighted', ['-vkRaster', '-rasterTransparency', 'weighted'])]:
            output = root / (name + '.png')
            result = subprocess.run([str(args.renderer.resolve()), str(wrapper), str(output),
                '-assetBaseDir', str(scene.parent), '-width', '640', '-height', '480',
                '-camera', '/Camera', '-bg', '0.07074,0.07074,0.07074', '-defaultTime',
                *flags], check=True, timeout=120, capture_output=True, text=True)
            if name == 'weighted' and 'raster transparency: weighted' not in result.stderr:
                raise AssertionError('weighted transparency was not confirmed active')
            width, height, pixels = read_png_rgba(output)
            assert (width, height) == (640, 480)
            images.append(pixels)
        cpu, sorted_image, weighted = images
        def error(image):
            return sum(abs(cpu[(y * 640 + x) * 4] - image[(y * 640 + x) * 4])
                       for y in range(190, 300) for x in range(110, 530)) / (110 * 420)
        sorted_error, weighted_error = error(sorted_image), error(weighted)
        if sorted_error < 0.5 or weighted_error > sorted_error * 0.6:
            raise AssertionError(f'sorted error {sorted_error:.3f}, weighted error {weighted_error:.3f}')
        for x, y in ((202, 235), (435, 239)):
            index = (y * 640 + x) * 4
            if abs(cpu[index] - weighted[index]) > 4 or sorted_image[index] < 35:
                raise AssertionError(f'translucent texture center became opaque at {(x, y)}: '
                                     f'CPU={cpu[index]}, sorted={sorted_image[index]}, weighted={weighted[index]}')
        print(f'PASS: CPU difference sorted={sorted_error:.3f}, weighted={weighted_error:.3f}')


if __name__ == '__main__':
    main()
