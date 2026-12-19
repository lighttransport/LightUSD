// SPDX-License-Identifier: Apache-2.0
// usdFBX document parser (see fbx-parse.hh). Written from the public
// descriptions of the FBX binary record layout and the ASCII syntax.
#include "fbx-parse.hh"

#include <charconv>
#include <cstring>
#include <memory>
#include <type_traits>

#include "fbx-inflate.hh"

namespace lightusd {
namespace fbx {
namespace {

constexpr char kMagic[] = "Kaydara FBX Binary  ";  // 20 chars + NUL
constexpr size_t kHeaderSize = 27;                 // magic, 0x1a 0x00, version

uint64_t LoadLE(const uint8_t* p, int n) {
  uint64_t v = 0;
  for (int i = n - 1; i >= 0; --i) v = (v << 8) | p[i];
  return v;
}
double LoadF64(const uint8_t* p) {
  const uint64_t bits = LoadLE(p, 8);
  double d;
  std::memcpy(&d, &bits, 8);
  return d;
}
float LoadF32(const uint8_t* p) {
  const uint32_t bits = uint32_t(LoadLE(p, 4));
  float f;
  std::memcpy(&f, &bits, 4);
  return f;
}
int ElemSize(char t) {
  switch (t) {
    case 'b': return 1;
    case 'i': case 'f': return 4;
    case 'l': case 'd': return 8;
    default: return 0;
  }
}

struct Builder {
  Document* doc;
  std::string* err;
  // last child per open node, for O(1) sibling linking
  std::vector<uint32_t> last_child;

