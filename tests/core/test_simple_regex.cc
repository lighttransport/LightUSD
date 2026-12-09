// SPDX-License-Identifier: Apache-2.0
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "simple-regex.hh"

using lightusd::RegexLimits;
using lightusd::RegexMatch;
using lightusd::RegexResult;
using lightusd::SimpleRegex;

static int failures = 0;
#define CHECK(cond)                                                      \
  do {                                                                   \
    if (!(cond)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++failures; } \
  } while (0)

static bool Find(const char* pat, const std::string& text, std::string* whole = nullptr) {
  SimpleRegex re(pat);
  if (!re.valid()) { std::fprintf(stderr, "bad pattern %s: %s\n", pat, re.error().c_str()); ++failures; return false; }
  RegexMatch m;
  bool ok = re.Search(text, &m) == RegexResult::kMatch;
  if (ok && whole) *whole = m.str(0);
  return ok;
}
static bool Full(const char* pat, const std::string& text) {
  SimpleRegex re(pat);
  if (!re.valid()) { std::fprintf(stderr, "bad pattern %s: %s\n", pat, re.error().c_str()); ++failures; return false; }
  return re.FullMatch(text) == RegexResult::kMatch;
}
static bool Bad(const char* pat, const RegexLimits& l = RegexLimits()) { return !SimpleRegex(pat, l).valid(); }

