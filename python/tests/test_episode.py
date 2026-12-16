# SPDX-License-Identifier: Apache-2.0
"""lightusd.episode: NumPy front end of usd-episode. Skips without the tool or NumPy."""
import os
import shutil

import pytest

np = pytest.importorskip("numpy")
import lightusd  # noqa: E402
from lightusd import episode  # noqa: E402

TOOL = os.environ.get("LIGHTUSD_USD_EPISODE") or shutil.which("usd-episode")
pytestmark = pytest.mark.skipif(not TOOL, reason="usd-episode not available")

STAGE = """#usda 1.0
def Xform "World"
{
    def Xform "base" (prepend apiSchemas = ["PhysicsRigidBodyAPI"]) {}
    def Xform "link" (prepend apiSchemas = ["PhysicsRigidBodyAPI"]) {}
    def PhysicsRevoluteJoint "hinge"
    {
        rel physics:body0 = </World/base>
        rel physics:body1 = </World/link>
    }
}
"""


def test_arrays_become_time_samples(tmp_path):
    robot = tmp_path / "robot.usda"
    robot.write_text(STAGE)
    t = np.array([0.0, 0.5, 1.0])
    pose = np.array([[0, 0, 1, 1, 0, 0, 0], [0, 0, 2, 1, 0, 0, 0], [0, 0, 3, 1, 0, 0, 0]], dtype=np.float32)
    out = episode.write(robot, tmp_path / "ep.usda", t, {"hinge": np.array([0.0, np.pi / 2, np.pi])},
                        poses={"base": pose}, fps=10, exe=TOOL)
    stage = lightusd.load(str(out), composed=False)
    state = stage.prim_at("/World/hinge").attribute("state:angular:physics:position")
    assert state.get(5.0) == pytest.approx(90.0, abs=1e-4)
    position = stage.prim_at("/World/base").attribute("xformOp:translate")
    assert tuple(position.get(10.0)) == pytest.approx((0, 0, 3))


def test_bad_input_is_rejected(tmp_path):
    robot = tmp_path / "robot.usda"
    robot.write_text(STAGE)
    out = tmp_path / "ep.usda"
    t = [0.0, 1.0]
    for kwargs in ({}, {"channels": {"hinge": [0.0]}}, {"channels": {"a,b": [0, 1]}},
                   {"channels": {"hinge": [0.0, np.nan]}}, {"poses": {"base": np.zeros((2, 3))}}):
        with pytest.raises(ValueError):
            episode.write(robot, out, t, exe=TOOL, **kwargs)
    with pytest.raises(RuntimeError):
        episode.write(robot, out, [1.0, 0.0], {"hinge": [0, 1]}, exe=TOOL)
    assert not out.exists()
