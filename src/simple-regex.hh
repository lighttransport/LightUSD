// SPDX-License-Identifier: Apache-2.0
//
// Small, bounded regular-expression engine for USD text tooling.
//
// Why not std::regex: it is a backtracking engine that recurses per input
// character (stack overflow on long lines), can go exponential, and is heavy
// for wasm. This engine is a Thompson/Pike VM:
//   * time   O(input * program)   - never backtracks, no exponential blowup
//   * memory O(program * groups)  - fixed by the compile limits below
//   * stack  bounded              - matching uses explicit stacks, no recursion
//   * input  capped (max_input)   - longer text returns kInputTooLong instead
//                                   of being scanned
// Header-only, C++17, no exceptions, no RTTI.
//
// Supported syntax (ECMAScript/Perl-like subset, byte oriented):
//   literals, '.'            (any byte except '\n')
//   [abc] [a-z] [^...]       classes with ranges; \d \w \s allowed inside
//   \d \D \w \W \s \S        classes;  \b \B word boundary;  \n \r \t \f \v
//   \<punct>                 escaped literal
//   ^ $                      start / end of the text (not line based)
//   ( ... )  (?: ... )       capturing / non-capturing group
//   a|b                      alternation (leftmost-first, Perl semantics)
//   * + ? {n} {n,} {n,m}     greedy repeat; add '?' for lazy (e.g. *?, {2,}?)
// Not supported (compile error): backreferences, lookaround, named groups,
// flags, Unicode classes.
#pragma once

#include <algorithm>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace lightusd {

struct RegexLimits {
  size_t max_pattern = 1024;    // pattern bytes
  size_t max_program = 4096;    // VM instructions after expansion of {n,m}
  size_t max_nodes = 4096;      // parse-tree nodes
  size_t max_depth = 64;        // group nesting
  size_t max_groups = 31;       // capture groups (excluding group 0)
  size_t max_repeat = 1000;     // largest {n,m} bound
  size_t max_input = 1u << 20;  // bytes of text accepted by Search/FullMatch
};

enum class RegexResult { kMatch, kNoMatch, kInputTooLong };

struct RegexSpan {
  size_t begin = std::string_view::npos;
  size_t end = std::string_view::npos;
  bool matched() const { return begin != std::string_view::npos; }
};

// Result of a successful match; group 0 is the whole match.
class RegexMatch {
 public:
  size_t size() const { return spans_.size(); }
  bool has(size_t i) const { return i < spans_.size() && spans_[i].matched(); }
  size_t begin(size_t i) const { return spans_[i].begin; }
  size_t end(size_t i) const { return spans_[i].end; }
  // Unmatched / out-of-range groups yield an empty view.
  std::string_view operator[](size_t i) const {
    return has(i) ? text_.substr(spans_[i].begin, spans_[i].end - spans_[i].begin)
                  : std::string_view();
  }
  std::string str(size_t i) const { return std::string((*this)[i]); }

 private:
  friend class SimpleRegex;
  std::string_view text_;
  std::vector<RegexSpan> spans_;
};

class SimpleRegex {
 public:
  SimpleRegex() = default;
  explicit SimpleRegex(std::string_view pattern, const RegexLimits& limits = RegexLimits()) {
    Compile(pattern, limits);
  }

  // Returns false (and fills error()) on a bad pattern or exceeded limit.
  bool Compile(std::string_view pattern, const RegexLimits& limits = RegexLimits()) {
    prog_.clear();
    classes_.clear();
    error_.clear();
    groups_ = 0;
    limits_ = limits;
    Parser p(pattern, limits_);
    if (!p.Parse()) { error_ = p.error; return false; }
    Compiler c(p, limits_, &prog_, &classes_);
    if (!c.Run()) { prog_.clear(); classes_.clear(); error_ = c.error; return false; }
    groups_ = p.groups;
    return true;
  }
  bool valid() const { return !prog_.empty(); }
  const std::string& error() const { return error_; }
  size_t group_count() const { return groups_; }  // excluding group 0

  // First (leftmost) match at or after `start`.
  RegexResult Search(std::string_view text, RegexMatch* m = nullptr, size_t start = 0) const {
    return Run(text, start, false, m);
  }
  bool Matches(std::string_view text) const { return Search(text) == RegexResult::kMatch; }
  // Whole text must match.
  RegexResult FullMatch(std::string_view text, RegexMatch* m = nullptr) const {
    return Run(text, 0, true, m);
  }

