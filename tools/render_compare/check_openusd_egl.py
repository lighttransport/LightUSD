#!/usr/bin/env python3
"""Exercise an OpenUSD Storm capture through surfaceless EGL on Linux."""
import argparse
import json
from pathlib import Path
import tempfile

from PIL import Image
import openusd_capture
from render_compare_mcp import settings


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('openusd_root', type=Path)
    parser.add_argument('--require-hardware', action='store_true')
    args = parser.parse_args()
    scene = Path(__file__).resolve().parents[2] / 'tests/usda/gpu-sidedness.usda'
    spec = settings({'scene': str(scene), 'width': 192, 'height': 96, 'camera': '/Front'})
    profile = {'root': str(args.openusd_root.resolve()),
               'env': {'LIGHTUSD_OPENUSD_GL_CONTEXT': 'egl', 'XCTEST_REAL_DISPLAY': '0'}}
    with tempfile.TemporaryDirectory(prefix='openusd-egl-test-') as tmp:
        folder = Path(tmp)
        openusd_capture.render(profile, 'usdrecord', 'gl', spec, str(scene), folder, 120)
        report = json.loads((folder / 'native-report.json').read_text())
        renderer = report.get('graphics', {}).get('renderer', '')
        if report.get('graphics_context') != 'EGL surfaceless OpenGL' or not renderer:
            raise AssertionError(f'missing EGL context or renderer evidence: {report}')
        if args.require_hardware and any(name in renderer.lower() for name in
                                         ('llvmpipe', 'softpipe', 'swiftshader')):
            raise AssertionError(f'software renderer selected: {renderer}')
        with Image.open(folder / 'capture.png') as image:
            if not image.convert('RGB').getbbox():
                raise AssertionError('capture is black')
        print(f'PASS: EGL Storm capture using {renderer}')


if __name__ == '__main__':
    main()
