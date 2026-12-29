// SPDX-License-Identifier: Apache-2.0
#include "core/stable-sort.hh"
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

int main() {
  using Row = std::pair<uint32_t, size_t>;
  uint32_t state = 42;
  // Check both sides of the insertion threshold, odd lengths, large equal
  // ranges and adversarial interleaving across the merge boundary.
  for (size_t n = 0; n <= 8192; n = n < 100 ? n + 1 : n * 2) {
    for (unsigned mode = 0; mode < 5; ++mode) {
      std::vector<Row> rows;
      for (size_t i = 0; i < n; ++i) {
        state = state * 1664525u + 1013904223u;
        const uint32_t key = mode == 0 ? 1u :
            mode == 1 ? static_cast<uint32_t>(i) :
            mode == 2 ? static_cast<uint32_t>(n - i) :
            mode == 3 ? static_cast<uint32_t>((i * 2) % (n | 1)) : state % 23;
        rows.emplace_back(key, i);
      }
      const auto less = [](const Row& a, const Row& b) { return a.first < b.first; };
      auto expected = rows;
      std::stable_sort(expected.begin(), expected.end(), less);
      lightusd::detail::StableSort(rows, less);
      assert(rows == expected);
    }
  }
  std::vector<std::unique_ptr<int>> owned;
  for (int i = 0; i < 257; ++i) owned.push_back(std::make_unique<int>(i));
  const int groups = 7;
  lightusd::detail::StableSort(owned, [groups](const auto& a, const auto& b) {
    return *a % groups > *b % groups;
  });
  size_t at = 0;
  for (int g = groups - 1; g >= 0; --g)
    for (int i = g; i < 257; i += groups) assert(*owned[at++] == i);
}
