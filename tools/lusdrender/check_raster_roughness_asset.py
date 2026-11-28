#!/usr/bin/env python3
"""Check the 0.33 roughness highlight in the USD-WG roughness asset."""
import argparse
from pathlib import Path
import subprocess
import tempfile

from check_lusdrender_smoke import read_png_rgba


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('renderer', type=Path)
    parser.add_argument('asset', type=Path, help='RoughnessTest.usdz')
    parser.add_argument('--vk-device', type=int)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='lusdr-roughness-') as tmp:
        output = Path(tmp) / 'roughness.png'
        cmd = [str(args.renderer.resolve()), str(args.asset.resolve()), str(output),
               '-vkRaster', '-width', '640', '-height', '480', '-viewDir',
               '0,-1,0', '-fitScale', '0.75', '-referenceCameraLight']
        if args.vk_device is not None:
            cmd += ['-vkDevice', str(args.vk_device)]
        subprocess.run(cmd, check=True, timeout=120)
        width, height, rgba = read_png_rgba(output)
        assert (width, height) == (640, 480)

        def mean(x0, x1):
            values = [rgba[(y * width + x) * 4] for y in range(220, 230)
                      for x in range(x0, x1)]
            return sum(values) / len(values)

        highlight, shoulder = mean(290, 350), mean(150, 210)
        if highlight - shoulder < 60:
            raise AssertionError(f'roughness highlight too weak: {highlight:.1f} vs {shoulder:.1f}')
        print(f'PASS: roughness highlight {highlight:.1f}, shoulder {shoulder:.1f}')


if __name__ == '__main__':
    main()
