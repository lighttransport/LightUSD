#!/usr/bin/env python3
"""Check CPU distant-light solid-angle scaling on the USD-WG normal asset."""
import argparse
from pathlib import Path
import subprocess
import tempfile

from check_lusdrender_smoke import read_png_rgba


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('renderer', type=Path)
    parser.add_argument('asset', type=Path, help='NormalsTextureBiasAndScale.usdz')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='lusdr-distant-light-') as tmp:
        pixels = []
        for enabled in (False, True):
            output = Path(tmp) / (str(enabled) + '.png')
            command = [str(args.renderer.resolve()), str(args.asset.resolve()), str(output),
                       '-camera', '/NormalsTextureBiasAndScale/Camera', '-width', '640',
                       '-height', '467', '-displayTransform', 'srgb']
            if enabled:
                command += ['-distantSolidAngle']
            subprocess.run(command, check=True, timeout=120)
            width, height, rgba = read_png_rgba(output)
            assert (width, height) == (640, 467)
            pixels.append(rgba[(300 * width + 130) * 4])
        if pixels[0] < 250 or not 50 <= pixels[1] <= 245:
            raise AssertionError(f'distant light scaling not applied: {pixels}')
        print(f'PASS: unscaled/scaled distant-light pixel {pixels}')


if __name__ == '__main__':
    main()
