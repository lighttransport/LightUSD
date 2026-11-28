// SPDX-License-Identifier: Apache-2.0
#include "dedup.hh"

#include <limits>
#include <unordered_map>

namespace lightusd { namespace tydra { namespace kernel {

DedupResult DedupCorners(const std::vector<uint32_t>& point_ids,
                         const DedupOptions& options,
                         const std::function<bool(size_t, size_t)>& equal) {
  DedupResult out;
  if (options.deduplicate && !equal) { out.ok = false; return out; }
  out.indices.resize(point_ids.size());
  out.unique_corners.reserve(point_ids.size());
  std::unordered_map<uint32_t, std::vector<uint32_t>> buckets;
  for (size_t i = 0; i < point_ids.size(); ++i) {
    const uint32_t point = point_ids[i];
    uint32_t id = (std::numeric_limits<uint32_t>::max)();
    auto& bucket = buckets[point];
    if (options.deduplicate) {
      for (uint32_t candidate : bucket) {
        const uint32_t source = out.unique_corners[candidate];
        if (equal(i, source)) { id = candidate; break; }
      }
    }
    if (id == (std::numeric_limits<uint32_t>::max)()) {
      if (out.unique_corners.size() >=
          static_cast<size_t>((std::numeric_limits<uint32_t>::max)())) {
        out.ok = false;
        out.indices.clear();
        out.unique_corners.clear();
        return out;
      }
      id = static_cast<uint32_t>(out.unique_corners.size());
      out.unique_corners.push_back(static_cast<uint32_t>(i));
      if (options.deduplicate &&
          bucket.size() < options.max_candidates_per_point) {
        bucket.push_back(id);
      }
    }
    out.indices[i] = id;
  }
  return out;
}

}}} // namespace lightusd::tydra::kernel
