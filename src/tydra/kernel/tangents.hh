// SPDX-License-Identifier: Apache-2.0
// Pure total Lengyel per-vertex tangent frame.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace lightusd { namespace tydra { namespace kernel {

struct TangentInput {
  std::vector<float> points;                 // xyz per point
  std::vector<float> normals;                // xyz per point
  std::vector<float> texcoords_0;            // xy per point
  std::vector<uint32_t> triangulated_indices; // 3 per triangle
};

struct TangentResult {
  bool ok = true;
  std::vector<float> tangents;  // xyzw per point (w = handedness)
};

// Mirrors the Lengyel branch of RenderSceneConverter::ComputeVertexTangents:
// sdir/tdir accumulation, Gram-Schmidt against normal, handedness from
// dot(cross(n,t), bitangent). Degenerate t -> (1,0,0). OOB triangles skipped.
// Total; false only when arrays are not the expected per-point sizes.
TangentResult ComputeVertexTangentsLengyel(const TangentInput& in);

}}} // namespace lightusd::tydra::kernel
