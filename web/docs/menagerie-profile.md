# MuJoCo Menagerie import and conversion profile

The offline run converted **223 of 224 MJCF inputs** across **69 model directories**. The remaining input, `aloha/filtered_cartesian_actuators.xml`, contains world sites and actuator definitions but no links or standalone robot. The importer read it and the USD authoring stage returned `URDF export JSON has no links`. The sweep took 150.0 seconds with 8 workers and recorded zero timeouts.

## Method

- Menagerie checkout revision `cda5236f98383f6fbaa4820c6b18dba892cd087f`. The runner used tracked files from the local checkout. It ignored 42 XML files without a `mujoco` root and a top-level world body or include. Scene and model variants with those elements were measured individually.
- Linux 7.0.0-44-generic, AMD Ryzen Threadripper 1950X (16 cores, 32 threads), Node.js v22.22.1. Each case invoked a fresh Node/LightUSD WASM converter process. All dataset reads were local.
- Import time covers source reads, XML parsing, include resolution, and construction of the conversion payload from mesh and texture data. Conversion time starts after WASM initialization and covers payload transfer, USD authoring, USDC serialization, writing to a temporary file, and exporter teardown. The export loop used the CLI's `--no-verify` switch to avoid a second export for schema-text checks.
- Peak RSS is the high-water resident size of the individual converter process reported by GNU `time`, including Node, WASM, and temporary buffers. The run profiles the Node/WASM pipeline. Chrome renderer, GPU, network and MuJoCo simulation resource usage are outside these measurements. Eight concurrent cases can contend for CPU and disk.

## Baseline results

| Metric | Median | P95 | Max | Input at max |
| --- | ---: | ---: | ---: | --- |
| Import (s) | 2.78 | 12.88 | 28.20 | `rainbow_robotics_rby1/rby1m_1.3.xml` |
| Convert to USDC (s) | 0.31 | 1.41 | 1.73 | `apptronik_apollo/scene.xml` |
| Peak RSS (MiB) | 230.21 | 532.90 | 797.89 | `rainbow_robotics_rby1/scene_rby1m_1.3.xml` |

Percentiles cover the successful cases. P95 uses the lower ranked sample at the 95th percentile.

## Optimized rerun

The optimized pipeline reuses mesh geometry across repeated MJCF asset
references and keeps authored normals and UV seams in indexed OBJ imports.
Mesh welding uses typed arrays. The converter releases staged geometry before
writing USDC and writes the returned byte array directly.

The rerun used the same checkout, 224 inputs, 8-worker configuration and
export options. It converted the same 223 inputs and reported the same
actuator fragment. Wall time covers the entire converter invocation.

| Metric | Baseline | Optimized |
| --- | ---: | ---: |
| Total sweep wall time (s) | 150.0 | 72.9 |
| Median import (s) | 2.78 | 0.57 |
| Median convert (s) | 0.31 | 0.28 |
| Slowest successful invocation (s) | 30.63 | 15.35 |
| Highest peak RSS (MiB) | 797.89 | 462.70 |

| Input | Import before / after (s) | Convert before / after (s) | Wall before / after (s) | Peak RSS before / after (MiB) |
| --- | ---: | ---: | ---: | ---: |
| `rainbow_robotics_rby1/scene_rby1m_1.3.xml` | 27.17 / 9.21 | 1.43 / 1.40 | 29.31 / 11.30 | 797.89 / 445.05 |
| `rainbow_robotics_rby1/rby1m_1.3.xml` | 28.20 / 8.98 | 1.45 / 1.17 | 30.63 / 10.78 | 770.27 / 444.09 |
| `apptronik_apollo/scene.xml` | 16.48 / 2.85 | 1.73 / 1.32 | 18.89 / 4.76 | 589.43 / 462.70 |
| `pndbotics_adam_lite/adam_lite.xml` | 15.57 / 13.76 | 0.96 / 0.91 | 17.53 / 15.35 | 524.67 / 373.11 |
| `toddlerbot_2xc/scene.xml` | 12.22 / 3.57 | 1.47 / 1.37 | 14.40 / 5.77 | 532.36 / 410.23 |
| `ms_human_700/scene_locomotion.xml` | 2.38 / 0.67 | 0.66 / 0.63 | 3.67 / 1.86 | 252.20 / 185.16 |

