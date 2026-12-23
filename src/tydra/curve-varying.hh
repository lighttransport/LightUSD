// SPDX-License-Identifier: Apache-2.0
// Copyright 2026-Present Light Transport Entertainment Inc.
//
// Varying primvars of pinned cubic (bspline / catmullRom) BasisCurves.
//
// Pinned curves are drawn like Storm does: the end points are repeated (twice
// for bspline, once for catmullRom), not reflected as the USD schema describes.
// A curve of n points then has n + 2 * dup - 3 spans. Authored varying data has
// one of two sizes per curve, neither of which is that span count plus one for
// bspline:
//   n                 the USD schema (n - 1 segments, one value per point)
//   max(n - 4, 0) + 2 Storm, which counts the curve as if it were nonperiodic
// Both are mapped to one value per span end, so consumers can interpolate
// linearly over a span: the value of the control point the span end belongs to.
#ifndef LIGHTUSD_TYDRA_CURVE_VARYING_HH_
#define LIGHTUSD_TYDRA_CURVE_VARYING_HH_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace lightusd {
namespace tydra {

// For every span end of every curve, the index of its authored varying element.
// Curves with fewer than two points keep their n elements. Returns false when
// `elements` is neither the schema's nor Storm's total (the schema wins a tie).
template <typename Count>
bool BuildPinnedVaryingMap(const Count* counts, size_t num_curves, bool bspline,
                           size_t elements, std::vector<uint32_t>* map) {
  const auto points = [&](size_t c) {
    return counts[c] > 0 ? static_cast<size_t>(counts[c]) : size_t(0);
  };
  const auto storm_count = [](size_t n) {
    return n < 2 ? n : (n > 4 ? n - 4 : 0) + 2;
  };
  size_t schema_total = 0, storm_total = 0;
  for (size_t c = 0; c < num_curves; ++c) {
    schema_total += points(c);
    storm_total += storm_count(points(c));
  }
  map->clear();
  const bool storm = elements != schema_total;
  if (storm && elements != storm_total) return false;
  const size_t lead = bspline ? 1 : 0;  // span ends before the one at point 0
  size_t base = 0;
  for (size_t c = 0; c < num_curves; ++c) {
    const size_t n = points(c);
    const size_t ends = n < 2 ? n : n + 2 * lead;
    for (size_t e = 0; e < ends; ++e) {
      size_t i = std::min(e > lead ? e - lead : 0, n - 1);  // control point
      if (storm && n >= 2)
        i = std::min(i > 0 ? i - 1 : 0, storm_count(n) - 1);
      map->push_back(static_cast<uint32_t>(base + i));
    }
    base += storm ? storm_count(n) : n;
  }
  return true;
}

// Applies such a map to `dim`-component tuples.
inline std::vector<float> GatherTuples(const float* values, size_t dim,
                                       const std::vector<uint32_t>& map) {
  std::vector<float> out;
  out.reserve(map.size() * dim);
  for (uint32_t i : map)
    out.insert(out.end(), values + size_t(i) * dim, values + (size_t(i) + 1) * dim);
  return out;
}

}  // namespace tydra
}  // namespace lightusd

#endif  // LIGHTUSD_TYDRA_CURVE_VARYING_HH_
