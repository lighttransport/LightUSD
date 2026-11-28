# Tydra refactor behavior-change ledger

Phase 0 P0-2. Public API breakage is allowed for this refactor, but **no silent
output change**. Every intentional change to `RenderScene`, `RenderMesh`, or
raytracing output must be recorded here with: phase/PR, what changed, why,
migration, and test evidence. Canonical dumps (`DumpRenderScene`) are compared
old-vs-new; `tests/tydra/diff_harness.*` reports line differences.

## Schema
- kind, id, phase, modules, before, after, reason, migration, tests.

## Entries
- **P0-1 canonical dump added** (`render-scene-dump.*`): no `RenderScene` change;
  new `DumpRenderScene`, schema `kRenderSceneDumpSchemaVersion=1`. No output change.
- **P2-3 `kernel::Triangulate` wired** (`kernel/triangulate.*`,
  `render-converter-triangulate.cc`): `TriangulateMesh` now delegates the
  topology math to the pure kernel while preserving chunked storage, budgets,
  and warnings. Intentional hardening: the all-triangle fast path now rejects
  OOB corners (previously copied them) and counts-overrun input becomes a total
  partial result instead of `false`; `ConvertMesh` already sanitizes, so normal
  conversion output is unchanged. `material_subsets` are remapped to triangle
  space by the kernel; `AssignMeshMaterialBinding` clears/recomputes them.
  Evidence: `core_kernel_triangulate`, `core_test_tydra`, `core_mesh_index`,
  `core_usd_export`, `core_obj_export`, `core_gltf_export`.
- **P2-2 `kernel::primvar` wired** (`kernel/primvar.*`,
  `render-converter-primvars.cc`): interpolation token parsing, unauthored
  domain inference, expected element counts, and indexed-direct expansion now
  use the pure kernel. No intentional output change: authored interpolation
  still wins, unauthored no-token matching keeps the historical Vertex default,
  and the indexed expansion is byte-for-byte the same when valid. Evidence:
  `core_kernel_primvar`, `core_test_tydra`, golden `cube.json` unchanged.
- **P2-4 `kernel::normals` wired** (`kernel/normals.*`,
  `render-converter-triangulate.cc`): area-weighted accumulation, OOB triangle
  skip, normalization, and zero-length `(0,1,0)` fallback now live in the pure
  kernel. Behavior preserved (same float math/order). Evidence:
  `core_kernel_normals`, `core_test_tydra`, golden `cube.json` unchanged.
- **P2-5 `kernel::tangents` wired (Lengyel path)** (`kernel/tangents.*`,
  `render-converter-tangents.cc`): per-vertex Lengyel sdir/tdir accumulation,
  Gram-Schmidt, fallback, and handedness now live in the pure kernel. The
  MikkTSpace/FastMikkTSpace/Hybrid corner-expanded paths remain in the
  converter pending their own kernel slice. Same float math/order. Evidence:
  `core_kernel_tangents`, `core_test_tydra`, golden `cube.json` unchanged.
- **P2-10 `kernel::transform` wired** (`kernel/transform.*`,
  `render-converter-instance-meshes.cc`, `render-converter-assembly.cc`,
  `raytracing/raytracing-scene-build.cc`): 4x4 inverse, determinant,
  point/direction transform, and row-vector matrix multiply now live in the
  pure kernel. Same math/order; `w2o` singular transforms report
  `invertible=false` with identity. Evidence: `core_kernel_transform`,
  `core_test_tydra`, `core_raytracing_scene`, golden `cube.json` unchanged.
- **P4-12 Lean-generated vectors + reflection** (`verif/lean/tydra/GenVectors.lean`,
  `tests/tydra/generated/lean/tydra-vectors.inc`,
  `tests/tydra/test_tydra_lean_vectors.cc`, `src/tydra/lean-reflection.hh`):
  no runtime/output change. Adds a Lean→C++ differential gate and the Tydra
  `Tydra.*` reflection table. Evidence: `core_tydra_lean_vectors`,
  `core_tydra_lean_reflection`, byte-identical regeneration.
- **P2-9 `kernel::material-binding` wired** (`kernel/material-binding.*`,
  `render-converter-bindings.cc`, `kernel/triangulate.cc`): GeomSubset
  face-range -> triangle-range remap and hole/degenerate dropping now use one
  pure prefix-sum routine. Same ordering/range math; total on short/decreasing
  offsets. Evidence: `core_kernel_material_binding`, `core_tydra_lean_vectors`,
  `core_test_tydra`, golden `cube.json` unchanged.
- **P2-8 `kernel::skinning` wired** (`kernel/skinning.*`,
  `render-converter-mesh.cc`): `enable_bone_reduction` top-N stable sort and
  per-point normalization now use `ReduceInfluences`; zero/non-finite sums
  fall back to first=1, rest=0. Existing authored order, clamping and weight
  math preserved. `NormalizeInfluences` is available for eval paths.
  Evidence: `core_kernel_skinning`, `core_tydra_lean_vectors`,
  `core_test_tydra`, golden `cube.json` unchanged.
- **P2-6 `kernel::dedup` wired** (`kernel/dedup.*`, `mesh-index.cc`): the
  point-bucket / first-seen welding loop now uses `DedupCorners` with a
  caller-provided channel equality callback. Output order, epsilon, bucket cap,
  material/skin/morph remaps and budget checks unchanged; `dedup=false` still
  yields identity indices. Evidence: `core_kernel_dedup`, `core_mesh_index`,
  `core_tydra_lean_vectors`, `core_test_tydra`, golden `cube.json` unchanged.
- **P2-8b `kernel::morph` wired** (`kernel/morph.*`, `mesh-index.cc`): blend
  shape dense/sparse offset remap, sparse pointIndices, normal offsets and
  inbetween arrays now use `RemapMorphOffsets`. Output vertex order, sparse
  emission, validity checks and chunk storage unchanged. Evidence:
  `core_kernel_morph`, `core_mesh_index`, `core_tydra_lean_vectors`,
  `core_test_tydra`, golden `cube.json` unchanged.
