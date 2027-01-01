#!/usr/bin/env python3
"""Manage one interactive Linux lusdview per port via user systemd and MCP."""
import argparse
import http.client
import json
import os
from pathlib import Path
import shlex
import socket
import subprocess
import time

root = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--port', type=int, default=8080)
parser.add_argument('command', choices='start status open reload watch capture call restart stop'.split())
parser.add_argument('value', nargs='?', help='scene, dependency, on/off, capture path or MCP tool')
parser.add_argument('arguments', nargs='?', default='{}', help='JSON tool arguments for call')
args = parser.parse_args()
if not 0 < args.port <= 65535:
    parser.error('invalid port')
unit = 'lusdview-review' + ('' if args.port == 8080 else f'-{args.port}')
endpoint = ('127.0.0.1', args.port)


def rpc(name, **arguments):
    conn = http.client.HTTPConnection(*endpoint, timeout=60)
    try:
        conn.request('POST', '/mcp', json.dumps(dict(
            jsonrpc='2.0', id=1, method='tools/call',
            params=dict(name=name, arguments=arguments))),
            {'Content-Type': 'application/json'})
        response = json.load(conn.getresponse())
    finally:
        conn.close()
    if 'error' in response:
        raise SystemExit(response['error'])
    result = response['result']
    text = result['content'][0]['text']
    if result.get('isError'):
        raise SystemExit(text)
    return json.loads(text)


def pid():
    return int(subprocess.check_output(
        ['systemctl', '--user', 'show', '-p', 'MainPID', '--value', unit]) or 0)


def status():
    info = rpc('get_scene_info')
    info.pop('layer_dependencies', None)
    gpu = subprocess.check_output(
        ['journalctl', '--user', '-u', unit, '-o', 'cat', '--no-pager',
         '-g', 'renderer: .*GPU:', '-n', '1'], text=True).strip()
    return dict(info, gpu=gpu.partition('GPU: ')[2].partition(', API:')[0], pid=pid(), endpoint=f'http://127.0.0.1:{args.port}/mcp')


def start(scene, options=None):
    if pid():
        return status()
    with socket.socket() as probe:
        if probe.connect_ex(endpoint) == 0:
            raise SystemExit('Port already occupied by an unmanaged process')
    if options is None:
        options = shlex.split(os.environ.get('LUSDVIEW_SESSION_OPTIONS', ''))
    subprocess.run(['systemd-run', '--user', '--collect', '--unit=' + unit,
                    '--same-dir', '-E', 'DISPLAY', '-E', 'WAYLAND_DISPLAY',
                    '-E', 'XCTEST_REAL_DISPLAY=1', str(root / 'scripts/xctest.sh'),
                    str(root / 'build_ninja/lusdview'), '--backend', 'vk',
                    '--core', '--load-payloads', '--large-scene-profile', 'off',
                    '--live-scene-reload', f'--mcp-http={args.port}',
                    *options, scene],
                   check=True)
    for _ in range(600):
        time.sleep(.25)
        try:
            info = status()
        except OSError:
            if not pid():
                break
            continue
        if not info['loading'] and info['loaded']:
            return info
    raise SystemExit(f'Viewer not ready. Check journalctl --user -u {unit}')


def main():
    op, value = args.command, args.value
    if op in ('capture', 'open', 'call', 'watch') and not value:
        parser.error('missing argument')
    if op in ('stop', 'restart'):
        if not pid():
            parser.error('no managed viewer')
        if op == 'restart':
            info = status()
            if info['loading'] or not Path(info['filepath']).is_file():
                parser.error('restart requires a loaded file')
            argv = Path(f"/proc/{info['pid']}/cmdline").read_bytes().decode().split('\0')
            # Preserve the managed launch options, excluding the original scene.
            first = argv.index(f'--mcp-http={args.port}') + 1
            options = argv[first:-2]
            if 'LUSDVIEW_SESSION_OPTIONS' in os.environ:
                options = shlex.split(os.environ['LUSDVIEW_SESSION_OPTIONS'])
            camera = rpc('viewport', op='get')
            selection = rpc('select', op='list')
        subprocess.run(['systemctl', '--user', 'stop', unit], check=True)
        if op == 'stop':
            return {'stopped': unit}
        start(info['filepath'], options)
        rpc('reload_layer', watch=info.get('watch', True))
        if info['has_animation']:
            rpc('timeline', op='seek', time=info['time'])
        rpc('viewport', op='set', **{k: camera[k] for k in ('target','yaw','pitch','distance')})
        for index, item in enumerate(selection['items']):
            rpc('select', op='set' if index == 0 else 'add', path=item['path'])
        return status()
    if op == 'start':
        if not value and not pid():
            parser.error('provide a scene to start a new viewer')
        return start(str(Path(value).resolve()) if value else '')
    if op == 'status':
        return status()
    if op == 'watch':
        if value not in ('on', 'off'):
            parser.error('expected on or off')
        return rpc('reload_layer', watch=value == 'on')
    if op == 'call':
        return rpc(value, **json.loads(args.arguments))
    tool = dict(open='load_usd', reload='reload_layer', capture='screenshot')[op]
    return rpc(tool, **({'path': str(Path(value).resolve())} if value else {}))


print(json.dumps(main(), indent=2))