int main() {
  std::string w;
  // literals, classes, anchors, escapes
  CHECK(Find("abc", "xxabcxx", &w) && w == "abc");
  CHECK(!Find("abd", "xxabcxx"));
  CHECK(Find("^ab", "abc") && !Find("^bc", "abc"));
  CHECK(Find("bc$", "abc") && !Find("ab$", "abc"));
  CHECK(Find("a.c", "abc") && !Find("a.c", "a\nc"));
  CHECK(Find("[a-c]+", "xxbcaz", &w) && w == "bca");
  CHECK(Find("[^a-c]+", "abxyc", &w) && w == "xy");
  CHECK(Find("[]a]+", "x]a]", &w) && w == "]a]");
  CHECK(Find("[\\d.]+", "v 12.5x", &w) && w == "12.5");
  CHECK(Find("\\d+", "ab 123 c", &w) && w == "123");
  CHECK(Find("\\w+", "  foo_1 ", &w) && w == "foo_1");
  CHECK(Find("\\s+$", "ab  \t") && !Find("\\S+$", "ab  "));
  CHECK(Find("a\\.b", "a.b") && !Find("a\\.b", "axb"));
  CHECK(Find("\\bdef\\b", "x def y") && !Find("\\bdef\\b", "undefined"));
  CHECK(Find("\\Bef", "undefined"));
  // alternation: leftmost-first (Perl) semantics
  CHECK(Find("a|ab", "ab", &w) && w == "a");
  CHECK(Find("(?:def|over|class)", "xx over", &w) && w == "over");
  CHECK(Full("a|ab", "ab"));
  // quantifiers, greedy vs lazy
  CHECK(Find("a*", "baaa", &w) && w.empty());
  CHECK(Find("a+", "baaa", &w) && w == "aaa");
  CHECK(Find("a+?", "baaa", &w) && w == "a");
  CHECK(Find("colou?r", "color") && Find("colou?r", "colour"));
  CHECK(Find("a{2}", "aaa", &w) && w == "aa");
  CHECK(Find("a{2,}", "aaaa", &w) && w == "aaaa");
  CHECK(Find("a{1,3}", "aaaa", &w) && w == "aaa");
  CHECK(Find("a{1,3}?", "aaaa", &w) && w == "a");
  CHECK(Find("x{", "x{") && Find("a{,2}", "a{,2}"));  // literal braces
  // captures
  {
    SimpleRegex re("apiSchemas\\s*=\\s*\\[([^\\]]*)\\]");
    RegexMatch m;
    CHECK(re.Search("prepend apiSchemas = [\"A\", \"B\"] x", &m) == RegexResult::kMatch);
    CHECK(m.size() == 2 && m[1] == "\"A\", \"B\"");
    // search with a start offset + iterate
    SimpleRegex name("\"([A-Za-z0-9_:]+)\"");
    std::string text = "[\"A\", \"B:c\", \"D\"]";
    std::string got;
    size_t at = 0;
    RegexMatch n;
    while (name.Search(text, &n, at) == RegexResult::kMatch) { got += n.str(1) + ";"; at = n.end(0); }
    CHECK(got == "A;B:c;D;");
  }
  {
    // the property-header pattern used by the SimReady physics test
    SimpleRegex head("^\\s*(?:(?:prepend|append)\\s+)?(?:(?:uniform|custom)\\s+)*([A-Za-z0-9_]+(?:\\[\\])?)\\s+([A-Za-z_][A-Za-z0-9_:]*?)(\\.[A-Za-z]+)?\\s*$");
    RegexMatch m;
    CHECK(head.Search("    uniform token physics:approximation ", &m) == RegexResult::kMatch);
    CHECK(m[1] == "token" && m[2] == "physics:approximation" && !m.has(3));
    CHECK(head.Search("    float physics:mass.timeSamples", &m) == RegexResult::kMatch);
    CHECK(m[2] == "physics:mass" && m[3] == ".timeSamples");
    CHECK(head.Search("    prepend rel physics:body0", &m) == RegexResult::kMatch && m[1] == "rel");
    CHECK(head.Search("def Xform \"x\"", &m) == RegexResult::kNoMatch);
    CHECK(head.Search("    float[] a:b", &m) == RegexResult::kMatch && m[1] == "float[]");
  }
  // bad patterns
  CHECK(Bad("(") && Bad(")") && Bad("[a") && Bad("*a") && Bad("a**") && Bad("a{2,1}") && Bad("\\") &&
        Bad("(?=a)") && Bad("(a)\\1") && Bad("^*"));
  // limits
  {
    RegexLimits l;
    l.max_pattern = 8;
    CHECK(Bad("aaaaaaaaaaaa", l));
    l = RegexLimits();
    CHECK(Bad("((a{1000}){1000}){1000}"));  // program limit
    l.max_depth = 4;
    CHECK(Bad("((((((a))))))", l));
    l = RegexLimits();
    l.max_groups = 2;
    CHECK(Bad("(a)(b)(c)", l));
    l = RegexLimits();
    l.max_input = 16;
    SimpleRegex re("a", l);
    CHECK(re.Search("aaaa") == RegexResult::kMatch);
    CHECK(re.Search(std::string(17, 'a')) == RegexResult::kInputTooLong);
    CHECK(re.FullMatch(std::string(17, 'a')) == RegexResult::kInputTooLong);
  }
  // pathological backtracking patterns stay linear, and long input needs no recursion
  {
    auto t0 = std::chrono::steady_clock::now();
    std::string text(200000, 'a');
    SimpleRegex evil("(a*)*b");
    CHECK(evil.valid() && evil.Search(text) == RegexResult::kNoMatch);
    SimpleRegex evil2("(a|aa)+$");
    CHECK(evil2.Search(text + "!") == RegexResult::kNoMatch);
    SimpleRegex dot(".*x");
    CHECK(dot.Search(text) == RegexResult::kNoMatch);
    SimpleRegex wide("^(?:[a-z]+\\s*=\\s*)?\"[^\"]*\"$");
    CHECK(wide.Search("k = \"" + text + "\"") == RegexResult::kMatch);
    double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::printf("pathological patterns over 200 KB input: %.3f s\n", sec);
    CHECK(sec < 20.0);
  }
  if (failures) { std::fprintf(stderr, "%d failure(s)\n", failures); return 1; }
  std::puts("simple-regex tests passed");
  return 0;
}