- **P3-5 `kernel::raytracing` BVH/ray parity** (`kernel/raytracing.*`,
  `test_raytracing.cc`): pure Möller–Trumbore ray/triangle, AABB slab test,
  median-split BVH, brute-force and BVH traversal, and `VerifyRayParity`.
  No production converter output change; adds a verification gate for the
  raytracing projection. Evidence: `core_kernel_raytracing`,
  `core_tydra_lean_vectors`, golden `cube.json` unchanged.
- **P2-5b `kernel::corner-tangents` wired** (`kernel/corner-tangents.*`,
  `render-converter-tangents.cc`): the corner-expanded MikkTSpace,
  FastMikkTSpace and Hybrid paths now live behind `ComputeCornerTangents`,
  including output-size validation, cross(n,t)·binormal handedness and
  `tangents4` production. Converter keeps its memory preflight and vertex/face-
  varying packing. Same algorithm calls/float math. Evidence:
  `core_kernel_corner_tangents`, `core_tydra_lean_vectors`, `core_test_tydra`,
  golden `cube.json` unchanged.
- **P3-2 shared Tydra HostScene core** (`raytracing/host-scene.*`): portable
  `RenderScene -> world-space triangles + instances + kernel::Bvh` builder and
  `VerifyHostSceneParity`; `examples/lusdview/rt_scene_build.hh` now includes
  the shared header and exposes `PortableHostScene`. The viewer keeps its
  GPU/refit fields. Evidence: `core_host_scene_parity` (real cube.usda,
  12 triangles, 289 rays, zero BVH/brute mismatches).
- **P3-2b production DrawScene bridge** (`rt_scene_build.{hh,cc}`,
  `lusdview_lightrt_bridge_test.cc`): `BuildPortableHostSceneFromDrawScene`
  converts the production `DrawScene` (world-baked vertices, submesh material
  ids) into the shared Tydra `HostScene` + `kernel::Bvh`, and the existing
  viewer bridge test asserts BVH-vs-brute parity through that path.
  Evidence: `lusdview_lightrt_bridge_test` passed (build_lusdview).
- **P4-12b broader generated vectors** (`GenVectors.lean`,
  `test_tydra_lean_vectors.cc`, `lean-reflection.hh`): added sanitize-topology,
  normals, Lengyel tangents, BVH parity and HostScene parity vectors; replay
  covers each against its C++ kernel. Reflection now includes `BuildBvh` and
  `RaycastBvh`. No runtime/output change. Evidence:
  `core_tydra_lean_vectors`, `core_tydra_lean_reflection`, byte-identical
  regeneration, golden `cube.json` unchanged.
- **P3-2c fixture-driven production parity** (`lightrt_bridge_test.cc`,
  `HostScene.lean`): multi-mesh `DrawScene`, non-identity column-major world
  translation, `BuildPortableHostSceneFromDrawScene`, two rays, zero
  BVH/brute mismatches, translated mesh reachable through `RaycastBvh`.
  Reflection now maps the bridge to `Tydra.worldPointX_translate`. Evidence:
  `lusdview_lightrt_bridge_test` passed.
- **P5-RenderScene validation** (`render-scene-validate.*`): pure
  `ValidateRenderScene` over roots, node type↔data, parent/child links,
  instancing/prototype refs, path maps, material/skin/blend-shape indices,
  point-instancer/draw refs, textures/images, animation targets and skeleton
  joints. Test asserts clean `cube.usda` conversion and 11 corruption classes.
  Evidence: `core_render_scene_validate`, `core_tydra_lean_vectors`,
  `core_tydra_lean_reflection`, lusdview bridge.
- **P5-RenderMesh validation** (`render-mesh-validate.*`): pure
  `ValidateRenderMesh` over face/corner counts, index ranges, triangulated
  arrays + corner map, face_triangle offsets, material-subset ranges/overlap,
  skin sizes/finiteness, blend-shape dense/sparse/inbetweens, subdivision
  ancestry, bbox, sanitize remap and attribute array sizes. Wired into
  `ValidateRenderScene` as `MeshInvariant`. Test covers 13 corruption classes.
  Evidence: `core_render_mesh_validate`, `core_render_scene_validate`.
- **P5-1/P5-2 validation bindings** (`lightusd-render-c.{h,cc}`,
  `py-render.c`, `tests/c-api/test_lightusd_render_validate.c`,
  `python/tests/test_tydra.py`): C exposes
  `lightusd_render_scene_validate` / `lightusd_render_mesh_validate`;
  Python adds `RenderScene.validate()` / `RenderMesh.validate()`.
  C11 test covers valid/clean + invalid id/null args. Python C syntax check
  passed; runtime pytest was blocked by the environment's missing pip/venv
  bootstrap.
- **Legacy RaytracingScene removed**: deleted
  `src/legacy/tydra/raytracing-data.{hh,cc}`,
  `raytracing-scene-converter.{hh,cc}`, `RAYTRACING_DATA_DESIGN.md`, and their
  `src/legacy/legacy.cmake` entries. No source references remain.
- **P5 corpus validation** (`test_render_scene_corpus.cc`): 14 real fixtures
  (cube, native instancing, skeletons, skel animation, blend shapes,
  inbetween/UE skinned blend shapes, point instancers, points/Gaussian points,
  curves/instanced curves, primvar interpolation) convert and pass both
  `ValidateRenderScene` and per-mesh `ValidateRenderMesh` (33 meshes).
  False-positive fix: `Xform` nodes may carry `data_id` for particle
  fields/volumes. Evidence: `core_render_scene_corpus`.
- **P5 corpus extension: volumes/particles/lights/cameras**
  (`test_render_scene_corpus.cc`, `render-scene-validate.*`): added
  `render_vol_placeholder`, `gsplat-schema-sh-degrees`,
  `usdlux_advanced_features`, `dome-light-1`, `lusdrender-backplate-001`,
  `lusdview-raster-shadow`. Corpus now asserts non-empty volumes/particle
  fields/lights/cameras and validates 20 scenes / 39 meshes. Verifier gained
  particle-field array-size, light-finite, camera clipping/optics and volume
  extent checks. Evidence: `core_render_scene_corpus`,
  `core_render_scene_validate`.
