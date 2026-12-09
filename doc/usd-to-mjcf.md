# USD Physics to MJCF export

`usd-to-mjcf` (source: `src/tydra/usd-to-mjcf.{hh,cc}`, CLI: `examples/usd-to-mjcf`) writes a MuJoCo MJCF file from a USD
Physics stage, the inverse of `urdf-to-usd --input-format mjcf`.

```sh
usd-to-mjcf robot.usda -o out/robot.xml [--model-name NAME] [--mesh-dir assets] [--no-meshes]
```

Meshes are written as OBJ files into `--mesh-dir` next to the output. The export reads authored values only; it does not
simulate. Warnings (loops, unsupported joints, placeholders) go to stderr.

## What is exported

| USD | MJCF |
| --- | --- |
| `PhysicsRigidBodyAPI` prims, nested by the joint graph (`body0` is the parent) | `<body>`; poses come from world transforms, so flat and nested layouts both work |
| a dynamic body with no incoming joint | `<freejoint>` |
| `PhysicsRevoluteJoint`, `PhysicsPrismaticJoint`, `PhysicsSphericalJoint` | `hinge`, `slide`, `ball` (anchor `localPos1`, axis rotated by `localRot1`); limits in radians; several joints stacked on one body stay stacked |
| `PhysicsFixedJoint` | the child body welded to its parent (no joint) |
| `PhysicsMassAPI` | `<inertial>` (mass, center, diagonal inertia, principal axes) |
| `Sphere`, `Capsule`, `Cylinder`, `Cube`, `Plane`, `Mesh` | `<geom>`; a non-uniformly scaled sphere is an `ellipsoid`, and so is a mesh the importer baked from an ellipsoid (`mjc:geomType = "ellipsoid"`, `mjc:geomSize` = half sizes); mirrored meshes are baked into the OBJ with the winding flipped |
| `mjc:gravcomp` on a body, `mjc:actuatorgravcomp`, `mjc:actuatorfrcrange` on a joint, `mjc:ref`/`mjc:springref` | `gravcomp`, `actuatorgravcomp`, `actuatorfrcrange`, `ref`/`springref` (a hinge's values are converted from the source compiler's angle unit, degrees by default, to radians) |
| a geom's `physics:mass` / `physics:density` | geom `mass` / `density` (decides the inertia MuJoCo computes for a body without `<inertial>`) |
| `MjcSiteAPI` prims | `<site>` (sphere, capsule, cylinder, box, ellipsoid) |
| `LusdAffordanceAPI:*` grasp / handle poses | hidden `<site name="aff_<type>__<name>" group="4">` on the owning body ([affordance.md](affordance.md)) |
| `mjc:` contact attributes, physics material friction | geom `contype`, `conaffinity`, `group`, `condim`, `priority`, `solref`, `solimp`, `solmix`, `margin`, `gap`, `friction` |
| `MjcActuator` | `<general>`, `<plugin>` (with `mjc:plugin`/`mjc:instance`; the instance config on `/World/MjcPlugins` becomes `<extension>`), or `<position kp dampratio>` when `mjc:biasPrm[2] > 0`; `mjc:inheritRange` becomes `inheritrange`; joint, tendon, site (with `refsite`, `slidersite`) and body transmissions |
| `MjcTendon` | `<fixed>` and `<spatial>` (sites, wrap geoms with side sites, pulleys) |
| `MjcEquality*API` | `<connect>`, `<weld>`, `<joint>` equalities |
| `physics:filteredPairs` | `<contact><exclude>` |
| `Contacts` scope prims with `mjc:geom1`/`mjc:geom2` | `<contact><pair>` |
| `MjcSensor` | the sensor element named by `mjc:type` |
| `MjcKeyframe` | `<keyframe><key>` |
| `Camera`, `*Light` | `<camera>` (including pinhole intrinsics), `<light>` |
| `PhysicsScene` `mjc:option:*`, `mjc:flag:*`, `mjc:statistic:*`, gravity, `newton:timeStepsPerSecond` | `<option>`, `<flag>`, `<statistic>` |

Deferred attributes are written back as the MJCF attribute they came from, not as resolved numbers: a positive
`mjc:biasPrm[2]` is a `dampratio`, `mjc:inheritRange` is `inheritrange`, `mjc:springdamper` is `springdamper`.

## Known limits

- Joint types with no MJCF equivalent (`PhysicsDistanceJoint`, the generic D6 `PhysicsJoint`) weld the child body and warn.
- Planes become infinite (`size="0 0 0.05"`): the converter writes a finite patch.
- Geoms and bodies keep the importer's names (`displayName`); unnamed MJCF elements come back with generated names.
- `<default>` classes are already resolved in the USD, so the export writes explicit attributes.
- The `openusd` profile has no schema for torsional and rolling friction or contact stiffness, so those do not come back.
- Mocap bodies, height fields, flex bodies, skins and tuples are not exported.
- A spherical/fixed joint that implements a connect/weld equality is exported as the equality only when it carries
  `MjcEqualityConnectAPI` or `MjcEqualityWeldAPI`; other loop-closing joints are reported and skipped.

