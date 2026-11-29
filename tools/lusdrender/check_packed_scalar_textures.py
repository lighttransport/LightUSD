#!/usr/bin/env python3
"""Verify packed UsdUVTexture scalar channels in Vulkan raster AOVs."""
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
  float inputs:roughness.connect = </Mat/Tex.outputs:g>
  float inputs:metallic.connect = </Mat/Tex.outputs:b>
  token outputs:surface
 }
 def Shader "Tex" {
  uniform token info:id = "UsdUVTexture"
  asset inputs:file = @packed.png@
  token inputs:sourceColorSpace = "raw"
  float2 inputs:st.connect = </Mat/ST.outputs:result>
  float outputs:g
  float outputs:b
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
    with tempfile.TemporaryDirectory(prefix='lusdr-packed-') as tmp:
        root = Path(tmp)
        (root / 'scene.usda').write_text(SCENE)
        Image.new('RGB', (4, 4), (0, 180, 230)).save(root / 'packed.png')
        for mode, expected in [('roughness', 180), ('metallic', 230)]:
            output = root / f'{mode}.png'
            subprocess.run([str(args.renderer.resolve()), str(root / 'scene.usda'), str(output),
                            '-w', '192', '-height', '192', '-viewDir', '0,0,1',
                            '-vkRaster', '-rtDebugAov', mode], check=True, timeout=120)
            with Image.open(output) as image:
                actual = image.convert('RGB').getpixel((96, 96))
            if any(abs(channel - expected) > 2 for channel in actual):
                raise AssertionError(f'{mode}: {actual}, expected {expected}')
            print(f'PASS: {mode} channel {actual[0]}')


if __name__ == '__main__':
    main()
