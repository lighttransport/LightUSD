// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
//
// Composition regressions, one scene each. Expected values follow OpenUSD.
#include "../compat/posix_compat.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "../../src/pcp/batched-compose.hh"
#include "../../src/pcp/cache.hh"
#include "../../src/pcp/layer-registry.hh"
#include "layer/asset-anchor.hh"
#include "layer/layer.hh"
#include "resolver/asset-resolver.hh"
#include "stage/stage.hh"
#include "writer/usda-writer.hh"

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
std::vector<std::string> g_files;

std::string Write(const std::string &name, const std::string &body) {
  const std::string path = g_dir + "/" + name;
  std::ofstream(path) << "#usda 1.0\n" << body;
  g_files.push_back(path);
  return path;
}

bool Has(const std::string &text, const std::string &needle) {
  return text.find(needle) != std::string::npos;
}

// The text of the prim `name` (to the closing brace at its indentation).
std::string Prim(const std::string &text, const std::string &name) {
  const size_t at = text.find("\"" + name + "\"");
  if (at == std::string::npos) return "";
  const size_t line = text.rfind('\n', at) + 1;
  const std::string indent(text.find_first_not_of(' ', line) - line, ' ');
  const size_t end = text.find("\n" + indent + "}", at);
  return text.substr(line, end - line);
}

std::string Compose(const std::string &root, const pcp::CompositionOptions &base = {}) {
  std::string first;
  for (int threads : {1, 8}) {
    AssetResolver resolver;
    pcp::CompositionOptions options = base;
    options.num_threads = threads;
    options.report_missing_arc_assets = true;
    Stage stage;
    std::string warn, err;
    CHECK(pcp::ComposeStageFromFile(root, resolver, &stage, options, &warn, &err),
          root + ": " + err);
    if (!stage.GetRootLayer()) return first;
    const std::string text = WriteLayerToString(*stage.GetRootLayer());
    if (threads == 1) first = text;
    CHECK(text == first, root + ": threads change the result");
  }
  return first;
}

// The class is authored in the root layer, so the reference's offset does not
// apply to it; the referenced layer's own samples are shifted.
void TestImpliedClassOffset() {
  Write("cls_mid.usda", R"(
def "M" {
    def "Char" ( inherits = </M/_cls> ) { double own.timeSamples = { 0: 1, 10: 2 } }
    class "_cls" { double c.timeSamples = { 0: 5, 10: 6 } }
}
def "R" ( inherits = </_class_A> ) { }
)");
  const std::string out = Compose(Write("cls_root.usda", R"(
class "_class_A" { double t.timeSamples = { 0: 1, 10: 2 } }
def "W" ( references = @./cls_mid.usda@</R> (offset = 100) ) { }
def "V" ( references = @./cls_mid.usda@</M> (offset = 100) ) {
    over "_cls" { double e.timeSamples = { 0: 7, 10: 8 } }
}
)"));
  const std::string w = Prim(out, "W"), c = Prim(out, "Char");
  CHECK(Has(w, "0: 1") && Has(w, "10: 2") && !Has(w, "100:"), "root class: " + w);
  CHECK(Has(c, "100: 1") && Has(c, "100: 5"), "referenced samples shift: " + c);
  CHECK(Has(c, "0: 7") && !Has(c, "100: 7"), "implied sub-root class: " + c);
}

void TestVariantContext() {
  Write("set_010.usda", "def \"S\" { int found = 1 }\n");
  const std::string out = Compose(Write("var_root.usda", R"((
    expressionVariables = { string SHOT = "010" }
)
def "A" ( variants = { string v = "on" }
          prepend variantSets = "v" ) {
    variantSet "v" = {
        "on" {
            def "Kid" ( references = @`"./set_${SHOT}.usda"`@</S> ) { }
        }
    }
}
)"));
  CHECK(Has(Prim(out, "Kid"), "int found = 1"), "expression in an option: " + out);
}

void TestNestedVariantSelection() {
  const std::string nested = R"(
def "P" ( variants = { string model = "A" }
          prepend variantSets = "model"
          prepend references = </Weak> ) {
    variantSet "model" = {
        "A" ( prepend variantSets = "lod" ) {
            variantSet "lod" = {
                "high" { int lod = 2
                         def "HighKid" { } }
                "low" { int lod = 1 }
            }
        }
    }
}
)";
  const std::string weak = Compose(Write(
      "nest_weak.usda",
      nested + "def \"Weak\" ( variants = { string lod = \"high\" } ) { int lod = 0 }\n"));
  CHECK(Has(Prim(weak, "P"), "int lod = 2") && Has(Prim(weak, "P"), "HighKid"),
        "nested set selected at a weaker site: " + weak);
  pcp::CompositionOptions options;
  options.variant_fallbacks["lod"] = {"low"};
  const std::string fallback =
      Compose(Write("nest_fb.usda", nested + "def \"Weak\" { }\n"), options);
  CHECK(Has(Prim(fallback, "P"), "int lod = 1"), "nested fallback: " + fallback);
}

