// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "core/offset-index.hh"
#include <cstddef>
#include <exception>
#include <iterator>
#include <new>
#include <type_traits>
#include <utility>

namespace lightusd::detail {
// Move-only owner for nontrivial objects in the C11 row store. Stable pools
// allocate a complete first block because PCP pins references from row zero.
template<class T, size_t Block, bool Stable = false>
class RowPool {
  static_assert(Block && (Block & (Block - 1)) == 0);
  static_assert(std::is_nothrow_move_constructible<T>::value);
  static_assert(alignof(T) <= alignof(std::max_align_t));
  lu_rows rows_{};
  size_t size_ = 0;

  static void relocate(void* dst, void* src, size_t n) {
    for (size_t i = 0; i < n; ++i) {
      auto* p = reinterpret_cast<T*>(static_cast<unsigned char*>(src) + i * sizeof(T));
      new (static_cast<unsigned char*>(dst) + i * sizeof(T)) T(std::move(*p));
      p->~T();
    }
  }
  void* address(size_t i) const { return lu_row_at(&rows_, i, sizeof(T), Block); }

 public:
  RowPool() = default;
  RowPool(const RowPool&) = delete;
  RowPool& operator=(const RowPool&) = delete;
  RowPool(RowPool&& other) noexcept { swap(other); }
  RowPool& operator=(RowPool&& other) noexcept {
    RowPool tmp(std::move(other));
    swap(tmp);
    return *this;
  }
  ~RowPool() {
    clear();
    lu_rows_destroy(&rows_, Block, &RowAllocator);
  }
  void swap(RowPool& other) noexcept {
    std::swap(rows_, other.rows_);
    std::swap(size_, other.size_);
  }
  size_t size() const { return size_; }
  size_t capacity() const { return rows_.capacity; }
  size_t bytes() const { return lu_rows_bytes(&rows_, sizeof(T), Block); }
  bool empty() const { return !size_; }
  T& operator[](size_t i) { return *static_cast<T*>(address(i)); }
  const T& operator[](size_t i) const { return *static_cast<const T*>(address(i)); }
  void clear() {
    while (size_) (*this)[--size_].~T();
  }
  void reserve(size_t n) {
    if (n <= capacity()) return;
    if (Stable && n < Block) n = Block;
    // Required allocations use operator new. Reject impossible byte counts
    // before allowing any placement construction outside the reserved rows.
    if (!lu_rows_reserve(&rows_, size_, n, sizeof(T), Block, relocate, &RowAllocator))
      std::terminate();
  }
  void resize(size_t n) {
    reserve(n);
    while (size_ < n) {
      new (address(size_)) T();
      ++size_;
    }
    while (size_ > n) (*this)[--size_].~T();
  }
  template<class... Args>
  void emplace_back(Args&&... args) {
    if (size_ == capacity()) {
      size_t next = size_ + 1;
      if (size_ && size_ < Block) next = size_ <= Block / 2 ? size_ * 2 : Block;
      reserve(next);
    }
    new (address(size_)) T(std::forward<Args>(args)...);
    ++size_;
  }
  void push_back(T&& value) {
    // value may itself be in the first allocation being relocated.
    if (size_ == capacity() && size_ && size_ < Block) {
      T saved(std::move(value));
      emplace_back(std::move(saved));
    } else {
      emplace_back(std::move(value));
    }
  }

  template<bool Const>
  struct Cursor {
    using iterator_category = std::forward_iterator_tag;
    using value_type = T;
    using difference_type = std::ptrdiff_t;
    using reference = std::conditional_t<Const, const T&, T&>;
    using pointer = std::conditional_t<Const, const T*, T*>;
    std::conditional_t<Const, const RowPool*, RowPool*> pool = nullptr;
    size_t row = 0;
    reference operator*() const { return (*pool)[row]; }
    pointer operator->() const { return &**this; }
    Cursor& operator++() { ++row; return *this; }
    Cursor operator++(int) { auto old = *this; ++*this; return old; }
    bool operator==(Cursor b) const { return pool == b.pool && row == b.row; }
    bool operator!=(Cursor b) const { return !(*this == b); }
  };
  using iterator = Cursor<false>;
  using const_iterator = Cursor<true>;
  iterator begin() { return {this, 0}; }
  iterator end() { return {this, size_}; }
  const_iterator begin() const { return {this, 0}; }
  const_iterator end() const { return {this, size_}; }
};
}  // namespace lightusd::detail
