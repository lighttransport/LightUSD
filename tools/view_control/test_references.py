# SPDX-License-Identifier: Apache-2.0
"""Run with the OpenUSD Python environment for reference layer coverage."""

import json
from pathlib import Path
import tempfile
import unittest

try:
    from pxr import Gf, Sdf, Usd, UsdGeom, UsdShade
except ImportError:
    Usd = None


@unittest.skipIf(Usd is None, "OpenUSD bindings required")
class ReferenceLayerTest(unittest.TestCase):
    def test_animated_mesh_extent_only(self):
        from reference_stage import prepare

        source = Path(__file__).resolve().parents[2] / "tests/usda/view-control-skeleton.usda"
        original = source.read_bytes()
        camera = dict(
            transform=[v for row in Gf.Matrix4d(1) for v in row],
            projection="perspective",
            aspect=1,
            fov_y=42,
            shift=[0, 0],
            near=0.1,
            far=100,
            distance=10,
        )
        with tempfile.TemporaryDirectory() as root:
            for enabled in (False, True):
                out = Path(root) / str(enabled)
                out.mkdir()
                state = dict(
                    camera=camera,
                    scene=dict(filepath=str(source)),
                    timeline=dict(time=6.5),
                    reference="usdview",
                    animated_extents=enabled,
                )
                (out / "state.json").write_text(json.dumps(state))
                prepare(out)
                stage = Usd.Stage.Open(str(out / "scene.usda"))
                mesh = UsdGeom.Mesh.Get(stage, "/Rig/Skeleton/Skin")
                self.assertEqual(mesh.GetPointsAttr().Get(6.5)[2][1], 2)
                self.assertEqual(mesh.GetExtentAttr().HasAuthoredValueOpinion(), enabled)
                if enabled:
                    bounds = mesh.GetExtentAttr().Get(6.5)
                    self.assertAlmostEqual(bounds[1][1], 2.15, places=5)
                    self.assertAlmostEqual(bounds[0][0], -0.25)
                    self.assertEqual(mesh.GetExtentAttr().GetTimeSamples(), [6.5])
                    spec = stage.GetRootLayer().GetPrimAtPath(mesh.GetPath())
                    self.assertEqual(list(spec.attributes.keys()), ["extent"])
        self.assertEqual(source.read_bytes(), original)

    def test_live_material_and_camera(self):
        from reference_stage import prepare

        with tempfile.TemporaryDirectory() as root:
            directory = Path(root)
            original = directory / "model.usda"
            stage = Usd.Stage.CreateNew(str(original))
            mat = UsdShade.Material.Define(stage, "/Mat")
            surface = UsdShade.Shader.Define(stage, "/Mat/Shader")
            surface.CreateIdAttr("UsdPreviewSurface")
            result = surface.CreateOutput("surface", Sdf.ValueTypeNames.Token)
            mat.CreateSurfaceOutput().ConnectToSource(result)
            color = surface.CreateInput("diffuseColor", Sdf.ValueTypeNames.Color3f)
            tex = UsdShade.Shader.Define(stage, "/Mat/Tex")
            tex.CreateIdAttr("UsdUVTexture")
            color.ConnectToSource(tex.CreateOutput("rgb", Sdf.ValueTypeNames.Float3))
            stage.GetRootLayer().Save()
            before = original.read_bytes()
            transform = Gf.Matrix4d().SetTranslate(Gf.Vec3d(2, 3, 4))
            for constant in (False, True):
                out = directory / str(constant)
                out.mkdir()
                camera = dict(
                    transform=[v for row in transform for v in row],
                    aspect=1.5,
                    projection="perspective",
                    fov_y=43,
                    shift=[0.2, -0.1],
                    near=0.05,
                    far=600,
                    distance=20,
                )
                edit = dict(
                    constant=constant,
                    preview=True,
                    base_color=[1, 0, 0],
                    specular_roughness=0.37,
                    base_metalness=0.6,
                )
                state = dict(
                    reference="usdrecord",
                    scene=dict(filepath=str(original)),
                    timeline=dict(time=12.4),
                    camera=camera,
                    material_edits={"/Mat": edit},
                )
                (out / "state.json").write_text(json.dumps(state))
                prepare(out)
                ref = Usd.Stage.Open(str(out / "scene.usda"))
                shader = UsdShade.Shader.Get(ref, "/Mat/Shader")
                self.assertEqual(shader.GetInput("diffuseColor").HasConnectedSource(), not constant)
                if constant:
                    self.assertEqual(shader.GetInput("diffuseColor").Get(), Gf.Vec3f(1, 0, 0))
                self.assertAlmostEqual(shader.GetInput("roughness").Get(), 0.37)
                self.assertAlmostEqual(shader.GetInput("metallic").Get(), 0.6)
                cam = UsdGeom.Camera.Get(ref, "/LusdReferenceCamera").GetCamera(12.4)
                self.assertEqual(cam.transform, transform)
                self.assertAlmostEqual(
                    2 * cam.horizontalApertureOffset / cam.horizontalAperture, 0.2
                )
                self.assertAlmostEqual(2 * cam.verticalApertureOffset / cam.verticalAperture, -0.1)
            self.assertEqual(original.read_bytes(), before)


if __name__ == "__main__":
    unittest.main()
