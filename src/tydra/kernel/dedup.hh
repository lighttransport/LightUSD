// SPDX-License-Identifier: Apache-2.0
// Pure total corner deduplication by point bucket + caller equality.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace lightusd { namespace tydra { namespace kernel {

struct DedupOptions {
  bool deduplicate = true;
  size_t max_candidates_per_point = 16;
};

struct DedupResult {
  bool ok = true;
  std::vector<uint32_t> indices;         // per input corner -> unique id
  std::vector<uint32_t> unique_corners;  // unique id -> first input corner
};

// Core of BuildVertexIndices' welding loop. `equal(a, b)` compares the
// already-resolved attribute values of input corners a and b; callers validate
// indices first. Stable: first-seen corner wins.
DedupResult DedupCorners(const std::vector<uint32_t>& point_ids,
                         const DedupOptions& options,
                         const std::function<bool(size_t, size_t)>& equal);

}}} // namespace lightusd::tydra::kernel
