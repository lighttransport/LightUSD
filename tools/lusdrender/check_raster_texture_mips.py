#!/usr/bin/env python3
"""Check that Vulkan raster minifies a checkerboard using texture mips."""
import argparse
from pathlib import Path
import subprocess
import tempfile

from PIL import Image

SCENE = '''#usda 1.0
def Mesh "Quad" (prepend apiSchemas = ["MaterialBindingAPI"]) {
 point3f[] points = [(-1,-1,0), (1,-1,0), (1,1,0), (-1,1,0)]
 int[] faceVertexCounts = [4]
 int[] faceVertexIndices = [0,1,2,3]
 uniform token subdivisionScheme = "none"
 uniform bool doubleSided = true
 texCoord2f[] primvars:st = [(0,0), (1,0), (1,1), (0,1)] (interpolation = "vertex")
 rel material:binding = </Mat>
}
def Material "Mat" {
 token outputs:surface.connect = </Mat/Surface.outputs:surface>
 def Shader "Surface" {
  uniform token info:id = "UsdPreviewSurface"
  color3f inputs:diffuseColor.connect = </Mat/Tex.outputs:rgb>
  token outputs:surface
 }
 def Shader "Tex" {
  uniform token info:id = "UsdUVTexture"
  asset inputs:file = @checker.png@
  token inputs:sourceColorSpace = "raw"
  float2 inputs:st.connect = </Mat/ST.outputs:result>
  float3 outputs:rgb
 }
 def Shader "ST" {
  uniform token info:id = "UsdPrimvarReader_float2"
  token inputs:varname = "st"
  float2 outputs:result
 }
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('renderer', type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='lusdr-mips-') as tmp:
        root = Path(tmp)
        checker = Image.new('RGB', (256, 256))
        checker.putdata([(255, 255, 255) if (x + y) % 2 else (0, 0, 0)
                         for y in range(256) for x in range(256)])
        checker.save(root / 'checker.png')
        for color_space in ('raw', 'sRGB', 'g22_ap1_scene'):
            scene = SCENE.replace('"raw"', f'"{color_space}"')
            if color_space == 'g22_ap1_scene':
                scene = SCENE.replace('asset inputs:file = @checker.png@',
                                      'asset inputs:file = @checker.png@ '
                                      '(colorSpace = "g22_ap1_scene")')
            (root / 'scene.usda').write_text(scene)
            output = root / 'result.png'
            subprocess.run([str(args.renderer.resolve()), str(root / 'scene.usda'), str(output),
                            '-w', '64', '-height', '64', '-viewDir', '0,0,1',
                            '-vkRaster', '-rtDebugAov', 'base'], check=True, timeout=120)
            with Image.open(output) as image:
                rgb = image.convert('RGB')
                samples = [rgb.getpixel((x, y))[0] for y in range(24, 40) for x in range(24, 40)]
            error = sum(abs(value - 128) for value in samples) / len(samples)
            if error > 4:
                raise AssertionError(f'{color_space} minified checkerboard mean deviation {error:.2f}')
            print(f'PASS: {color_space} checkerboard mean deviation {error:.2f}')

        # Pure emission with zero exposure is also a directly comparable shaded
        # result: linear 0.5 encoded to sRGB is approximately 188.
        emission = SCENE.replace('"raw"', '"sRGB"').replace(
            'color3f inputs:diffuseColor.connect', 'color3f inputs:emissiveColor.connect')
        emission = emission.replace('  token outputs:surface\n }',
                                    '  float inputs:metallic = 1\n'
                                    '  color3f inputs:diffuseColor = (0,0,0)\n'
                                    '  token outputs:surface\n }')
        (root / 'scene.usda').write_text(emission)
        output = root / 'emission.png'
        subprocess.run([str(args.renderer.resolve()), str(root / 'scene.usda'), str(output),
                        '-w', '64', '-height', '64', '-viewDir', '0,0,1', '-vkRaster',
                        '-referenceCameraLight', '-ambient', '0', '-exposure', '0'],
                       check=True, timeout=120)
        with Image.open(output) as image:
            actual = image.convert('RGB').getpixel((32, 32))
        if any(abs(channel - 188) > 4 for channel in actual):
            raise AssertionError(f'zero-exposure emission: {actual}, expected about 188')
        print(f'PASS: zero-exposure emission {actual}')


if __name__ == '__main__':
    main()
