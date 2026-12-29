// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "core/offset-index.hh"
#include "layer/layer.hh"
#include <functional>

namespace lightusd::detail {
// Supply the current pool on every call so reallocation during composition
// never invalidates a key. Erase before changing a path or reordering rows.
inline int MatchPrimPath(const void* owner, uint32_t row, const void* key) {
  return (*static_cast<const PrimStorage*>(owner))[row].path().str() ==
         *static_cast<const std::string*>(key);
}

inline uint32_t FindPrimPath(const OffsetIndex& index,
                             const PrimStorage& prims,
                             const std::string& path) {
  return index.find(std::hash<std::string>{}(path), MatchPrimPath,
                    &prims, &path);
}

inline void IndexPrimPath(OffsetIndex& index, const PrimStorage& prims,
                          uint32_t row, bool replace) {
  const auto& path = prims[row].path().str();
  index.assign(std::hash<std::string>{}(path), row, MatchPrimPath,
               &prims, &path, replace);
}
}  // namespace lightusd::detail