 private:
  // ---- program ------------------------------------------------------------
  enum Op : uint8_t { kChar, kAny, kClass, kSplit, kJmp, kSave, kBol, kEol, kWordB, kNotWordB, kMatchOp };
  struct Inst {
    Op op = kMatchOp;
    uint8_t c = 0;
    uint32_t x = 0, y = 0;  // kSplit: preferred x, other y; kJmp: x; kSave: slot in x; kClass: index in x
  };

  // ---- parse tree ---------------------------------------------------------
  enum NodeKind : uint8_t { kEmpty, kLit, kDot, kCls, kBolN, kEolN, kWordBN, kNotWordBN, kCat, kAlt, kRep, kGroup };
  struct Node {
    NodeKind kind = kEmpty;
    uint8_t c = 0;
    uint32_t cls = 0;
    uint32_t min = 0, max = 0;  // kRep; max == kInf for unbounded
    bool greedy = true;
    int cap = -1;               // kGroup: capture index, -1 = non-capturing
    std::vector<uint32_t> kids;
  };
  static constexpr uint32_t kInf = 0xFFFFFFFFu;

  static bool IsWord(unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
  }

  struct Parser {
    Parser(std::string_view p, const RegexLimits& l) : pat(p), lim(l) {}
    std::string_view pat;
    const RegexLimits& lim;
    size_t i = 0, depth = 0;
    size_t groups = 0;
    std::string error;
    std::vector<Node> nodes;
    std::vector<std::bitset<256>> classes;
    uint32_t root = 0;

    bool Fail(const char* msg) {
      if (error.empty()) error = std::string(msg) + " at offset " + std::to_string(i);
      return false;
    }
    bool NewNode(Node n, uint32_t* out) {
      if (nodes.size() >= lim.max_nodes) return Fail("pattern too complex (node limit)");
      nodes.push_back(std::move(n));
      *out = static_cast<uint32_t>(nodes.size() - 1);
      return true;
    }
    bool Parse() {
      if (pat.size() > lim.max_pattern) return Fail("pattern too long");
      if (!ParseAlt(&root)) return false;
      if (i != pat.size()) return Fail("unmatched ')'");
      return true;
    }
    bool More() const { return i < pat.size(); }