void TestVariantActive() {
  const std::string out = Compose(Write("active.usda", R"(
def "P" ( variants = { string v = "on" }
          prepend variantSets = "v"
          prepend references = </Base> ) {
    variantSet "v" = {
        "on" ( active = true ) { }
    }
}
def "Base" ( active = false ) { def "Kid" { } }
)"));
  CHECK(Has(Prim(out, "P"), "Kid"), "active option keeps the children: " + out);
}

void TestBracketPath() {
  const std::string dir = g_dir + "/shot[1]";
  CHECK(::mkdir(dir.c_str(), 0700) == 0, "create " + dir);
  Write("shot[1]/a.usda", "def \"A\" { int x = 3 }\n");
  const std::string root =
      Write("shot[1]/root.usda", "def \"R\" ( references = @./a.usda@</A> ) { }\n");
  const std::string out = Compose(root);
  CHECK(Has(out, "int x = 3"), "a directory name with [: " + out);
  std::remove((dir + "/a.usda").c_str());
  std::remove((dir + "/root.usda").c_str());
  ::rmdir(dir.c_str());
}

void TestExpressionVariableKinds() {
  Write("pick_high.usda", "def \"L\" { string lod = \"high\" }\n");
  Write("pick_low.usda", "def \"L\" { string lod = \"low\" }\n");
  Write("pick.usda", R"((
    subLayers = [@`if(contains(${LODS}, "high"), "./pick_high.usda", "./pick_low.usda")`@]
)
)");
  for (const char *lod : {"high", "low"})
    Write(std::string("vars_") + lod + ".usda",
          std::string("(\n    expressionVariables = { string[] LODS = [\"") + lod +
              "\"] }\n)\ndef \"S\" ( references = @./pick.usda@</L> ) { }\n");
  const std::string out = Compose(Write("vars_root.usda", R"(
def "H" ( references = @./vars_high.usda@</S> ) { }
def "G" ( references = @./vars_low.usda@</S> ) { }
)"));
  CHECK(Has(Prim(out, "H"), "\"high\"") && Has(Prim(out, "G"), "\"low\""),
        "array variables select different stacks: " + out);
}

void TestAssetAnchor() {
  const std::string dir = g_dir + "/lib";
  CHECK(::mkdir(dir.c_str(), 0700) == 0, "create " + dir);
  Write("lib/a.usda", R"(
def "Tex" ( variants = { string v = "x" }
            prepend variantSets = "v" ) {
    asset inputs:file = @./tex.png@
    variantSet "v" = { "x" { asset inputs:normal = @./n.png@ } }
}
)");
  const std::string root = Write("anchor.usda", R"(
def "One" ( references = @./lib/a.usda@</Tex> ) { float s = 2 }
def "Two" ( references = @./lib/a.usda@</Tex> ) { asset inputs:own = @./own.png@ }
)");
  AssetResolver resolver;
  Stage stage;
  std::string warn, err;
  CHECK(pcp::ComposeStageFromFile(root, resolver, &stage, {}, &warn, &err), err);
  const auto file = [&](const char *prim, const char *name) {
    const PrimSpec *p = stage.GetRootLayer()->prim_at_path(prim);
    const Value *v = p ? p->property_value(name) : nullptr;
    if (!v || !v->as_asset_path()) return std::string("(none)");
    return ResolveAssetAnchorPath(std::string(*v->as_asset_path()), p->asset_anchor_id());
  };
  const auto ends = [&](const std::string &path, const std::string &tail) {
    CHECK(path.size() > tail.size() &&
              path.compare(path.size() - tail.size(), tail.size(), tail) == 0,
          path + " should end with " + tail);
  };
  ends(file("/One", "inputs:file"), "/lib/tex.png");
  ends(file("/One", "inputs:normal"), "/lib/n.png");
  ends(file("/Two", "inputs:file"), "/lib/tex.png");
  ends(file("/Two", "inputs:normal"), "/lib/n.png");
  ends(file("/Two", "inputs:own"), "/own.png");
  CHECK(!Has(file("/Two", "inputs:own"), "/lib/"), "own path keeps the root anchor");
  std::remove((dir + "/a.usda").c_str());
  ::rmdir(dir.c_str());
}

pcp::Cache OpenCache(AssetResolver &resolver, const std::string &root,
                     const pcp::CompositionOptions &options = {},
                     std::shared_ptr<Layer> *root_layer = nullptr) {
  std::string warn, err;
  auto layer = pcp::LoadLayerFromFile(root, &warn, &err, pcp::LayerLoadOptions());
  if (root_layer) *root_layer = layer;
  auto cache = pcp::Cache::Open(resolver, layer, root, options);
  CHECK(bool(cache), "open " + root);
  return std::move(*cache);
}

int IntValue(pcp::Cache &cache, const char *prim, const char *name) {
  std::string warn, err;
  const PrimSpec *p = cache.ComposePrim(Path(prim), &warn, &err);
  const Value *v = p ? p->property_value(name) : nullptr;
  return v && v->as_int() ? *v->as_int() : -1;
}

void TestInvalidation() {
  AssetResolver resolver;
  Write("inv_asset.usda", "def \"A\" { int x = 1 }\n");
  const std::string root = Write("inv_root.usda", R"(
def "R" ( references = @./inv_asset.usda@</A> ) { }
def "Set" ( variants = { string v = "a" }
            prepend variantSets = "v" ) {
    variantSet "v" = { "a" { int y = 1 } "b" { int y = 2 } }
}
def "User" ( references = </Set> ) { }
def "Src" { int z = 3 }
def "SrcUser" ( references = </Src> ) { }
)");
  std::shared_ptr<Layer> edited;
  pcp::Cache cache = OpenCache(resolver, root, {}, &edited);
  CHECK(IntValue(cache, "/R", "x") == 1, "first composition");
  CHECK(IntValue(cache, "/SrcUser", "z") == 3, "referenced value");
  const std::string asset = Write("inv_asset.usda", "def \"A\" { int x = 2 }\n");
  for (const std::string &id : cache.layer_registry().identifiers())
    if (Has(id, "inv_asset")) cache.InvalidateLayer(id);
  CHECK(IntValue(cache, "/R", "x") == 2, "InvalidateLayer picks up the new layer");

  CHECK(IntValue(cache, "/User", "y") == 1, "variant a");
  cache.SetVariantSelections({{"/Set", {{"v", "b"}}}});
  CHECK(IntValue(cache, "/Set", "y") == 2, "the selected variant changes");
  // Selections are per composed prim: /User keeps its own.
  CHECK(IntValue(cache, "/User", "y") == 1, "a referencing prim keeps its variant");

  edited->prim_at_path_mutable("/Src")->upsert_property("z", Value(int32_t(4)));
  cache.Invalidate(Path("/Src"));
  CHECK(IntValue(cache, "/SrcUser", "z") == 4, "an edited prim reaches prims that reference it");
}

void TestFailedReload() {
  AssetResolver resolver;
  pcp::CompositionOptions options;
  options.error_when_asset_not_found = true;
  const std::string root = Write("reload.usda", "def \"A\" { int x = 1 }\n");
  pcp::Cache cache = OpenCache(resolver, root, options);
  CHECK(IntValue(cache, "/A", "x") == 1, "before reload");
  Write("reload.usda", "(\n    subLayers = [@./gone.usda@]\n)\ndef \"A\" { int x = 2 }\n");
  std::string warn, err;
  CHECK(!cache.ReloadLayer(root, &warn, &err), "a missing sublayer fails the reload");
  CHECK(IntValue(cache, "/A", "x") == 1, "the old content stays usable");
  Write("reload.usda", "def \"A\" { int x = 3 }\n");
  CHECK(cache.ReloadLayer(root, &warn, &err) && IntValue(cache, "/A", "x") == 3,
        "a later reload works");
}

void TestBatched() {
  const std::string body = "def \"W\" { def \"A\" { int x = 1 } def \"B\" ( references = </W/A> ) { } }\n";
  AssetResolver resolver;
  const std::string text = "#usda 1.0\n" + body;
  const std::string id = resolver.RegisterMemoryAsset(
      "mem_root.usda", std::vector<uint8_t>(text.begin(), text.end()));
  Stage whole, batched;
  std::string warn, err;
  CHECK(pcp::ComposeStageFromFile(id, resolver, &whole, {}, &warn, &err), "memory root: " + err);
  CHECK(pcp::ComposeStageBatched(id, resolver, &batched, {}, {}, &warn, &err),
        "batched memory root: " + err);
  if (whole.GetRootLayer() && batched.GetRootLayer())
    CHECK(WriteLayerToString(*whole.GetRootLayer()) ==
              WriteLayerToString(*batched.GetRootLayer()), "same result");

  Stage partial;
  warn.clear();
  err.clear();
  AssetResolver files;
  CHECK(pcp::ComposeStageBatched(
            Write("missing_sub.usda", "(\n    subLayers = [@./anim_gone.usda@]\n)\n" + body),
            files, &partial, {}, {}, &warn, &err), "permissive batched: " + err);
  CHECK(Has(warn + err, "anim_gone.usda"), "a missing sublayer is reported: " + warn + err);
}

// A stored (uncompressed) zip with one entry.
std::vector<uint8_t> Package(const std::string &name, const std::string &data) {
  uint32_t crc = 0xffffffffu;
  for (unsigned char c : data) {
    crc ^= c;
    for (int k = 0; k < 8; ++k) crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
  }
  crc = ~crc;
  std::vector<uint8_t> z;
  const auto put = [&](uint32_t v, int bytes) {
    for (int i = 0; i < bytes; ++i) z.push_back(uint8_t(v >> (8 * i)));
  };
  const uint32_t size = uint32_t(data.size()), len = uint32_t(name.size());
  const uint32_t pad = (64 - (30 + len) % 64) % 64;
  put(0x04034b50, 4); put(10, 2); put(0, 2); put(0, 2); put(0, 4);
  put(crc, 4); put(size, 4); put(size, 4); put(len, 2); put(pad, 2);
  z.insert(z.end(), name.begin(), name.end());
  z.insert(z.end(), pad, 0);
  z.insert(z.end(), data.begin(), data.end());
  const uint32_t dir = uint32_t(z.size());
  put(0x02014b50, 4); put(10, 2); put(10, 2); put(0, 2); put(0, 2); put(0, 4);
  put(crc, 4); put(size, 4); put(size, 4); put(len, 2); put(0, 2); put(0, 2);
  put(0, 2); put(0, 2); put(0, 4); put(0, 4);
  z.insert(z.end(), name.begin(), name.end());
  const uint32_t dir_size = uint32_t(z.size()) - dir;
  put(0x06054b50, 4); put(0, 2); put(0, 2); put(1, 2); put(1, 2);
  put(dir_size, 4); put(dir, 4); put(0, 2);
  return z;
}

void TestPackages() {
  std::string warn, err;
  const std::string model = "#usda 1.0\ndef \"M\" { asset f = @./tex.png@ }\n";
  const std::vector<uint8_t> usd = Package("geo/model.usda", model);
  auto layer = pcp::LoadLayerFromMemory("/x/pkg.usdz[geo/model.usda]", usd.data(),
                                        usd.size(), &warn, &err, {});
  CHECK(layer, "entry of a memory package: " + err);
  if (layer)
    CHECK(ResolveAssetAnchorPath("./tex.png", layer->prim(0)->asset_anchor_id()) ==
              "/x/pkg.usdz[geo/tex.png]", "anchor inside the package");
  const std::vector<uint8_t> mtlx = Package(
      "mat/wood.mtlx",
      "<?xml version=\"1.0\"?>\n<materialx version=\"1.38\">\n"
      "  <standard_surface name=\"SR\" type=\"surfaceshader\" />\n"
      "  <surfacematerial name=\"Wood\" type=\"material\">\n"
      "    <input name=\"surfaceshader\" type=\"surfaceshader\" nodename=\"SR\" />\n"
      "  </surfacematerial>\n</materialx>\n");
  err.clear();
  layer = pcp::LoadLayerFromMemory("/x/m.usdz[mat/wood.mtlx]", mtlx.data(),
                                   mtlx.size(), &warn, &err, {});
  CHECK(layer && layer->prim_at_path("/MaterialX/Materials/Wood"),
        "MaterialX entry of a package: " + err);
}

}  // namespace

