// SPDX-License-Identifier: Apache-2.0
// Pure total skin-influence normalization / top-N bone reduction.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace lightusd { namespace tydra { namespace kernel {

struct InfluenceInput {
  size_t point_count = 0;
  size_t influences_per_vertex = 0;
  std::vector<int32_t> joint_indices;
  std::vector<float> joint_weights;
};

struct InfluenceResult {
  bool ok = true;
  size_t influences_per_vertex = 0;
  std::vector<int32_t> joint_indices;
  std::vector<float> joint_weights;
};

// Per-point: clamp negative weights to 0, divide by the clamped sum; a
// non-finite/zero sum yields weight 1 on the first influence and 0 elsewhere.
// Total: false on size mismatch/overflow.
InfluenceResult NormalizeInfluences(const InfluenceInput& in);

// Stable descending top-`target` reduction, then normalization (same rule as
// the converter's `enable_bone_reduction` branch).
InfluenceResult ReduceInfluences(const InfluenceInput& in, size_t target);

}}} // namespace lightusd::tydra::kernel
