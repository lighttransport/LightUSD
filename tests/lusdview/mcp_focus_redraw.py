#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check stationary focus changes in the windowed render thread under Xvfb."""
from pathlib import Path
import sys
import tempfile
import time

from mcp_render_batch import McpClient, SKIP
from mcp_oit_promotion import capture, pixels


def main(root):
    scene = root / 'pair.usda'
    scene.write_text('#usda 1.0\n' + ''.join(f'''def Mesh "{name}" {{
    double3 xformOp:translate = ({x},0,0)
    uniform token[] xformOpOrder = ["xformOp:translate"]
    point3f[] points = [(-1,-1,0),(1,-1,0),(1,1,0),(-1,1,0)]
    int[] faceVertexCounts = [4]
    int[] faceVertexIndices = [0,1,2,3]
    uniform token subdivisionScheme = "catmullClark"
}}
''' for name, x in [('Left', -1.5), ('Right', 1.5)]))
    config = root / 'config.json'
    config.write_text('{}')
    client = McpClient([sys.argv[1], '--config', str(config), '--threaded',
                        '--backend', 'vk', '--mcp-stdio', '--no-grid', '--no-axes',
                        '--size', '1024x720', str(scene)])
    try:
        stats = client.call('get_render_stats', timeout=90)
        if not stats['threaded']:
            raise RuntimeError('requires a threaded window')
        info = client.call('get_scene_info')
        if info['backend'] != 'vk':
            return SKIP
        client.call('viewport', dict(op='set', target=[0, 0, 0], yaw=0, pitch=0, distance=6))
        time.sleep(0.6)  # Let camera interaction and adaptive quality settle.
        camera = client.call('viewport', dict(op='get'))
        for name in ('Left', 'Right', None):
            if name:
                client.call('set_focus', dict(path='/' + name))
            else:
                client.call('select', dict(op='clear'))
            shot = root / f'{name}.ppm'
            for _ in range(10):
                time.sleep(0.08)
                capture(client, shot)
                size, data = pixels(shot)
                width, height = map(int, size.split())
                orange = [0, 0]
                for i in range(0, len(data), 3):
                    if data[i] > 190 and 65 <= data[i+1] <= 205 and data[i+2] < 110:
                        orange[(i//3) % width >= width//2] += 1
                if [n > 10 for n in orange] == [name == 'Left', name == 'Right']:
                    break
            else:
                raise RuntimeError(f'focus {name}: stale orange pixel counts {orange}')
            if client.call('viewport', dict(op='get')) != camera:
                raise RuntimeError('camera changed during focus test')
        print('PASS: stationary focus and deselection redraw')
    finally:
        client.close()


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as directory:
        sys.exit(main(Path(directory)))