// A class arc to a prim that comes from another reference keeps the attributes
// written directly in the target's selected variant.
void TestClassArcToVariantProperties() {
  for (const std::string arc : {"inherits", "specializes", "references"}) {
    const std::string text = Compose(Write("inline_" + arc + ".usda", R"(
def "Src" {
  def "Base" ( variants = { string w = "x" }
    prepend variantSets = "w" ) {
    int plain = 1
    variantSet "w" = {
      "x" ( doc = "option" ) {
        int inlineAttr = 5
        rel inlineRel = </Src/Base/Kid>
        def "Kid" { int k = 1
        }
      }
      "y" { int inlineAttr = 6
      }
    }
  }
}
def "Mid" {
  def "Holder" ( prepend references = </Src> ) {
  }
  def "User" ( prepend )" + arc + R"( = </Mid/Holder/Base> ) {
  }
  def "Other" ( prepend )" + arc + R"( = </Mid/Holder/Base>
    variants = { string w = "y" } ) {
  }
}
def "Outer" ( prepend references = </Mid> ) {
}
)"));
    for (const char *root : {"Mid", "Outer"}) {
      const std::string user = Prim(Prim(text, root), "User");
      CHECK(Has(user, "int inlineAttr = 5") && Has(user, "int plain = 1") &&
                Has(user, std::string("inlineRel = </") + root + "/User/Kid>"),
            arc + ": " + text);
      CHECK(Has(Prim(Prim(text, root), "Other"), "int inlineAttr = 6"),
            arc + ": " + text);
    }
  }
}

int main() {
  g_dir = "pcp_regressions_" + std::to_string(getpid());
  if (::mkdir(g_dir.c_str(), 0700) != 0) {
    std::cerr << "FAIL: cannot create " << g_dir << "\n";
    return 1;
  }
  TestImpliedClassOffset();
  TestClassArcToVariantProperties();
  TestVariantContext();
  TestNestedVariantSelection();
  TestVariantActive();
  TestBracketPath();
  TestExpressionVariableKinds();
  TestAssetAnchor();
  TestInvalidation();
  TestFailedReload();
  TestBatched();
  TestPackages();
  for (const std::string &f : g_files) std::remove(f.c_str());
  ::rmdir(g_dir.c_str());
  if (g_failures) return 1;
  std::cout << "pcp regression tests passed\n";
  return 0;
}