- **P5 generated-VDB converter/sampling case**
  (`test_tydra.cc::TestGeneratedVolumeConvertAndSample`): builds a temp
  sphere level-set `.vdb`, authors `Volume` + `OpenVDBAsset`, converts through
  `RenderSceneConverter`, asserts field binding/name/level-set, extent,
  `ValidateRenderScene`, and samples the decoded field inside/outside
  (`<0` / `>0`). Evidence: `core_test_tydra` (all Tydra tests passed).
- **RenderMesh redesign start: canonical mesh view**
  (`canonical-mesh.{hh,cc}`): new pure `BuildCanonicalMesh` returns a welded,
  triangle-only mesh (unified index buffer), explicit per-triangle-corner
  authored-corner map, and triangle-space material ranges, without changing
  `RenderScene`/existing `RenderMesh` output. `BuildVertexIndices` gained an
  optional unique-source-corner output. Validated over the 20-fixture/39-mesh
  corpus. Evidence: `core_canonical_mesh`, `core_render_scene_corpus`.
- **RenderScene canonicalization migration** (`BuildCanonicalRenderScene`,
  `raytracing-scene-build.cc`): scene-level canonical views for every mesh;
  `BuildRaytracingScene` now consumes the canonical welded triangle/index
  stream + triangle-space material ranges. Source `RenderScene` and golden
  output are unchanged. Corpus validates all 39 meshes; raytracing/HostScene
  parity tests still pass. Evidence: `core_canonical_mesh`,
  `core_render_scene_corpus`, `core_raytracing_scene`,
  `core_host_scene_parity`.
- **HostScene production internals wired to shared canonical/BVH path**
  (`rt_scene_build.hh/.cc`, `lightrt_bridge_test.cc`): `lusdview::HostScene`
  now carries `PortableHostScene canonical`, built by `BuildHostScene` via
  `BuildPortableHostSceneFromDrawScene`; the production bridge test asserts
  canonical triangle count matches `triCount` and BVH nodes exist. `lusdrender`
  rebuilds against the same path. Evidence: `lusdview_lightrt_bridge_test`
  passed, `lusdrender` linked.
- **Attribute-aware canonical HostScene prototypes** (`host-scene.hh/.cc`,
  `rt_scene_build.cc`, `lightrt_bridge_test.cc`): `HostPrototypeMesh` carries
  positions/normals/UVs/colors/tangents/material/face + per-prototype BVH.
  `tydra::BuildHostScene(RenderScene)` fills it from canonical meshes;
  `BuildPortableHostSceneFromDrawScene` fills the production DrawScene path.
  Bridge test asserts canonical prototype SoA is byte-identical to legacy
  `host.tris/nrms/uv/mat` on the fixture. Evidence:
  `lusdview_lightrt_bridge_test`, `core_host_scene_parity`.
- **Per-prototype canonical BVH parity** (`host-scene.*`,
  `test_host_scene_parity.cc`): `VerifyHostPrototypeParity` compares
  brute-force vs each `HostPrototypeMesh::bvh`; real `cube.usda` prototypes
  pass. This is the data path the CPU/GPU cutover consumes. The CPU tracer
  itself still intersects through the legacy LightRT TLAS/BLAS; switching its
  hit resolution requires an explicit prototype-triangle -> legacy `src`
  mapping. Evidence: `core_host_scene_parity`,
  `lusdview_lightrt_bridge_test`.
- **CPU tracer cutover to canonical prototype BVH**
  (`host-scene.hh`, `rt_scene_build.cc`, `cpu/cpu_raytracer.cc`,
  `lightrt_bridge_test.cc`): HostPrototypeMesh gained `triangles` +
  `legacy_tri_offset`; production prototypes are sliced from the legacy SoA and
  get exact 1:1 triangle mapping. `CpuRayTracer::Intersect` now raycasts the
  canonical prototype BVH with legacy instance transforms and maps hits back to
  legacy `src`; legacy TLAS remains as fallback. Fixture test asserts hit
  `t=1`, `inst=0`, `src=0`. Evidence: `lusdview_lightrt_bridge_test`.
- **Canonical -> rt_bvh::Node GPU adapter** (`rt_scene_build.{hh,cc}`,
  `lightrt_bridge_test.cc`): `BuildPrototypeRtBvh` maps
  `HostPrototypeMesh`/`kernel::Bvh` nodes into legacy `Node` BLAS, reorders
  triangles to canonical leaf order, and rebases leaves by `first_tri`.
  Bridge test builds it for the fixture. CPU tracer already consumes the
  canonical BVH; GPU/Vulkan/CUDA/HIP switch to this adapter is still pending
  refit migration. Evidence: `lusdview_lightrt_bridge_test`.
- **Vulkan compute-BVH canonical switch** (`rt_scene_build.*`,
  `vk/vk_renderer.cc`, `lightrt_bridge_test.cc`): `CanonicalizeHostSoA`
  rewrites each prototype's triangles/normals/UVs/colors/materials/faces/
  geomprops into adapter leaf order, rebuilds BLAS roots + TLAS from the
  canonical per-prototype BVH, and `rebuildSwBvh` now calls it before SSBO
  upload. Bridge test verifies the conversion preserves tri count and creates
  BLAS/TLAS. Refit still operates on the pre-canonical leaf order and is not
  migrated yet. Evidence: `lusdview_lightrt_bridge_test`, `lusdview` build.
- **Refit-safe canonical leaf order + Vulkan switch**
  (`rt_scene_build.*`, `vk/vk_renderer.cc`, `lightrt_bridge_test.cc`):
  `HostScene::canonical_leaf_order` records the adapter permutation;
  `RefitHostScene` writes canonical-order slots by composing the original
  refit map with that permutation and then refreshes canonical prototype
  positions/BVHs. `rebuildSwBvh` canonicalizes before SSBO upload. Bridge test
  builds with refit, canonicalizes, refits, and asserts canonical prototype
  positions equal the uploaded triangle SoA. Evidence:
  `lusdview_lightrt_bridge_test`, `lusdview`/`lusdrender` builds.
