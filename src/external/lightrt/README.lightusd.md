# LightRT Vendor Import (maintained fork)

Upstream: https://github.com/syoyo/lightrt (local: `~/work/lightrt`)

This is a **copied vendor import that has diverged into a maintained fork**, not a
pristine snapshot and not a git submodule. Both sides have evolved: lightusd added
features/fixes here, and upstream advanced independently. Keep that in mind before
re-syncing — a blind overwrite would drop lightusd-only code that `lusdrender`
depends on.

## Last re-sync

2026-12-23 (fourth): curve coverage and moving curves on CUDA, now in lightrt
`main` @ `9cfeddc` (merge of lighttransport/lightrt#19):
- `lightrt_c_cuda_curves.cu` (`lrt_cuda_curves_*`): moving round curves on CUDA,
  with a refit and a full tree build (H-PLOC) on the device. Built by hand, see
  `benchmark/curves/cuda_refit.cu`; `cuda_refit check` runs its hit tests. Uses
  `lrt_tri_curve_shared_data`. `lightrt_c_cuda_rlc.h` holds the curve test it
  shares with `lightrt_c_cuda.cu`.
  `lightrt_c_cuda_curves_{trace,build}.h` hold its kernels and the order they run
  in; lusdview compiles the same headers with NVRTC.
- `lrt_tri_curve_cover`: the round curves that cover part of a ray's footprint,
  nearest first. Boxes grow by the footprint while the tree is walked.
- `tri_cubic_view_span` also tests a box turned along the span (same hits, 1.2 to
  1.5 times less work). Oriented child bounds in the nodes were tried as well and
  dropped: 2 to 5% on segment scenes, nothing on cubic spans.
`test_curve_cover.c` is upstream `tests/test_lightrt_c_curve_cover.c`. Upstream
also has the scenes of `cuda_refit check` as `tests/test_lightrt_c_cuda_curves.c`.

2026-12-23 (third): ribbon refit, now in lightrt `main` @ `554da10` (merge of
lighttransport/lightrt#18):
- Refitting a ribbon scene after `lrt_tri_scene_compact_shading` keeps its leaf
  index, as `lrt_curve_refit` does; `lrt_tri_ribbon_frame` failed for every
  segment before (`test_ribbon.c`, upstream `tests/test_lightrt_c_ribbon.c`).

2026-12-23 (second): ribbon leaves and centroids, now in lightrt `main` @
`cf6efcc` (merge of lighttransport/lightrt#17):
- Ribbon leaves are written one named vector at a time (`TRI_SET_LANE3`), not by
  indexing across neighbouring arrays, which UBSan reports.
- The instance tree is built without a centroid array (`tri_cen` computes it from
  the box): 12 bytes per instance less at the build's peak, same tree.

2026-12-23: instance trees over borrowed placements, now in lightrt `main` @
`cf6efcc` (lighttransport/lightrt#16, merged through #17):
- `lrt_tlas_build_placements`: refers to the caller's 52-byte placements rather
  than keeping 120 bytes per instance; same hits as `lrt_tlas_build`.
  `lrt_tlas_memory`.
- The build frees its bounds before the collapse, and computes the
  `LRT_TRI_LEAF_BOX_EXACT` margins without storing them per instance.
- Instance tree traversal tests four child boxes at once and inverts placements
  with SSE4 (`tlas_node_hits`, `tlas_local_ray`; scalar elsewhere), with the same
  operations in the same order: bit-identical hits.
- Each build has its own parallel-binning buffer. It was one static buffer, so
  scenes built at the same time on several application threads corrupted each
  other's split choices (upstream test: `test_concurrent_builds`).
`test_tlas_placements.c` is upstream `tests/test_lightrt_c_tlas_placements.c`.

2026-12-22 (third): curve memory, now in lightrt `main` @ `f23a624` (merge of
lighttransport/lightrt#15):
- `lrt_cubic_curve_scene_build`: round cubic spans stored as control points,
  segments made for each ray (`TRI_PRIM_CUBICSPAN`); `lrt_cubic_weights`. Only
  segments the ray can reach are tested (`tri_cubic_reach`), with the same hits.
- `lrt_tri_scene_compact_shading`: a 4-byte leaf index instead of the second
  copy of curve and ribbon segments.
- `lrt_roundcurve_shared_scene_build`: round segments with each strand point
  stored once (`TRI_PRIM_RLSHARED`), same tree and hits.
- `lrt_tri_curve_segment`, `lrt_tri_scene_memory`.
`test_cubic_curves.c` is upstream `tests/test_lightrt_c_cubic_curves.c`.

2026-12-22 (second): ribbon GLSL and first-hit tube solver, now in lightrt
`main` @ `4eb0578` (lighttransport/lightrt#13, merged through #14):
- `vk/shaders/ribbon_kernel.glsl`: the GLSL port of `lightrt_ribbon_kernel.h`,
  moved out of lusdview's `raytrace.comp`, which includes it. Change both files
  together: `check_ribbon_glsl.py` compares their constants and
  `test_ribbon_vk.c` + `ribbon_vk_test.{comp,spv.h}` their results on a device
  (upstream `tests/`; ctests `lightrt-ribbon-glsl-constants`, `lightrt-ribbon-vk`).
- `lightrt_ribbon_kernel.h` gained `lrt_ribbon_tube_first`, not used by a renderer.
The proofs about LightUSD's tinysubdiv (`src/tsd`) and the generator of
`tests/feat/subdiv/tsd_lean_vectors.txt` are upstream in `formal/LightRT/Tsd/`,
`formal/rocq/tsd/` and `formal/TsdVec.lean`.

2026-12-22: subd clip and ribbon fixes, now in lightrt `main` @ `c142690`
(merge of lighttransport/lightrt#12):
- `lightrt_subd_kernel.h`, `vk/shaders/subd_kernel.glsl`,
  `subd_trace{,_rtx}.spv.h`: the clip range is the hull of all 16 points (the
  union of the rows' ranges lost hits on twisted patches), leaf depth is checked
  against the ray interval again, wider clip band.
- `lightrt_ribbon_kernel.h` (new): ribbon intersectors shared by lusdview's
  CUDA/HIP programs and the CPU tests.
  `test_ribbon_kernel.c` is upstream `tests/test_lightrt_ribbon_kernel.c`.
- `lightrt_c_tri.c` `tri_poly_roots_01`: scale-invariant (ribbons at small
  scales lost their hits); `test_ribbon.c` gained the scale test.
The proofs and Lean vectors stay upstream (`formal/`, `docs/subd-bezclip.md`,
`docs/ribbon-kernel.md`).

2026-12-21: the analytic ruled-ribbon curve kernels (bilinear, oriented,
ray-facing and cubic ribbons in `lightrt_c_tri.{c,h}`) were written here first
and are now upstream: lightrt `main` @ `7069d84` (merge of
lighttransport/lightrt#11), whose diff is this copy's ribbon changes
applied to upstream `main`. `test_ribbon.c` is upstream
`tests/test_lightrt_c_ribbon.c` (ctest `lightrt_c_ribbon_test`), differing
only in the include path and usage line. Ribbon fixes go to both copies.

2026-12-20: subdivision-surface direct ray tracing (`lrt_subd`, JCGT 4(1) 2015
Bezier clipping) vendored from lightrt, now in upstream `main`
(`715666d`, merged with lighttransport/lightrt#10):
`lightrt_c_subd.{c,h}`, `lightrt_subd_kernel.h` (portable C11 kernel, also the
HIP/CUDA device code), `lightrt_c_subd_gpu.{h,cu}` (HIP + CUDA from one source),
`vk/shaders/subd_{kernel.glsl,trace.comp}` + `subd_trace{,_rtx}.spv.h`
(Vulkan compute BVH and AABB ray-query paths). The Vulkan host code
(`lrt_vk_subd_scene_*`) was appended to lightusd's `lightrt_c_vk.{c,h}` by hand
(the upstream diff does not apply to the forked file); `compile_shaders.sh`
gained the two `subd_trace` lines. The kernel's hull clip range is the exact
pairwise-crossing form (the reference `scanConvex` walk missed roots; found by
the Lean vectors, `tests/subd_lean_vectors.txt` upstream).

2026-12-10: `mtlxrender/bsdf.c` and `mtlx_eval.h` 3-way merged (base `0b7757f`)
against lightrt `feature/mtlx-openpbr-viewer` @ `50ff8a1`: OpenPBR diffuse
attenuation scaled by specular_weight (`602013a`), interior glass rebalance at
all roughnesses and diffuse-only SSS-walk flag (`50ff8a1`), plus the inert
`MTLX_BSDF_DEVICE` guards. The two conflicts (mutex block) kept lightusd's
Windows SRWLOCK side; lightusd never builds `bsdf.c` for a device.

2026-12-08 (follow-up): `lightrt_c_tri.c` matches upstream `main` @ `9b0ea41`
(`fa22338`: FP contraction off; `9b0ea41`: `intersect_n`'s SSE node test
mirrors the robust, inflated slab) apart from the local patches below. No
other vendored file changed upstream since `0b7757f`.

2026-12-08: 3-way merged every vendored file against upstream `main` @
`0b7757f` (includes the `formal-lean`, `mtlx-conformance` and
`tri-intersect-n-window` work). Each file's merge base is the newest upstream
commit whose blob equals some version of that file in lightusd history (most
root files: `dec6ee9`; `mtlxrender/*`: the commit each file was last synced
from). Decisions taken in this sync:

- `lightrt_c_tri.c` `tri_isect_lane`: kept lightusd's shared-edge tolerance
  (`edge_eps = 1e-6`) in upstream's NaN-rejecting comparison form.
- `lightrt_c_hip.c`: upstream now includes its own loader `lightrt_hipew.h`;
  lightusd keeps `#include "hipew.h"` (`src/external/hipew`, also used by the
  rest of lusdrender) so the two loaders' `hipewInit` symbols do not collide.
  `lightrt_hipew.{c,h}` are not vendored.
- New upstream files vendored: `lrt_sqrtf.h`, and
  `mtlxrender/{certified_bsdf.{c,h},cert_surrogate_table.h}` (required by
  `bsdf.c`'s energy mode 2); every CMake target compiling `bsdf.c` also
  compiles `certified_bsdf.c`.
- `mtlxrender/texture.{c,h}` borrowed-mip / decoded-budget and
  `mtlx_eval.h` `color_transform` hook: lightusd side kept.
- Only `trace_bvh.spv.h` was regenerated (its `.comp` changed); the other
  `*.spv.h` are unchanged because their sources are.

To re-sync again: for each diverged file run
`git merge-file --diff3 ours <base> <upstream-main>` (base found as above), resolve any conflicts
(they cluster in `rtx_scene_build_core`; keep the staging-buffer side — see
below), then rebuild + run `ctest -R tool-lusdrender-smoke`.

## lightusd-local patches (must survive a re-sync)

Core CPU kernel (`lightrt_c_tri.{c,h}`), not upstream:
- `lrt_tri_scene_build_indexed()` (indexed triangle build)
- hit-vertex recovery from BVH leaves (drops the resident vertex soup, −1.5 GB)
- memory-capped + parallelized 22M-instance TLAS build
- cache-coherent leaf-slot color reorder (opt-in)
- MinGW/MSVC Windows portability (`_aligned_malloc`, `<threads.h>` gating,
  `_BitScanReverse64`/`Forward` fallbacks; 32-bit MSVC scans the two halves
  with `_BitScanReverse`)
- `lrt_tri_intersect_n_window()`: multi-hit query that keeps only hits within
  a window past the closest one (pruned during traversal, cut exactly on
  return); `lusdrender`'s visible-hit query depends on it
- `lrt_tlas_intersect1_with()`: two-level closest hit with a caller's query per
  instance; `lusdrender` looks through back faces of single-sided meshes with it
- `lrt_vk_proto.cull_back_faces`: `trace_ray_query.comp` culls back faces, and
  every instance of a prototype without that flag turns culling off
- SSE 4-wide node test in the `lrt_tri_intersect_n` walk (bit-identical to the
  scalar test)
- `lrt_tri_scene_save_to_memory_edges()`: serializes a watertight scene with
  classic edge leaves (v0, v1 - v0, v2 - v0; header flags 4/8 and the aux
  vertex region dropped), byte-identical in the block region to a
  `-DLRT_TRI_NO_WATERTIGHT_TRI` build. The D3D11/D3D12 uploads use it, because
  their shaders read edge blocks and have no watertight leaf (Vulkan, HIP and
  CUDA read the exact vertices from the aux region). Drop it once the D3D
  shaders get the watertight leaf.

Vulkan (`lightrt_c_vk.c`):
- ray-query AS build inputs are **staged into device-local memory** (the AS build
  input must be device-local on some drivers — "NVIDIA requires it"). Upstream
  uploads them host-visible; on a re-sync, keep the lightusd staging path.
- `vk/shaders/trace_materialx_path.comp`: `domeTexture()` reads an image dome
  texel by texel, wrapping in longitude, so that lookups match the sampled
  cells. The general sampler stretches the image from edge to edge and does not
  blend across the seam. The top bit of a triangle's material marks a
  single-sided one, which camera rays see only from the front. Regenerate `trace_materialx_path.spv.h` and
  `trace_materialx_gsplat_path.spv.h` after changing it.

lightusd-only files (no upstream counterpart — never overwrite):
- `lightrt_c_d3d11.{cpp,h}`, `d3d/shaders/*` — the Direct3D 11 compute backend
- `vk/shaders/compile_shaders.sh` — relocated next to the shaders (upstream keeps
  it under `scripts/`); its `SH` path is adjusted accordingly
- `README.lightusd.md` (this file), `test_indexed_build.c`
- `lightrt_c_gsplat.{c,h}`, `vk/shaders/trace_gsplat.{comp,spv.h}`,
  `hip/trace_gsplat_hip.h`, `test_gsplat.c`: the 3D Gaussian splat primitive
  (Blender Cycles kernel port, chunked under a device-memory budget). Its
  entry points `lrt_vk_gsplat_trace` (`lightrt_c_vk.c`, plus the
  `vk_buffer_create_cached` helper) and `lrt_hip_gsplat_trace`
  (`lightrt_c_hip.c`) are lightusd additions in shared files. Keep them on a
  re-sync.

## Imported / tracked files

`LICENSE`, `lightrt_c.{c,h}`, `lightrt_c_tri.{c,h}`, `lightrt_c_vk.{c,h}`,
`lightrt_vkew.{c,h}`, `vk/shaders/{trace_bvh,build_morton,trace_ray_query,shade_analytic}.{comp,spv.h}`.

The committed `*.spv.h` are regenerated from the `*.comp` with
`vk/shaders/compile_shaders.sh` (needs a `GL_EXT_ray_query`-capable glslang).

## MaterialX / OpenPBR snapshot

The `mtlxrender/` subtree and CUDA C entry files were copied from local LightRT
commit `13ec9814f2da84846d64828b0dd96daa33df3582`. The existing root-level
CPU/Vulkan/HIP files remain the lightusd-maintained fork described above.

- 2026-11-11: `mtlxrender/mtlx_doc.{c,h}`, `mtlx_eval.c` and the new
  `mtlx_stdlib_defs.inc` were re-synced from LightRT branch `mtlx-conformance`
  (`8dd2a78`, on top of `formal-lean` `83471f4`): standard-library nodedef
  defaults at load, nearest-scope `fileprefix`, node fixes found by the
  Lean vectors, and a V-axis correction for `ramptb`, `ramp4` and `splittb`. `mtlx_stdlib_defs.inc`
  is generated (`lake exe mtlxspec-gen`); do not edit it by hand.
- 2026-11-14: `mtlxrender/mtlx_doc.c` and the generated standard nodedef
  table match LightRT `552c128` for retaining `defaultgeomprop` metadata.
  The table is generated from conformance commit `bfc654e`; that metadata
  change alone did not evaluate geometry-property defaults.
- 2026-11-14: `mtlxrender/mtlx_doc.c` and `mtlx_eval.c` include LightRT
  `e406222`'s standard geometry-default binding and object/world geometry-node
  transforms. Nonzero geometry indices and unsupported definitions are rejected.
- 2026-11-14: `mtlxrender/mtlx_eval.c` includes LightRT `238a0dd`'s literal
  image-coordinate and tiled UDIM footprint fixes.
- 2026-11-14: `mtlxrender/mtlx_eval.c` includes LightRT `f912eb5`'s
  finite-difference footprints for connected coordinate graphs and varying
  tiled-image controls.
- 2026-11-14: `mtlxrender/mtlx_eval.c` includes LightRT `6b7db50`'s USD
  Preview workflow fix: `specularColor` is applied only in specular workflow;
  metalness workflow retains dielectric Fresnel. Both workflow branches have
  evaluator regressions, and the official USD Preview default image passes.
- 2026-11-14: `mtlxrender/bsdf.c` includes LightRT `6222caa`'s fix for
  duplicate dielectric Fresnel reflection across Standard Surface specular and
  transmission samplers. The 50k-sample regression failed before this change;
  the Standard Surface glass MaterialXView RMSE improved from 0.046249 to
  0.009449. Standard, glTF and chess glass goldens were refreshed.
- 2026-11-14: `mtlxrender/mtlx_eval.c` includes LightRT `6b7db50`'s USD
  Preview workflow fix: `specularColor` is applied only in specular workflow;
  metalness workflow retains dielectric Fresnel. Both workflow branches have
  evaluator regressions, and the official USD Preview default image passes.
- 2026-11-14: `mtlxrender/bsdf.c` includes LightRT `6222caa`'s fix for
  duplicate dielectric Fresnel reflection across Standard Surface specular and
  transmission samplers. The 50k-sample regression failed before this change;
  the Standard Surface glass MaterialXView RMSE improved from 0.046249 to
  0.009449. Standard, glTF and chess glass goldens were refreshed.
- 2026-11-12: `mtlxrender/bsdf.c` is synchronized with LightRT
  `mtlx-conformance` commit `87f8a75`: the weighted Schlick response now
  attenuates diffuse/subsurface energy, with a standalone white-furnace test
  in LightRT and a CTest integration in `tools/lusdrender`.
- 2026-11-13: `mtlxrender/{bsdf.c,bsdf.h,mtlx_eval.c,mtlx_eval.h}` matches
  LightRT `ae93885` for bounded sheen mixtures and the Zeltner mode.
- 2026-11-13: `mtlxrender/mtlx_eval.c` matches LightRT `398db9a`, including
  the zero default for BSDF, EDF and VDF mix weights.
- 2026-11-13: `mtlxrender/mtlx_eval.c` matches LightRT `1daffcb` for
  angle-independent opaque-diffuse layer throughput.
- 2026-11-13: `mtlxrender/mtlx_eval.c` matches LightRT `e700f11` for
  view-dependent sheen layer throughput.
- 2026-11-13: `mtlxrender/{bsdf.c,bsdf.h}` matches LightRT `78d407a` for
  an independently tested isotropic MaterialX conductor response building block.
- 2026-11-13: `mtlxrender/{bsdf.c,mtlx_eval.c,mtlx_eval.h}` matches LightRT
  `8967e2a` for bounded independent conductor closures and diffuse layering.
- 2026-11-13: `mtlxrender/{bsdf.c,bsdf.h,mtlx_eval.c,mtlx_eval.h}` matches
  LightRT `7dc1d03` for anisotropic conductor response and tangent routing.
- 2026-11-13: `mtlxrender/{bsdf.c,bsdf.h}` matches LightRT `99e5a9e` for
  anisotropic conductor proposals and normalized mixture sampling.
- 2026-11-13: `mtlxrender/bsdf.c` matches LightRT `ac60f55` for the
  aggregate nonfinite roughness guard.
- 2026-11-13: `mtlxrender/{bsdf.c,mtlx_eval.c,mtlx_eval.h}` matches LightRT
  `4271ac7` for channel-preserving diffuse closure multiplication.
- 2026-11-13: `mtlxrender/{bsdf.c,mtlx_eval.c,mtlx_eval.h}` matches LightRT
  `a46887c` for preserving bounded diffuse closure mixtures.
- 2026-11-13: `mtlxrender/{bsdf.c,mtlx_eval.c,mtlx_eval.h}` matches LightRT
  `853120a` for qualitative Oren–Nayar and Burley diffuse selection/response.
- 2026-11-13: `mtlxrender/{bsdf.c,mtlx_eval.c,mtlx_eval.h}` matches LightRT
  `5eaf175` for energy-compensated rough diffuse shading and its selection.
- 2026-11-13: `mtlxrender/bsdf.c` matches LightRT `5827793` for isotropic
  height-correlated Smith visibility in the base and coat GGX lobes.
- 2026-11-12: `mtlxrender/bsdf.{c,h}` is synchronized with LightRT
  `mtlx-conformance` commit `2839b5c`: `bsdf_lobe_weights()` exposes the four
  importance-sampling probabilities for validation AOVs. LightRT's
  `test-white-furnace` still passes after the API addition.
- 2026-11-12: `mtlxrender/mtlx_eval.c`'s checkerboard evaluator matches
  `NG_checkerboard_color3`: it subtracts `uvoffset` before flooring and maps odd
  cell parity to `color1`. Four appended Lean vectors exposed the previous phase
  inversion and offset-sign mismatch; LightRT commit `622d6ee` carries the same
  fix and the canonical vector rows.
- 2026-11-12: the procedural grid evaluator uses MaterialX floor-based modulo
  (`x - y*floor(x/y)`) instead of C `fmod`, matching `NG_grid_color3` for
  negative UVs. The appended grid vectors cover negative coordinates,
  subtractive offsets, staggered rows and the strict thickness threshold.
  LightRT commit `348082f` carries the same implementation and vectors; its
  1,296-vector replay and 67 independent node-truth checks pass.
- 2026-11-12: the Tydra MaterialX constant folder evaluates
  `NG_crosshatch_color3` as the union of its two rounded diagonal line tests.
  The rational vectors cover diagonal hits, the gap between diagonals, negative
  UVs, subtractive offset and stagger selection; LightRT's existing evaluator
  replays the same cases with the floor-modulo correction from `348082f`.
- 2026-11-12: `ND_hexagon_float` is evaluated from its post-clamp residual sign,
  matching the selected LightRT signed-distance samples. Lean issue `LEAN-208`
  records that the reference graph sends negative values to `sqrt` and relies
  on NaN comparison behavior to select its inside branch. Four exact and four
  approximate vectors cover center, radius vertex, outside and translated center.
- 2026-11-13: `mtlxrender/texture.{c,h}` adds LightRT's optional round-up mip
  chain API (`5d28320`) to the vendored evaluator. LightUSD adds
  `texcache_preload_mips()` and a `buildMipmaps` option on
  `CreateMaterialXSurfaceRuntime`; derivative-aware image nodes use trilinear
  LOD when the cache has mip chains. The ordinary preload path is unchanged.
- 2026-11-13: LightUSD's `mtlx_eval_volume` rejects unsupported VDF and EDF
  closure categories, unknown connected value-node categories, and overly deep
  graphs and unresolved authored input connections. This is a local change to
  preserve on the next LightRT sync. Volume `measured_edf` is rejected until
  its IES profile is evaluated; the surface fallback is unchanged.
- 2026-11-13: Material surface and volume inputs can resolve a nodegraph output
  to the shader node; unresolved outputs and non-default suboutputs are rejected.
- 2026-11-13: Tydra embeds the evaluator for sampled volume coefficients,
  with a private stb decoder and an asset-reader callback in the texture cache.
  Tydra uses its asset resolver and a decoded-memory cap; volume graph traversal
  has a 100,000-visit work limit. The cache failure flag can be cleared between
  evaluations so a reusable evaluator can retry a failed texture read. Optional
  lazy mip chains are charged to the resolver-backed decoded pixel budget.
  The cache can also borrow shared-decoder mip pixels and bound native base
  image loading; keep borrowed data alive until the cache is destroyed.
  Preserve these local changes during sync.
- 2026-11-13: VDF/EDF multiplication uses the declared closure input and
  supports connected color weights; VDF coefficients retain signed RGB
  weights under a coefficient-wise interpretation of the PBR specification's
  distribution multiply equation. The MDL implementation instead uses
  `1 - weight * (1 - absorption)` for its absorption coefficient. The spec
  describes a normalized phase function and separate coefficients, so this
  interpretation and cross-target parity remain to be established.
- 2026-11-13: Volume evaluation retains up to 64 distinct scattering phase
  lobes while preserving aggregate coefficients and the legacy single-phase
  field. Identical anisotropies are combined; evaluation fails on overflow.
  This changes `MtlxVolumeParams` and all consumers must be rebuilt together.
- `mtlxrender/` contains the C11 MaterialX document parser, node evaluator,
  texture cache, environment light helpers, and OpenPBR BSDF support from
  `examples/mtlxrender`.
- `lightrt_c_cuda.{cu,h}` contains the upstream CUDA C entry point for the later
  lusdview CUDA RT material path.

The lusdview material bridge links the vendored MaterialX parser, evaluator,
texture cache and BSDF, and adapts USD/Tydra material parameters into the
LightRT/OpenPBR CPU block. `lusdrender --mtlx` also retains a graph runtime for
per-hit CPU evaluation. GL/Vulkan raster still consume the existing preview
material subset; VK/CUDA RT can be extended to sample the full LightRT/OpenPBR
block.

## License

The top-level `LICENSE` is MIT. Some copied C sources carry
`SPDX-License-Identifier: Apache-2.0` comments; preserved unchanged to keep
upstream provenance intact.

- 2026-11-13: `mtlxrender/bsdf.c` matches LightRT `862e1f6` for
  anisotropic conductor visible-normal proposals.

- 2026-11-13: `mtlxrender/{bsdf.c,bsdf.h,mtlx_eval.c,mtlx_eval.h}`
  matches LightRT `786c4ad` for independent conductor thin films.

- 2026-11-13: `mtlxrender/{bsdf.c,mtlx_eval.c,mtlx_eval.h}` matches LightRT
  `c3339f4` for per-conductor normals and matching sampling.

- 2026-11-13: `mtlxrender/{bsdf.c,mtlx_eval.c,mtlx_eval.h}` matches LightRT
  `123cb89` for per-conductor retroreflection and its sampling PDF.

- 2026-11-13: `mtlxrender/mtlx_eval.c` matches LightRT `d0c46a3` for
  dielectric and generalized Schlick reflection-layer throughput.

- 2026-11-13: `mtlxrender/{bsdf.c,bsdf.h,mtlx_eval.c,mtlx_eval.h}`
  matches LightRT `046d86a` for independent dielectric and Schlick reflections.
- 2026-11-13: `mtlxrender/bsdf.c` matches LightRT `c93ec00` for the
  probability-corrected legacy glass sampling branch.
- 2026-11-13: `mtlxrender/{bsdf.c,mtlx_eval.c,mtlx_eval.h}` matches LightRT
  `dc45d46` for view-direction substrate attenuation and OpenPBR coat darkening.
- 2026-11-13: the same files match LightRT `f80fa52` for OpenPBR-specific
  coat-relative IOR and base-roughness remapping.
- 2026-11-13: `mtlxrender/{bsdf.c,bsdf.h}` matches LightRT `2c78177` for
  compensated OpenPBR dielectric base and coat responses.
- 2026-11-13: `mtlxrender/bsdf.c` matches LightRT `fee41a9` for the
  no-film OpenPBR dielectric/metal closure mixture.
- 2026-11-13: `mtlxrender/bsdf.c` matches LightRT `75d0165` for the
  specular-weighted OpenPBR transmission IOR and refraction tests.
- 2026-11-13: `mtlxrender/bsdf.c` matches LightRT `7216cae` for
  OpenPBR glass reflection and interior IOR handling.
- 2026-11-13: `mtlxrender/bsdf.c` matches LightRT `23d21ed` for
  visible-normal GGX sampling and masking of rough OpenPBR transmission.
- 2026-11-13: `mtlxrender/bsdf.c` matches LightRT `397cf47` for
  OpenPBR coat tint, darkening and throughput on transmission.
- 2026-11-13: `mtlxrender/bsdf.c` matches LightRT `c317a90` for
  OpenPBR Zeltner fuzz response and underlying-layer throughput.
- 2026-11-13: `mtlxrender/bsdf.c` matches LightRT `fe231e6` for OpenPBR
  visible-normal base-reflection sampling and its matching PDF. The upstream
  glass furnace test covers both interface sides and a grazing-weight regression.
- 2026-11-13: `mtlxrender/bsdf.{c,h}` matches LightRT `3fcc2c0` for
  evaluable rough OpenPBR transmission and its visible-normal MIS density.
- 2026-11-13: `mtlxrender/mtlx_eval.c` matches LightRT `3d3db05` for
  boolean-output conditional nodes.
- 2026-11-13: `mtlxrender/mtlx_eval.c` matches LightRT `df64395` for
  MaterialX range reciprocal gamma, per-channel remapping and optional clamp.
- 2026-11-13: `mtlxrender/mtlx_eval.c` matches LightRT `adaf32c` for
  MaterialX place2d reference rotation, offset and operation order.
- 2026-11-13: `mtlxrender/mtlx_eval.c` matches LightRT `bda215a` for
  MaterialX colorcorrect luma, gamma and input defaults.
- 2026-11-14: `mtlxrender/{mtlx_eval.c,mtlx_eval.h}` matches LightRT
  `21d7c2d` for model-space point, direction and normal transforms, including
  normal normalization for identity/same-space transforms.
- 2026-11-14: `mtlxrender/mtlx_doc.c` matches LightRT `f2bf750` for accepting
  model-space `geompropdef` defaults; its 81-case node-truth regression evaluates
  the implicit position node through the supplied world-to-model transform.
- 2026-11-14: `mtlxrender/{mtlx_doc.c,mtlx_eval.c,mtlx_eval.h}` matches
  LightRT `4a7c3c0` for nonnegative geometry indices and an indexed texcoord
  callback, with UV0 fallback when the renderer cannot sample the requested set.
- 2026-11-14: `mtlxrender/{mtlx_doc.c,mtlx_eval.c,mtlx_eval.h}` matches
  LightRT `4a7c3c0` for nonnegative geometry indices and an indexed texcoord
  callback, with UV0 fallback when the renderer cannot sample the requested set.
- 2026-12-23: Added LightRT's sparse volume path tracing (local LightRT `main` after
  `941fcdd`): `mtlxrender/{light_volume.h,vdb_volume.*,vdb_material.*}` and the spectral
  files they include (`spectral.h`, `spectral_color.h`, `spectral_*.inc`, `spectrum_*`),
  unchanged. `mtlx_doc` reads spectrum inputs (`MV_SPECTRUM`) and `mtlx_eval` has
  `mtlx_eval_begin` and `mtlx_eval_input`, both as in LightRT.
- 2026-12-24: `mtlxrender/{light_volume.h,vdb_volume.*}` match LightRT `3b4cc71`: flames are
  sampled like lamps (`LvFlame`, `lv_flame_sample`; `lv_track` takes the weight of the light
  that a ray finds by itself).
