#!/usr/bin/env python3
"""Check normal-map tangent orientation from both sides of a quad."""
import argparse
from pathlib import Path
import subprocess
import tempfile

from check_lusdrender_smoke import read_png_rgba, write_png_rgba

SCENE = '''#usda 1.0
(upAxis = "Y")
def Mesh "Quad" {
 uniform token subdivisionScheme = "none"
 uniform bool doubleSided = true
 point3f[] points = [(-1,-1,0),(1,-1,0),(1,1,0),(-1,1,0)]
 int[] faceVertexCounts = [4]
 int[] faceVertexIndices = [0,1,2,3]
 normal3f[] normals = [(0,0,1)] (interpolation = "constant")
 texCoord2f[] primvars:st = [(0,0),(1,0),(1,1),(0,1)] (interpolation = "vertex")
 rel material:binding = </Material>
}
def Material "Material" {
 token outputs:surface.connect = </Material/Surface.outputs:surface>
 def Shader "Surface" {
  uniform token info:id = "UsdPreviewSurface"
  normal3f inputs:normal.connect = </Material/Normal.outputs:rgb>
  token outputs:surface
 }
 def Shader "Normal" {
  uniform token info:id = "UsdUVTexture"
  asset inputs:file = @normal.png@
  token inputs:sourceColorSpace = "raw"
  float4 inputs:scale = (2,2,2,1)
  float4 inputs:bias = (-1,-1,-1,0)
  float2 inputs:st.connect = </Material/UV.outputs:result>
  float3 outputs:rgb
 }
 def Shader "UV" {
  uniform token info:id = "UsdPrimvarReader_float2"
  token inputs:varname = "st"
  float2 outputs:result
 }
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('renderer', type=Path)
    parser.add_argument('--vk-device', type=int)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='lusdr-normal-frame-') as tmp:
        folder = Path(tmp)
        scene = folder / 'scene.usda'
        write_png_rgba(folder / 'normal.png', 1, 1, bytearray([128, 204, 230, 255]))
        results = []
        for mirrored in (False, True):
            scene.write_text(SCENE.replace('[(0,0),(1,0),(1,1),(0,1)]',
                '[(1,0),(0,0),(0,1),(1,1)]') if mirrored else SCENE, encoding='utf-8')
            for direction in ('0,0,1', '0,0,-1'):
                output = folder / (str(len(results)) + '.png')
                cmd = [str(args.renderer.resolve()), str(scene), str(output), '-vkRaster',
                       '-width', '128', '-height', '128', '-viewDir', direction,
                       '-fitScale', '0.75', '-rtDebugAov', 'normal']
                if args.vk_device is not None:
                    cmd += ['-vkDevice', str(args.vk_device)]
                subprocess.run(cmd, check=True, timeout=120)
                width, height, rgba = read_png_rgba(output)
                offset = (width * (height // 2) + width // 2) * 4
                results.append(tuple(rgba[offset:offset + 3]))
        for rgb in results:
            if not (118 <= rgb[0] <= 138 and 190 <= rgb[1] <= 216 and 218 <= rgb[2] <= 241):
                raise AssertionError(f'wrong tangent orientation: {results}')
        if max(max(rgb[channel] for rgb in results) - min(rgb[channel] for rgb in results)
               for channel in range(3)) > 3:
            raise AssertionError(f'view-dependent tangent orientation: {results}')
        print(f'PASS: normal map front/back and mirrored UVs {results}')


if __name__ == '__main__':
    main()