- **Canonical leaf-order/refit vectors**: Lean `composeLeafOrder` +
  `composeLeafOrder_example/empty`; `tydra-gen` emits `canonical_leaf_order`;
  C++ replay checks the same composition; reflection maps `RefitHostScene`.
  Python runtime remains environment-blocked; see
  `doc/tydra-refactor/python-runtime-blocker.md`.
- **Python runtime validation check**:
  `python/tests/test_c_api_validation_ctypes.py` loads `liblightusd_c.so`
  with ctypes and runs scene+mesh validation on a generated cube; registered
  as CTest `core_test_render_validate_python_ctypes`. This executes Python
  without pip/venv. Evidence: 354/354 full ctest.
- **CPython extension runtime smoke**: `scripts/test-python-ext-smoke.sh`
  builds `_core` from `src/python/py-*.c` + `liblightusd_c.so`, imports it,
  converts a cube and validates scene/mesh. CTest `core_python_ext_smoke`.
  Full ctest: 355/355.
- **General affine inverse theorem**: `Tydra/TransformAffine.lean` defines the
  integer 2D affine adjugate and proves `affineAdjZ_apply`
  (`adj(M)∘M` rescales by `det M`) plus the unit-determinant corollary
  `affineAdjZ_inverse_of_det_one`. Vector `affine_inverse` replays
  `InvertMatrix4` + `MultiplyMatrix4` + `TransformPoint` in
  `test_tydra_lean_vectors.cc`; reflection gate now 39.
- **Value-level top-N skinning reduction**: `Tydra/SkinWeights.lean` adds
  `reducePrefix` with `reducePrefix_get?` (kept influence k equals ranked
  influence k) and `reducePrefix_normalized_sum` (normalized prefix sums to 1
  when its total is nonzero). Vector `skin_topn_values` checks
  `ReduceInfluences([5,6,7],[1,3,2],target=2)` yields indices `[6,7]`,
  weights `[0.6,0.4]`, summing to 1. Reflection gate now 41.
- **Value-level interpolation**: `Tydra/Interpolation.lean` proves `lerpScaled_zero`,
  `lerpScaled_den`, `lerpScaled_half` and the three vertex identities of `bary2`.
  New pure kernel `kernel::LerpScalar` (`src/tydra/kernel/interpolate.hh`) backs the
  MaterialX `ND_mix` blend (no behavioral change) and is replayed by vectors
  `interp_lerp` / `interp_bary2`.
- **Closest-hit primitive identity**: `Tydra/BvhSpatial.lean` adds `choose`
  (strict `<`, earliest minimum wins) with `choose_mem`, `choose_min`, and
  `choose_prim_eq_of_perm`: when the minimum-t candidate is unique, any
  traversal order selects the same primitive. Vector `bvh_prim_unique` checks
  brute force / BVH primitive equality, minimality, and uniqueness.
  Reflection gate now 46.
- **Value-level skinning blend identity**: `Tydra/SkinWeights.lean` proves
  `weightedSum_const`: if the normalized weights sum to 1, blending identical
  joint contributions returns that contribution unchanged. Vector
  `skin_blend_identity` replays it through `NormalizeInfluences` with
  contribution `(2,-3,4)`; `tests/tydra/kernel/test_skinning.cc` also asserts
  the 3-axis blend identity. Reflection gate now 47.
- **Non-unique closest-hit tie-break**: `Tydra/BvhSpatial.lean` adds
  `choose_head_min` (a minimal head is kept on ties) and `choose_tie_pair`
  (two equidistant candidates select the earlier one), matching the kernel's
  left-to-right strict-`<` scan. Vector `bvh_tie_first` replays two triangles
  that both hit at the same `t`: brute force and BVH both return triangle 0,
  and the minimum is verified non-unique. Reflection gate now 49.
- **Traversal-order tie semantics**: `Tydra/BvhSpatial.lean` proves
  `choose_t_eq_of_perm` (selected hit `t` is invariant under any order
  permutation), `choose_perm_mem` (a permuted traversal still selects an
  original minimum candidate), and `choose_flip_prim` (swapping two equidistant
  candidates swaps the primitive). Vector `bvh_tie_permuted` uses 6 triangles so
  the BVH reorders; it asserts brute force picks flat-leftmost `0`, BVH picks a
  member of `{0,5}`, both report `t=7`/same material, and `VerifyRayParity`
  passes. Reflection gate now 52.
- **Full Python extension pytest unblocked**: a uv-managed Python 3.12 has a
  working pip, so `scripts/run-python-pytest.sh` installs pytest with
  `pip --target`, builds `lightusd/_core` against `liblightusd_c.so`, and runs
  the real suite: **544 passed, 37 skipped** (skips are GPU/toolchain/assets
  gated). This replaces the old "pytest blocked" status.
- **Linear-blend skinning affine invariant**: `Tydra/SkinWeights.lean` proves
  `blendZ_identity` and `blendZ_same_affine`: with unit-sum weights, identical
  joint transforms leave the transformed vertex unchanged. Vector
  `skin_lbs_affine` replays it through `NormalizeInfluences` + a 4x4
  `TransformPoint`. Reflection gate now 53.
- **Dual-quaternion invariants**: new `Tydra/DualQuat.lean` proves
  `quat_sign_align` (pivot sign alignment makes `dot(q,pivot)` positive),
  `quat_dot_neg_both`, `quat_unit_of_exact_scale` (exact-norm scaling preserves
  unit norm), and `blendQuatZ_const` / `blendQuatZ_unit` (weighted identical
  unit rotations stay unit and unchanged). New pure kernel
  `src/tydra/kernel/quaternion.hh` (`QuatDot4`, `QuatNeedsSignFlip`,
  `QuatNormalize`) is used by the DQS path in `render-extract.cc`.
  Vectors `dqs_sign_align`, `dqs_unit_normalize`, `dqs_weighted_unit` replay it;
  reflection gate now 56.
