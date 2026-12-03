# usd-episode: trajectory playback as USD time samples

```
usd-episode robot.usda rollout.csv -o episode.usda [--fps 30] [--degrees]
```

`rollout.csv` has a `time` column (seconds, strictly increasing) and one column per channel, which is what qpos/ctrl arrays
from MuJoCo, LeRobot or HDF5 exports reduce to (`np.savetxt` / pandas `to_csv`). Columns name prims of the robot stage by
prim name (or full path when the name is ambiguous):

| Column | Written as |
| --- | --- |
| `NAME` (revolute / prismatic joint) | `state:angular\|linear:physics:position` (`PhysicsJointStateAPI`); revolute radians become degrees unless `--degrees` |
| `target:NAME` | `drive:angular\|linear:physics:targetPosition` (`PhysicsDriveAPI`) |
| `NAME.tx .ty .tz` (rigid body) | `xformOp:translate` |
| `NAME.qw .qx .qy .qz` (rigid body) | `xformOp:orient` (normalized) |

The output is an override layer: `subLayers = [@episode.usda@, @robot.usda@]`. Time codes are `seconds * fps`, with
`timeCodesPerSecond`, `startTimeCode` and `endTimeCode` in the layer metadata. USD rescales sublayer time to the root
layer, so give the root the same `timeCodesPerSecond`. A body with pose columns gets `xformOpOrder = [translate, orient]`,
which replaces its authored transform ops, so use pose columns for the floating base and joint columns for the rest.

From Python, pass arrays directly (the way to use parquet, HDF5 or npz data: load it with the library of your
choice). It runs the same tool (`exe=`, `$LIGHTUSD_USD_EPISODE` or `PATH`):

```python
from lightusd import episode
data = np.load("rollout.npz")
episode.write("robot.usda", "episode.usda", data["time"],
              {"shoulder": data["qpos"][:, 7], "target:elbow": data["ctrl"][:, 1]},
              poses={"base": data["qpos"][:, :7]},   # x y z qw qx qy qz, as a MuJoCo free joint
              fps=60)
```

Not covered: initial state from `MjcKeyframe`, reading parquet/HDF5 in the tool itself, and computing link transforms
from joint positions (a viewer applies the joint state through the articulation).
Tested in `tests/core/test_episode.cc`.
