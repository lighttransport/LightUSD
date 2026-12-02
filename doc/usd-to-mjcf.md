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
| `Sphere`, `Capsule`, `Cylinder`, `Cube`, `Plane`, `Mesh` | `<geom>`; a non-uniformly scaled sphere is an `ellipsoid`; mirrored meshes are baked into the OBJ with the winding flipped |
| `MjcSiteAPI` prims | `<site>` (sphere, capsule, cylinder, box, ellipsoid) |
| `mjc:` contact attributes, physics material friction | geom `contype`, `conaffinity`, `group`, `condim`, `priority`, `solref`, `solimp`, `solmix`, `margin`, `gap`, `friction` |
| `MjcActuator` | `<general>`, or `<position kp dampratio>` when `mjc:biasPrm[2] > 0`; `mjc:inheritRange` becomes `inheritrange`; joint, tendon, site (with `refsite`, `slidersite`) and body transmissions |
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
- Ellipsoid colliders were tessellated into meshes by the importer; the export is that mesh.
- Geoms and bodies keep the importer's names (`displayName`); unnamed MJCF elements come back with generated names.
- `<default>` classes are already resolved in the USD, so the export writes explicit attributes.
- The `openusd` profile has no schema for torsional and rolling friction or contact stiffness, so those do not come back.
- Mocap bodies, height fields, flex bodies, skins and tuples are not exported.
- A spherical/fixed joint that implements a connect/weld equality is exported as the equality only when it carries
  `MjcEqualityConnectAPI` or `MjcEqualityWeldAPI`; other loop-closing joints are reported and skipped.

## Verification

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