  bool Fail(const std::string& why) {
    if (err) *err = "FBX: " + why;
    return false;
  }
  bool NewNode(uint32_t parent, std::string_view name, uint32_t* out) {
    if (doc->nodes.size() >= UINT32_MAX - 1) return Fail("too many nodes");
    if (!doc->Charge(sizeof(Node) + sizeof(uint32_t), err)) return false;
    const uint32_t id = uint32_t(doc->nodes.size());
    Node n;
    n.name = name;
    n.parent = parent;
    n.first_prop = uint32_t(doc->props.size());
    doc->nodes.push_back(n);
    last_child.push_back(UINT32_MAX);
    if (last_child[parent] == UINT32_MAX) doc->nodes[parent].first_child = id;
    else doc->nodes[last_child[parent]].next_sibling = id;
    last_child[parent] = id;
    *out = id;
    return true;
  }
  bool AddProp(uint32_t node, const Property& p) {
    if (doc->props.size() >= UINT32_MAX - 1) return Fail("too many properties");
    if (!doc->Charge(sizeof(Property), err)) return false;
    doc->props.push_back(p);
    doc->nodes[node].num_props++;
    return true;
  }
  void Root() {
    doc->nodes.clear();
    doc->props.clear();
    doc->nodes.push_back(Node{});
    last_child.assign(1, UINT32_MAX);
  }
};

// ---------------------------------------------------------------- binary

bool ParseBinary(const uint8_t* data, size_t size, Document* doc, std::string* err) {
  Builder b{doc, err, {}};
  b.Root();
  if (size < kHeaderSize) return b.Fail("truncated header");
  doc->binary = true;
  doc->version = uint32_t(LoadLE(data + 23, 4));
  if (doc->version < 6000 || doc->version >= 8000)
    return b.Fail("unsupported binary FBX version " + std::to_string(doc->version) +
                  " (6.x and 7.x supported)");
  const bool wide = doc->version >= 7500;
  const size_t hdr = wide ? 25 : 13;
  const int w = wide ? 8 : 4;
  struct Open {
    uint32_t node;
    uint64_t end;
  };
  std::vector<Open> stack{{0, size}};
  size_t pos = kHeaderSize;
  for (;;) {
    const Open top = stack.back();
    if (stack.size() > 1 && pos == top.end) {  // children ended without sentinel
      stack.pop_back();
      continue;
    }
    if (top.end - pos < hdr) {
      if (stack.size() == 1) break;  // footer / end of file
      return b.Fail("truncated node record at offset " + std::to_string(pos));
    }
    const uint8_t* h = data + pos;
    const uint64_t end = LoadLE(h, w), nprops = LoadLE(h + w, w), plen = LoadLE(h + 2 * w, w);
    const uint8_t name_len = h[3 * w];
    if (end == 0) {  // null record: closes the current list
      if (nprops || plen || name_len) return b.Fail("malformed null record at offset " + std::to_string(pos));
      pos += hdr;
      if (stack.size() == 1) break;
      if (pos != top.end) return b.Fail("node list end mismatch at offset " + std::to_string(pos));
      stack.pop_back();
      continue;
    }
    if (end <= pos || end > top.end) return b.Fail("node end offset out of range at offset " + std::to_string(pos));
    const size_t body = pos + hdr;
    if (name_len > end - body || plen > end - body - name_len)
      return b.Fail("node name/property list out of range at offset " + std::to_string(pos));
    if (nprops > plen) return b.Fail("property count exceeds property list at offset " + std::to_string(pos));
    uint32_t node;
    if (!b.NewNode(top.node, std::string_view(reinterpret_cast<const char*>(data + body), name_len), &node))
      return false;
    size_t p = body + name_len;
    const size_t pend = p + size_t(plen);
    for (uint64_t k = 0; k < nprops; ++k) {
      if (p >= pend) return b.Fail("truncated property list at offset " + std::to_string(p));
      Property pr;
      pr.type = char(data[p++]);
      const size_t left = pend - p;
      auto need = [&](size_t n) { return n <= left; };
      switch (pr.type) {
        case 'Y':
          if (!need(2)) return b.Fail("truncated property");
          pr.i = int16_t(LoadLE(data + p, 2));
          p += 2;
          break;
        case 'C':
          if (!need(1)) return b.Fail("truncated property");
          pr.i = data[p] ? 1 : 0;
          p += 1;
          break;
        case 'I':
          if (!need(4)) return b.Fail("truncated property");
          pr.i = int32_t(LoadLE(data + p, 4));
          p += 4;
          break;
        case 'F':
          if (!need(4)) return b.Fail("truncated property");
          pr.d = LoadF32(data + p);
          p += 4;
          break;
        case 'D':
          if (!need(8)) return b.Fail("truncated property");
          pr.d = LoadF64(data + p);
          p += 8;
          break;
        case 'L':
          if (!need(8)) return b.Fail("truncated property");
          pr.i = int64_t(LoadLE(data + p, 8));
          p += 8;
          break;
        case 'S':
        case 'R': {
          if (!need(4)) return b.Fail("truncated property");
          const uint64_t n = LoadLE(data + p, 4);
          p += 4;
          if (n > pend - p) return b.Fail("string/raw property out of range at offset " + std::to_string(p));
          pr.data = std::string_view(reinterpret_cast<const char*>(data + p), size_t(n));
          p += size_t(n);
          break;
        }
        case 'f': case 'd': case 'l': case 'i': case 'b': {
          if (!need(12)) return b.Fail("truncated array header");
          pr.count = uint32_t(LoadLE(data + p, 4));
          pr.encoding = uint32_t(LoadLE(data + p + 4, 4));
          const uint64_t n = LoadLE(data + p + 8, 4);
          p += 12;
          if (n > pend - p) return b.Fail("array data out of range at offset " + std::to_string(p));
          if (pr.encoding > 1) return b.Fail("unknown array encoding " + std::to_string(pr.encoding));
          if (pr.encoding == 0 && n != uint64_t(pr.count) * uint64_t(ElemSize(pr.type)))
            return b.Fail("array length mismatch at offset " + std::to_string(p));
          pr.data = std::string_view(reinterpret_cast<const char*>(data + p), size_t(n));
          p += size_t(n);
          break;
        }
        default:
          return b.Fail(std::string("unknown property type 0x") + "0123456789abcdef"[uint8_t(pr.type) >> 4] +
                        "0123456789abcdef"[uint8_t(pr.type) & 15] + " at offset " + std::to_string(p - 1));
      }
      if (!b.AddProp(node, pr)) return false;
    }
    if (p != pend) return b.Fail("property list length mismatch at offset " + std::to_string(p));
    pos = pend;
    if (pos < end) {
      if (stack.size() > doc->limits.max_depth) return b.Fail("nesting deeper than max_depth");
      stack.push_back({node, end});
    } else {
      pos = size_t(end);
    }
  }
  return true;
}

// ---------------------------------------------------------------- ASCII

struct Lexer {
  const char* p;
  const char* end;
  size_t line = 1;
  void Skip() {
    while (p < end) {
      const char c = *p;
      if (c == '\n') {
        ++line;
        ++p;
      } else if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v') {
        ++p;
      } else if (c == ';') {
        while (p < end && *p != '\n') ++p;
      } else {
        break;
      }
    }
  }
  static bool IdentStart(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
  }
  static bool IdentChar(char c) {
    return IdentStart(c) || (c >= '0' && c <= '9') || c == '|' || c == '-' || c == '.';
  }
};

bool ParseNumber(std::string_view s, Property* out) {
  if (s.empty()) return false;
  bool real = false;
  for (char c : s)
    if (c == '.' || c == 'e' || c == 'E') real = true;
  if (!real) {
    int64_t v = 0;
    auto r = std::from_chars(s.data(), s.data() + s.size(), v);
    if (r.ec == std::errc() && r.ptr == s.data() + s.size()) {
      out->type = 'L';
      out->i = v;
      return true;
    }
  }
  double d = 0;
  auto r = std::from_chars(s.data(), s.data() + s.size(), d);
  if (r.ec != std::errc() || r.ptr != s.data() + s.size()) return false;
  out->type = 'D';
  out->d = d;
  return true;
}

bool ParseASCII(const uint8_t* data, size_t size, Document* doc, std::string* err) {
  Builder b{doc, err, {}};
  b.Root();
  doc->binary = false;
  Lexer lx{reinterpret_cast<const char*>(data), reinterpret_cast<const char*>(data) + size};
  std::vector<uint32_t> open{0};  // nodes whose { } is open
  uint32_t current = UINT32_MAX;  // node receiving values (no '{' yet)
  auto fail = [&](const std::string& why) { return b.Fail(why + " at line " + std::to_string(lx.line)); };
  for (;;) {
    lx.Skip();
    if (lx.p >= lx.end) break;
    const char c = *lx.p;
    if (c == '}') {
      if (open.size() <= 1) return fail("unbalanced '}'");
      open.pop_back();
      current = UINT32_MAX;
      ++lx.p;
      continue;
    }
    if (c == '{') {
      if (current == UINT32_MAX) return fail("'{' without a node");
      if (open.size() > doc->limits.max_depth) return fail("nesting deeper than max_depth");
      open.push_back(current);
      current = UINT32_MAX;
      ++lx.p;
      continue;
    }
    if (c == ',') {
      if (current == UINT32_MAX) return fail("',' without a node");
      ++lx.p;
      continue;
    }
    if (c == '"') {
      if (current == UINT32_MAX) return fail("value without a node");
      const char* s = ++lx.p;
      while (lx.p < lx.end && *lx.p != '"') {
        if (*lx.p == '\n') ++lx.line;
        ++lx.p;
      }
      if (lx.p >= lx.end) return fail("unterminated string");
      Property pr;
      pr.type = 'S';
      pr.ascii = true;
      pr.data = std::string_view(s, size_t(lx.p - s));
      ++lx.p;
      if (!b.AddProp(current, pr)) return false;
      continue;
    }
    if (c == '*') {  // *N { a: v, v, ... }
      if (current == UINT32_MAX) return fail("array without a node");
      ++lx.p;
      const char* s = lx.p;
      while (lx.p < lx.end && *lx.p >= '0' && *lx.p <= '9') ++lx.p;
      uint64_t n = 0;
      auto r = std::from_chars(s, lx.p, n);
      if (r.ec != std::errc() || r.ptr != lx.p || n > UINT32_MAX) return fail("bad array count");
      lx.Skip();
      if (lx.p >= lx.end || *lx.p != '{') return fail("expected '{' after array count");
      ++lx.p;
      lx.Skip();
      if (lx.end - lx.p >= 2 && lx.p[0] == 'a' && lx.p[1] == ':') lx.p += 2;
      const char* body = lx.p;
      while (lx.p < lx.end && *lx.p != '}') {
        if (*lx.p == '\n') ++lx.line;
        ++lx.p;
      }
      if (lx.p >= lx.end) return fail("unterminated array");
      Property pr;
      pr.type = 'd';
      pr.ascii = true;
      pr.count = uint32_t(n);
      pr.data = std::string_view(body, size_t(lx.p - body));
      ++lx.p;
      if (!b.AddProp(current, pr)) return false;
      continue;
    }
    // identifier (node name when followed by ':'), number or bare word
    const char* s = lx.p;
    if (Lexer::IdentStart(c)) {
      while (lx.p < lx.end && Lexer::IdentChar(*lx.p)) ++lx.p;
      const std::string_view word(s, size_t(lx.p - s));
      if (lx.p < lx.end && *lx.p == ':') {
        ++lx.p;
        if (!b.NewNode(open.back(), word, &current)) return false;
        continue;
      }
      if (current == UINT32_MAX) return fail("unexpected word '" + std::string(word.substr(0, 32)) + "'");
      Property pr;
      pr.type = 'S';
      pr.ascii = true;
      pr.data = word;
      if (!b.AddProp(current, pr)) return false;
      continue;
    }
    if ((c >= '0' && c <= '9') || c == '-' || c == '+' || c == '.') {
      if (current == UINT32_MAX) return fail("value without a node");
      while (lx.p < lx.end && (Lexer::IdentChar(*lx.p) || *lx.p == '+' || *lx.p == '#')) ++lx.p;
      std::string_view num(s, size_t(lx.p - s));
      if (!num.empty() && num[0] == '+') num.remove_prefix(1);
      Property pr;
      pr.ascii = true;
      if (!ParseNumber(num, &pr)) return fail("bad number '" + std::string(num.substr(0, 32)) + "'");
      if (!b.AddProp(current, pr)) return false;
      continue;
    }
    return fail(std::string("unexpected character '") + c + "'");
  }
  if (open.size() != 1) return b.Fail("unterminated node block at end of file");
  // Version from FBXHeaderExtension/FBXVersion.
  const uint32_t hx = doc->Child(0, "FBXHeaderExtension");
  const uint32_t fv = hx == UINT32_MAX ? UINT32_MAX : doc->Child(hx, "FBXVersion");
  const Property* v = fv == UINT32_MAX ? nullptr : doc->Prop(fv, 0);
  doc->version = v && v->IsNumber() ? uint32_t(v->AsInt()) : 0;
  if (doc->version < 6000 || doc->version >= 8000)
    return b.Fail("unsupported ASCII FBX version " + std::to_string(doc->version) +
                  " (6.x and 7.x supported)");
  return true;
}

template <class T>
T Convert(double d) {
  if (std::is_floating_point<T>::value) return T(d);
  return T(SatInt(d));
}

int Base64Value(char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+') return 62;
  if (c == '/') return 63;
  return -1;
}

}  // namespace

bool IsBinaryFBX(const uint8_t* data, size_t size) {
  return data && size >= 21 && std::memcmp(data, kMagic, 21) == 0;
}

bool Parse(const uint8_t* data, size_t size, const Limits& limits, Document* doc,
           std::string* err) {
  doc->limits = limits;
  if (doc->limits.max_depth == 0) doc->limits.max_depth = 1;
  if (!data && size) {
    if (err) *err = "FBX: null data";
    return false;
  }
  if (IsBinaryFBX(data, size)) return ParseBinary(data, size, doc, err);
  return ParseASCII(data, size, doc, err);
}

uint32_t Document::Child(uint32_t parent, std::string_view name) const {
  if (parent >= nodes.size()) return UINT32_MAX;
  for (uint32_t c = nodes[parent].first_child; c != UINT32_MAX; c = nodes[c].next_sibling)
    if (nodes[c].name == name) return c;
  return UINT32_MAX;
}

bool Document::Charge(size_t bytes, std::string* err) const {
  if (bytes > limits.max_memory || used_ > limits.max_memory - bytes) {
    if (err) *err = "FBX: memory limit exceeded";
    return false;
  }
  used_ += bytes;
  return true;
}

template <class T>
bool Document::Array(uint32_t node, std::vector<T>* out, std::string* err) const {
  out->clear();
  if (node >= nodes.size()) return true;
  const Node& n = nodes[node];
  const Property* arr = nullptr;
  for (uint32_t k = 0; k < n.num_props; ++k)
    if (props[n.first_prop + k].IsArray()) {
      arr = &props[n.first_prop + k];
      break;
    }
  if (!arr) {  // list of scalars (or nothing)
    if (!Charge(size_t(n.num_props) * sizeof(T), err)) return false;
    for (uint32_t k = 0; k < n.num_props; ++k) {
      const Property& p = props[n.first_prop + k];
      if (!p.IsNumber()) continue;
      out->push_back(std::is_floating_point<T>::value ? Convert<T>(p.AsDouble()) : T(p.AsInt()));
    }
    return true;
  }
  // Declared sizes must be plausible for the bytes present before anything
  // is allocated: ASCII needs >= 1 character per value, deflate expands at
  // most ~1032:1.
  if (arr->ascii ? arr->count > arr->data.size() + 1
                 : arr->encoding == 1 &&
                       double(arr->count) * ElemSize(arr->type) > 1032.0 * double(arr->data.size()) + 64) {
    if (err) *err = "FBX: array '" + std::string(nodes[node].name) + "' declares more data than present";
    return false;
  }
  if (!Charge(size_t(arr->count) * sizeof(T), err)) return false;
  if (arr->ascii) {
    out->reserve(arr->count);
    const char* p = arr->data.data();
    const char* e = p + arr->data.size();
    while (p < e) {
      while (p < e && (*p == ',' || *p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
      if (p >= e) break;
      const char* s = p;
      while (p < e && *p != ',' && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') ++p;
      Property v;
      if (!ParseNumber(std::string_view(s, size_t(p - s)), &v)) {
        if (err) *err = "FBX: bad number in array '" + std::string(nodes[node].name) + "'";
        return false;
      }
      if (out->size() >= arr->count) {
        if (err) *err = "FBX: array '" + std::string(nodes[node].name) + "' longer than declared";
        return false;
      }
      out->push_back(std::is_floating_point<T>::value ? Convert<T>(v.AsDouble()) : T(v.AsInt()));
    }
    if (out->size() != arr->count) {
      if (err) *err = "FBX: array '" + std::string(nodes[node].name) + "' shorter than declared";
      return false;
    }
    return true;
  }
  const size_t es = size_t(ElemSize(arr->type));
  const size_t raw_size = size_t(arr->count) * es;
  const uint8_t* raw = reinterpret_cast<const uint8_t*>(arr->data.data());
  std::unique_ptr<uint8_t[]> decoded;
  if (arr->encoding == 1) {
    if (!Charge(raw_size, err)) return false;
    decoded.reset(new (std::nothrow) uint8_t[raw_size ? raw_size : 1]);
    if (!decoded) {
      Release(raw_size);
      if (err) *err = "FBX: out of memory";
      return false;
    }
    const char* why = nullptr;
    if (!ZlibDecode(raw, arr->data.size(), decoded.get(), raw_size, &why)) {
      Release(raw_size);
      if (err) *err = "FBX: array '" + std::string(nodes[node].name) + "': " + why;
      return false;
    }
    raw = decoded.get();
  } else if (arr->data.size() != raw_size) {
    if (err) *err = "FBX: array length mismatch";
    return false;
  }
  out->resize(arr->count);
  for (size_t i = 0; i < arr->count; ++i) {
    const uint8_t* q = raw + i * es;
    switch (arr->type) {
      case 'b': (*out)[i] = T(q[0] ? 1 : 0); break;
      case 'i': (*out)[i] = T(int32_t(LoadLE(q, 4))); break;
      case 'l': (*out)[i] = T(int64_t(LoadLE(q, 8))); break;
      case 'f': (*out)[i] = Convert<T>(LoadF32(q)); break;
      case 'd': (*out)[i] = Convert<T>(LoadF64(q)); break;
    }
  }
  if (decoded) Release(raw_size);
  return true;
}

bool Document::Doubles(uint32_t node, std::vector<double>* out, std::string* err) const {
  return Array(node, out, err);
}
bool Document::Ints(uint32_t node, std::vector<int64_t>* out, std::string* err) const {
  return Array(node, out, err);
}

bool Document::Bytes(const Property& p, std::vector<uint8_t>* out, std::string* err) const {
  out->clear();
  if (!p.IsString()) return true;
  if (!p.ascii) {
    if (!Charge(p.data.size(), err)) return false;
    out->assign(p.data.begin(), p.data.end());
    return true;
  }
  if (!Charge(p.data.size() / 4 * 3 + 3, err)) return false;
  out->reserve(p.data.size() / 4 * 3 + 3);
  uint32_t acc = 0;
  int bits = 0;
  for (char c : p.data) {
    if (c == '=') break;
    const int v = Base64Value(c);
    if (v < 0) {
      if (c == '\n' || c == '\r' || c == ' ' || c == '\t') continue;
      if (err) *err = "FBX: bad base64 content";
      return false;
    }
    acc = (acc << 6) | uint32_t(v);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out->push_back(uint8_t(acc >> bits));
      acc &= (1u << bits) - 1;
    }
  }
  return true;
}

}  // namespace fbx
}  // namespace lightusd