In a separate single-process comparison, `scene_rby1m_1.3.xml` took **25.94 s
and 801.83 MiB** before the changes and **10.49 s and 438.45 MiB** after. The
two USDC files were byte-identical.

Nine successful cases took up to 0.33 s longer in the parallel rerun.
Peak RSS increased by 2.41 MiB for one input, `trossen_wxai/wxai_follower.xml`.
All optimized cases stayed below 512 MiB peak RSS.

## Indexed OBJ parser pass

The second pass matches triangle indices and vertex attributes directly in
the OBJ source. It avoids allocating a line substring and token array for
each vertex or face. The mesh welding and export paths are shared with the
previous pass.

| Metric | First optimized run | Second pass |
| --- | ---: | ---: |
| Full sweep wall time (s) | 72.9 | 54.6 |
| Median import (s) | 0.57 | 0.51 |
| Slowest successful invocation (s) | 15.35 | 7.37 |
| Highest peak RSS (MiB) | 462.70 | 469.62 |

The second 8-worker sweep converted the same 223 inputs. The Rainbow
`scene_rby1m_1.3.xml` invocation dropped from 11.30 s to 6.06 s and used
444.70 MiB. The slowest input was Adam Lite at 7.37 s. All runs remained
below 512 MiB peak RSS.

In isolated runs, Rainbow dropped from 10.49 s to 5.79 s at 440.21 MiB.
Adam Lite dropped from 14.04 s to 6.95 s at 376.43 MiB. Both USDC files
were byte-identical to their respective earlier outputs.

## Load and conversion diagnostics

A follow-up scan used the same 224 local inputs with full warning text.
The 223 successful conversions went from 2,701 warnings to 25. The
missing-frame, tendon-wrap, and dependent actuator warnings cleared after
the exporter preserved MJCF body and joint frames, native wrap shapes, and
the tendon and actuator blocks from all included files. The 25 remaining
warnings identify actuators whose target joints were outside the export.
The same standalone actuator fragment still reports the missing-links error.

The Menagerie preview now carries Panda's full inertia tensor into export.
Browser conversion puts detailed warnings in a collapsible panel. CLI
conversion summarizes repeated native warnings and prints every instance with
`--verbose`.

## Browser checks

The separate headless Chrome regression used the web catalog's pinned revision `71f066ad0be9cd271f7ed58c030243ef157af9f4`. Its fixture responses came from the same local Git checkout at that revision.

- Shadow Dexee loaded and stepped with upstream `mujoco.pid` compiled into the full WASM module.
- MS Human 700 Locomotion rendered live tendon segments and updated their transforms as it moved. Tubes connect the current MuJoCo wrap points with straight segments.

## Reproduce

Run from the repository root after preparing LightUSD WASM.

```bash
python3 web/js/tests/profile-menagerie.py ~/work/mujoco_menagerie \
  --jobs 8 --output /tmp/menagerie-profile.json
```

## Baseline per-input measurements

