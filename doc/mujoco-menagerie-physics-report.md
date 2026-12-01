# MuJoCo Menagerie → USD physics verification

Dataset: [google-deepmind/mujoco_menagerie](https://github.com/google-deepmind/mujoco_menagerie),
commit `79a68d43c43bf2a2b281495be4c0fe7759506db2`, 62 `scene.xml` files (75 model directories).
The checkout is read-only input; conversions go to a private temporary directory that is deleted per
scene. Oracle: MuJoCo 4.0.1 (`mujoco.MjModel.from_xml_path`).

Reproduce (`urdf-to-usd` needs `-DLIGHTUSD_BUILD_EXAMPLES=ON`):

```sh
python3 -I tests/mujoco-menagerie-physics.py <menagerie> <urdf-to-usd> <lusdchecker> \
    --mujoco-path <dir with the mujoco wheel> --jobs 6 [--json out.json]
```

Per scene and per profile (`newton`, `openusd`) it converts MJCF → USDA, runs
`lusdchecker --groups physics`, and compares structure counts with MuJoCo.

## Result

| | newton | openusd |
| --- | --- | --- |
| converted | 62 / 62 | 62 / 62 |
| physics-clean (`lusdchecker --groups physics`) | 62 / 62 | 62 / 62 |
| structure mismatches vs MuJoCo | 0 | 0 |
| converter warnings | 0 | 0 |

Totals over the 62 scenes (identical for both profiles): 1149 rigid bodies, 1656 colliders,
1436 actuators, 1282 joint prims, 3018 meshes, 14.9k prims, 1.7 GiB of USDA per profile.
MuJoCo reports 31 free joints, no weld constraints.

### Structure contract (exact, all 62 scenes)

| USD | equals (MuJoCo) |
| --- | --- |
| `PhysicsRigidBodyAPI` prims | bodies, world excluded |
| `PhysicsCollisionAPI` prims | geoms with `contype` or `conaffinity` ≠ 0 |
| actuator prims | actuators |
| joint prims | non-free joints + jointless bodies (fixed joint to the parent) + `connect` equality constraints (spherical joint) |

## Findings

First run: 60 / 62 clean, 2 scenes with 159 errors. Both causes were **validator** defects, not
converter output defects, and are fixed:

1. `physics.extension.mjc.array` — `mjc:sideSites:indices` was required to have one entry per
   `mjc:sideSites` target. The mjcPhysics schema defines it as parallel to the tendon route (entry *i*
   is the position in the unique `mjc:sideSites` table used by route element *i*, or -1). Affected
   `ms_human_700` (154 findings) and `iit_softfoot` (5). The validator now checks the length against
   `mjc:path:indices` (or the `mjc:path` targets) and that each value lies in `[-1, #sideSites)`.
2. `physics.extension.mjc.relationship` — an `MjcActuator`'s `mjc:target` was required to be a joint,
   but the schema calls it the transmission target (joint, tendon, site or body). 700 warnings in
   `ms_human_700` (muscle actuators targeting tendons) were hidden at first by the report's severity
   regex and found when it was corrected; only existence is checked for actuators now.

Fixtures: `tests/usda/validation/valid/physics-mjc-tendon-sidesites.usda`,
`invalid/physics-mjc-sidesites-bad.usda` (ctest `lusdchecker_physics_mjc_*`).

## Not covered

- Values are not compared (masses, inertias, limits, gains, friction): only counts and validator rules.
- The reference OpenUSD physics validators were not run on these outputs.
- Counts come from the USDA text; `QueryPhysics` snapshots were not compared.
