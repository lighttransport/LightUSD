// SPDX-License-Identifier: Apache-2.0
// Pure material-subset (GeomSubset) remap from face space to triangle space.
#pragma once

#include <cstdint>
#include <vector>

#include "triangulate.hh"

namespace lightusd { namespace tydra { namespace kernel {

// Remaps consecutive face ranges through a monotonic face_triangle_offsets
// prefix-sum table (size nfaces+1; last == triangle count). Subsets that fall
// entirely in a zero-triangle face (hole/degenerate) are dropped. Total:
// invalid/short offsets yield an empty result, never UB.
std::vector<MaterialSubset> RemapMaterialSubsetsToTriangles(
    const std::vector<MaterialSubset>& face_subsets,
    const std::vector<uint32_t>& face_triangle_offsets);

}}} // namespace lightusd::tydra::kernel
