// SPDX-License-Identifier: Apache-2.0
#include "morph.hh"

#include <unordered_map>

namespace lightusd { namespace tydra { namespace kernel {

MorphOutput RemapMorphOffsets(const MorphInput& in,
                              const std::vector<uint32_t>& unique_points) {
  MorphOutput out;
  const bool sparse = !in.point_indices.empty();
  const size_t elements = sparse ? in.point_indices.size() : in.source_point_count;
  if (in.point_offsets.size() % 3 != 0 ||
      in.point_offsets.size() / 3 != elements ||
      (!in.normal_offsets.empty() &&
       (in.normal_offsets.size() % 3 != 0 ||
        in.normal_offsets.size() / 3 != elements))) {
    out.ok = false;
    return out;
  }
  for (const auto& ib : in.inbetween_offsets) {
    if (ib.size() != in.point_offsets.size()) {
      out.ok = false;
      return out;
    }
  }
  std::unordered_map<uint32_t, size_t> sparse_map;
  if (sparse) {
    sparse_map.reserve(in.point_indices.size());
    for (size_t i = 0; i < in.point_indices.size(); ++i) {
      if (in.point_indices[i] >= in.source_point_count ||
          !sparse_map.emplace(in.point_indices[i], i).second) {
        out.ok = false;
        return out;
      }
    }
  }
  out.inbetween_offsets.resize(in.inbetween_offsets.size());
  for (size_t v = 0; v < unique_points.size(); ++v) {
    const uint32_t point = unique_points[v];
    size_t slot = point;
    if (sparse) {
      const auto it = sparse_map.find(point);
      if (it == sparse_map.end()) continue;
      slot = it->second;
      out.point_indices.push_back(static_cast<uint32_t>(v));
    } else {
      if (point >= in.source_point_count) {
        out.ok = false;
        return out;
      }
    }
    for (size_t c = 0; c < 3; ++c) {
      out.point_offsets.push_back(in.point_offsets[slot * 3 + c]);
      if (!in.normal_offsets.empty()) {
        out.normal_offsets.push_back(in.normal_offsets[slot * 3 + c]);
      }
      for (size_t j = 0; j < in.inbetween_offsets.size(); ++j) {
        out.inbetween_offsets[j].push_back(in.inbetween_offsets[j][slot * 3 + c]);
      }
    }
  }
  return out;
}

}}} // namespace lightusd::tydra::kernel
