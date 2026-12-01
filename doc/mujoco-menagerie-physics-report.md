# MuJoCo Menagerie → USD physics verification

Dataset: [google-deepmind/mujoco_menagerie](https://github.com/google-deepmind/mujoco_menagerie),
commit `79a68d43c43bf2a2b281495be4c0fe7759506db2`, 62 `scene.xml` files (75 model directories).
The checkout is read-only input; conversions go to a private temporary directory that is deleted per
scene. Oracle: MuJoCo 4.0.1 (`mujoco.MjModel.from_xml_path`).

Reproduce (`urdf-to-usd` needs `-DLIGHTUSD_BUILD_EXAMPLES=ON`):

```sh
python3 -I tests/mujoco-menagerie-physics.py <menagerie> <urdf-to-usd> <lusdchecker> \
    --mujoco-path <dir with the mujoco wheel> --usd-core <usd-core 26.11 site-packages> \
    --snapshot-tool <build>/src/physics_snapshot_dump --jobs 6 [--json out.json]
```

As ctest (registered in `tools/lusdchecker/CMakeLists.txt` when `urdf-to-usd` is built, i.e. with
`-DLIGHTUSD_BUILD_EXAMPLES=ON`): `tool-menagerie-physics` runs `--strict` on four models (about 15 s) and skips
(exit 77) unless `-DLIGHTUSD_MENAGERIE_DIR` (or `$MUJOCO_MENAGERIE_DIR`), `-DLIGHTUSD_MENAGERIE_MUJOCO_PATH` and
`-DLIGHTUSD_MENAGERIE_USD_CORE` are set. `tool-menagerie-physics-self-test` (`--self-test`) needs no dataset: it
checks that every comparison reports a perturbed value.

Per scene and per profile (`newton`, `openusd`) it converts MJCF → USDA, runs
`lusdchecker --groups physics`, compares structure counts with MuJoCo and, with `--usd-core`
(the stock OpenUSD wheel, driven by `tests/menagerie-usd-probe.py`), runs the reference
`usdPhysicsValidators:*` and compares values read through stock `UsdPhysics`. With `--snapshot-tool`
(`tests/core/physics_snapshot_dump.cc`, a JSON dump of `lightusd_stage_query_physics`) it also checks the
lightusd snapshot.

## Result

| | newton | openusd |
| --- | --- | --- |
| converted | 62 / 62 | 62 / 62 |
| physics-clean (`lusdchecker --groups physics`) | 62 / 62 | 62 / 62 |
| structure mismatches vs MuJoCo | 0 | 0 |
| reference OpenUSD physics validators (usd-core 26.11) | 62 / 62 clean | 62 / 62 clean |
| value mismatches vs MuJoCo (mass, inertia, limits, actuators) | 0 | 0 |
| `QueryPhysics` snapshot: group counts vs MuJoCo, values vs stock OpenUSD | 62 / 62 agree | 62 / 62 agree |
| `QueryPhysics` snapshot values vs MuJoCo | 62 / 62 match | 62 / 62 match |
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

### Values (all 62 scenes, both profiles)

Read through stock OpenUSD and compared with the compiled MuJoCo model (tolerance 1e-3 relative;
1130 positive-mass bodies, 943 limited hinge/slide joints, 1436 actuators):

- body `physics:mass` and `physics:diagonalInertia` (assignment by tolerance; mirrored bodies share
  masses to five digits, so sorting is not a stable pairing);
- joint `physics:lowerLimit/upperLimit` (degrees in USD for revolute, converted to radians);
- actuator `mjc:gainPrm[0]`, `biasPrm[1..2]`, `gear[0]`, `ctrlRange`, `forceRange`, matched by
  actuator name, or through the target joint/tendon when MuJoCo's actuator is unnamed.

Two actuator attributes are intentionally **deferred to the consumer** and are authored as the MJCF
value, not the compiled one. The check resolves them with MuJoCo's rule and compares:

| authored | MuJoCo resolves it as | scenes / actuators | result |
| --- | --- | --- | --- |
| `mjc:inheritRange` (no `ctrlRange`) | `ctrlrange = mid ± inheritrange · halfwidth` of the target joint range | 18 / 192 | all equal MuJoCo's `ctrlrange` |
| positive `mjc:biasPrm[2]` (`dampratio`) | `kv = dampratio · 2 · sqrt(kp · m)`, `m = 1 / (dof_invweight0 · gear²)` | 7 / 57 | all equal MuJoCo's `kv` |

A consumer that does not run MuJoCo's compiler (for example one that reads only `ctrlRange` or
`biasPrm[2]` as a plain number) sees no control range or a wrong damping for these 18 and 7 scenes.
That is a property of the schema contract, not a conversion error; it is listed because it is the
only place where the USD does not carry MuJoCo's compiled value.

### `QueryPhysics` snapshots (all 62 scenes, both profiles)

12.6k records per profile. Checked per scene:

- group counts equal MuJoCo's counts: records with `PhysicsRigidBodyAPI` = bodies, `colliders` = geoms with
  contact bits, `actuators` = actuators, `joints` = the joint-prim contract above;
- the `rigid_bodies` group is the union of `PhysicsRigidBodyAPI` and mass-only prims (`PhysicsMassAPI` on
  collider geometry, 926 prims over the 62 scenes). That is the documented "body/mass grouping" and not a
  defect, but a consumer that counts that group as rigid bodies overcounts: 22 scenes differ from MuJoCo's
  body count when it is used that way;
- snapshot mass, diagonal inertia, center of mass, joint limits and bodies, and all `mjc:` actuator
  parameters equal what stock `UsdPhysics` reads from the same file (tolerance 1e-6);
- snapshot values equal MuJoCo's compiled values, with the same rules as the stock comparison.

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

- Friction, contact parameters (`solref`/`solimp`), tendon geometry and center-of-mass are not compared.
- Ball/free-joint limits and weld/connect constraint parameters are not compared.
- Counts for the structure contract come from the USDA text.
- Snapshots are queried at numeric time 0 on the default load; composed variants and time samples are not
  exercised (the converter writes none).
- Dampratio is verified for joint transmissions only (tendon-driven actuators with `dampratio` are not
  resolved by the check).
