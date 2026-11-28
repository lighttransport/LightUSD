// SPDX-License-Identifier: Apache-2.0
#include "material-binding.hh"

#include <algorithm>

namespace lightusd { namespace tydra { namespace kernel {

std::vector<MaterialSubset> RemapMaterialSubsetsToTriangles(
    const std::vector<MaterialSubset>& face_subsets,
    const std::vector<uint32_t>& face_triangle_offsets) {
  std::vector<MaterialSubset> out;
  if (face_triangle_offsets.size() < 2) return out;
  const uint32_t nfaces =
      static_cast<uint32_t>(face_triangle_offsets.size() - 1);
  for (uint32_t i = 1; i < face_triangle_offsets.size(); ++i) {
    if (face_triangle_offsets[i] < face_triangle_offsets[i - 1]) return out;
  }
  out.reserve(face_subsets.size());
  for (const MaterialSubset& ms : face_subsets) {
    if (ms.face_start >= nfaces) continue;
    const uint32_t face_end =
        std::min<uint32_t>(ms.face_start + ms.face_count, nfaces);
    const uint32_t tri_start = face_triangle_offsets[ms.face_start];
    const uint32_t tri_count = face_triangle_offsets[face_end] - tri_start;
    if (tri_count == 0) continue;
    out.push_back(MaterialSubset{tri_start, tri_count, ms.material_id, ms.name});
  }
  return out;
}

}}} // namespace lightusd::tydra::kernel
