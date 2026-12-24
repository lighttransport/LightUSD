// SPDX-License-Identifier: Apache-2.0
#pragma once
// usdFBX document parser: binary FBX 6.x/7.x (32- and 64-bit record
// offsets, zlib-compressed arrays) and ASCII FBX 6.x/7.x into one node tree.
//
// The tree is flat (an arena of nodes and properties); strings and arrays
// reference the input buffer, which must outlive the Document. Arrays are
// decoded on demand by the typed accessors, each charged against the
// document's memory budget. Parsing is iterative; nesting depth, node count
// and property count are bounded.
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace lightusd {
namespace fbx {

struct Limits {
  size_t max_memory = SIZE_MAX;  // node tree + decoded arrays
  size_t max_depth = 64;         // node nesting
};

// Saturating conversions (out-of-range float -> integer/float casts are
// undefined behaviour; hostile files must not reach them).
inline int64_t SatInt(double d) {
  if (!(d == d)) return 0;
  if (d >= 9.2e18) return INT64_MAX;
  if (d <= -9.2e18) return INT64_MIN;
  return int64_t(d);
}
inline float SatFloat(double d) {
  if (d > 3.4028234663852886e38) return 3.4028234663852886e38f;
  if (d < -3.4028234663852886e38) return -3.4028234663852886e38f;
  return float(d);
}
inline int SatInt32(double d) {
  const int64_t v = SatInt(d);
  return v > INT32_MAX ? INT32_MAX : v < INT32_MIN ? INT32_MIN : int(v);
}

struct Property {
  // Binary type code: Y C I F D L (scalars), S R (string/raw), f d l i b
  // (arrays). ASCII values map to L (integers), D (reals), S (strings and
  // bare words) and, for `*N { a: ... }`, an array of type 'd'.
  char type = 0;
  bool ascii = false;
  int64_t i = 0;
  double d = 0;
  // S/R: the bytes. Arrays: element count; `data` is the raw payload
  // (compressed when `encoding` is 1) or, for ASCII, the text of the list.
  uint32_t count = 0;
  uint32_t encoding = 0;
  std::string_view data;

  bool IsArray() const { return type == 'f' || type == 'd' || type == 'l' || type == 'i' || type == 'b'; }
  bool IsNumber() const {
    return type == 'Y' || type == 'C' || type == 'I' || type == 'F' || type == 'D' || type == 'L';
  }
  bool IsString() const { return type == 'S' || type == 'R'; }
  double AsDouble() const {
    return (type == 'F' || type == 'D') ? d : double(i);
  }
  int64_t AsInt() const { return (type == 'F' || type == 'D') ? SatInt(d) : i; }
};

struct Node {
  std::string_view name;
  uint32_t first_prop = 0, num_props = 0;
  uint32_t first_child = UINT32_MAX, next_sibling = UINT32_MAX;
  uint32_t parent = UINT32_MAX;
};

class Document {
 public:
  bool binary = false;
  uint32_t version = 0;  // 6100, 7400, 7500, ...
  std::vector<Node> nodes;  // nodes[0] is the synthetic root
  std::vector<Property> props;

  const Node& root() const { return nodes[0]; }
  // First child of `parent` named `name` (UINT32_MAX when absent).
  uint32_t Child(uint32_t parent, std::string_view name) const;
  // Children of `parent`, in file order.
  template <class F>
  void ForChildren(uint32_t parent, F&& f) const {
    for (uint32_t c = nodes[parent].first_child; c != UINT32_MAX; c = nodes[c].next_sibling) f(c);
  }
  const Property* Prop(uint32_t node, uint32_t k) const {
    const Node& n = nodes[node];
    return k < n.num_props ? &props[n.first_prop + k] : nullptr;
  }

  // Typed array of the node's values: a single array property, or (ASCII
  // 6-style lists) every numeric property. False with `err` on malformed
  // data or when the decoded size exceeds the memory budget.
  bool Doubles(uint32_t node, std::vector<double>* out, std::string* err) const;
  bool Ints(uint32_t node, std::vector<int64_t>* out, std::string* err) const;
  // Bytes of an 'R' (raw) property, or of an ASCII base64 string.
  bool Bytes(const Property& p, std::vector<uint8_t>* out, std::string* err) const;

  // Memory charged so far (node tree + decoded arrays). Decoded arrays are
  // charged when produced; callers that drop them may Release.
  bool Charge(size_t bytes, std::string* err) const;
  void Release(size_t bytes) const { used_ -= bytes < used_ ? bytes : used_; }
  size_t used() const { return used_; }
  Limits limits;

 private:
  template <class T>
  bool Array(uint32_t node, std::vector<T>* out, std::string* err) const;
  mutable size_t used_ = 0;
};

// Parse binary or ASCII FBX. Returns false with `err` set on malformed input,
// unsupported versions (< 6000 or >= 8000) or budget overruns.
bool Parse(const uint8_t* data, size_t size, const Limits& limits, Document* doc,
           std::string* err);

// "Kaydara FBX Binary  \0" magic test (for format detection).
bool IsBinaryFBX(const uint8_t* data, size_t size);

}  // namespace fbx
}  // namespace lightusd
