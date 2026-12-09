// SPDX-License-Identifier: Apache-2.0
//
// C++ wrapper over the bounded C11 regex engine (src/c/simple-regex.{h,c}).
//
// Why not std::regex: it is a backtracking engine that recurses per input
// character (stack overflow on long lines), can go exponential, and is heavy
// for wasm. The C11 engine is a Thompson/Pike VM:
//   * time   O(input * program)   - never backtracks, no exponential blowup
//   * memory O(program * groups)  - fixed by the compile limits below
//   * stack  bounded              - matching uses explicit stacks, no recursion
//   * input  capped (max_input)   - longer text returns kInputTooLong instead
//                                   of being scanned
// This header only adapts the C API to RAII/string_view; the syntax subset is
// documented in src/c/simple-regex.h. C++17, no exceptions, no RTTI.
#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "c/simple-regex.h"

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
    re_.reset();
    error_.clear();
    lu_regex_limits l;
    l.max_pattern = limits.max_pattern;
    l.max_program = limits.max_program;
    l.max_nodes = limits.max_nodes;
    l.max_depth = limits.max_depth;
    l.max_groups = limits.max_groups;
    l.max_repeat = limits.max_repeat;
    l.max_input = limits.max_input;
    char err[160];
    lu_regex* raw = nullptr;
    int rc = lu_regex_compile(lu_view{pattern.data(), pattern.size()}, &l, &raw, err, sizeof err);
    if (rc != LU_OK) {
      error_ = err[0] ? err : "regex compile failed";
      return false;
    }
    re_.reset(raw);
    return true;
  }
  bool valid() const { return re_ != nullptr; }
  const std::string& error() const { return error_; }
  size_t group_count() const { return re_ ? lu_regex_group_count(re_.get()) : 0; }  // excluding group 0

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
  struct Deleter {
    void operator()(lu_regex* r) const { lu_regex_destroy(r); }
  };

  RegexResult Run(std::string_view text, size_t start, bool full, RegexMatch* m) const {
    if (!re_) return RegexResult::kNoMatch;
    std::vector<lu_regex_span> spans(m ? group_count() + 1 : 0);
    lu_view v{text.data(), text.size()};
    lu_regex_span* out = spans.empty() ? nullptr : spans.data();
    int rc = full ? lu_regex_full_match(re_.get(), v, out, spans.size())
                  : lu_regex_search(re_.get(), v, start, out, spans.size());
    if (rc == LU_ERR_LIMIT) return RegexResult::kInputTooLong;
    if (rc != 1) return RegexResult::kNoMatch;
    if (m) {
      m->text_ = text;
      m->spans_.assign(spans.size(), RegexSpan());
      for (size_t g = 0; g < spans.size(); ++g)
        if (spans[g].begin != LU_REGEX_NPOS) m->spans_[g] = {spans[g].begin, spans[g].end};
    }
    return RegexResult::kMatch;
  }

  std::unique_ptr<lu_regex, Deleter> re_;
  std::string error_;
};

}  // namespace lightusd
