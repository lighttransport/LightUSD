#!/usr/bin/env python3
"""Ensure fractional texels are not promoted to opaque in a mixed atlas."""
import argparse
from pathlib import Path
import subprocess
import tempfile

from check_lusdrender_smoke import read_png_rgba

SCENE = '''#usda 1.0
def Mesh "Plane" {
 uniform token subdivisionScheme = "none"
 point3f[] points = [(-1,-1,0),(1,-1,0),(1,1,0),(-1,1,0)]
 int[] faceVertexCounts = [4]
 int[] faceVertexIndices = [0,1,2,3]
 texCoord2f[] primvars:st = [(0,0),(1,0),(1,1),(0,1)] (interpolation = "vertex")
 rel material:binding = </M>
}
def Material "M" {
 token outputs:surface.connect = </M/S.outputs:surface>
 def Shader "S" {
  uniform token info:id = "UsdPreviewSurface"
  color3f inputs:diffuseColor = (0,0,0)
  float inputs:roughness = 1
  float inputs:opacity.connect = </M/T.outputs:r>
  token outputs:surface
 }
 def Shader "T" {
  uniform token info:id = "UsdUVTexture"
  asset inputs:file = @a.ppm@
  token inputs:sourceColorSpace = "raw"
  token inputs:wrapS = "clamp"
  token inputs:wrapT = "clamp"
  float2 inputs:st.connect = </M/UV.outputs:result>
  float outputs:r
 }
 def Shader "UV" {
  uniform token info:id = "UsdPrimvarReader_float2"
  string inputs:varname = "st"
  float2 outputs:result
 }
}
def Camera "C" {
 token projection = "orthographic"
 float horizontalAperture = 30
 float verticalAperture = 30
 double3 xformOp:translate = (0,0,4)
 uniform token[] xformOpOrder = ["xformOp:translate"]
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('renderer', type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='lusdr-mixed-opacity-') as tmp:
        root = Path(tmp)
        scene = root / 'scene.usda'
        scene.write_text(SCENE, encoding='utf-8')
        (root / 'a.ppm').write_bytes(b'P6\n2 1\n255\n' + bytes([179]*3 + [255]*3))
        values = {}
        for name, flags in (('cpu', ['--displayTransform', 'srgb', '-noShadows']),
                            ('sorted', ['-vkRaster']),
                            ('weighted', ['-vkRaster', '-rasterTransparency', 'weighted'])):
            output = root / (name + '.png')
            subprocess.run([str(args.renderer.resolve()), str(scene), str(output),
                            '-width', '128', '-height', '128', '-camera', '/C',
                            '-bg', '0.18,0.18,0.18', *flags], check=True,
                           timeout=120, capture_output=True, text=True)
            width, height, rgba = read_png_rgba(output)
            assert (width, height) == (128, 128)
            values[name] = [rgba[(64 * width + x) * 4] for x in (32, 80)]
        if values['sorted'][0] - values['sorted'][1] < 15:
            raise AssertionError(f'sorted raster lost fractional opacity: {values}')
        if values['weighted'][0] - values['weighted'][1] < 25:
            raise AssertionError(f'weighted raster lost fractional opacity: {values}')
        if abs(values['weighted'][0] - values['cpu'][0]) > 15:
            raise AssertionError(f'weighted fractional opacity differs from CPU: {values}')
        print(f'PASS: partial and opaque texture samples: {values}')


if __name__ == '__main__':
    main()
