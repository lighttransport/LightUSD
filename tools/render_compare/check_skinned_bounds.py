#!/usr/bin/env python3
"""Check that the RiggedSimple capture bounds include its animated skin."""
import argparse
from pathlib import Path

import openusd_capture


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('openusd_root', type=Path)
    parser.add_argument('asset', type=Path, help='RiggedSimple.usdz')
    args = parser.parse_args()
    result = openusd_capture.inspect_scene({'root': str(args.openusd_root.resolve())},
                                           str(args.asset))
    if not result['animated'] or len(result['times']) != 6:
        raise AssertionError('expected six sampled animation times')
    low, high = result['bounds']
    # The bound on the skeleton alone ends near y=4.2 and misses the mesh.
    # The actual animated mesh reaches y=8.75 and bends beyond x=2.9.
    if high[1] < 8.7 or high[0] < 2.8 or low[0] > -0.9:
        raise AssertionError(f'skinned animation is outside the bound: {result["bounds"]}')
    print(f'PASS: skinned animation bounds {result["bounds"]}')


if __name__ == '__main__':
    main()
