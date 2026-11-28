# LEAN formalization of Tydra

D-LEAN. Public API breakage allowed; C++ remains C++17, no Lean runtime.

## Reality in this checkout
No in-repo Lean formalization of Tydra existed. LightUSD's precedent is
**external Lean 4 + Mathlib repos + generated conformance vectors replayed in
C++ + `kLeanReflectionTable`** (`usdspec-conformance` `verif/lean` `UsdSpec`;
`materialx-conformance` `MtlxSpec`). Those repos are not present here; this repo
consumes generated artifacts.

## This repo (initial increment)
- `verif/lean/tydra/` standalone Lean4 package `tydra` (no Mathlib yet),
  `lean-toolchain` `leanprover/lean4:v4.36.0`, `lakefile.toml`, `.lake/` ignored.
- `Tydra/SanitizeTopology.lean`: `namespace Tydra`, `TopologyInput`,
  `SanitizedTopology`, `emptyTopologyInput`, `emptySanitizedTopology`,
  `sanitizeTopologyEmpty`, theorem `sanitizeTopology_empty` (`rfl`,
  `#print axioms` => no axioms). No `sorry`, no `partial`, no `unsafe`.
- `Tydra/CanonicalMesh.lean`: `canonicalIndexCount`, `materialRangeValid`,
  `canonicalIndexCount_zero/quad/tri`, `materialRangeValid_full/oob`
  (no axioms).
- `Tydra/RenderMeshValidate.lean`: `cornerCount`, `offsetsMonotonic`,
  `cornerCount_nil/tri/mixed`, `offsetsMonotonic_ok/bad/single` (no axioms).
- `Tydra/RenderSceneValidate.lean`: `indexInRange`, `rootResolves`,
  `indexInRange_zero_one/one_one/missing`, `rootResolves_zero_one/one_one`
  (no axioms). C++ `ValidateRenderScene` enforces the fuller invariant set.
- `Tydra/HostScene.lean`: `instancedTriangleCount`,
  `instancedTriangleCount_one/zero/two` (no axioms).
- `Tydra/CornerTangents.lean`: `CornerTangentMethod`, `methodCode`,
  `frameFloatCount`, `methodCode_mikk/fast/hybrid`, `frameCount_tri/quad`
  (no axioms).
- `Tydra/Raytracing.lean`: `hitRange`, `acceptDet`,
  `hitRange_inside/at_min/at_max`,
  `acceptDet_front_positive/negative`, `acceptDet_double_negative`
  (allowed axioms only).
- `Tydra/Morph.lean`: `sparseSlot`, `denseElementCount`,
  `sparseSlot_nil/head/miss`, `denseElementCount_zero/two`;
`hitRange_inside/at_min/at_max`, `acceptDet_front_positive/negative`,
`acceptDet_double_negative`; `methodCode_mikk/fast/hybrid`,
`frameCount_tri/quad`; `instancedTriangleCount_one/zero/two`,
`worldPointX_identity/translate`; `indexInRange_zero_one/one_one/missing`,
`rootResolves_zero_one/one_one`; `cornerCount_nil/tri/mixed`,
`offsetsMonotonic_ok/bad/single`; `canonicalIndexCount_zero/quad/tri`,
`materialRangeValid_full/oob`.
- `Tydra/Dedup.lean`: `bucketAccept`, `StrictlyIncreasing`,
  `bucketAccept_zero/full/over`, `strictlyIncreasing_single/pair`;
`sparseSlot_nil/head/miss`, `denseElementCount_zero/two`;
`hitRange_inside/at_min/at_max`, `acceptDet_front_positive/negative`,
`acceptDet_double_negative`; `methodCode_mikk/fast/hybrid`,
`frameCount_tri/quad`; `instancedTriangleCount_one/zero/two`,
`worldPointX_identity/translate`; `indexInRange_zero_one/one_one/missing`,
`rootResolves_zero_one/one_one`; `cornerCount_nil/tri/mixed`,
`offsetsMonotonic_ok/bad/single`; `canonicalIndexCount_zero/quad/tri`,
`materialRangeValid_full/oob`.
- `Tydra/Skinning.lean`: `clampWeight`, `zeroSumFallback`,
  `clamp_negative/positive/zero`, `zeroSumFallback_two/three` (no axioms).
- `Tydra/MaterialBinding.lean`: `subset`, `remapCount`,
  `remapCount_single/span/hole/empty` (only `propext`).
- `Tydra/Transform.lean`: `identity`, `transformPoint`, `determinant3`;
  `transformPoint_identity`, `determinant_identity`,
  `determinant_negative_scale` (only `propext` or no axioms).
