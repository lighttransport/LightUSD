// SPDX-License-Identifier: Apache-2.0
// lusdview --subd-direct: GPU-API independent packing of one mesh's
// limit-surface patches (DrawSubdCPU) into the 32-bit word buffer that the
// Vulkan ray-query shader (vk/shaders/raytrace.comp) and the HIP trace kernel
// (raytracer_kernel_src.txt, LU_SUBD_DIRECT) read, plus the axis-aligned boxes
// of the patch sub-rectangles that their BVHs are built over.
//
// Each box bounds one dyadic sub-rectangle of one patch (object space): a
// patch whose box is loose -- long, thin or curved -- is split by de Casteljau
// until splitting no longer tightens it, so the BVH culls most misses before
// the Bezier-clipping kernel runs. Only (patch, rectangle) is stored per box;
// the tracer crops the patch to the rectangle on the fly and reports the hit
// as a hit on the cage triangle holding the hit's face parameter.
//
// Word buffer layout (32-bit words, offsets in words):
//   [0] patch  [1] triFace  [2] prims  [3] wcp (0 = none)  [4] records
//   [5] faceStart  [6] faceTris  [7] triSlots
//   [8] eps0 (float)  [9] eps_cone  [10] uv_margin  [11] max_level (int)
//   [12] root_abs (float)  [13] npatches  [14] nfaces  [15] ntri
//   [16] facePatchStart  [17] facePatches  [18] reserved (0)
//   [19] kind: 0 = subd patches, 1 = ribbon segments (BuildRibbonWords)
//   patch:     48 floats per patch (object-space Bezier control points)
//   triFace:   per cage triangle, its base face
//   prims:     (patch id, rectangle code) per box; the code packs u level
//              (3 bits), u index (7), v level (3), v index (7):
//              u in [iu, iu+1] / 2^lu, v likewise
//   wcp:       transition-edge bits, 4 patches per word
//   records:   8 words per patch: face, subface | corners << 16, origin.xy,
//              du.xy, dv.xy (face parameter = origin + u*du + v*dv)
//   faceStart: nfaces+1 offsets into faceTris (cage triangles of each face)
//   triSlots:  per cage triangle, the face-corner slot of its 3 vertices
//              (8 bits each)
//   facePatchStart: nfaces+1 offsets into facePatches (patches of each face)
// Keep in sync with raytrace.comp (SUBD_*) and the HIP kernel (luSubd*).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "render-material/gpu_scene.hh"

namespace lusdview {

constexpr uint32_t kSubdHeaderWords = 20;

// Blob kind (word 19) of the --moving-curves proxy: one box, traced by the tree
// in the kernel global luCv.
constexpr uint32_t kSubdKindMoving = 3;

struct SubdWordsBuild {
  std::vector<uint32_t> words;
  std::vector<float> aabbs;  // 6 floats per box: min.xyz, max.xyz
  uint32_t boxCount{0};
  size_t patchCount{0};
};

// Packs `sd` for a mesh with `ntri` cage triangles. Returns false (with a
// reason in *why) when the patch table does not match the cage or the patch
// image cannot be built; the caller then traces the control cage.
bool BuildMovingWords(const float box[6], SubdWordsBuild* out);
bool BuildSubdWords(const DrawSubdCPU& sd, size_t ntri, SubdWordsBuild* out,
                    std::string* why);

// --ribbon-curves: the same container for analytic ribbon segments
// (DrawRibbonCPU; segment k is proxy triangle k). Header: [0] segments
// (11 floats each; 15 when oriented), [2] prims as (segment, 0xFFFFFFFF),
// [13] segment count, [19] kind = 1 (ray-facing) or 2 (oriented); one box
// per segment.
constexpr uint32_t kSubdKindPatch = 0, kSubdKindRibbon = 1, kSubdKindOrientedRibbon = 2;
constexpr uint32_t kRibbonPrimCode = 0xFFFFFFFFu;
bool BuildRibbonWords(const DrawRibbonCPU& rb, size_t ntri, SubdWordsBuild* out,
                      std::string* why);

}  // namespace lusdview
