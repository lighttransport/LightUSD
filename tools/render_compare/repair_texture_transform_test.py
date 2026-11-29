#!/usr/bin/env python3
"""Create a review-only USD layer repairing misplaced test-asset markers.

Run with the Python interpreter and pxr modules from an OpenUSD installation.
The original USD and its texture assets are not modified.
"""
import argparse
from pathlib import Path

from pxr import Sdf, Usd


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("scene", type=Path, help="TextureTransformTest.usd")
    parser.add_argument("output", type=Path, help="new .usda review layer")
    args = parser.parse_args()
    source = args.scene.resolve(strict=True)
    output = args.output.resolve()
    if output == source or output.exists():
        parser.error("output must be a new file distinct from the input")
    original = Usd.Stage.Open(str(source))
    if not original:
        parser.error("cannot open source stage")
    pairs = [("Rotation___Correct", "Rotation"),
             ("Rotation___Not_Supported", "Rotation"),
             ("Rotation___Error", "Rotation"),
             ("Scale___Correct", "Scale"),
             ("Scale___Not_Supported", "Scale"),
             ("All___Correct", "All")]
    matrices = []
    for marker, parent in pairs:
        path = "/TextureTransformTest/" + marker
        prim = original.GetPrimAtPath(path)
        parent_prim = original.GetPrimAtPath("/TextureTransformTest/" + parent)
        if not prim or not parent_prim:
            parser.error(f"expected test asset prims for {marker}")
        marker_matrix = prim.GetAttribute("xformOp:transform").Get()
        parent_matrix = parent_prim.GetAttribute("xformOp:transform").Get()
        if marker_matrix is None or parent_matrix is None:
            parser.error(f"missing transform for {marker} or {parent}")
        matrices.append((path, marker_matrix * parent_matrix))
    layer = Sdf.Layer.CreateNew(str(output))
    layer.subLayerPaths = [str(source)]
    stage = Usd.Stage.Open(layer)
    for path, matrix in matrices:
        stage.OverridePrim(path).GetAttribute("xformOp:transform").Set(matrix)
    layer.Save()
    print(f"Wrote {output}")


if __name__ == "__main__":
    main()
