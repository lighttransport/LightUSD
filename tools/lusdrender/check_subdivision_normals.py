#!/usr/bin/env python3
"""Check default CPU subdivision normals and flat polygon isolation."""
import argparse
from pathlib import Path
import subprocess
import tempfile

from check_lusdrender_smoke import read_png_rgba

POLYGON = '''#usda 1.0
def Mesh "Polygon" {
 uniform token subdivisionScheme = "none"
 point3f[] points = [(-1,-1,0),(1,-1,0),(1,1,0),(-1,1,0)]
 int[] faceVertexCounts = [4]
 int[] faceVertexIndices = [0,1,2,3]
 normal3f[] normals = [(-0.7,0,0.7),(0.7,0,0.7),(0.7,0,0.7),(-0.7,0,0.7)] (interpolation = "vertex")
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('renderer', type=Path)
    parser.add_argument('scene', type=Path, help='Catmull–Clark cube')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='lusdr-subdiv-normals-') as tmp:
        root = Path(tmp)
        polygon = root / 'polygon.usda'
        polygon.write_text(POLYGON, encoding='utf-8')

        def render(name, scene, flags):
            output = root / (name + '.png')
            subprocess.run([str(args.renderer.resolve()), str(scene), str(output),
                            '-width', '160', '-height', '160', '-viewDir', '0,0,1',
                            '-fitScale', '0.75', *flags], check=True, timeout=120)
            return read_png_rgba(output)[2]

        default = render('default', args.scene.resolve(), ['-complexity', 'high'])
        smooth = render('smooth', args.scene.resolve(), ['-complexity', 'high', '-smooth'])
        difference = sum(abs(a - b) for a, b in zip(default, smooth)) / len(default)
        if difference > 0.1:
            raise AssertionError(f'default subdivision differs from smooth: {difference:.3f}')
        flat = render('flat', polygon, ['-complexity', 'low', '-flat'])
        flat_with_subdiv = render('flat-subdiv', polygon, ['-complexity', 'high', '-flat'])
        poly_smooth = render('polygon-smooth', polygon, ['-complexity', 'high', '-smooth'])
        if flat != flat_with_subdiv:
            raise AssertionError('subdivision changed polygonal shading')
        if sum(abs(a - b) for a, b in zip(flat, poly_smooth)) / len(flat) < 1:
            raise AssertionError('polygon fixture did not distinguish smooth and flat shading')
        print(f'PASS: subdivision normals match smooth default ({difference:.3f}); -flat polygon stays flat')


if __name__ == '__main__':
    main()
