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
| joint dynamics, equality constraints, tendons vs MuJoCo | 62 / 62 match | 62 / 62 match |
| collider friction and contact parameters vs MuJoCo geoms | 62 / 62 match | 62 / 62 match |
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

### Contacts, joint dynamics, equalities, tendons (all 62 scenes, both profiles)

Matched by tolerance against the compiled model (names are rewritten, so colliders are assigned as a multiset;
joints and actuators by name):

- **Center of mass**: `physics:centerOfMass` equals `body_ipos` for every positive-mass body.
- **Colliders** (every geom with a contact bit; 1.0k+ colliders): sliding friction from the bound physics
  material's `physics:staticFriction`/`dynamicFriction`; torsional and rolling friction
  (`newton:torsionalFriction`, `newton:rollingFriction`); `newton:contactStiffness/Damping` from `solref`
  (`1/(t²d²)`, `2/t`, or the direct negative form); `mjc:solimp`, `mjc:condim`, `mjc:priority`;
  `newton:contactMargin/Gap`.
- **Joint dynamics**: damping, armature and friction loss. The `newton` profile authors them as `newton:damping`
  (per degree for angular joints), `newton:armature`, `newton:friction`; the `openusd` profile authors MuJoCo's own
  `mjc:damping/armature/frictionloss` (per radian). Both equal MuJoCo after the unit conversion.
- **Equality constraints**: kind counts, `solref`, `solimp`, active flag, and connect anchors (site-based connects
  use the site position). `MjcEqualityJointAPI` on the joint prim carries the joint-equality values.
- **Tendons** (including the 700 muscle tendons of `ms_human_700`): fixed/spatial type, limited and range, width,
  and the wrap count of fixed tendons.

Three more attributes are deferred to the consumer, like `inheritRange` and `dampratio`: a hinge with
`springdamper` has no damping/stiffness in USD (`mjc:springdamper` is authored); resolving it with MuJoCo's rule
(`damping = 2m/timeconst`, `stiffness = m/(timeconst·dampratio)²`, `m = 1/dof_invweight0`) gives MuJoCo's
compiled values (`flybody`, 2 joints).

**Profile difference.** The `openusd` profile authors no Newton data: `newton:torsionalFriction`,
`newton:rollingFriction` and `newton:contactStiffness/Damping` are absent in 61 of 62 scenes, and the values are
not reachable through any other attribute (UsdPhysics has no rolling or torsional friction and no contact
stiffness). This is listed as a note, not a mismatch.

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

### Sensors, keyframes, contact pairs and excludes, cameras, lights, scene options (all 62 scenes, both profiles)

The MuJoCo model is the oracle (`mj_id2name`, `sensor_*`, `key_*`, `pair_*`, `exclude_signature`, `cam_*`,
`opt`, `stat`); the USD side is read with stock `pxr`. All 62 scenes match in both profiles after the
fixes below.

| element | in the dataset | compared |
| --- | --- | --- |
| `<sensor>` | 153 in 14 scenes | count, type, measured object type and name, reference object, noise, cutoff, user data, in order |
| `<keyframe>` | 54 in 48 scenes | qpos, qvel, act, ctrl, mpos, mquat; an unauthored array must equal MuJoCo's default; frames only allocated by `<size nkey>` are not keyframes |
| `<contact><pair>` | 188 in 3 scenes | geom pair (unordered), condim, margin, gap, friction, solref, solimp |
| `<contact><exclude>` | 188 in 31 scenes | body pairs against `physics:filteredPairs` |
| `<camera>` | 59 in 23 scenes | vertical field of view; pinhole cameras also the horizontal field of view and the principal point |
| `<light>` | 96 in 62 scenes | count (skybox textures become `DomeLight`s and are not counted) |
| `<option>` | all | any value that differs from MuJoCo's default is authored with the compiled value; gravity |
| `<option><flag>` | none sets a non-default flag | same rule for the solver and contact flags (exercised by `--self-test` only) |
| `<statistic>` | 38 scenes | an authored override equals what MuJoCo uses |
| `<plugin>` | 4 instances in 1 scene | instance count |

Newton data stands in for deprecated `mjc:option:*` names in the `newton` profile: `timestep` is
`1 / newton:timeStepsPerSecond`, `iterations` is `newton:maxSolverIterations` (-1 means unset).

Gaps found by this comparison and fixed in the converter:

1. **Pinhole cameras** (`sensorsize` with `focal` or `focalpixel`, optional `principal` or `principalpixel`):
   the converter authored the default 45 degree camera. 4 scenes (`aloha`, `arx_l5`, `google_barkour_vb`,
   `trossen_wxai`) differed. The apertures now carry fx and fy
   (`aperture = sensorsize * 50 / focal`, focal length 50) and the principal point becomes
   `horizontalApertureOffset`/`verticalApertureOffset`. MuJoCo shifts the frustum right and down for a
   positive principal point, so the vertical offset changes sign (checked with `mjv_updateScene`'s
   `frustum_center`).
2. **`<statistic>`** was dropped. `meaninertia` and `meanmass` scale the solver, so authored overrides are now
   kept as `mjc:statistic:{meaninertia,meanmass,meansize,extent,center}` on the physics scene. Only authored
   values are written.

Not representable and not in the dataset: mocap bodies, height fields, flex bodies, skins, custom
numeric/tuple/text data. The check reports any of them as "present in MuJoCo, not compared".

## USD to MJCF round trip

`usd-to-mjcf` (see [usd-to-mjcf.md](usd-to-mjcf.md)) exports each converted scene back to MJCF, and
`tests/mujoco-menagerie-export.py` compares the model MuJoCo compiles from the export with the one it compiles from the
original. All 62 scenes are identical in both profiles. Differences it found and that are fixed:

- joints stacked on one body (`stanford_tidybot`, `umi_gripper`, `flybody`, `iit_softfoot`) were treated as loops;
- unlimited joints carry infinite limits in USD (`agility_cassie`, `robotis_op3`, `kinova_gen3`, others);
- mirrored meshes (negative determinant) lost their reflection;
- the importer dropped the type of capsule, cylinder and box `<site>` elements and the `fromto` form (`flybody`,
  `iit_softfoot`, `google_barkour_vb`); site, keyframe and similar names that USD had to rename were not kept as
  `displayName` (`flybody`, `trossen_wxai`);
- `<mesh inertia>` of visual meshes is not carried, so flat meshes needed `inertia="shell"` on export
  (`hello_robot_stretch`, `franka_fr3_duo`, `pndbotics_adam_lite`).

What the comparison treats as equal by design: free-joint names, mesh counts when identical meshes are shared,
`<size nkey>` placeholder frames, mesh-local frames (meshes are compared in the world frame), the symmetry of
spheres, capsules, cylinders and boxes, off-diagonal inertia below 0.1 percent of the largest entry, and an ellipsoid
collider against the mesh the importer tessellated it into.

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

- Weld equality constraints (none in the dataset), ball/free-joint limits (no limited ball joint in the
  dataset), tendon stiffness/damping, `solmix`, geom `fluid`/`shellinertia` options.
- Sensor dimension and sensor readings (the check compares what is authored, not a simulated measurement),
  `<visual>` and `<size>` hints, mocap, height fields, flex, skins and custom numeric/tuple/text data.
- Counts for the structure contract come from the USDA text.
- Snapshots are queried at numeric time 0 on the default load; composed variants and time samples are not
  exercised (the converter writes none).
- `dampratio`/`springdamper` are verified for joint transmissions and hinge/ball joints only.
