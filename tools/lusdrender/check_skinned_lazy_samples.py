#!/usr/bin/env python3
"""Stress concurrent lazy animation sampling in a multi-mesh skinned asset."""
import argparse
from pathlib import Path
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('renderer', type=Path)
    parser.add_argument('asset', type=Path, help='usd-assets BrainStem.usdz')
    parser.add_argument('--runs', type=int, default=8)
    args = parser.parse_args()
    if args.runs < 1:
        parser.error('--runs must be positive')
    with tempfile.TemporaryDirectory(prefix='lusdr-skin-race-') as tmp:
        for index in range(args.runs):
            output = Path(tmp) / f'{index}.png'
            subprocess.run([str(args.renderer.resolve()), str(args.asset.resolve()),
                            str(output), '-width', '192', '-height', '144',
                            '-viewDir', '0,0,1', '-timecode', '0'],
                           stdout=subprocess.DEVNULL, check=True, timeout=120)
            if not output.is_file() or output.stat().st_size < 100:
                raise AssertionError(f'run {index + 1}: no rendered image')
    print(f'PASS: {args.runs} parallel skinning captures')


if __name__ == '__main__':
    main()