    bool ParseAlt(uint32_t* out) {
      if (++depth > lim.max_depth) return Fail("groups nested too deeply");
      std::vector<uint32_t> alts;
      for (;;) {
        uint32_t c;
        if (!ParseCat(&c)) return false;
        alts.push_back(c);
        if (More() && pat[i] == '|') { ++i; continue; }
        break;
      }
      --depth;
      if (alts.size() == 1) { *out = alts[0]; return true; }
      Node n;
      n.kind = kAlt;
      n.kids = std::move(alts);
      return NewNode(std::move(n), out);
    }
    bool ParseCat(uint32_t* out) {
      std::vector<uint32_t> items;
      while (More() && pat[i] != '|' && pat[i] != ')') {
        uint32_t a;
        if (!ParseRepeat(&a)) return false;
        items.push_back(a);
      }
      if (items.size() == 1) { *out = items[0]; return true; }
      Node n;
      n.kind = items.empty() ? kEmpty : kCat;
      n.kids = std::move(items);
      return NewNode(std::move(n), out);
    }
    bool ParseNumber(uint32_t* v) {
      size_t s = i;
      uint64_t x = 0;
      while (More() && pat[i] >= '0' && pat[i] <= '9') {
        x = x * 10 + static_cast<uint64_t>(pat[i] - '0');
        if (x > lim.max_repeat) return Fail("repeat count too large");
        ++i;
      }
      if (i == s) return Fail("expected number in {}");
      *v = static_cast<uint32_t>(x);
      return true;
    }
    bool ParseRepeat(uint32_t* out) {
      uint32_t atom;
      if (!ParseAtom(&atom)) return false;
      if (!More()) { *out = atom; return true; }
      uint32_t mn, mx;
      char q = pat[i];
      if (q == '*') { mn = 0; mx = kInf; ++i; }
      else if (q == '+') { mn = 1; mx = kInf; ++i; }
      else if (q == '?') { mn = 0; mx = 1; ++i; }
      else if (q == '{') {
        size_t save = i;
        ++i;
        if (!More() || pat[i] < '0' || pat[i] > '9') { i = save; *out = atom; return true; }  // literal '{'
        if (!ParseNumber(&mn)) return false;
        mx = mn;
        if (More() && pat[i] == ',') {
          ++i;
          if (More() && pat[i] == '}') mx = kInf;
          else if (!ParseNumber(&mx)) return false;
        }
        if (!More() || pat[i] != '}') return Fail("unterminated {}");
        ++i;
        if (mx != kInf && mx < mn) return Fail("bad repeat range");
      } else {
        *out = atom;
        return true;
      }
      Node n;
      n.kind = kRep;
      n.min = mn;
      n.max = mx;
      n.kids = {atom};
      if (More() && pat[i] == '?') { n.greedy = false; ++i; }
      if (More() && (pat[i] == '*' || pat[i] == '+' || pat[i] == '?')) return Fail("nothing to repeat");
      Node& a = nodes[atom];
      if (a.kind == kBolN || a.kind == kEolN || a.kind == kWordBN || a.kind == kNotWordBN)
        return Fail("cannot repeat an assertion");
      return NewNode(std::move(n), out);
    }
    static void AddRange(std::bitset<256>& s, unsigned lo, unsigned hi) {
      for (unsigned c = lo; c <= hi; ++c) s.set(c);
    }
    static void AddEscapeClass(std::bitset<256>& s, char e) {
      std::bitset<256> t;
      if (e == 'd' || e == 'D') AddRange(t, '0', '9');
      else if (e == 'w' || e == 'W') { for (unsigned c = 0; c < 256; ++c) if (IsWord(static_cast<unsigned char>(c))) t.set(c); }
      else { for (char c : {' ', '\t', '\n', '\r', '\f', '\v'}) t.set(static_cast<unsigned char>(c)); }
      if (e == 'D' || e == 'W' || e == 'S') t.flip();
      s |= t;
    }
    static bool IsClassEscape(char e) {
      return e == 'd' || e == 'D' || e == 'w' || e == 'W' || e == 's' || e == 'S';
    }
    static bool ControlEscape(char e, uint8_t* c) {
      switch (e) {
        case 'n': *c = '\n'; return true;
        case 'r': *c = '\r'; return true;
        case 't': *c = '\t'; return true;
        case 'f': *c = '\f'; return true;
        case 'v': *c = '\v'; return true;
        default: return false;
      }
    }
    bool AddClass(const std::bitset<256>& set, uint32_t* out) {
      if (classes.size() >= 256) return Fail("too many character classes");
      classes.push_back(set);
      Node n;
      n.kind = kCls;
      n.cls = static_cast<uint32_t>(classes.size() - 1);
      return NewNode(std::move(n), out);
    }
    bool ParseClass(uint32_t* out) {
      ++i;  // '['
      std::bitset<256> set;
      bool neg = false;
      if (More() && pat[i] == '^') { neg = true; ++i; }
      bool first = true;
      for (;;) {
        if (!More()) return Fail("unterminated [");
        char ch = pat[i];
        if (ch == ']' && !first) { ++i; break; }
        first = false;
        ++i;
        int lo;
        if (ch == '\\') {
          if (!More()) return Fail("trailing backslash");
          char e = pat[i++];
          if (IsClassEscape(e)) { AddEscapeClass(set, e); continue; }
          uint8_t c;
          lo = ControlEscape(e, &c) ? c : static_cast<unsigned char>(e);
        } else {
          lo = static_cast<unsigned char>(ch);
        }
        int hi = lo;
        if (i + 1 < pat.size() && pat[i] == '-' && pat[i + 1] != ']') {
          ++i;
          char h = pat[i++];
          if (h == '\\') {
            if (!More()) return Fail("trailing backslash");
            char e = pat[i++];
            if (IsClassEscape(e)) return Fail("class escape cannot end a range");
            uint8_t c;
            hi = ControlEscape(e, &c) ? c : static_cast<unsigned char>(e);
          } else {
            hi = static_cast<unsigned char>(h);
          }
          if (hi < lo) return Fail("bad class range");
        }
        AddRange(set, static_cast<unsigned>(lo), static_cast<unsigned>(hi));
      }
      if (neg) set.flip();
      return AddClass(set, out);
    }
    bool ParseAtom(uint32_t* out) {
      char ch = pat[i];
      Node n;
      switch (ch) {
        case '(': {
          ++i;
          int cap = -1;
          if (i + 1 < pat.size() && pat[i] == '?') {
            if (pat[i + 1] != ':') return Fail("unsupported group syntax");
            i += 2;
          } else {
            if (groups >= lim.max_groups) return Fail("too many capture groups");
            cap = static_cast<int>(++groups);
          }
          uint32_t inner;
          if (!ParseAlt(&inner)) return false;
          if (!More() || pat[i] != ')') return Fail("missing ')'");
          ++i;
          n.kind = kGroup;
          n.cap = cap;
          n.kids = {inner};
          return NewNode(std::move(n), out);
        }
        case '[': return ParseClass(out);
        case '.': ++i; n.kind = kDot; return NewNode(std::move(n), out);
        case '^': ++i; n.kind = kBolN; return NewNode(std::move(n), out);
        case '$': ++i; n.kind = kEolN; return NewNode(std::move(n), out);
        case '*': case '+': case '?': return Fail("nothing to repeat");
        case '\\': {
          ++i;
          if (!More()) return Fail("trailing backslash");
          char e = pat[i++];
          if (IsClassEscape(e)) {
            std::bitset<256> s;
            AddEscapeClass(s, e);
            return AddClass(s, out);
          }
          if (e == 'b') { n.kind = kWordBN; return NewNode(std::move(n), out); }
          if (e == 'B') { n.kind = kNotWordBN; return NewNode(std::move(n), out); }
          if (e >= '1' && e <= '9') return Fail("backreferences are not supported");
          uint8_t c;
          n.kind = kLit;
          n.c = ControlEscape(e, &c) ? c : static_cast<uint8_t>(e);
          return NewNode(std::move(n), out);
        }
        default:
          ++i;
          n.kind = kLit;
          n.c = static_cast<uint8_t>(ch);
          return NewNode(std::move(n), out);
      }
    }
  };

