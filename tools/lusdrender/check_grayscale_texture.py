#!/usr/bin/env python3
"""Compare grayscale-alpha textures with equivalent RGBA textures."""
import argparse
from pathlib import Path
import subprocess
import tempfile

from PIL import Image, ImageChops
from check_color_filtering import SCENE


def compare(renderer, scene_a, scene_b, root, label, alpha_control=None,
            vkr_cpu_shade=False, gpu_chunk=None, force_compute=False):
    for backend in ('cpu', 'vkraster', 'vkr'):
        options = {'cpu': ['-rtPreview', '-threads', '1'],
                   'vkraster': ['-vkRaster', '-exposure', '0'],
                   'vkr': (['-vkr', '-gpuShade', 'cpu'] if vkr_cpu_shade
                           else ['-vkr', '-gpuShade', 'preview'])}[backend]
        if backend == 'vkr' and gpu_chunk:
            options += ['-gpuTriangleChunk', str(gpu_chunk)]
        if backend == 'vkr' and force_compute:
            options += ['-forceVkrFallback']
        outputs = []
        scenes = [scene_a, scene_b] + ([alpha_control] if alpha_control else [])
        for index, scene in enumerate(scenes):
            output = root / f'{label}-{backend}-{index}.png'
            subprocess.run([str(renderer), str(scene), str(output), '-w', '96',
                            '-height', '96', '-bg', '0,0,0'] +
                           (['-camera', '/C'] if label in ('generated', 'layered', 'clipped', 'blended') else []) + options,
                           check=True, timeout=120, stdout=subprocess.DEVNULL)
            outputs.append(Image.open(output).convert('RGBA'))
        if max(hi for _, hi in outputs[0].convert('RGB').getextrema()) < 10:
            raise AssertionError(f'{label} {backend}: image is blank')
        if label in ('layered', 'clipped', 'blended'):
            red_pixels = sum(r > g + 30 and r > b + 30
                             for r, g, b in outputs[0].convert('RGB').getdata())
            if label in ('layered', 'blended') and red_pixels < 100:
                raise AssertionError(f'{label} {backend}: rear surface is not visible through cutout')
            if label == 'clipped' and red_pixels > 10:
                raise AssertionError(f'{label} {backend}: cutout ray passed the camera far plane')
        error = max(hi for _, hi in ImageChops.difference(outputs[0], outputs[1]).getextrema())
        if error > 1:
            raise AssertionError(f'{label} {backend}: maximum channel difference {error}')
        if alpha_control:
            alpha_effect = max(hi for _, hi in ImageChops.difference(
                outputs[0], outputs[2]).getextrema())
            if alpha_effect < 5:
                raise AssertionError(f'{label} {backend}: opacity has no visible effect')
        print(f'PASS: {label} {backend} max channel difference {error}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('renderer', type=Path)
    parser.add_argument('asset', type=Path, help='TextureFileFormatTests/png_grayscale_8-bit.usda')
    parser.add_argument('--vkr-cpu-shade', action='store_true',
                        help='test Vulkan ray tracing with CPU preview shading')
    parser.add_argument('--gpu-chunk', type=int, help='force Vulkan triangle chunk size')
    parser.add_argument('--force-compute', action='store_true',
                        help='force the Vulkan compute tracing fallback')
    args = parser.parse_args()
    renderer, asset = args.renderer.resolve(), args.asset.resolve()
    with tempfile.TemporaryDirectory(prefix='lusdr-grayscale-') as tmp:
        root = Path(tmp)
        # Vary both grayscale and alpha so an incorrect channel mapping cannot
        # pass by treating an opaque image as RGB.
        la = Image.new('LA', (8, 8))
        la.putdata([(40 if x < 4 else 200, 64 if y < 4 else 224)
                    for y in range(8) for x in range(8)])
        la.save(root / 'gray.png')
        la.convert('RGBA').save(root / 'rgba.png')
        opaque = la.convert('RGBA')
        opaque.putalpha(255)
        opaque.save(root / 'opaque.png')
        source = SCENE.replace('@blackwhite.ppm@', '@TEXTURE@').replace(
            '[(0.5,0.5)] (interpolation = "constant")',
            '[(0,0),(1,0),(1,1),(0,1)] (interpolation = "vertex")').replace(
            'color3f inputs:emissiveColor.connect = </Mat/T.outputs:rgb>',
            'color3f inputs:emissiveColor.connect = </Mat/T.outputs:rgb>\n'
            '   float inputs:opacity.connect = </Mat/T.outputs:a>\n'
            '   float inputs:opacityThreshold = 0.5').replace(
            'float3 outputs:rgb', 'float3 outputs:rgb\n   float outputs:a')
        scenes = []
        for name in ('gray', 'rgba', 'opaque'):
            scene = root / f'{name}.usda'
            scene.write_text(source.replace('TEXTURE', name + '.png'))
            scenes.append(scene)
        compare(renderer, scenes[0], scenes[1], root, 'generated', scenes[2], args.vkr_cpu_shade, args.gpu_chunk, args.force_compute)

        # A second emissive quad behind the cutout requires actual continuation
        # through the front hit; blending only with the clear color fails.
        rear = '''
def Mesh "Rear" (prepend apiSchemas = ["MaterialBindingAPI"]) {
 uniform token subdivisionScheme = "none"
 uniform bool doubleSided = true
 point3f[] points = [(-2,-2,-0.5),(2,-2,-0.5),(2,2,-0.5),(-2,2,-0.5)]
 int[] faceVertexCounts = [4]
 int[] faceVertexIndices = [0,1,2,3]
 rel material:binding = </RearMat>
}
def Material "RearMat" {
 token outputs:surface.connect = </RearMat/S.outputs:surface>
 def Shader "S" {
  uniform token info:id = "UsdPreviewSurface"
  color3f inputs:diffuseColor = (0,0,0)
  color3f inputs:emissiveColor = (1,0,0)
  token outputs:surface
 }
}
'''
        layered = []
        for name in ('gray', 'rgba', 'opaque'):
            scene = root / f'layered-{name}.usda'
            scene.write_text(source.replace('TEXTURE', name + '.png') + rear)
            layered.append(scene)
        compare(renderer, layered[0], layered[1], root, 'layered', layered[2], args.vkr_cpu_shade, args.gpu_chunk, args.force_compute)
        blended = []
        for name in ('gray', 'rgba', 'opaque'):
            scene = root / f'blended-{name}.usda'
            scene.write_text((source.replace('TEXTURE', name + '.png') + rear).replace(
                'float inputs:opacityThreshold = 0.5',
                'token inputs:opacityMode = "presence"'))
            blended.append(scene)
        compare(renderer, blended[0], blended[1], root, 'blended', blended[2], args.vkr_cpu_shade, args.gpu_chunk, args.force_compute)
        clipped = []
        for name in ('gray', 'rgba', 'opaque'):
            scene = root / f'clipped-{name}.usda'
            scene.write_text((source.replace('TEXTURE', name + '.png') + rear).replace(
                'float focalLength = 50',
                'float2 clippingRange = (0.1, 5.25)\n  float focalLength = 50'))
            clipped.append(scene)
        compare(renderer, clipped[0], clipped[1], root, 'clipped', clipped[2], args.vkr_cpu_shade, args.gpu_chunk, args.force_compute)

        # Preserve the actual asset and its relative sublayer; override only
        # the texture file with a losslessly expanded equivalent.
        rgba = root / 'asset-rgba.png'
        with Image.open(asset.with_suffix('.png')) as original:
            original.convert('RGBA').save(rgba)
        wrapper = root / 'asset-rgba.usda'
        wrapper.write_text(f'''#usda 1.0
(subLayers = [@{asset}@])
over "Scene" {{ over "Looks" {{
  over "MainMaterial" {{ over "Diffuse" {{ asset inputs:file = @{rgba}@ }} }}
  over "MainMaterialWithOpacity" {{ over "Diffuse" {{ asset inputs:file = @{rgba}@ }} }}
}} }}
''')
        compare(renderer, asset, wrapper, root, 'usd-asset', vkr_cpu_shade=args.vkr_cpu_shade, gpu_chunk=args.gpu_chunk, force_compute=args.force_compute)


if __name__ == '__main__':
    main()
