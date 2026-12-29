// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "c/offset-index.h"

namespace lightusd::detail {
// Preserve the library's operator new policy for required allocations.
extern const lu_row_allocator RowAllocator;

class OffsetIndex {
 public:
  OffsetIndex() = default;
  ~OffsetIndex();
  OffsetIndex(const OffsetIndex&);
  OffsetIndex& operator=(const OffsetIndex&);
  OffsetIndex(OffsetIndex&& other) noexcept;
  OffsetIndex& operator=(OffsetIndex&& other) noexcept;
  bool empty() const { return !index_.count; }
  size_t bytes() const { return lu_offset_bytes(&index_); }
  void clear();
  void reserve(size_t count);
  uint32_t find(uint64_t hash, lu_offset_match match, const void* owner,
                const void* key) const;
  void assign(uint64_t hash, uint32_t row, lu_offset_match match = nullptr,
              const void* owner = nullptr, const void* key = nullptr,
              bool replace = true);
  void erase(uint64_t hash, lu_offset_match match, const void* owner,
             const void* key);
 private:
  lu_offset_index index_{};
};
}  // namespace lightusd::detail