  struct Compiler {
    Compiler(Parser& p, const RegexLimits& l, std::vector<Inst>* prog,
             std::vector<std::bitset<256>>* classes)
        : ps(p), lim(l), out(prog), cls(classes) {}
    Parser& ps;
    const RegexLimits& lim;
    std::vector<Inst>* out;
    std::vector<std::bitset<256>>* cls;
    std::string error;

    bool Emit(Inst in) {
      if (out->size() >= lim.max_program) {
        if (error.empty()) error = "pattern too complex (program limit)";
        return false;
      }
      out->push_back(in);
      return true;
    }
    uint32_t Pc() const { return static_cast<uint32_t>(out->size()); }
    static Inst Make(Op op, uint32_t x = 0, uint32_t y = 0, uint8_t c = 0) {
      Inst i;
      i.op = op;
      i.x = x;
      i.y = y;
      i.c = c;
      return i;
    }
    bool Run() {
      *cls = ps.classes;
      if (!Emit(Make(kSave, 0))) return false;
      if (!Gen(ps.root)) return false;
      if (!Emit(Make(kSave, 1))) return false;
      return Emit(Make(kMatchOp));
    }
    // Emit `e` once; recursion depth is bounded by the parser limits.
    bool Gen(uint32_t id) {
      const Node& n = ps.nodes[id];
      switch (n.kind) {
        case kEmpty: return true;
        case kLit: return Emit(Make(kChar, 0, 0, n.c));
        case kDot: return Emit(Make(kAny));
        case kCls: return Emit(Make(kClass, n.cls));
        case kBolN: return Emit(Make(kBol));
        case kEolN: return Emit(Make(kEol));
        case kWordBN: return Emit(Make(kWordB));
        case kNotWordBN: return Emit(Make(kNotWordB));
        case kCat:
          for (uint32_t k : n.kids) if (!Gen(k)) return false;
          return true;
        case kAlt: {
          // split L1, next ; L1: a ; jmp end ; next: split ...
          std::vector<uint32_t> jumps;
          for (size_t k = 0; k < n.kids.size(); ++k) {
            uint32_t split = 0;
            bool last = k + 1 == n.kids.size();
            if (!last) { split = Pc(); if (!Emit(Make(kSplit))) return false; }
            if (!last) (*out)[split].x = Pc();
            if (!Gen(n.kids[k])) return false;
            if (!last) {
              jumps.push_back(Pc());
              if (!Emit(Make(kJmp))) return false;
              (*out)[split].y = Pc();
            }
          }
          for (uint32_t j : jumps) (*out)[j].x = Pc();
          return true;
        }
        case kGroup: {
          if (n.cap < 0) return Gen(n.kids[0]);
          if (!Emit(Make(kSave, static_cast<uint32_t>(2 * n.cap)))) return false;
          if (!Gen(n.kids[0])) return false;
          return Emit(Make(kSave, static_cast<uint32_t>(2 * n.cap + 1)));
        }
        case kRep: return GenRep(n);
      }
      return false;
    }
    bool Split(bool greedy, uint32_t body, uint32_t exit_pc, uint32_t at) {
      (*out)[at].x = greedy ? body : exit_pc;
      (*out)[at].y = greedy ? exit_pc : body;
      return true;
    }
    bool GenRep(const Node& n) {
      const uint32_t child = n.kids[0];
      for (uint32_t k = 0; k < n.min; ++k)
        if (!Gen(child)) return false;
      if (n.max == kInf) {
        // x* : L: split body,exit ; body: x ; jmp L ; exit:
        uint32_t l = Pc();
        if (!Emit(Make(kSplit))) return false;
        uint32_t body = Pc();
        if (!Gen(child)) return false;
        if (!Emit(Make(kJmp, l))) return false;
        return Split(n.greedy, body, Pc(), l);
      }
      // (max-min) nested optionals: (x(x(x)?)?)?
      std::vector<uint32_t> splits;
      for (uint32_t k = n.min; k < n.max; ++k) {
        splits.push_back(Pc());
        if (!Emit(Make(kSplit))) return false;
        uint32_t body = Pc();
        (*out)[splits.back()].x = body;  // provisional; fixed below
        if (!Gen(child)) return false;
      }
      uint32_t exit_pc = Pc();
      for (uint32_t s : splits) Split(n.greedy, s + 1, exit_pc, s);
      return true;
    }
  };