- `Tydra/Tangents.lean`: `tangentFallback`, `handednessSign`,
  `tangentFallback_eq`, `handedness_negative/nonnegative` (allowed axioms).
- `Tydra/Normals.lean`: `safeIndex`, `safeIndex_in/oob`,
  `normalFallback`/`normalFallback_eq` (only `propext`,
  `Classical.choice`, `Quot.sound`).
- `Tydra/Primvar.lean`: `parsePrimvarInterpolation`,
  `expectedPrimvarElements`, `parse_constant`, `parse_unknown_is_vertex`,
  `expected_constant`, `expected_faceVarying` (no axioms).
- `Tydra/Triangulate.lean`: `triangulateFan`, `triangulateFan_nil/single/triple`
  (`rfl`, `#print axioms` => no axioms). Mirrors the fan path + corner-map
  contract; full Earcut/orientation proof is LEAN-T3b.
- `src/tydra/canonical-mesh.{hh,cc}`: `BuildCanonicalMesh` unified-index +
  corner-map + material-range view; no RenderScene output change.
- `src/tydra/render-mesh-validate.{hh,cc}`: pure `ValidateRenderMesh` + 23
  mesh issue codes, wired into `ValidateRenderScene`.
- `src/tydra/render-scene-validate.{hh,cc}`: pure
  `ValidateRenderScene` + 22 issue codes; wired only as a verifier.
- `src/tydra/raytracing/host-scene.{hh,cc}`: shared portable
  `BuildHostScene(RenderScene)` + `VerifyHostSceneParity`; viewer
  `rt_scene_build.hh` includes it and exposes `PortableHostScene`.
- `src/tydra/kernel/corner-tangents.{hh,cc}` pure
  `ComputeCornerTangents` (MikkTSpace/FastMikkTSpace/Hybrid + handedness),
  wired from `render-converter-tangents.cc`.
- `src/tydra/kernel/raytracing.{hh,cc}` pure `RayTriangle`, `RayAabb`,
  `BuildBvh`, `RaycastBruteForce`, `RaycastBvh`, `VerifyRayParity`
  (BVH/brute-force differential).
- `src/tydra/kernel/morph.{hh,cc}` pure total `RemapMorphOffsets`, wired
  from `mesh-index.cc`.
- `src/tydra/kernel/dedup.{hh,cc}` pure total `DedupCorners`, wired from
  `mesh-index.cc`.
- `src/tydra/kernel/skinning.{hh,cc}` pure total `NormalizeInfluences`,
  `ReduceInfluences`, wired from `render-converter-mesh.cc` bone reduction.
- `src/tydra/kernel/material-binding.{hh,cc}` pure total
  `RemapMaterialSubsetsToTriangles`, wired from converter bindings and
  `kernel::Triangulate`.
- `src/tydra/kernel/transform.{hh,cc}` pure total `InvertMatrix4`,
  `Determinant3x3`, `TransformPoint`, `TransformDirectionNormalize`,
  `MultiplyMatrix4`, wired from the instance/assembly/raytracing paths.
- `src/tydra/kernel/tangents.{hh,cc}` pure total
  `ComputeVertexTangentsLengyel`, wired from
  `src/tydra/render-converter-tangents.cc`.
- `src/tydra/kernel/normals.{hh,cc}` pure total `ComputeVertexNormals`,
  wired from `src/tydra/render-converter-triangulate.cc`.
- `src/tydra/kernel/primvar.{hh,cc}` pure total `ParsePrimvarInterpolation`,
  `ResolvePrimvarInterpolation`, `ExpectedPrimvarElementCount`,
  `ValidatePrimvarElementCount`, `ExpandIndexedPrimvar`, wired from
  `src/tydra/render-converter-primvars.cc`.
- C++ kernel `src/tydra/kernel/sanitize-topology.{hh,cc}` pure total
  `lightusd::tydra::kernel::SanitizeTopology`, used by
  `src/tydra/render-converter-topology.cc`.
- `src/tydra/kernel/triangulate.{hh,cc}` pure total `Triangulate`
  (`triangulated_indices`, `triangulated_face_vertex_indices`,
  `face_triangle_offsets`, material-subset remap, Earcut/Fan, shorter diagonal,
  holes, left-handed, OOB totality), wired from
  `src/tydra/render-converter-triangulate.cc`.
- `tests/tydra/kernel/test_sanitize_topology.cc` (`core_kernel_sanitize_topology`),
  `test_triangulate.cc` (`core_kernel_triangulate`), `test_primvar.cc`
  (`core_kernel_primvar`), `test_normals.cc` (`core_kernel_normals`),
  `test_tangents.cc` (`core_kernel_tangents`),
  `test_transform.cc` (`core_kernel_transform`),
  `test_material_binding.cc` (`core_kernel_material_binding`),
  `test_skinning.cc` (`core_kernel_skinning`),
  `test_dedup.cc` (`core_kernel_dedup`), `test_morph.cc`
  (`core_kernel_morph`).