| MJCF input | Result | Import (s) | Convert (s) | Peak RSS (MiB) |
| --- | --- | ---: | ---: | ---: |
| `agilex_piper/piper.xml` | Pass | 3.28 | 0.36 | 239.16 |
| `agilex_piper/scene.xml` | Pass | 3.20 | 0.31 | 246.54 |
| `agility_cassie/cassie.xml` | Pass | 1.79 | 0.21 | 203.45 |
| `agility_cassie/scene.xml` | Pass | 1.74 | 0.20 | 207.54 |
| `aloha/aloha.xml` | Pass | 6.43 | 0.46 | 258.37 |
| `aloha/filtered_cartesian_actuators.xml` | Fragment | 0.01 | — | 95.38 |
| `aloha/scene.xml` | Pass | 8.16 | 0.62 | 312.90 |
| `anybotics_anymal_b/anymal_b.xml` | Pass | 8.36 | 0.49 | 333.69 |
| `anybotics_anymal_b/scene.xml` | Pass | 8.48 | 0.50 | 333.66 |
| `anybotics_anymal_c/anymal_c.xml` | Pass | 1.14 | 0.19 | 205.77 |
| `anybotics_anymal_c/anymal_c_mjx.xml` | Pass | 1.17 | 0.18 | 203.09 |
| `anybotics_anymal_c/scene.xml` | Pass | 1.30 | 0.24 | 215.81 |
| `anybotics_anymal_c/scene_mjx.xml` | Pass | 1.27 | 0.18 | 202.51 |
| `apptronik_apollo/apptronik_apollo.xml` | Pass | 18.32 | 1.72 | 597.70 |
| `apptronik_apollo/scene.xml` | Pass | 16.48 | 1.73 | 589.43 |
| `arx_l5/arx_l5.xml` | Pass | 1.74 | 0.20 | 210.31 |
| `arx_l5/scene.xml` | Pass | 1.65 | 0.20 | 213.91 |
| `berkeley_humanoid/berkeley_humanoid.xml` | Pass | 5.30 | 0.69 | 319.77 |
| `berkeley_humanoid/scene.xml` | Pass | 5.72 | 0.70 | 327.16 |
| `bitcraze_crazyflie_2/cf2.xml` | Pass | 0.27 | 0.09 | 133.74 |
| `bitcraze_crazyflie_2/scene.xml` | Pass | 0.27 | 0.09 | 131.61 |
| `booster_t1/scene.xml` | Pass | 1.84 | 0.30 | 210.23 |
| `booster_t1/t1.xml` | Pass | 1.91 | 0.29 | 211.65 |
| `boston_dynamics_spot/scene.xml` | Pass | 5.15 | 0.34 | 289.77 |
| `boston_dynamics_spot/scene_arm.xml` | Pass | 6.04 | 0.47 | 336.96 |
| `boston_dynamics_spot/spot.xml` | Pass | 5.58 | 0.34 | 313.13 |
| `boston_dynamics_spot/spot_arm.xml` | Pass | 6.20 | 0.47 | 309.19 |
| `dynamixel_2r/dynamixel_2r.xml` | Pass | 2.06 | 0.25 | 194.60 |
| `dynamixel_2r/scene.xml` | Pass | 2.15 | 0.29 | 195.62 |
| `flexiv_rizon4/assets/link0/link0.xml` | Pass | 0.39 | 0.09 | 127.85 |
| `flexiv_rizon4/assets/link1/link1.xml` | Pass | 0.34 | 0.07 | 118.25 |
| `flexiv_rizon4/assets/link2/link2.xml` | Pass | 0.39 | 0.08 | 119.48 |
| `flexiv_rizon4/assets/link3/link3.xml` | Pass | 0.38 | 0.08 | 125.06 |
| `flexiv_rizon4/assets/link4/link4.xml` | Pass | 0.36 | 0.12 | 130.80 |
| `flexiv_rizon4/assets/link5/link5.xml` | Pass | 0.37 | 0.08 | 115.67 |
| `flexiv_rizon4/assets/link6/link6.xml` | Pass | 0.48 | 0.09 | 130.46 |
| `flexiv_rizon4/assets/link7/link7.xml` | Pass | 0.37 | 0.07 | 124.27 |
| `flexiv_rizon4/flexiv_rizon4.xml` | Pass | 1.04 | 0.12 | 170.39 |
| `flexiv_rizon4/scene.xml` | Pass | 0.95 | 0.13 | 172.23 |
| `flexiv_rizon4s/flexiv_rizon4s.xml` | Pass | 1.08 | 0.11 | 174.86 |
| `flexiv_rizon4s/scene.xml` | Pass | 1.10 | 0.13 | 171.48 |
| `flybody/fruitfly.xml` | Pass | 10.30 | 0.56 | 445.46 |
| `flybody/scene.xml` | Pass | 10.23 | 0.55 | 487.11 |
| `fourier_n1/n1.xml` | Pass | 13.46 | 1.25 | 533.98 |
| `fourier_n1/scene.xml` | Pass | 14.76 | 1.33 | 533.02 |
| `franka_emika_panda/hand.xml` | Pass | 0.48 | 0.08 | 142.33 |
| `franka_emika_panda/mjx_hand.xml` | Pass | 0.53 | 0.12 | 142.95 |
| `franka_emika_panda/mjx_panda.xml` | Pass | 4.62 | 0.30 | 259.51 |
| `franka_emika_panda/mjx_panda_nohand.xml` | Pass | 4.42 | 0.30 | 248.16 |
| `franka_emika_panda/mjx_scene.xml` | Pass | 4.20 | 0.36 | 262.94 |
| `franka_emika_panda/mjx_single_cube.xml` | Pass | 4.12 | 0.33 | 262.50 |
| `franka_emika_panda/panda.xml` | Pass | 3.29 | 0.28 | 262.07 |
| `franka_emika_panda/panda_nohand.xml` | Pass | 3.03 | 0.27 | 263.02 |
| `franka_emika_panda/scene.xml` | Pass | 3.30 | 0.29 | 260.70 |
| `franka_fr3/fr3.xml` | Pass | 4.32 | 0.35 | 255.43 |
| `franka_fr3/scene.xml` | Pass | 4.64 | 0.34 | 269.27 |
| `franka_fr3_v2/fr3v2.xml` | Pass | 4.82 | 0.34 | 312.10 |
| `franka_fr3_v2/scene.xml` | Pass | 4.20 | 0.37 | 320.64 |
| `google_barkour_v0/barkour_v0.xml` | Pass | 3.49 | 0.35 | 249.96 |
| `google_barkour_v0/barkour_v0_mjx.xml` | Pass | 3.55 | 0.35 | 252.28 |
| `google_barkour_v0/scene.xml` | Pass | 3.51 | 0.35 | 256.84 |
| `google_barkour_v0/scene_barkour.xml` | Pass | 3.61 | 0.35 | 250.04 |
| `google_barkour_v0/scene_mjx.xml` | Pass | 3.52 | 0.37 | 244.29 |
| `google_barkour_vb/barkour_vb.xml` | Pass | 1.65 | 0.20 | 204.58 |
| `google_barkour_vb/barkour_vb_mjx.xml` | Pass | 1.54 | 0.23 | 199.88 |
| `google_barkour_vb/scene.xml` | Pass | 1.58 | 0.20 | 204.57 |
| `google_barkour_vb/scene_hfield_mjx.xml` | Pass | 1.60 | 0.34 | 238.36 |
| `google_barkour_vb/scene_mjx.xml` | Pass | 1.56 | 0.20 | 201.95 |
| `google_robot/robot.xml` | Pass | 0.61 | 0.12 | 157.27 |
| `google_robot/scene.xml` | Pass | 0.58 | 0.12 | 158.89 |
| `hello_robot_stretch/scene.xml` | Pass | 9.06 | 0.70 | 550.41 |
| `hello_robot_stretch/stretch.xml` | Pass | 8.97 | 0.72 | 550.38 |
| `hello_robot_stretch_3/scene.xml` | Pass | 9.57 | 0.78 | 542.53 |
| `hello_robot_stretch_3/stretch.xml` | Pass | 9.50 | 0.79 | 538.20 |
| `i2rt_yam/scene.xml` | Pass | 0.98 | 0.18 | 190.67 |
| `i2rt_yam/scene_linear_4310.xml` | Pass | 0.96 | 0.16 | 186.71 |
| `i2rt_yam/yam.xml` | Pass | 0.94 | 0.17 | 189.14 |
| `i2rt_yam/yam_linear_4310.xml` | Pass | 0.95 | 0.18 | 188.04 |
| `iit_softfoot/scene.xml` | Pass | 2.46 | 0.30 | 223.76 |
| `iit_softfoot/softfoot.xml` | Pass | 2.54 | 0.34 | 229.05 |
| `kinova_gen3/gen3.xml` | Pass | 1.55 | 0.20 | 201.01 |
| `kinova_gen3/scene.xml` | Pass | 1.56 | 0.20 | 203.50 |
| `kuka_iiwa_14/iiwa14.xml` | Pass | 1.12 | 0.15 | 177.45 |
| `kuka_iiwa_14/scene.xml` | Pass | 1.03 | 0.14 | 174.96 |
| `leap_hand/left_hand.xml` | Pass | 6.69 | 0.59 | 341.96 |
| `leap_hand/right_hand.xml` | Pass | 5.84 | 0.52 | 335.51 |
| `leap_hand/scene_left.xml` | Pass | 6.32 | 0.63 | 342.50 |
| `leap_hand/scene_right.xml` | Pass | 5.44 | 0.51 | 337.79 |
| `low_cost_robot_arm/low_cost_robot_arm.xml` | Pass | 1.38 | 0.23 | 201.87 |
| `low_cost_robot_arm/scene.xml` | Pass | 1.35 | 0.22 | 198.88 |
| `ms_human_700/MS-Human-700-Locomotion.xml` | Pass | 2.12 | 0.65 | 238.43 |
| `ms_human_700/MS-Human-700-Manipulation.xml` | Pass | 3.06 | 0.86 | 293.37 |
| `ms_human_700/MS-Human-700.xml` | Pass | 2.05 | 0.65 | 235.87 |
| `ms_human_700/scene.xml` | Pass | 2.07 | 0.61 | 236.80 |
| `ms_human_700/scene_locomotion.xml` | Pass | 2.38 | 0.66 | 252.20 |
| `ms_human_700/scene_manipulation.xml` | Pass | 2.96 | 0.74 | 295.09 |
| `pal_talos/scene_motor.xml` | Pass | 2.31 | 0.36 | 222.91 |
| `pal_talos/scene_position.xml` | Pass | 2.37 | 0.34 | 235.93 |
| `pal_talos/talos.xml` | Pass | 2.30 | 0.34 | 242.84 |
| `pal_talos/talos_motor.xml` | Pass | 2.34 | 0.34 | 230.73 |
| `pal_talos/talos_position.xml` | Pass | 2.32 | 0.37 | 232.91 |
| `pal_tiago/scene_motor.xml` | Pass | 1.24 | 0.21 | 194.29 |
| `pal_tiago/scene_position.xml` | Pass | 1.33 | 0.24 | 186.89 |
| `pal_tiago/scene_velocity.xml` | Pass | 1.19 | 0.23 | 194.29 |
| `pal_tiago/tiago.xml` | Pass | 1.30 | 0.29 | 184.42 |
| `pal_tiago/tiago_motor.xml` | Pass | 1.49 | 0.36 | 191.15 |
| `pal_tiago/tiago_position.xml` | Pass | 1.55 | 0.28 | 191.31 |
| `pal_tiago/tiago_velocity.xml` | Pass | 1.89 | 0.30 | 191.18 |
| `pal_tiago_dual/scene_motor.xml` | Pass | 3.54 | 0.36 | 211.81 |
| `pal_tiago_dual/scene_position.xml` | Pass | 3.41 | 0.38 | 211.09 |
| `pal_tiago_dual/scene_velocity.xml` | Pass | 3.26 | 0.36 | 208.64 |
| `pal_tiago_dual/tiago_dual.xml` | Pass | 3.20 | 0.31 | 207.57 |
| `pal_tiago_dual/tiago_dual_motor.xml` | Pass | 3.35 | 0.45 | 209.11 |
| `pal_tiago_dual/tiago_dual_position.xml` | Pass | 3.50 | 0.42 | 209.54 |
| `pal_tiago_dual/tiago_dual_velocity.xml` | Pass | 3.43 | 0.42 | 207.16 |
| `pndbotics_adam_lite/adam_lite.xml` | Pass | 15.57 | 0.96 | 524.67 |
| `pndbotics_adam_lite/scene.xml` | Pass | 14.52 | 0.93 | 515.53 |
| `rainbow_robotics_rby1/rby1a_1.2.xml` | Pass | 5.00 | 0.37 | 268.55 |
| `rainbow_robotics_rby1/rby1a_1.2_no_gripper.xml` | Pass | 4.49 | 0.34 | 236.00 |
| `rainbow_robotics_rby1/rby1m_1.2.xml` | Pass | 9.37 | 0.61 | 310.89 |
| `rainbow_robotics_rby1/rby1m_1.2_no_gripper.xml` | Pass | 8.98 | 0.55 | 297.93 |
| `rainbow_robotics_rby1/rby1m_1.3.xml` | Pass | 28.20 | 1.45 | 770.27 |
| `rainbow_robotics_rby1/scene_rby1a_1.2.xml` | Pass | 4.87 | 0.39 | 264.30 |
| `rainbow_robotics_rby1/scene_rby1a_1.2_no_gripper.xml` | Pass | 3.97 | 0.44 | 235.09 |
| `rainbow_robotics_rby1/scene_rby1m_1.2.xml` | Pass | 8.73 | 0.65 | 308.30 |
| `rainbow_robotics_rby1/scene_rby1m_1.2_no_gripper.xml` | Pass | 8.25 | 0.97 | 305.21 |
| `rainbow_robotics_rby1/scene_rby1m_1.3.xml` | Pass | 27.17 | 1.43 | 797.89 |
| `realsense_d435i/d435i.xml` | Pass | 4.72 | 0.41 | 505.17 |
| `rethink_robotics_sawyer/sawyer.xml` | Pass | 3.13 | 0.30 | 229.47 |
| `rethink_robotics_sawyer/scene.xml` | Pass | 3.66 | 0.29 | 230.21 |
| `robot_soccer_kit/robot_soccer_kit.xml` | Pass | 11.51 | 0.86 | 341.85 |
| `robot_soccer_kit/scene.xml` | Pass | 11.11 | 0.81 | 341.14 |
| `robotiq_2f85/2f85.xml` | Pass | 1.90 | 0.17 | 191.62 |
| `robotiq_2f85/scene.xml` | Pass | 1.74 | 0.16 | 194.66 |
| `robotiq_2f85_v4/2f85.xml` | Pass | 2.78 | 0.28 | 225.54 |
| `robotiq_2f85_v4/mjx_2f85.xml` | Pass | 1.66 | 0.25 | 199.28 |
| `robotiq_2f85_v4/scene.xml` | Pass | 2.76 | 0.26 | 223.50 |
| `robotis_omy_3m/omy_3m.xml` | Pass | 3.67 | 0.43 | 277.91 |
| `robotis_omy_3m/scene.xml` | Pass | 3.38 | 0.45 | 278.75 |
| `robotis_op3/op3.xml` | Pass | 8.13 | 1.10 | 441.56 |
| `robotis_op3/scene.xml` | Pass | 8.18 | 0.94 | 447.18 |
| `robotstudio_so101/scene.xml` | Pass | 3.83 | 0.42 | 257.47 |
| `robotstudio_so101/scene_box.xml` | Pass | 3.74 | 0.45 | 273.40 |
| `robotstudio_so101/so101.xml` | Pass | 3.60 | 0.40 | 263.95 |
| `seeed_rebot_devarm/scene.xml` | Pass | 2.89 | 0.42 | 251.60 |
| `seeed_rebot_devarm/seeed_rebot_devarm.xml` | Pass | 3.07 | 0.41 | 241.02 |
| `shadow_dexee/scene.xml` | Pass | 2.98 | 0.29 | 215.71 |
| `shadow_dexee/shadow_dexee.xml` | Pass | 3.09 | 0.31 | 216.99 |
| `shadow_hand/left_hand.xml` | Pass | 1.16 | 0.15 | 194.69 |
| `shadow_hand/right_hand.xml` | Pass | 1.18 | 0.14 | 194.25 |
| `shadow_hand/scene_left.xml` | Pass | 1.20 | 0.18 | 195.28 |
| `shadow_hand/scene_right.xml` | Pass | 1.14 | 0.15 | 194.91 |
| `sharpa_wave/left_hand.xml` | Pass | 2.16 | 0.26 | 208.04 |
| `sharpa_wave/right_hand.xml` | Pass | 2.16 | 0.27 | 204.29 |
| `sharpa_wave/scene_left.xml` | Pass | 1.95 | 0.27 | 211.30 |
| `sharpa_wave/scene_right.xml` | Pass | 1.97 | 0.25 | 206.83 |
| `skydio_x2/scene.xml` | Pass | 0.14 | 0.07 | 113.11 |
| `skydio_x2/x2.xml` | Pass | 0.15 | 0.06 | 113.33 |
| `stanford_tidybot/base.xml` | Pass | 0.17 | 0.07 | 117.45 |
| `stanford_tidybot/scene.xml` | Pass | 2.49 | 0.29 | 222.98 |
| `stanford_tidybot/scene_base.xml` | Pass | 0.20 | 0.06 | 115.94 |
| `stanford_tidybot/tidybot.xml` | Pass | 2.57 | 0.27 | 223.39 |
| `tetheria_aero_hand_open/left_hand.xml` | Pass | 0.91 | 0.20 | 208.96 |
| `tetheria_aero_hand_open/right_hand.xml` | Pass | 0.92 | 0.19 | 203.00 |
| `tetheria_aero_hand_open/scene_right.xml` | Pass | 0.96 | 0.22 | 209.50 |
| `toddlerbot_2xc/scene.xml` | Pass | 12.22 | 1.47 | 532.36 |
| `toddlerbot_2xc/scene_mjx.xml` | Pass | 12.45 | 1.50 | 538.09 |
| `toddlerbot_2xc/scene_pos.xml` | Pass | 12.88 | 1.40 | 528.40 |
| `toddlerbot_2xc/toddlerbot_2xc.xml` | Pass | 11.90 | 1.53 | 535.14 |
| `toddlerbot_2xc/toddlerbot_2xc_mjx.xml` | Pass | 11.73 | 1.41 | 523.87 |
| `toddlerbot_2xc/toddlerbot_2xc_pos.xml` | Pass | 12.69 | 1.38 | 527.28 |
| `toddlerbot_2xm/scene.xml` | Pass | 12.72 | 1.41 | 532.90 |
| `toddlerbot_2xm/scene_mjx.xml` | Pass | 12.20 | 1.37 | 526.13 |
| `toddlerbot_2xm/scene_pos.xml` | Pass | 13.03 | 1.53 | 529.56 |
| `toddlerbot_2xm/toddlerbot_2xm.xml` | Pass | 13.55 | 1.55 | 527.74 |
| `toddlerbot_2xm/toddlerbot_2xm_mjx.xml` | Pass | 13.37 | 1.58 | 525.70 |
| `toddlerbot_2xm/toddlerbot_2xm_pos.xml` | Pass | 13.23 | 1.45 | 531.27 |
| `trossen_vx300s/scene.xml` | Pass | 0.64 | 0.12 | 163.44 |
| `trossen_vx300s/vx300s.xml` | Pass | 0.60 | 0.12 | 160.10 |
| `trossen_wx250s/scene.xml` | Pass | 0.32 | 0.09 | 133.81 |
| `trossen_wx250s/wx250s.xml` | Pass | 0.39 | 0.13 | 128.45 |
| `trossen_wxai/scene.xml` | Pass | 1.96 | 0.28 | 190.97 |
| `trossen_wxai/wxai_follower.xml` | Pass | 1.07 | 0.19 | 171.55 |
| `trossen_wxai/wxai_follower_biarm.xml` | Pass | 1.94 | 0.25 | 192.39 |
| `trs_so_arm100/scene.xml` | Pass | 1.17 | 0.16 | 175.93 |
| `trs_so_arm100/so_arm100.xml` | Pass | 1.03 | 0.15 | 176.74 |
| `ufactory_lite6/lite6.xml` | Pass | 0.83 | 0.14 | 181.39 |
| `ufactory_lite6/lite6_gripper_narrow.xml` | Pass | 0.88 | 0.17 | 182.23 |
| `ufactory_lite6/lite6_gripper_wide.xml` | Pass | 0.99 | 0.17 | 182.43 |
| `ufactory_lite6/scene.xml` | Pass | 0.84 | 0.15 | 181.89 |
| `ufactory_xarm7/hand.xml` | Pass | 0.66 | 0.11 | 158.51 |
| `ufactory_xarm7/scene.xml` | Pass | 0.88 | 0.15 | 178.62 |
| `ufactory_xarm7/xarm7.xml` | Pass | 0.89 | 0.16 | 178.45 |
| `ufactory_xarm7/xarm7_nohand.xml` | Pass | 0.48 | 0.10 | 143.67 |
| `umi_gripper/scene.xml` | Pass | 0.60 | 0.12 | 164.43 |
| `umi_gripper/umi_gripper.xml` | Pass | 0.67 | 0.12 | 166.91 |
| `unitree_a1/a1.xml` | Pass | 6.21 | 0.32 | 270.78 |
| `unitree_a1/scene.xml` | Pass | 5.85 | 0.33 | 326.34 |
| `unitree_g1/g1.xml` | Pass | 7.18 | 0.54 | 302.95 |
| `unitree_g1/g1_mjlab.xml` | Pass | 4.82 | 0.47 | 264.41 |
| `unitree_g1/g1_mjx.xml` | Pass | 4.29 | 0.49 | 289.75 |
| `unitree_g1/g1_with_hands.xml` | Pass | 10.48 | 0.93 | 375.41 |
| `unitree_g1/scene.xml` | Pass | 5.55 | 0.52 | 309.30 |
| `unitree_g1/scene_mjx.xml` | Pass | 3.86 | 0.47 | 262.21 |
| `unitree_g1/scene_with_hands.xml` | Pass | 10.51 | 0.87 | 382.91 |
| `unitree_go1/go1.xml` | Pass | 4.11 | 0.41 | 273.43 |
| `unitree_go1/scene.xml` | Pass | 3.92 | 0.40 | 273.65 |
| `unitree_go2/go2.xml` | Pass | 7.62 | 0.57 | 323.86 |
| `unitree_go2/go2_mjx.xml` | Pass | 8.32 | 0.50 | 322.44 |
| `unitree_go2/scene.xml` | Pass | 8.58 | 0.51 | 324.36 |
| `unitree_go2/scene_mjx.xml` | Pass | 8.63 | 0.56 | 321.51 |
| `unitree_h1/h1.xml` | Pass | 2.54 | 0.35 | 249.46 |
| `unitree_h1/scene.xml` | Pass | 2.63 | 0.35 | 238.44 |
| `unitree_z1/scene.xml` | Pass | 1.83 | 0.23 | 229.08 |
| `unitree_z1/z1.xml` | Pass | 1.89 | 0.24 | 205.23 |
| `unitree_z1/z1_gripper.xml` | Pass | 2.83 | 0.32 | 248.66 |
| `universal_robots_ur10e/scene.xml` | Pass | 3.44 | 0.26 | 256.18 |
| `universal_robots_ur10e/ur10e.xml` | Pass | 3.61 | 0.25 | 264.05 |
| `universal_robots_ur5e/scene.xml` | Pass | 3.17 | 0.24 | 250.83 |
| `universal_robots_ur5e/ur5e.xml` | Pass | 3.29 | 0.23 | 264.15 |
| `wonik_allegro/left_hand.xml` | Pass | 0.46 | 0.11 | 137.60 |
| `wonik_allegro/right_hand.xml` | Pass | 0.34 | 0.10 | 135.94 |
| `wonik_allegro/scene_left.xml` | Pass | 0.47 | 0.10 | 141.23 |
| `wonik_allegro/scene_right.xml` | Pass | 0.35 | 0.10 | 130.63 |