  // ---- matcher ------------------------------------------------------------
  struct ThreadList {
    std::vector<uint32_t> dense, sparse;  // sparse set of visited pcs
    std::vector<uint32_t> pcs;            // consuming/match threads, priority order
    std::vector<int> caps;                // pcs.size() * slots
    void Init(size_t prog, size_t slots) {
      dense.assign(prog, 0);
      sparse.assign(prog, 0);
      pcs.clear();
      pcs.reserve(prog);
      caps.assign(prog * slots, -1);
      count = 0;
    }
    void Clear() { count = 0; pcs.clear(); }
    bool Seen(uint32_t pc) const { return sparse[pc] < count && dense[sparse[pc]] == pc; }
    void Mark(uint32_t pc) { sparse[pc] = static_cast<uint32_t>(count); dense[count++] = pc; }
    size_t count = 0;
  };

  struct Frame {
    uint32_t pc;
    int slot;  // >= 0: restore caps[slot] = old; < 0: explore pc
    int old;
  };

  bool Assert(Op op, std::string_view t, size_t pos) const {
    switch (op) {
      case kBol: return pos == 0;
      case kEol: return pos == t.size();
      case kWordB:
      case kNotWordB: {
        bool a = pos > 0 && IsWord(static_cast<unsigned char>(t[pos - 1]));
        bool b = pos < t.size() && IsWord(static_cast<unsigned char>(t[pos]));
        return (a != b) == (op == kWordB);
      }
      default: return false;
    }
  }

