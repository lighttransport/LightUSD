#!/usr/bin/env python3
"""Profile the Node/LightUSD WASM pipeline using a local Menagerie checkout."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import subprocess
import tempfile
import time
import xml.etree.ElementTree as ET

CLI = Path(__file__).resolve().parents[1] / 'cli' / 'urdf-to-usd.js'


def profile(dataset, name, timeout):
    row = {'file': name}
    with tempfile.TemporaryDirectory(prefix='menagerie-profile-') as temp:
        dest = Path(temp)
        start = time.monotonic()
        try:
            result = subprocess.run([
                '/usr/bin/time', '-f', '%M', '-o', str(dest / 'rss'),
                'timeout', '--kill-after=5s', f'{timeout}s',
                'node', str(CLI), str(dataset / name),
                '--input-format', 'mjcf', '--asset-dir', str(dataset),
                '--format', 'usdc', '--output', str(dest / 'model.usdc'),
                '--no-verify', '--profile', '--max-usdc-mb', '1024',
                '--max-mem-mb', '2048',
            ], capture_output=True, text=True, timeout=timeout + 10)
            for line in result.stdout.splitlines():
                if line.startswith('PROFILE '):
                    row.update(json.loads(line.removeprefix('PROFILE ')))
            rss = (dest / 'rss').read_text().splitlines()
            if rss and rss[-1].isdigit():
                row['peakRSSKiB'] = int(rss[-1])
            row['status'] = 'pass' if result.returncode == 0 else 'fail'
            if result.returncode == 124:
                row.update(status='timeout', error=f'exceeded {timeout} s')
            elif result.returncode:
                error = result.stderr.strip().splitlines()
                row['error'] = next((line.strip() for line in error if 'Error:' in line),
                                    error[-1] if error else f'exit {result.returncode}')
        except subprocess.TimeoutExpired:
            row.update(status='timeout', error=f'exceeded {timeout} s')
        row['wallMs'] = (time.monotonic() - start) * 1000
    return row


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('dataset', type=Path)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--jobs', type=int, default=4)
    parser.add_argument('--timeout', type=int, default=180)
    args = parser.parse_args()
    dataset = args.dataset.resolve()
    tracked = subprocess.check_output(['git', '-C', str(dataset), 'ls-files', '-z', '*.xml'])
    candidates = sorted(name.decode() for name in tracked.split(b'\0') if name)
    cases, skipped = [], []
    for name in candidates:
        try:
            root = ET.parse(dataset / name).getroot()
            if root.tag == 'mujoco' and (root.find('worldbody') is not None or root.find('include') is not None):
                cases.append(name)
            else:
                skipped.append(name)
        except ET.ParseError:
            # Give the actual converter a chance to report malformed inputs.
            cases.append(name)
    start = time.monotonic()
    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        rows = []
        for row in pool.map(lambda name: profile(dataset, name, args.timeout), cases):
            rows.append(row)
            print(f'{len(rows)}/{len(cases)} {row["status"]} {row["file"]}', flush=True)
    result = {
        'revision': subprocess.check_output(['git', '-C', str(dataset), 'rev-parse', 'HEAD'], text=True).strip(),
        'jobs': args.jobs, 'seconds': time.monotonic() - start,
        'skipped': skipped, 'cases': rows,
    }
    args.output.write_text(json.dumps(result, indent=2) + '\n')


if __name__ == '__main__':
    main()
