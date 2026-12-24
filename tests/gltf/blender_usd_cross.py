# SPDX-License-Identifier: Apache-2.0
"""Cross-check the glTF importer against Blender + Pixar USD (Blender 5.x):

  blender -b --factory-startup --python tests/gltf/blender_usd_cross.py -- \
      LUSDCAT GLTF_DIR WORK_DIR

For each fixture, LightUSD's layer (flattened by `lusdcat --flatten` through a
wrapper that references the .glb) and Blender's own glTF import exported with
its USD exporter (Y-up) are opened with Blender's bundled `pxr`. The world
bounds of the meshes (frame 1, unskinned points) must agree to 1e-3; mesh point totals are printed
(Blender may weld or split vertices differently and is not required to match).
Exit 77 (skip) without pxr; 1 on a mismatch.
"""
import os
import subprocess
import sys

try:
    import bpy
    from pxr import Gf, Usd, UsdGeom
except ImportError:
    print("skip: needs Blender with pxr")
    sys.exit(77)

LUSDCAT, SRC, WORK = sys.argv[sys.argv.index("--") + 1:][:3]
os.makedirs(WORK, exist_ok=True)
FIXTURES = ["tex_cube.glb", "multi_mat.glb", "hierarchy.glb", "morph.glb", "features.glb",
            "webp_fallback.glb"]


def stats(path):
    stage = Usd.Stage.Open(path)
    box = Gf.Range3d()
    points = 0
    for prim in Usd.PrimRange(stage.GetPseudoRoot(), Usd.TraverseInstanceProxies()):
        if not prim.IsA(UsdGeom.Mesh):
            continue
        pts = UsdGeom.Mesh(prim).GetPointsAttr().Get(Usd.TimeCode(1))
        points += len(pts) if pts else 0
        # bounds of the points under the prim's world transform (no extents hint)
        xf = UsdGeom.Xformable(prim).ComputeLocalToWorldTransform(Usd.TimeCode(1))
        for p in pts or []:
            box.UnionWith(xf.Transform(Gf.Vec3d(p)))
    return points, box


failed = 0
for name in FIXTURES:
    wrapper = os.path.join(WORK, name + ".wrap.usda")
    with open(wrapper, "w") as f:
        f.write('#usda 1.0\n(\n    defaultPrim = "W"\n    upAxis = "Y"\n    metersPerUnit = 1\n)\n'
                f'def Xform "W" (references = @{os.path.join(os.path.abspath(SRC), name)}@) {{}}\n')
    ours = os.path.join(WORK, name + ".lightusd.usda")
    subprocess.check_call([LUSDCAT, "--flatten", "-o", ours, wrapper])
    bpy.ops.wm.read_factory_settings(use_empty=True)
    bpy.ops.import_scene.gltf(filepath=os.path.join(SRC, name))
    theirs = os.path.join(WORK, name + ".blender.usda")
    bpy.ops.wm.usd_export(filepath=theirs, convert_orientation=True,
                          export_global_up_selection='Y', export_animation=False)
    n0, b0 = stats(ours)
    n1, b1 = stats(theirs)
    d = max(max(abs(a - b) for a, b in zip(b0.GetMin(), b1.GetMin())),
            max(abs(a - b) for a, b in zip(b0.GetMax(), b1.GetMax())))
    ok = d <= 1e-3
    failed += not ok
    print(f"{'ok  ' if ok else 'FAIL'} {name}: points lightusd {n0} blender {n1}, "
          f"bounds {tuple(b0.GetMin())}..{tuple(b0.GetMax())} max diff {d:.2e}")
sys.exit(1 if failed else 0)
