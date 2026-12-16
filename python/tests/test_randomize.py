# SPDX-License-Identifier: Apache-2.0
"""lightusd.randomize: NumPy view of usd-randomize. Skips without the tool or NumPy."""
import os
import shutil

import pytest

np = pytest.importorskip("numpy")
from lightusd import randomize  # noqa: E402

TOOL = os.environ.get("LIGHTUSD_USD_RANDOMIZE") or shutil.which("usd-randomize")
pytestmark = pytest.mark.skipif(not TOOL, reason="usd-randomize not available")

STAGE = """#usda 1.0
def Xform "World"
{
    def Xform "a" (prepend apiSchemas = ["PhysicsRigidBodyAPI", "PhysicsMassAPI"])
    {
        float physics:mass = 2
    }
    def SphereLight "lamp"
    {
        float inputs:intensity = 100
    }
}
"""


def test_batch(tmp_path):
    stage = tmp_path / "s.usda"
    stage.write_text(STAGE)
    kw = dict(count=5, seed=3, exe=TOOL)
    b = randomize.sample(stage, tmp_path / "r", {"mass": (0.5, 2.0), "light": (0.9, 1.1)}, **kw)
    assert b.values.shape == (5, 2) and len(b.layers) == 5 and all(p.exists() for p in b.layers)
    mass = b.column("/World/a", "physics:mass")
    assert np.all((mass >= 1.0 - 1e-6) & (mass <= 4.0 + 1e-6)) and len(set(mass)) > 1
    again = randomize.sample(stage, tmp_path / "t", {"mass": (0.5, 2.0), "light": (0.9, 1.1)}, **kw)
    np.testing.assert_array_equal(b.values, again.values)
    with pytest.raises(ValueError):
        randomize.sample(stage, tmp_path / "u", {"nope": (1, 2)}, exe=TOOL)
    with pytest.raises(RuntimeError):
        randomize.sample(stage, tmp_path / "v", {"mass": (2.0, 1.0)}, exe=TOOL)


TEXTURED = """#usda 1.0
def Material "mat"
{
    def Shader "surf"
    {
        uniform token info:id = "UsdPreviewSurface"
        color3f inputs:diffuseColor.connect = </mat/color.outputs:rgb>
    }
    def Shader "color"
    {
        uniform token info:id = "UsdUVTexture"
        asset inputs:file = @./original.png@
        float3 outputs:rgb
    }
}
"""


def test_textures_are_written_relative_to_the_layers(tmp_path):
    import lightusd

    (tmp_path / "asset").mkdir()
    (tmp_path / "tex").mkdir()
    (tmp_path / "out").mkdir()
    stage = tmp_path / "asset" / "s.usda"
    stage.write_text(TEXTURED)
    textures = [tmp_path / "tex" / n for n in ("b.png", "c.png")]
    for t in textures:
        t.write_bytes(b"x")
    b = randomize.sample(stage, tmp_path / "out" / "r", {}, textures=textures, count=8, seed=1, exe=TOOL)
    assert b.values.shape == (8, 1) and b.attributes == ("inputs:file",) and b.base[0] == -1
    assert set(b.values[:, 0]) == {0.0, 1.0}
    for index, layer in zip(b.values[:, 0], b.layers):
        assert "@../tex/%s@" % textures[int(index)].name in layer.read_text()
    root = tmp_path / "out" / "composed.usda"
    root.write_text('#usda 1.0\n(\n    subLayers = [@%s@, @../asset/s.usda@]\n)\n' % b.layers[0].name)
    composed = lightusd.load(str(root))
    value = composed.prim_at("/mat/color").get("inputs:file")
    assert textures[int(b.values[0, 0])].name in str(value)
    with pytest.raises(RuntimeError):
        randomize.sample(stage, tmp_path / "out" / "m", {}, textures=[tmp_path / "tex" / "missing.png"], exe=TOOL)
