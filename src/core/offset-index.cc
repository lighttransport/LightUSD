// SPDX-License-Identifier: Apache-2.0
#include "offset-index.hh"
#include <new>
#include <utility>

namespace lightusd::detail {
const lu_row_allocator RowAllocator = {
    [](size_t bytes) { return ::operator new(bytes); },
    [](void* ptr) { ::operator delete(ptr); }};

OffsetIndex::~OffsetIndex() { lu_offset_destroy(&index_, &RowAllocator); }
OffsetIndex::OffsetIndex(const OffsetIndex& other) {
  lu_offset_copy(&index_, &other.index_, &RowAllocator);
}
OffsetIndex& OffsetIndex::operator=(const OffsetIndex& other) {
  lu_offset_copy(&index_, &other.index_, &RowAllocator);
  return *this;
}
OffsetIndex::OffsetIndex(OffsetIndex&& other) noexcept
    : index_(std::exchange(other.index_, {})) {}
OffsetIndex& OffsetIndex::operator=(OffsetIndex&& other) noexcept {
  if (this != &other) {
    lu_offset_destroy(&index_, &RowAllocator);
    index_ = std::exchange(other.index_, {});
  }
  return *this;
}

void OffsetIndex::clear() { lu_offset_clear(&index_); }
void OffsetIndex::reserve(size_t count) {
  lu_offset_reserve(&index_, count, &RowAllocator);
}
uint32_t OffsetIndex::find(uint64_t hash, lu_offset_match match,
                           const void* owner, const void* key) const {
  return lu_offset_find(&index_, hash, match, owner, key);
}
void OffsetIndex::assign(uint64_t hash, uint32_t row, lu_offset_match match,
                         const void* owner, const void* key, bool replace) {
  lu_offset_assign(&index_, hash, row, match, owner, key, replace, &RowAllocator);
}
void OffsetIndex::erase(uint64_t hash, lu_offset_match match,
                        const void* owner, const void* key) {
  lu_offset_erase(&index_, hash, match, owner, key);
}
}  // namespace lightusd::detail
