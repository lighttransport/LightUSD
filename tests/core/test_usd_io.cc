// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
//
// USDA and USDC spellings that OpenUSD reads: they must load, and survive a
// write in either format. Expected results were compared with OpenUSD 26.11.
#include <cstdint>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "../../src/pcp/layer-registry.hh"
#include "layer/layer.hh"
#include "layer/prim-spec.hh"
#include "parser/ascii-parser.hh"
#include "writer/prim-printer.hh"
#include "writer/usda-writer.hh"
#include "writer/usdc-writer.hh"
#include "writer/usdz-writer.hh"

using namespace lightusd;

namespace {

int g_failures = 0;
#define CHECK(cond, msg)                                                 \
  do {                                                                   \
    if (!(cond)) {                                                       \
      std::cerr << "FAIL: " << (msg) << "  (line " << __LINE__ << ")\n"; \
      ++g_failures;                                                      \
    }                                                                    \
  } while (0)

std::string g_dir;

bool Has(const std::string &text, const std::string &needle) {
  return text.find(needle) != std::string::npos;
}

std::shared_ptr<Layer> Load(const std::string &path, std::string *err) {
  std::string warn;
  return pcp::LoadLayerFromFile(path, &warn, err, pcp::LayerLoadOptions());
}

std::string Prim(const std::string &body) {
  return "#usda 1.0\ndef \"A\"\n{\n" + body + "\n}\n";
}

// USDA text of `text` after a load; through USDC first when asked.
std::string Rewrite(const std::string &text, bool usdc = false) {
  const std::string path = g_dir + "/io.usda";
  std::ofstream(path, std::ios::binary) << text;
  std::string err;
  auto layer = Load(path, &err);
  for (int pass = 0; layer && usdc && pass < 2; ++pass) {
    const std::string crate = g_dir + "/io" + std::to_string(pass) + ".usdc";
    const auto written = WriteLayerToUSDCFile(crate, *layer);
    CHECK(written.success, "write USDC: " + written.error);
    layer = Load(crate, &err);
  }
  if (!layer) return "LOAD FAILED: " + err;
  return WriteLayerToString(*layer);
}

void Expect(const std::string &text, const std::string &needle, bool usdc = false) {
  const std::string out = Rewrite(text, usdc);
  CHECK(Has(out, needle), "expected `" + needle + "` in\n" + out);
  if (!usdc) {
    const std::string again = Rewrite(out);
    CHECK(again == out, "a second round trip changes\n" + out + "to\n" + again);
  }
}

void ExpectError(const std::string &text) {
  const std::string out = Rewrite(text);
  CHECK(Has(out, "LOAD FAILED"), "expected an error, got\n" + out);
}

void TestArrays() {
  Expect(Prim("float[] x = [1e-50, 1, 1e40]"), "float[] x = [0, 1, inf]");
  Expect(Prim("double[] x = [1e-400, 1e400]"), "double[] x = [0, inf]");
  Expect(Prim("bool[] b = [True, False]"), "bool[] b = [");
  Expect(Prim("int[] x = [1, /* c ] ' */ 2, // ]\n 3]\nint y = 4"), "int[] x = [1, 2, 3]");
  Expect(Prim("int[] x = [1, /* c ] ' */ 2, // ]\n 3]\nint y = 4"), "int y = 4");
  Expect(Prim("float2[] x = [(1, /* , */ 2)]"), "float2[] x = [(1, 2)]");
  Expect(Prim("asset[] b = [@C:\\tex\\@, @b@]\nint y = 4"), "@C:\\tex\\@, @b@");
  Expect(Prim("asset[] b = [@http://a/b@, @@@c@d@@@]"), "[@http://a/b@, @@@c@d@@@]");
  Expect(Prim("string a = \"\\u0041\"\nstring[] b = [\"\\u0041\"]"), "string a = \"u0041\"");
  Expect(Prim("string a = \"\\u0041\"\nstring[] b = [\"\\u0041\"]"), "string[] b = [\"u0041\"]");
  ExpectError(Prim("int2 x = (3000000000, 1)"));
  ExpectError(Prim("uint2 x = (4294967296, 1)"));
  Expect(Prim("int2 x = (-2147483648, 2147483647)\nuint2 u = (4294967295, 0)"), "(-2147483648, 2147483647)");
  Expect(Prim("int[] x = edit [append 5 # note\n]\nint y = 4"), "int[] x = edit [append 5]");
}

void TestCommentsAndStatements() {
  Expect("#usda 1.0\n// note\ndef \"A\" // end\n{\n}\n", "def \"A\"");
  Expect("#usda 1.0\ndef \"A\" {}\n/* end */", "def \"A\"");
  ExpectError("#usda 1.0\ndef \"A\" {}\n/* end ");
  Expect(Prim("reorder nameChildren = \"b\"\ndef \"a\" {}\ndef \"b\" {}"), "reorder nameChildren = ");
  Expect("#usda 1.0\ndef \"A\" (variants = { string a = \"x\"; string b = \"y\" }) {}\n", "string b = \"y\"");
  Expect("#usda 1.0\ndef \"A\" (variants = { string class = \"x\" }) {}\n", "string class = \"x\"");
  Expect("#usda 1.0\ndef \"A\" (variants = { string \"a-b\" = \"x\" }) {}\n", "string \"a-b\" = \"x\"");
  ExpectError("#usda 1.0\ndef \"A\" (variants = { string a = 5 }) {}\n");
  ExpectError(Prim("int x = 1 ( customData = { int big = 3000000000 } )"));
  ExpectError(Prim("rel r = [</A>, \"foo\"]"));
  ExpectError(Prim("float x.connect = [</A.y>, 5]"));
  ExpectError("#usda 1.0\ndef \"A\" (apiSchemas = [\"A\", 5, \"B\"]) {}\n");
  Expect("#usda 1.0\ndef \"A\" (prepend apiSchemas = \"B\") {}\n", "apiSchemas = ");

  const std::string stray = Prim("</foo>\n123");
  for (bool strict : {false, true}) {
    ParseOptions options;
    options.strict_aousd_conformance = strict;
    AsciiParser parser(options);
    CHECK(parser.Parse(stray.data(), stray.size()) == !strict, "stray tokens fail only in strict mode");
  }
}

void TestStatementsKept() {
  const std::string spline = Prim(
      "double s = 1 (doc = \"d\")\ndouble s.spline = {\n1: 5; post held,\n}\ndouble s.connect = </Q.y>\n"
      "int[] e = edit [append 5]\nint[] e.connect = </Q.e>");
  Expect(spline, "double s = 1 (");
  Expect(spline, "double s.spline = ");
  Expect(spline, "double s.connect = </Q.y>");
  Expect(spline, "int[] e.connect = </Q.e>");
  Expect(Prim("uniform float u.timeSamples = {1: 1, 2: 2}"), "uniform float u.timeSamples");
}

void TestCrate() {
  Expect(Prim("uint2 u.timeSamples = {0: (4294967295, 1)}"), "0: (4294967295, 1)", true);
  Expect(Prim("uint2[] u.timeSamples = {0: [(3000000000, 1)]}"), "0: [(3000000000, 1)]", true);
  const std::string permission =
      "#usda 1.0\ndef \"A\" (permission = private)\n{\n    float a = 1 (permission = private)\n}\n";
  const std::string out = Rewrite(permission, true);
  CHECK(out.find("permission = private") != out.rfind("permission = private"), "both permissions in\n" + out);
  Expect("#usda 1.0\n(\n    hasOwnedSubLayers = true\n    owner = \"me\"\n)\ndef \"A\" {}\n",
         "hasOwnedSubLayers = true", true);
  const std::string targets = Prim(
      "rel r = </A/x>\nrel ra = </A.r[/A/x].foo>\nrel rb = </P/Q.r[/A.b[/C].d]>\ndef \"x\" {}");
  Expect(targets, "</A.r[/A/x].foo>", true);
  Expect(targets, "</P/Q.r[/A.b[/C].d]>", true);
  Expect(targets, "rel r = </A/x>", true);
  const std::string option = Rewrite(
      "#usda 1.0\ndef \"A\" (prepend variantSets = \"v\")\n{\n    variantSet \"v\" = {\n        \"o\" {\n"
      "            def \"Z\" {}\n            def \"M\" {}\n            def \"B\" {}\n        }\n    }\n}\n", true);
  CHECK(option.find("\"Z\"") < option.find("\"M\"") && option.find("\"M\"") < option.find("\"B\""),
        "authored child order of an option in\n" + option);
}

void TestPrintersAndPackages() {
  const std::string path = g_dir + "/print.usda";
  std::ofstream(path, std::ios::binary)
      << "#usda 1.0\n(\n    subLayers = [@@@a@b.usda@@@]\n)\nclass \"C\" {}\ndef \"A\" (inherits = </C>)\n{\n    int b = None\n}\n";
  std::string err;
  auto layer = Load(path, &err);
  CHECK(layer, "load print.usda: " + err);
  if (layer) {
    const std::string text = PrintLayer(*layer);
    CHECK(Has(text, "[</C>]") && Has(text, "int b = None") && Has(text, "@@@a@b.usda@@@"), text);
    std::vector<uint8_t> root_data;
    const auto root = WriteLayerToUSDCMemory(root_data, *layer);
    CHECK(root.success, "root layer");
    for (const auto &name : std::vector<std::pair<std::string, bool>>{
             {"textures/wood..png", true}, {"../a.png", false}, {"./a.png", false},
             {"a//b.png", false}, {"a/", false}, {"/a.png", false}}) {
      std::map<std::string, std::vector<uint8_t>> assets = {{name.first, {1, 2, 3}}};
      std::vector<uint8_t> archive;
      const auto r = WriteUSDZFromUSDCAndAssetsToMemory(archive, root_data.data(), root_data.size(), assets);
      CHECK(r.success == name.second, "package path " + name.first + ": " + r.error);
    }
  }
}

}  // namespace

int main() {
  g_dir = ".";
  TestArrays();
  TestCommentsAndStatements();
  TestStatementsKept();
  TestCrate();
  TestPrintersAndPackages();
  if (g_failures) {
    std::cerr << g_failures << " failure(s)\n";
    return 1;
  }
  std::cout << "USD I/O tests passed\n";
  return 0;
}