- `tests/tydra/generated/lean/` reserved for `lake exe tydra-gen` vectors.

## What is proved vs assumed
Proved (Lean): `sanitizeTopology_empty`; `triangulateFan_nil/single/triple`;
`parse_constant`, `parse_unknown_is_vertex`, `expected_constant`,
`expected_faceVarying`; `safeIndex_in/oob`, `normalFallback_eq`;
`tangentFallback_eq`, `handedness_negative/nonnegative`;
`transformPoint_identity`, `determinant_identity/negative_scale`;
`remapCount_single/span/hole/empty`;
`clamp_negative/positive/zero`, `zeroSumFallback_two/three`;
`bucketAccept_zero/full/over`, `strictlyIncreasing_single/pair`;
`sparseSlot_nil/head/miss`, `denseElementCount_zero/two`;
`hitRange_inside/at_min/at_max`, `acceptDet_front_positive/negative`,
`acceptDet_double_negative`; `methodCode_mikk/fast/hybrid`,
`frameCount_tri/quad`; `instancedTriangleCount_one/zero/two`,
`worldPointX_identity/translate`; `indexInRange_zero_one/one_one/missing`,
`rootResolves_zero_one/one_one`; `cornerCount_nil/tri/mixed`,
`offsetsMonotonic_ok/bad/single`; `canonicalIndexCount_zero/quad/tri`,
`materialRangeValid_full/oob`. Totality/no-UB of C++ `SanitizeTopology`
is by construction + C++ tests, not yet a Lean proof. **LEAN-T1** full proof,
**LEAN-T3** full triangulation+corner-map/Earcut proof,
**LEAN-T2** full primvar expansion preservation proof,
**LEAN-T4** full area-weighted-normal proof,
**LEAN-T5** full Lengyel + MikkTSpace tangent proof,
**LEAN-T10** full transform monoid/inverse/winding proof,
**LEAN-T8** full material-binding/subset-partition proof,
**LEAN-T7** full skinning/normalization/top-N proof,
**LEAN-T6** full dedup/remap-preservation proof,
**LEAN-T7b** full morph dense/sparse/inbetween remap proof,
**LEAN-T12/T13** full ray/BVH parity proof,
**LEAN-T5b** full corner-expanded MikkTSpace tangent proof,
**LEAN-T13** real-scene HostScene/BVH parity,
**LEAN-T-RenderScene** full scene-graph consistency proof,
**LEAN-T-RenderMesh** full mesh invariant proof,
**LEAN-T-CanonicalMesh** canonical-index/material-range proof,
**LEAN-T2/T3/...** (primvar, triangulate+corner-map, dedup, normals/tangents,
skinning/morph, transforms, material binding, `RealtimePbrMaterial`,
raytracing parity, subdivision contract, analytic->mesh, totality) are planned
(P4-1..P4-13 in `doc/tydra-refactor`, revised PR breakdown). `UsdSpec`,
`MtlxSpec`, `src/tsd`, LightRT are assumed inputs. `kLeanReflectionTable`
extension `Tydra.*` + `check-lean-reflection` is P4-0/P4-14.

## Verify
```sh
cd verif/lean/tydra && ~/.elan/bin/lake build
scripts/xctest.sh ctest --test-dir build_ninja -R core_kernel_sanitize_topology --output-on-failure
```
`#print axioms` gate: only `propext`/`Classical.choice`/`Quot.sound`; no `sorry`.

## Generated vectors + reflection (P4-12 / P4-0)
- `GenVectors.lean` + `tydra-gen` (`lake exe tydra-gen`) emit
  `tests/tydra/generated/lean/tydra-vectors.inc` (JSON embedded in a C++
  raw string) for primvar parse/expected counts, `TriangulateFan`, transform
  point/determinant, material-subset remap, skin normalize/reduce, dedup, morph dense/sparse, ray/triangle, corner tangent, and normal
  fallback.
- `tests/tydra/test_tydra_lean_vectors.cc` (`core_tydra_lean_vectors`) replays
  every vector against the C++ kernel: sanitize, normals, Lengyel tangents,
  BVH parity (incl. HostScene) and all earlier kinds.
- `src/tydra/lean-reflection.hh` (`core_tydra_lean_reflection`) maps Tydra
  kernel symbols to Lean declarations and invariants (`Tydra.*`).
- Regeneration is reproducible (byte-identical `tydra-gen` output).
