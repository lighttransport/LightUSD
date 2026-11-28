// SPDX-License-Identifier: Apache-2.0
// Pure total area-weighted vertex normals from canonical triangles.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace lightusd { namespace tydra { namespace kernel {

struct NormalInput {
  std::vector<float> points;                 // xyz interleaved
  std::vector<uint32_t> triangulated_indices; // 3 per triangle
};

struct NormalResult {
  bool ok = true;
  std::vector<float> normals;  // xyz per point; unit or (0,1,0) fallback
};

// Mirrors RenderSceneConverter::ComputeVertexNormals:
// area-weighted face-normal accumulation, OOB triangles skipped, zero-length
// result -> (0,1,0). Total; false only when points/indices are not triples.
NormalResult ComputeVertexNormals(const NormalInput& in);

}}} // namespace lightusd::tydra::kernel
