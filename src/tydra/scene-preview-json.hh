// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "core/minijson.hh"
#include <filesystem>

namespace lightusd::tydra::preview_detail {
minijson::Value ReadPreviewJson(const std::filesystem::path& path,
                               size_t limit = 64u << 20);

template <class Range>
minijson::Value JsonArray(const Range& items) {
  auto out = minijson::Value::array();
  out.reserve(items.size());
  for (const auto& item : items) out.push_back(item);
  return out;
}
}  // namespace lightusd::tydra::preview_detail