- **Quaternion rotation sign invariance**: `Tydra/DualQuat.lean` defines the
  Hamilton product `mulZ`, `conjZ`, `rotateZ` and proves `mulZ_neg_left`,
  `mulZ_neg_right`, `mulZ_neg_neg`, `conjZ_neg`, and **`rotateZ_neg`**
  (`rotateZ (-q) p = rotateZ q p`). New kernel `QuatMul` / `QuatRotate` in
  `kernel/quaternion.hh`; DQS `DqRotate` now delegates to `QuatRotate`. Vector
  `dqs_rotate_neg` rotates `(1,2,3)` by `q` and `-q` and asserts identical
  output. Reflection gate now 57.
- **Corpus converter parity**: `tests/tydra/test_render_scene_corpus.cc` now checks,
  for all 20 fixtures:
  - every canonical triangle corner resolves through `corner_map` to the
    authored `face_vertex_indices` point and matches its position exactly;
  - `BuildHostScene` emits one prototype per canonical mesh;
  - each `HostPrototypeMesh` is an exact slice of canonical triangles
    (positions, `material`, `face`, and `kernel::Triangle` vertices).
  This turns the previous "shape-only" corpus validation into value-level
  canonical/HostScene/legacy parity. Full ctest: 355/355.
- **DQS dual-part translation blending**: `Tydra/DualQuat.lean` adds
  `quatZ_ext`, `mulZ_scale_left/right`, `scaleZ_scale`,
  `duquatTranslationZ` (`2 * dual * conj(real)`), and proves
  `duquatTranslationZ_scale` (linearity in the dual part) plus
  `duquatTranslationZ_blend` (unit-total weights preserve the extracted
  translation of identical dual quaternions). New kernel
  `QuatConj` / `DualQuatTranslation` in `kernel/quaternion.hh`; the DQS
  translation in `render-extract.cc` now uses it. Vector
  `dqs_translation_blend` replays normalized blending of identical duals.
  Reflection gate now 59.
- **World-space instance parity**: `tests/tydra/test_render_scene_corpus.cc`
  now compares `BuildHostScene` against the legacy `BuildRaytracingScene`
  projection for all 20 fixtures:
  - instance table fields (mesh id, material, o2w components, visible, invertible);
  - every visible instanced triangle (count, `o2w`-transformed v0/v1/v2, and
    per-triangle material resolution) against `HostScene::triangles`;
  - `HostScene::triangle_count` consistency.
  Full ctest: 355/355.
- **HostPrototypeMesh attribute parity**: the 20-fixture corpus test now checks
  per-corner normals, UV0, RGBA colors (3/4-component and default-alpha rules)
  and tangents in `HostPrototypeMesh` against the canonical per-vertex buffers,
  including the zero/one fallbacks used when an attribute is absent. Full
  ctest: 355/355; pytest 544 passed / 37 skipped.
- **Corpus BVH parity gate**: the 20-fixture corpus test now generates
  deterministic ray batches from each world-space triangle bbox and each
  prototype-local bbox, then requires `VerifyHostSceneParity` and
  `VerifyHostPrototypeParity` to report zero mismatches. A generated
  `bvh_ray_batch` vector also replays a two-ray miss/hit batch through
  `BuildBvh` + `RaycastBruteForce` / `RaycastBvh` in
  `test_tydra_lean_vectors.cc`. Full ctest: 355/355; pytest 544 passed /
  37 skipped.
- **rt_bvh adapter corpus parity**: `examples/lusdview/tests/lightrt_bridge_test.cc`
  now loads all 20 fixtures, converts to `tydra::HostScene`, and for every
  non-empty prototype checks `BuildPrototypeRtBvh`:
  - node count and every AABB;
  - leaf `(count, left=start)` and interior `(left,right)` indices;
  - root==0, leaf order equals `proto.bvh.order`, and reordered triangles match;
  - reconstructed adapter BVH vs brute force over generated bbox rays
    (hit/miss, `t`, material).
  `LIGHTUSD_TEST_USDA_DIR` is passed to the test target. Build_lusdview
  bridge test: passed; full ctest: 355/355; pytest: 544 passed / 37 skipped.
- **Canonical BVH leaf-order/partition semantics**: `Tydra/CanonicalMesh.lean`
  adds `RangeBvh` / `RangeCovers` / `rangeLeafIndices` and proves
  `rangeLeafIndices_eq_range'`: flattened leaf `(start,count)` ranges equal
  `List.range' s c` (no gaps/overlaps), plus `leafOrder_nodup`,
  `leafOrder_lt`, `leafOrder_length` for the leaf-order permutation. Vector
  `bvh_leaf_partition` builds an 8-triangle BVH in C++ and checks the order is
  a duplicate-free permutation and the leaf ranges partition `[0,n)`.
  Reflection gate now 61.
- **rt_bvh first_tri offset partition**: `Tydra/CanonicalMesh.lean` adds
  `rangeLeafIndicesShift`, `range'_map_add`, `flatMap_shift`,
  `rangeLeafIndicesShift_eq` and `rangeLeafIndicesShift_eq_range'`: rebasing
  every leaf by `first_tri` partitions `[s+first_tri, s+first_tri+c)`. Vector
  `bvh_leaf_shift` replays an 8-triangle BVH with `first_tri=7` and checks the
  shifted ranges start at 7 and sum to `7+n`. Reflection gate now 63.
- Full ctest is 354/355 while unrelated external Lean builds hold memory:
  `tool-view-control-headless` fails its `reserve_mib=4096` guard with
  ~3.5 GiB available. Excluding it, 354/354 pass; pytest 544 passed /
  37 skipped.
