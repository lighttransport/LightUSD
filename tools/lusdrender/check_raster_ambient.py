#!/usr/bin/env python3
"""Check the Vulkan raster ambient control and its unchanged default."""
import argparse
from pathlib import Path
import subprocess
import tempfile

from check_lusdrender_smoke import read_png_rgba
from check_raster_camera_light import SCENE


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('renderer', type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='lusdr-ambient-') as tmp:
        root = Path(tmp)
        scene = root / 'scene.usda'
        scene.write_text(SCENE)
        colors = []
        for index, flags in enumerate(([], ['-ambient', '0.12'], ['-ambient', '0'])):
            output = root / f'{index}.png'
            subprocess.run([str(args.renderer.resolve()), str(scene), str(output),
                            '-vkRaster', '-referenceCameraLight', '-camera', '/Near',
                            '-width', '64', '-height', '64', *flags], check=True, timeout=120)
            width, height, rgba = read_png_rgba(output)
            offset = ((height // 2) * width + width // 2) * 4
            colors.append(tuple(rgba[offset:offset + 3]))
        if max(abs(a - b) for a, b in zip(colors[0], colors[1])) > 1:
            raise AssertionError(f'default ambient changed: {colors}')
        if min(a - b for a, b in zip(colors[1], colors[2])) < 5:
            raise AssertionError(f'ambient option did not affect raster output: {colors}')
        print(f'PASS: default, explicit 0.12, and zero ambient: {colors}')


if __name__ == '__main__':
    main()
