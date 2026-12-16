# Run inside Blender (bundled pxr): compare pxr UsdUtilsStitchLayers with the
# LightUSD stitch of the same fixture (written by test_lightusd_layer_edit
# --dump-stitch). Both results are canonicalized through pxr's USDA writer.
import difflib
import os
import sys

try:
    from pxr import Sdf, UsdUtils
except ImportError:
    print("STITCH-SKIP pxr not available")
    sys.exit(0)

work = sys.argv[sys.argv.index("--") + 1]
strong = Sdf.Layer.FindOrOpen(os.path.join(work, "stitch_strong.usda"))
weak = Sdf.Layer.FindOrOpen(os.path.join(work, "stitch_weak.usda"))
ours = Sdf.Layer.FindOrOpen(os.path.join(work, "stitch_ours.usda"))
expected = Sdf.Layer.CreateAnonymous(".usda")
expected.TransferContent(strong)
UsdUtils.StitchLayers(expected, weak)

def canon(layer):
    copy = Sdf.Layer.CreateAnonymous(".usda")
    copy.TransferContent(layer)
    return copy.ExportToString().splitlines()


ok = True
a, b = canon(expected), canon(ours)
if a != b:
    ok = False
    for line in difflib.unified_diff(a, b, "pxr", "lightusd", lineterm=""):
        print(line)
print("STITCH-MATCH" if ok else "STITCH-MISMATCH")