- **DQS component-blend linearity**: `Tydra/DualQuat.lean` adds
  `sum_map_mul_assoc` and `blendQuatZ_scale`: componentwise blending commutes
  with uniform quaternion scaling. Vector `dqs_component_blend` replays it
  through normalized `[1,3,2]` weights and scale 2. Reflection gate now 64.
- **Material/primvar parity**: the 20-fixture corpus test compares canonical
  material ranges against a fresh legacy triangulation (start/count/material/
  name) and vertex-interpolated primvar values at every canonical corner via
  `corner_map` -> authored point. Full ctest is now **355/355** (headless test
  passed once memory pressure eased); pytest 544 passed / 37 skipped.
- **Canonicalized HostScene parity**: the lusdview bridge test now builds a
  multi-mesh `DrawScene` (2 world-transformed prototypes), calls
  `BuildHostScene` + `CanonicalizeHostSoA`, and checks:
  - `canonical_permutation[p] == BuildPrototypeRtBvh` leaf order;
  - every BLAS node bound/count/leaf index, with internal children rebased by
    the global node offset;
  - canonicalized `tris` equal the adapter-ordered triangles;
  - `VerifyHostPrototypeParity` over generated rays reports zero mismatches.
  Full ctest: 355/355; pytest 544 passed / 37 skipped.
- **20-fixture CanonicalizeHostSoA parity**: `lightrt_bridge_test` now builds a
  `lusdview::HostScene` shim from every fixture's portable `HostScene`
  prototypes (identity instances), then runs the real `CanonicalizeHostSoA`
  and checks per prototype:
  - `canonical_leaf_order` equals `BuildPrototypeRtBvh` order;
  - BLAS bounds/leaf counts/leaf starts and node-offset-rebased children;
  - `tris` equals adapter-ordered triangles;
  - `VerifyHostPrototypeParity` over generated rays is clean.
  This exercises real fixture geometry through the viewer canonicalization
  function without linking the full USD→DrawScene loader.
  Full ctest: 355/355; pytest 544 passed / 37 skipped.
- **Distinct-unit DQS blend**: `Tydra/DualQuat.lean` adds `weightedQuat3`,
  basis quaternions `qW/qX/qY`, their unit proofs, and
  `distinctUnitBlend_unit`: blending the three **distinct** unit rotations with
  weights `(1,2,2)` gives `(1,2,2,0)` with squared norm `3^2` (exact `decide`
  proof, no axioms). Vector `dqs_blend_distinct` feeds the same data through
  `QuatNormalize` and checks the result has unit norm and equals
  `(1/3,2/3,2/3,0)`. Reflection gate now 65.
  Full ctest: 355/355; pytest 544 passed / 37 skipped.
- **General normalized-blend cross form**: `Tydra/DualQuat.lean` adds
  `NormalizedUnitCross b s := dot b b = s*s` and proves
  `normalizedUnitCross_scale`: `(t·b)/(t·s)` is unit iff `b/s` is (for `t≠0`).
  Adds `weightedQuat4`, `qZ`, and `distinctUnitBlend4_unit`: four distinct unit
  rotations with weights `(1,2,2,4)` blend to `(1,2,2,4)` with squared norm
  `5^2` (exact `decide`, no axioms). Vector `dqs_blend_distinct4` normalizes
  both the raw and 2×-scaled blend and checks they agree with
  `(0.2,0.4,0.4,0.8)` and unit norm. Reflection gate now 67.
  Full ctest: 355/355; pytest 544 passed / 37 skipped.
- **Symbolic normalized-blend theorem**: `Tydra/DualQuat.lean` adds
  `normalizedUnitCross_supplied`: for **any** quaternion `b` with
  `dot b b = s^2`, `(s·b)/(s^2)` is unit in cross-multiplied form. Adds
  `weightedQuat5`, `qNegZ`, and `distinctUnitBlend5_norm`: five distinct unit
  rotations with weights `(1,2,2,2,2)` blend to `(1,2,2,0)` with squared norm
  `3^2` (exact `decide`). Vector `dqs_blend_arbitrary` normalizes the five-term
  blend through `QuatNormalize` and checks `(1/3,2/3,2/3,0)`. Reflection gate
  now 69. Full ctest: 355/355; pytest 544 passed / 37 skipped.
- **DrawScene-loader caveat**: `CanonicalizeHostSoA` still runs on real fixture
  prototypes through the portable shim plus a 2-prototype real `DrawScene`;
  linking `core_scene_loader.cc` (viewer_document/streaming/GUI deps) into the
  test target remains a separate build-integration task, not a user blocker.
- **Real DrawScene loader canonicalization test**: new
  `lusdview_core_scene_canonical_test` links `LoadUSDViaCore` (core loader ->
  RenderScene -> DrawScene), runs `BuildHostScene` + `CanonicalizeHostSoA`, and
  checks BLAS nodes/leaf-order maps against `BuildPrototypeRtBvh` plus
  `VerifyHostPrototypeParity` over generated rays. 13/20 fixtures produce
  renderable DrawScene geometry; the other 7 are volume/light/particle-only and
  are skipped with an explicit message. Registered in CTest.
  Full ctest: 355/355; pytest 544 passed / 37 skipped.
- **DQS normalization/translation invariance**: `Tydra/DualQuat.lean` adds
  `conjZ_scale`, `scaleZ_scale_mul`, `duquatTranslationZ_scale_both`
  (consistent real/dual rescaling scales the extracted translation by `s^2`)
  and `duquatTranslationZ_normalized` (dividing by the real squared norm is
  translation-preserving). Vector `dqs_translation_scale` replays `T(2r,2d) =
  4·T(r,d)` and checks that normalizing both parts by their real lengths leaves
  the translation unchanged. Reflection gate now 71.
  Full ctest: 355/355; pytest 544 passed / 37 skipped.
