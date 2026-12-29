// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "c/stable-sort.h"
#include <utility>
#include <vector>

namespace lightusd::detail {
// Only the comparison and typed swap depend on the element type.
template<class T, class Less>
void StableSort(std::vector<T>& rows, Less less) {
  struct Range {
    T* data;
    Less compare;
  } range{rows.data(), std::move(less)};
  lu_stable_sort(&range, rows.size(),
      [](const void* p, size_t i, size_t j) -> int {
        const auto& r = *static_cast<const Range*>(p);
        return r.compare(r.data[i], r.data[j]);
      },
      [](void* p, size_t i, size_t j) {
        auto* data = static_cast<Range*>(p)->data;
        using std::swap;
        swap(data[i], data[j]);
      });
}
}  // namespace lightusd::detail