  // Follow epsilon edges from pc (explicit stack), appending consuming threads
  // to `list` in priority order. `work` holds the capture state being built.
  void AddThread(ThreadList& list, uint32_t pc0, std::string_view t, size_t pos,
                 std::vector<int>& work, std::vector<Frame>& stack, size_t slots) const {
    stack.clear();
    stack.push_back({pc0, -1, 0});
    while (!stack.empty()) {
      Frame f = stack.back();
      stack.pop_back();
      if (f.slot >= 0) { work[static_cast<size_t>(f.slot)] = f.old; continue; }
      uint32_t pc = f.pc;
      if (list.Seen(pc)) continue;
      list.Mark(pc);
      const Inst& in = prog_[pc];
      switch (in.op) {
        case kJmp: stack.push_back({in.x, -1, 0}); break;
        case kSplit:
          stack.push_back({in.y, -1, 0});
          stack.push_back({in.x, -1, 0});  // popped first: higher priority
          break;
        case kSave: {
          size_t s = in.x;
          if (s < slots) {
            stack.push_back({0, static_cast<int>(s), work[s]});
            work[s] = static_cast<int>(pos);
          }
          stack.push_back({pc + 1, -1, 0});
          break;
        }
        case kBol: case kEol: case kWordB: case kNotWordB:
          if (Assert(in.op, t, pos)) stack.push_back({pc + 1, -1, 0});
          break;
        default: {  // kChar kAny kClass kMatchOp
          size_t idx = list.pcs.size();
          list.pcs.push_back(pc);
          for (size_t s = 0; s < slots; ++s) list.caps[idx * slots + s] = work[s];
          break;
        }
      }
    }
  }

  RegexResult Run(std::string_view t, size_t start, bool full, RegexMatch* m) const {
    if (prog_.empty()) return RegexResult::kNoMatch;
    if (t.size() > limits_.max_input) return RegexResult::kInputTooLong;
    if (start > t.size()) return RegexResult::kNoMatch;
    const size_t slots = 2 * (groups_ + 1);
    ThreadList a, b;
    a.Init(prog_.size(), slots);
    b.Init(prog_.size(), slots);
    ThreadList* cur = &a;
    ThreadList* nxt = &b;
    std::vector<int> work(slots, -1), best;
    std::vector<Frame> stack;
    stack.reserve(prog_.size() * 3 + 4);
    bool matched = false;
    for (size_t pos = start;; ++pos) {
      if (!matched && (!full || pos == start)) {
        std::fill(work.begin(), work.end(), -1);
        AddThread(*cur, 0, t, pos, work, stack, slots);
      }
      if (cur->pcs.empty()) {
        if (matched || full || pos >= t.size()) break;
        // nothing alive: fast-forward is just the next iteration
        cur->Clear();
        continue;
      }
      nxt->Clear();
      const bool have = pos < t.size();
      const unsigned char ch = have ? static_cast<unsigned char>(t[pos]) : 0;
      for (size_t i = 0; i < cur->pcs.size(); ++i) {
        const Inst& in = prog_[cur->pcs[i]];
        bool ok = false;
        switch (in.op) {
          case kChar: ok = have && ch == in.c; break;
          case kAny: ok = have && ch != '\n'; break;
          case kClass: ok = have && classes_[in.x].test(ch); break;
          case kMatchOp:
            if (!full || pos == t.size()) {
              best.assign(cur->caps.begin() + static_cast<std::ptrdiff_t>(i * slots),
                          cur->caps.begin() + static_cast<std::ptrdiff_t>((i + 1) * slots));
              matched = true;
              i = cur->pcs.size();  // drop lower-priority threads
            }
            break;
          default: break;
        }
        if (ok) {
          std::copy(cur->caps.begin() + static_cast<std::ptrdiff_t>(i * slots),
                    cur->caps.begin() + static_cast<std::ptrdiff_t>((i + 1) * slots), work.begin());
          AddThread(*nxt, cur->pcs[i] + 1, t, pos + 1, work, stack, slots);
        }
      }
      std::swap(cur, nxt);  // cur keeps its visited marks: the next start thread dedupes against them
      if (pos >= t.size()) break;
    }
    if (!matched) return RegexResult::kNoMatch;
    if (m) {
      m->text_ = t;
      m->spans_.assign(groups_ + 1, RegexSpan());
      for (size_t g = 0; g <= groups_; ++g) {
        int bg = best[2 * g], en = best[2 * g + 1];
        if (bg >= 0 && en >= bg) m->spans_[g] = {static_cast<size_t>(bg), static_cast<size_t>(en)};
      }
    }
    return RegexResult::kMatch;
  }

  std::vector<Inst> prog_;
  std::vector<std::bitset<256>> classes_;
  size_t groups_ = 0;
  RegexLimits limits_;
  std::string error_;
};

}  // namespace lightusd
