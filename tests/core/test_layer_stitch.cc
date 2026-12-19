// SPDX-License-Identifier: Apache-2.0
// Unit tests for StitchLayers / CombineStringListOps (layer/layer-stitch.hh).
#include "layer/layer-stitch.hh"
#include "reader/usda-reader.hh"
#include "writer/usda-writer.hh"

#include <iostream>
#include <string>
#include <vector>

using namespace lightusd;

namespace {

int failures = 0;

void Expect(bool cond, const char* what) {
  if (!cond) {
    std::cerr << "FAIL: " << what << "\n";
    ++failures;
  }
}

StringListOps Ops(bool is_explicit, std::vector<std::string> exp,
                  std::vector<std::string> pre, std::vector<std::string> app,
                  std::vector<std::string> del) {
  StringListOps o;
  o.authored = true;
  o.is_explicit = is_explicit;
  o.explicit_items = std::move(exp);
  o.prepended = std::move(pre);
  o.appended = std::move(app);
  o.deleted = std::move(del);
  return o;
}

void TestListOps() {
  StringListOps out;
  // Strong explicit wins.
  Expect(CombineStringListOps(Ops(true, {"a"}, {}, {}, {}),
                              Ops(false, {}, {"b"}, {}, {}), &out) &&
             out.is_explicit && out.explicit_items == std::vector<std::string>{"a"},
         "strong explicit wins");
  // Weak explicit: strong edits applied to it.
  Expect(CombineStringListOps(Ops(false, {}, {"x"}, {"y"}, {"b"}),
                              Ops(true, {"a", "b", "c"}, {}, {}, {}), &out) &&
             out.is_explicit &&
             out.explicit_items == std::vector<std::string>{"x", "a", "c", "y"},
         "strong edits over weak explicit");
  // Two edit lists combine; strong items leave weak's sublists.
  Expect(CombineStringListOps(Ops(false, {}, {"p"}, {"q"}, {"d"}),
                              Ops(false, {}, {"d", "w"}, {"p"}, {"q"}), &out) &&
             !out.is_explicit &&
             out.prepended == std::vector<std::string>{"p", "w"} &&
             out.appended == std::vector<std::string>{"q"} &&
             out.deleted == std::vector<std::string>{"d"},
         "combined prepend/append/delete");
  // `add` cannot be combined.
  StringListOps add = Ops(false, {}, {}, {}, {});
  add.added = {"a"};
  Expect(!CombineStringListOps(add, Ops(false, {}, {"b"}, {}, {}), &out) &&
             out.added == std::vector<std::string>{"a"},
         "add is not combinable");
  // Unauthored sides.
  Expect(CombineStringListOps(StringListOps(), Ops(false, {}, {"b"}, {}, {}),
                              &out) &&
             out.prepended == std::vector<std::string>{"b"},
         "unauthored strong takes weak");
}

std::string Stitch(const char* strong_text, const char* weak_text,
                   StitchReport* report) {
  auto s = LoadUSDAFromString(strong_text);
  auto w = LoadUSDAFromString(weak_text);
  if (!s.success || !w.success) return "<load failed>";
  StitchLayers(*s.stage.GetRootLayer(), *w.stage.GetRootLayer(), report);
  return WriteUSDAToString(s.stage);
}

bool Has(const std::string& text, const char* needle) {
  return text.find(needle) != std::string::npos;
}

void TestVariantContent() {
  StitchReport report;
  const std::string out = Stitch(R"USD(#usda 1.0
def Scope "P" (
  prepend variantSets = "look"
) {
  variantSet "look" = {
    "red" {
      float gain = 1
      float anim.timeSamples = { 0: 1 }
      def Scope "Child" { int x = 7 }
    }
  }
}
)USD",
                                 R"USD(#usda 1.0
def Scope "P" (
  prepend variantSets = "look"
) {
  variantSet "look" = {
    "red" {
      float gain = 5
      float anim.timeSamples = { 0: 9, 1: 2 }
      def Scope "Child" { int x = 1
        int y = 2 }
      def Scope "Other" {}
    }
  }
}
)USD",
                                 &report);
  Expect(report.warnings.empty() && report.errors.empty(), "variant: clean");
  Expect(Has(out, "float gain = 1"), "variant: strong inline value");
  Expect(!Has(out, "gain = 5"), "variant: weak inline value dropped");
  Expect(Has(out, "0: 1,") && Has(out, "1: 2,") && !Has(out, "0: 9"),
         "variant: time sample union");
  Expect(Has(out, "int x = 7") && Has(out, "int y = 2"),
         "variant: content child merged");
  Expect(Has(out, "def Scope \"Other\""), "variant: content child added");
  if (failures) std::cerr << out;
}

void TestConflictsAndRelationships() {
  StitchReport report;
  const std::string out = Stitch(R"USD(#usda 1.0
def "P" {
  float a = 1
  rel r = None
  rel declared
}
)USD",
                                 R"USD(#usda 1.0
def "P" (
  customData = { int k = 1 }
) {
  rel a = </X>
  rel r = </Y>
  rel declared = </Z>
  rel extra = [</E1>, </E2>]
}
)USD",
                                 &report);
  Expect(report.warnings.size() == 1 && Has(report.warnings[0], "/P.a"),
         "conflict: one spec-type warning");
  Expect(Has(out, "float a = 1"), "conflict: attribute kept");
  Expect(Has(out, "rel r = None"), "rel: strong explicit None wins");
  Expect(Has(out, "rel declared = </Z>"),
         "rel: declared-only strong takes weak targets");
  Expect(Has(out, "rel extra = [") && Has(out, "</E2>,"), "rel: new relationship");
  Expect(Has(out, "int k = 1"), "customData copied");
  if (failures) std::cerr << out;
}

}  // namespace

int main() {
  TestListOps();
  TestVariantContent();
  TestConflictsAndRelationships();
  if (failures) {
    std::cerr << failures << " layer stitch check(s) failed\n";
    return 1;
  }
  std::cout << "layer stitch tests passed\n";
  return 0;
}