- **Proxy-carrier loader coverage**: `lusdview_core_scene_canonical_test` now
  promotes point/curve/gaussian DrawScene carriers through
  `BuildNonMeshRtProxyMeshes` before `BuildHostScene` + `CanonicalizeHostSoA`,
  raising real-loader coverage from 13 to 15/20 fixtures. The remaining 5
  (`inbetween-blendshape`, `view-control-instanced-curves`,
  `render_vol_placeholder`, `gsplat-schema-sh-degrees`, `dome-light-1`) are
  volume/light-only or rejected by the loader as having no renderable geometry;
  their prototype data is still covered by the 20-fixture portable corpus test.
  Full ctest: 355/355; pytest 544 passed / 37 skipped.
- **GPU-upload buffer parity**: `lusdview_core_scene_canonical_test` now
  validates the host buffers consumed by CUDA/HIP/Vulkan upload:
  `Node`/`Inst` are trivially copyable, BLAS/TLAS sizes match
  `blasNodeCount`/`tlasNodeCount`, a byte round-trip preserves node bounds and
  left/right/count, and each prototype's uploaded leaf `(left,count)` ranges
  tile `[triOffset, triOffset+triCount)`. `canonical_leaf_order` is checked
  against `BuildPrototypeRtBvh` order. This is a host-side upload-buffer parity
  check (no physical GPU is exercised). Full ctest: 355/355; pytest 544 passed
  / 37 skipped.
- **Fixture classification for canonicalization**: `lusdview_core_scene_canonical_test`
  now explicitly classifies every fixture as loader-covered (15) or
  no-triangle-geometry (5: inbetween-blendshape, view-control-instanced-curves,
  render_vol_placeholder, gsplat-schema-sh-degrees, dome-light-1). The
  no-triangle list is an asserted allowlist; an unexpected fixture with no
  triangles fails the test. The 5 have no triangle geometry even through the
  real Tydra RenderScene converter (volumes/lights/curves/gaussians or a bare
  BlendShape prim), so their canonicalization is vacuous rather than skipped
  silently. Full ctest: 355/355; pytest 544 passed / 37 skipped.
- **Genuine GPU execution parity**: new
  `tests/lusdview/check-gpu-cpu-bvh-parity.py` runs
  `lusdview --backend vk --rt` (canonicalized HostScene BLAS upload; compute-BVH
  fallback on this RADV device) and `lusdview --cpu-rt` on the same fixture, and
  requires the same traced triangle count, identical image dimensions and
  non-empty silhouettes; skips (77) when Vulkan RT is unavailable. Registered
  as `lusdview-gpu-cpu-bvh-parity` (gpu/vulkan labels). On this AMD RADV host
  it passes, and the existing `lusdview-rt-blas-refit` (Vulkan) and
  `lusdview-hip-bvh-refit` (ROCm) GPU tests also pass.
  Full ctest: 355/355; pytest 544 passed / 37 skipped.
- **15-fixture GPU/CPU BVH parity**: `check-gpu-cpu-bvh-parity.py` now runs
  all 15 renderable fixtures through Vulkan RT (compute-BVH/hardware path) and
  the CPU RT tracer. For the 11 pure-mesh fixtures it requires the GPU's
  uploaded canonical HostScene world-triangle count (logged after
  `CanonicalizeHostSoA`) to equal the CPU tracer's traced triangle count and
  both silhouettes non-empty. Points/curves/gaussian fixtures expand carriers
  differently per backend, so those require successful non-empty renders only.
  Executes on this AMD RADV host; Vulkan RT refit and HIP BVH refit tests also
  pass. Full ctest: 355/355; pytest 544 passed / 37 skipped.
- **General list-blend normalization theorem**: `Tydra/DualQuat.lean` adds
  `qsum`/`addZ`/`zeroZ` and proves `qsum_scale` (any-length blend of distinct
  quaternions scales linearly) and `duquatTranslationZ_qsum_scale` (scaling
  every real/dual term by `s` scales the extracted translation by `s^2`).
  Vector `dqs_translation_list_scale` replays a two-term distinct list through
  `DualQuatTranslation`. Reflection gate now 73.
  Full ctest: 355/355; pytest 544 passed / 37 skipped; GPU parity tests pass.
- **Backend-specific carrier expansion assertions**: `check-gpu-cpu-bvh-parity.py`
  now pins carrier expectations instead of only requiring non-empty renders:
  - points-full: 55 loader point samples -> 440 CPU proxy triangles;
  - gaussian points: 4 samples -> 32 CPU proxy triangles;
  - curves: 55298 GPU canonical tessellated triangles vs 27650 CPU;
  - primvar-interpolation: 624 GPU canonical triangles vs 400 CPU.
  All 15 renderable fixtures now have strict GPU/CPU expansion assertions.
  GPU tests (Vulkan parity, Vulkan refit, HIP refit), full ctest and pytest pass.
- **Hamilton associativity / rotation composition**: `Tydra/DualQuat.lean`
  proves `mulZ_assoc`, `conjZ_mul` (reverses order) and `rotateZ_comp`
  (`rotate(q·r,p) = rotate(q, rotate(r,p))`), the skinning rotation
  composition law. Vector `dqs_rotate_compose` rotates a point by `q2` then
  `q1` and by `QuatMul(q1,q2)`, requiring identical results. Reflection gate
  now 75.
- **Hamilton associativity / rotation composition**: `Tydra/DualQuat.lean`
  proves `mulZ_assoc`, `conjZ_mul` (conjugation reverses order) and
  `rotateZ_comp` (`rotate(q·r,p) = rotate(q, rotate(r,p))`). Vector
  `dqs_rotate_compose` rotates by `q2` then `q1` and by `QuatMul(q1,q2)` and
  requires identical points. Reflection gate now 75.
- **Environment note**: concurrent GPU test runs wedged the amdgpu driver
  (three lusdrender processes stuck in D-state in `amdgpu_info_ioctl`;
  `vulkaninfo` hangs). Full ctest and GPU tests cannot complete until the GPU
  recovers/reboots; CPU/Lean/pytest verification passes.