## Verification

Two checks, one static and one dynamic.

`tests/mujoco-menagerie-export.py` converts every MuJoCo Menagerie scene to USD (both profiles), exports it back, and
compares the models MuJoCo compiles from the original and from the export: counts, body poses, masses and inertia tensors,
joint types, ranges, axes and dynamics, geom shapes, poses and contact parameters, actuator gains and ranges, tendons,
equalities, sensors, pairs, excludes, cameras, lights, options and keyframes. Both models are compiled by the same MuJoCo,
so a difference is a loss in the round trip, not a convention artifact. All 62 scenes are identical in both profiles
(`openusd` compared on sliding friction only, ellipsoid colliders compared with their tessellation). Run it with

```sh
python3 -I tests/mujoco-menagerie-export.py MENAGERIE_DIR URDF_TO_USD USD_TO_MJCF --mujoco-path MUJOCO_SITE --strict
python3 -I tests/mujoco-menagerie-export.py --self-test   # mutation checks, no dataset needed
```

`core_test_usd_to_mjcf` (`tests/core/test_usd_to_mjcf.cc`) checks the export of a small hand-written stage.

### Dynamic parity

Compiling to equal models is not the same as behaving alike: a parameter that is not part of the static comparison can
be lost without a trace. `tests/mujoco-menagerie-dynamics.py` steps the original and the exported model in MuJoCo from
the same state (keyframe 0, else `qpos0`) for 200 steps with the same time-varying controls (matched by actuator name),
and compares qpos (matched by joint name; free joints by body), the sensor readings at the end, and the contacts.

```sh
python3 -I tests/mujoco-menagerie-dynamics.py MENAGERIE_DIR URDF_TO_USD USD_TO_MJCF --mujoco-path MUJOCO_SITE
```

Because a stiff or contact-rich model amplifies float32 round-off, the allowed drift is judged against a calibration:
three copies of the original with 1e-7 relative noise on their parameters are stepped alongside, and the exported
model may drift at most 100 times what that noise alone causes (never less than 1e-3). Contacts are compared by the body
pairs that touch. Two models in slightly different states can make a different number of contact points for the same
pair; that is not a lost parameter, so from the first step on which the contacts
differ the trajectories are not compared any more (the report says how many steps were compared). It is a failure only
when a pair that penetrates by more than 1 mm exists in one model and not in the other.

The first run found six losses that the static comparison could not see, all fixed here: hinge `ref`/`springref` written in
degrees into a radian file (Cassie's knee started 45 radians off), body `gravcomp` and joint `actuatorgravcomp` dropped
(the Piper and the Rizon fell), joint `actuatorfrcrange` dropped, plugin actuators (`mujoco.pid`) written as plain
`<general>` without their `<extension>` instances (the importer also lost `actdim`, `dynprm`, `actrange` and the limited
flags on them), and ellipsoids that came back as meshes (flybody's collider contacts differ). With these, all 72 scenes
step within tolerance in the `newton` profile.

The `openusd` profile is not claimed: it has no schema for torsional and rolling friction, so contact-heavy robots
(legged robots, hands) drift by 1e-3 to 4e-2 there. `--profiles newton,openusd` reports it.

### Where the remaining differences come from

Three round-trip losses that static comparison missed were found by comparing compiled model arrays and then disabling
constraint classes one at a time: armature and damping of `<joint type="free">` (kept as `lusd:freeJoint:*` on the body),
a small `principalAxes` rotation whose float32 `w` rounds to 1, and site-based `connect` / `weld` written back as
body-anchor constraints (the site names are kept as `lusd:equalitySite1/2`). With these fixed, `rby1` and `toddlerbot`
match to float32 noise.

The two Shadow models were isolated the same way, after checking that inertia tensors, colliders and contact parameters
are equal:

- `shadow_hand` differs only through contacts (4e-9 with contacts disabled), and by about as much as the original
  differs from itself after a 1e-7 perturbation of its state: contact-rich chaos, not a lost parameter.
- `shadow_dexee` (6e-5 at 42 steps) is precision sensitivity. Rounding only the original's geom frames and sizes to
  float32 moves its trajectory by 3e-5, and a tighter line search (`ls_iterations`, `ls_tolerance`) in both models
  removes the drift (4e-7). The noise calibration does not perturb geom rotations, so it underestimates this model.

OBJ meshes keep the source file's vertex order (MuJoCo's hull and contact points depend on it); the OBJ reader alone
would number points by first use in the faces. This did not change either Shadow result, whose mesh collider already
was in that order.
