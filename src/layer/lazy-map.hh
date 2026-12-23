// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
//
// LightUSD - a std::unordered_map that costs one pointer while unused.

#ifndef LIGHTUSD_LAYER_LAZY_MAP_HH_
#define LIGHTUSD_LAYER_LAZY_MAP_HH_

#include <cstddef>
#include <memory>
#include <unordered_map>
#include <utility>

namespace lightusd {

/// The subset of the std::unordered_map API that PrimSpec's cold data uses.
/// Reads never allocate; the map is created by the first operator[].
template <typename K, typename V>
class LazyMap {
 public:
  using map_type = std::unordered_map<K, V>;
  using iterator = typename map_type::iterator;
  using const_iterator = typename map_type::const_iterator;

  LazyMap() = default;
  LazyMap(const LazyMap& o)
      : m_(o.empty() ? nullptr : new map_type(*o.m_)) {}
  LazyMap(LazyMap&&) noexcept = default;
  LazyMap& operator=(const LazyMap& o) {
    if (this != &o) m_.reset(o.empty() ? nullptr : new map_type(*o.m_));
    return *this;
  }
  LazyMap& operator=(LazyMap&&) noexcept = default;

  /// The contents (a shared empty map while unallocated).
  const map_type& get() const {
    static const map_type kEmpty;
    return m_ ? *m_ : kEmpty;
  }

  bool empty() const { return !m_ || m_->empty(); }
  std::size_t size() const { return m_ ? m_->size() : 0; }
  std::size_t count(const K& key) const { return m_ ? m_->count(key) : 0; }
  const_iterator begin() const { return get().begin(); }
  const_iterator end() const { return get().end(); }
  const_iterator find(const K& key) const { return get().find(key); }
  // Unallocated: value-initialized iterators, which compare equal.
  iterator begin() { return m_ ? m_->begin() : iterator(); }
  iterator end() { return m_ ? m_->end() : iterator(); }
  iterator find(const K& key) { return m_ ? m_->find(key) : iterator(); }
  V& operator[](const K& key) {
    if (!m_) m_.reset(new map_type());
    return (*m_)[key];
  }
  std::size_t erase(const K& key) { return m_ ? m_->erase(key) : 0; }
  iterator erase(iterator it) { return m_->erase(it); }

 private:
  std::unique_ptr<map_type> m_;
};

}  // namespace lightusd

#endif  // LIGHTUSD_LAYER_LAZY_MAP_HH_