- **Quaternion norm invariants**: `Tydra/DualQuat.lean` proves
  `quat_dot_mul` (`|a·b|² = |a|²|b|²`), `quat_dot_conj` (conjugation preserves
  norm), `rotateZ_norm` (rotation scales squared norm by `|q|^4`) and
  `rotateZ_unit_norm` (unit `q` preserves the rotated point's norm). Vector
  `dqs_rotate_norm` rotates `(1,2,3)` by a unit quaternion and checks the norm
  is unchanged. Reflection gate now 77.
- GPU driver remains wedged (D-state `amdgpurender`/`lusdrender`), so full
  ctest and GPU tests are still blocked pending reboot/GPU reset; CPU-only
  ctest subset, pytest, Lean and golden/vector diffs pass.
- **LBS linearity invariants**: `Tydra/SkinWeights.lean` proves `blendZ_add`
  (linear blend skinning is linear in the vertex position) and `blendZ_scale`
  (scaling the vertex scales the blend by the total influence weight), with
  helper `sum_map_add` / `sum_map_mul_scale`. Vector `skin_blend_linear`
  replays both identities through raw-weight blending. Reflection gate now 79.
  GPU driver remains wedged; CPU ctest subset, pytest, Lean and diffs pass.
- **DQS component-blend additivity/negation**: `Tydra/DualQuat.lean` proves
  `blendQuatZ_add` (component blend is additive in the quaternion argument) and
  `blendQuatZ_neg` (blend commutes with quaternion negation), with helper
  `sum_map_neg`. Vector `dqs_blend_linear` replays both through raw weights.
  Reflection gate now 81. GPU driver still wedged (PID 1536338 D-state);
  CPU ctest subset, pytest, Lean and golden/vector diffs pass.
- **Quaternion inverse rotation**: `Tydra/DualQuat.lean` adds `oneZ`,
  `conjZ_invol`, `mulZ_one`/`mulZ_one_left`, `conjZ_mul_self`
  (`conj(q)·q = |q|²` as a real quaternion) and `rotateZ_conj` (for unit `q`,
  rotating by `conj q` undoes a rotation by `q`). Vector `dqs_rotate_inverse`
  replays rotate-then-conjugate through `QuatRotate`. Reflection gate now 83.
  GPU driver still wedged (PID 1536338 D-state); CPU ctest subset, pytest,
  Lean and golden/vector diffs pass.
- **DQS dual-part additivity**: `Tydra/DualQuat.lean` proves `mulZ_add_left`,
  `scaleZ_add` and `duquatTranslationZ_add`: translation extraction is additive
  in the dual part. Vector `dqs_translation_add` replays
  `T(r,d1+d2) = T(r,d1)+T(r,d2)` through `DualQuatTranslation`. Reflection gate
  now 84. GPU driver still wedged (PID 1536338 D-state); CPU ctest subset,
  pytest, Lean and golden/vector diffs pass.
- **DQS blend/conjugation commutation**: `Tydra/DualQuat.lean` proves
  `blendQuatZ_conj` (`blend(conj q) = conj(blend q)`). Vector
  `dqs_blend_conj` replays it through raw weights and `QuatConj`. Reflection
  gate now 85. GPU driver still wedged (PID 1536338 D-state); CPU ctest subset,
  pytest, Lean and golden/vector diffs pass.
- **Rotation linearity in the point**: `Tydra/DualQuat.lean` proves
  `rotateZ_scale` (`rotate(q, s·p) = s·rotate(q,p)`). Vector
  `dqs_rotate_scale` replays rotate(2p) == 2·rotate(p) through `QuatRotate`.
  Reflection gate now 86. GPU driver still wedged (PID 1536338 D-state); CPU
  ctest subset, pytest, Lean and golden/vector diffs pass.
- **Unit-sum LBS translation invariance**: `Tydra/SkinWeights.lean` proves
  `blendZ_translate`: with unit-sum weights, blending `p + t` equals blending
  `p` plus `t`. Vector `skin_blend_translate` replays it through
  `NormalizeInfluences`. Reflection gate now 87. GPU driver still wedged
  (PID 1536338 D-state); CPU ctest subset, pytest, Lean and golden/vector diffs
  pass.
- **LBS superposition**: `Tydra/SkinWeights.lean` adds `ptSum`, `sum_map_zero`,
  `blendZ_zero` and proves `blendZ_sum`: blending a sum of points equals the
  sum of their blended images. Vector `skin_blend_sum` replays it with three
  points. Reflection gate now 88. GPU driver still wedged (PID 1536338
  D-state); CPU ctest subset, pytest, Lean and golden/vector diffs pass.
- **Material-range partition**: `Tydra/CanonicalMesh.lean` adds
  `MaterialRange`, `contiguousFrom`, `materialRangeTotal`,
  `materialRangeIndices` and proves `materialRanges_flat_range`: contiguous
  triangle-space ranges tile `[s, s+total)` exactly. Vector
  `material_range_flat` replays `[[0,2],[2,3]] -> [0..4]`. Reflection gate now
  89. GPU driver still wedged (PID 1536338 D-state); CPU ctest subset, pytest,
  Lean and golden/vector diffs pass.
- **Lean helper dedup (CPU-only refactor)**: moved `sum_map_neg` into the
  shared list-helper section of `Tydra/SkinWeights.lean` and dropped the
  duplicate `sum_map_neg` / `sum_map_mul_assoc` from `Tydra/DualQuat.lean`
  (the latter now uses `SkinWeights.sum_map_mul_scale`). Rebuilt the tree from
  scratch after the prior build directory was cleared; CPU ctest subset,
  pytest, Lean and golden/vector diffs pass. GPU tests intentionally skipped
  per user request.
- **Rational interpolation / normalization and morph-skin linearity**:
  new `Tydra/RatInterp.lean` proves `rat_norm_unit` (rational squared norm
  divided by itself is 1) and `lerpR_zero` / `lerpR_one` (exact rational lerp
  endpoints). `Tydra/SkinWeights.lean` proves `blendZ_morph` (morph offsets and
  skinning commute). Vectors `skin_morph_skin` replay the latter; reflection
  gate now 94. CPU ctest subset, pytest, Lean and golden/vector diffs pass.
