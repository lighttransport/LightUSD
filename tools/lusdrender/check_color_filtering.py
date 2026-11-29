#!/usr/bin/env python3
"""Check linear-light texture filtering in CPU and Vulkan raster renders."""
import argparse
from pathlib import Path
import subprocess
import tempfile

from check_lusdrender_smoke import read_png_rgba

SCENE = '''#usda 1.0
 def Mesh "Quad" (prepend apiSchemas = ["MaterialBindingAPI"]) {
  uniform token subdivisionScheme = "none"
  uniform bool doubleSided = true
  point3f[] points = [(-2,-2,0),(2,-2,0),(2,2,0),(-2,2,0)]
  int[] faceVertexCounts = [4]
  int[] faceVertexIndices = [0,1,2,3]
  texCoord2f[] primvars:st = [(0.5,0.5)] (interpolation = "constant")
  rel material:binding = </Mat>
 }
 def Material "Mat" {
  token outputs:surface.connect = </Mat/S.outputs:surface>
  def Shader "S" {
   uniform token info:id = "UsdPreviewSurface"
   color3f inputs:diffuseColor = (0,0,0)
   color3f inputs:emissiveColor.connect = </Mat/T.outputs:rgb>
   token outputs:surface
  }
  def Shader "T" {
   uniform token info:id = "UsdUVTexture"
   asset inputs:file = @blackwhite.ppm@
   token inputs:sourceColorSpace = "COLORSPACE"
   float2 inputs:st.connect = </Mat/ST.outputs:result>
   float3 outputs:rgb
  }
  def Shader "ST" {
   uniform token info:id = "UsdPrimvarReader_float2"
   token inputs:varname = "st"
   float2 outputs:result
  }
 }
 def Camera "C" {
  double3 xformOp:translate = (0,0,5)
  uniform token[] xformOpOrder = ["xformOp:translate"]
  float focalLength = 50
  float horizontalAperture = 20
  float verticalAperture = 20
 }
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('renderer', type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='lusdr-color-filter-') as tmp:
        root = Path(tmp)
        (root / 'blackwhite.ppm').write_bytes(b'P6\n2 1\n255\n' + bytes([0]*3 + [255]*3))
        for space in ('raw', 'sRGB'):
            scene = root / 'scene.usda'
            scene.write_text(SCENE.replace('COLORSPACE', space))
            for backend in ('cpu', 'vkraster'):
                output = root / (backend + '.png')
                options = (['-rtPreview', '-diagnosticEmission', '-threads', '1']
                           if backend == 'cpu' else ['-vkRaster', '-exposure', '0'])
                subprocess.run([str(args.renderer.resolve()), str(scene), str(output),
                                '-camera', '/C', '-w', '32', '-height', '32'] + options,
                               check=True, timeout=120)
                width, height, pixels = read_png_rgba(output)
                assert (width, height) == (32, 32)
                center = pixels[(16 * width + 16) * 4:(16 * width + 16) * 4 + 3]
                if any(abs(value - 188) > 2 for value in center):
                    raise AssertionError(f'{backend} {space} midpoint: {tuple(center)}')
                print(f'PASS: {backend} {space} midpoint {tuple(center)}')


if __name__ == '__main__':
    main()
