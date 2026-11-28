// SPDX-License-Identifier: Apache-2.0
// Pure total blend-shape / morph offset remap to a deduplicated vertex order.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace lightusd { namespace tydra { namespace kernel {

struct MorphInput {
  size_t source_point_count = 0;
  std::vector<uint32_t> point_indices;   // empty = dense
  std::vector<float> point_offsets;      // xyz per element
  std::vector<float> normal_offsets;     // xyz per element (optional)
  std::vector<std::vector<float>> inbetween_offsets; // same element count
};

struct MorphOutput {
  bool ok = true;
  std::vector<uint32_t> point_indices;   // sparse only, indexes output vertices
  std::vector<float> point_offsets;
  std::vector<float> normal_offsets;
  std::vector<std::vector<float>> inbetween_offsets;
};

// Remaps offsets from authored point numbering to `unique_points` (old point
// id per deduplicated vertex, in output order). Sparse targets carry the
// output vertex index for every emitted element. Total: malformed sizes,
// duplicate/out-of-range sparse indices => ok=false, no output.
MorphOutput RemapMorphOffsets(const MorphInput& in,
                              const std::vector<uint32_t>& unique_points);

}}} // namespace lightusd::tydra::kernel
