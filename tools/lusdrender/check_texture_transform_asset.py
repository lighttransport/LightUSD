#!/usr/bin/env python3
"""Compare CPU and Vulkan results for usd-assets TextureTransformTest."""
import argparse
from pathlib import Path
import subprocess
import tempfile

from PIL import Image, ImageChops, ImageFilter, ImageStat

from check_lusdrender_smoke import read_png_rgba


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('renderer', type=Path)
    parser.add_argument('asset', type=Path, help='TextureTransformTest.usd')
    parser.add_argument('--vk-device', type=int)
    parser.add_argument('--backend', choices=('vkraster', 'vkr'), default='vkraster')
    args = parser.parse_args()
    renderer, asset = args.renderer.resolve(), args.asset.resolve()
    with tempfile.TemporaryDirectory(prefix='lusdr-texture-transform-') as tmp:
        images = []
        for backend in ('cpu', args.backend):
            path = Path(tmp) / (backend + '.png')
            cmd = [str(renderer), str(asset), str(path), '-width', '800',
                   '-height', '600', '-viewDir', '0,0,1', '-fitScale', '0.75',
                   '-referenceCameraLight', '-ambient', '0']
            if backend == 'cpu':
                # Match the display encoding used by the GPU raster path in
                # the render-comparison capture set. Without this, CPU uses
                # its default filmic curve while Vulkan writes sRGB display
                # values, creating a large brightness error unrelated to UVs.
                cmd += ['-displayTransform', 'srgb']
            if backend != 'cpu':
                cmd += ['-vkRaster' if backend == 'vkraster' else '-vkr']
                if args.vk_device is not None:
                    cmd += ['-vkDevice', str(args.vk_device)]
            subprocess.run(cmd, check=True, timeout=120)
            width, height, pixels = read_png_rgba(path)
            assert (width, height) == (800, 600)
            images.append(pixels)

        # These regions cover the six panel interiors and avoid their borders.
        # CPU sampling uses USD's lower-left UV origin and authored wrap modes;
        # comparing the full regions catches both flipped images and repeating
        # the arrow where the USD material specifies clamp.
        boxes = [(85, 100, 250, 270), (315, 100, 480, 270),
                 (550, 100, 715, 270), (85, 325, 260, 500),
                 (315, 325, 480, 500), (545, 325, 715, 500)]
        for index, (x0, y0, x1, y1) in enumerate(boxes):
            error = sum(abs(images[0][(y * 800 + x) * 4 + c] -
                            images[1][(y * 800 + x) * 4 + c])
                        for y in range(y0, y1) for x in range(x0, x1)
                        for c in range(3)) / ((x1 - x0) * (y1 - y0) * 3)
            if args.backend == 'vkr':
                # Ray-query lighting differs from CPU PreviewSurface shading
                # on these gray/metal panels. Compare luminance edges here so
                # brightness changes do not obscure a misplaced or flipped
                # texture; raster parity still checks the full RGB values.
                edge_images = []
                for pixels in images:
                    image = Image.frombytes('RGBA', (800, 600), bytes(pixels))
                    edge_images.append(image.convert('RGB').convert('L').filter(
                        ImageFilter.FIND_EDGES).crop((x0, y0, x1, y1)))
                edge_error = ImageStat.Stat(ImageChops.difference(*edge_images)).mean[0]
                if edge_error > 8:
                    raise AssertionError(
                        f'panel {index + 1}: texture edge difference {edge_error:.2f}')
                print(f'panel {index + 1}: RGB mean {error:.2f}, '
                      f'texture edge mean {edge_error:.2f}')
            else:
                if error > 18:
                    raise AssertionError(f'panel {index + 1}: mean difference {error:.2f}')
                print(f'panel {index + 1}: mean difference {error:.2f}')
        print(f'PASS: CPU and {args.backend} texture transform panels agree')


if __name__ == '__main__':
    main()
