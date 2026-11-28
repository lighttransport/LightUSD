// SPDX-License-Identifier: Apache-2.0
#include "skinning.hh"

#include <algorithm>
#include <cmath>
#include <utility>

namespace lightusd { namespace tydra { namespace kernel {
namespace {

bool SizeValid(const InfluenceInput& in) {
  if (in.influences_per_vertex == 0) return in.point_count == 0;
  if (in.point_count > (SIZE_MAX / in.influences_per_vertex)) return false;
  const size_t expected = in.point_count * in.influences_per_vertex;
  return in.joint_indices.size() == expected &&
         in.joint_weights.size() == expected;
}

void NormalizeRow(const InfluenceInput& in, size_t point, size_t width,
                  int32_t* out_indices, float* out_weights) {
  const size_t src = point * in.influences_per_vertex;
  float sum = 0.0f;
  for (size_t i = 0; i < width; ++i) {
    const float w = in.joint_weights[src + i];
    if (std::isfinite(w) && w > 0.0f) sum += w;
  }
  for (size_t i = 0; i < width; ++i) {
    out_indices[i] = in.joint_indices[src + i];
    const float w = in.joint_weights[src + i];
    const float clamped = (std::isfinite(w) && w > 0.0f) ? w : 0.0f;
    out_weights[i] = (sum > 0.0f) ? clamped / sum : (i == 0 ? 1.0f : 0.0f);
  }
}

}  // namespace

InfluenceResult NormalizeInfluences(const InfluenceInput& in) {
  InfluenceResult out;
  out.influences_per_vertex = in.influences_per_vertex;
  if (!SizeValid(in)) { out.ok = false; return out; }
  const size_t width = in.influences_per_vertex;
  if (in.point_count > (SIZE_MAX / width)) { out.ok = false; return out; }
  const size_t total = in.point_count * width;
  out.joint_indices.resize(total);
  out.joint_weights.resize(total);
  for (size_t p = 0; p < in.point_count; ++p) {
    NormalizeRow(in, p, width, &out.joint_indices[p * width],
                 &out.joint_weights[p * width]);
  }
  return out;
}

InfluenceResult ReduceInfluences(const InfluenceInput& in, size_t target) {
  InfluenceResult out;
  if (!SizeValid(in) || target == 0) { out.ok = false; return out; }
  const size_t width = in.influences_per_vertex;
  const size_t keep = std::min(target, width);
  out.influences_per_vertex = keep;
  if (in.point_count > (SIZE_MAX / keep)) { out.ok = false; return out; }
  out.joint_indices.resize(in.point_count * keep);
  out.joint_weights.resize(in.point_count * keep);
  std::vector<std::pair<float, int32_t>> ranked(width);
  for (size_t p = 0; p < in.point_count; ++p) {
    const size_t src = p * width;
    for (size_t i = 0; i < width; ++i) {
      ranked[i] = {in.joint_weights[src + i], in.joint_indices[src + i]};
    }
    std::stable_sort(ranked.begin(), ranked.end(),
                     [](const auto& a, const auto& b) { return a.first > b.first; });
    float sum = 0.0f;
    for (size_t i = 0; i < keep; ++i) {
      const float w = ranked[i].first;
      if (std::isfinite(w) && w > 0.0f) sum += w;
    }
    for (size_t i = 0; i < keep; ++i) {
      const size_t dst = p * keep + i;
      out.joint_indices[dst] = ranked[i].second;
      const float w = ranked[i].first;
      const float clamped = (std::isfinite(w) && w > 0.0f) ? w : 0.0f;
      out.joint_weights[dst] =
          (sum > 0.0f) ? clamped / sum : (i == 0 ? 1.0f : 0.0f);
    }
  }
  return out;
}

}}} // namespace lightusd::tydra::kernel
