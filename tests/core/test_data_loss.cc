// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
//
// Opinions that used to be lost or files that used to be destroyed without an
// error: saving a layer over itself, threaded USDA arrays, asset paths holding
// '@', and variant option contents. Also crate inputs that expand far beyond
// their file size.
#include "../compat/posix_compat.h"

#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include "../../src/pcp/cache.hh"
#include "../../src/pcp/layer-registry.hh"
#include "crate/crate-format.hh"
#include "layer/arc-reference.hh"
#include "layer/layer.hh"
#include "load-usd.hh"
#include "reader/usda-reader.hh"
#include "reader/usdc-reader.hh"
#include "stage/stage.hh"
#include "writer/usda-writer.hh"
#include "writer/usdc-writer.hh"

#include "nested_dictionary_usdc.inc"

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

std::string ReadAll(const std::string &path) {
  std::ifstream f(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(f), {});
}

void WriteAll(const std::string &path, const std::string &text) {
  std::ofstream f(path, std::ios::binary);
  f << text;
}

std::shared_ptr<Layer> LoadLayer(const std::string &path) {
  std::string warn, err;
  auto layer = pcp::LoadLayerFromFile(path, &warn, &err, pcp::LayerLoadOptions());
  CHECK(layer, "load " + path + ": " + err);
  return layer;
}

bool Has(const std::string &text, const std::string &needle) {
  return text.find(needle) != std::string::npos;
}

size_t TemporaryFiles(const std::string &dir) {
  size_t n = 0;
  if (DIR *d = opendir(dir.c_str())) {
    while (const dirent *e = readdir(d))
      if (std::string(e->d_name).compare(0, 10, ".lightusd-") == 0) ++n;
    closedir(d);
  }
  return n;
}

// Loading a layer keeps large arrays as references into the file.
void TestSaveOverItself(const std::string &dir) {
  std::string text = "#usda 1.0\ndef \"A\"\n{\n    float[] v = [";
  for (int i = 0; i < 300000; ++i) text += (i ? ", " : "") + std::to_string(i % 977);
  text += "]\n}\n";
  const std::string usda = dir + "/self.usda", usdc = dir + "/self.usdc";
  WriteAll(usda, text);
  auto source = LoadLayer(usda);
  if (!source) return;
  CHECK(WriteLayerToUSDCFile(usdc, *source).success, "first USDC write");
  const std::string before = ReadAll(usdc);
  {
    auto layer = LoadLayer(usdc);
    if (!layer) return;
    CHECK(WriteLayerToUSDCFile(usdc, *layer).success, "save USDC over itself");
  }
  CHECK(!before.empty() && ReadAll(usdc) == before,
        "a USDC layer saved over itself is unchanged");
  {
    auto layer = LoadLayer(usda);
    if (!layer) return;
    CHECK(WriteLayerToFile(usda, *layer).success, "save USDA over itself");
  }
  auto again = LoadLayer(usda);
  CHECK(again && WriteLayerToString(*again) == WriteLayerToString(*source),
        "a USDA layer saved over itself keeps its values");
  CHECK(!WriteLayerToUSDCFile(dir + "/missing/x.usdc", *source).success,
        "a missing directory is an error");
  CHECK(TemporaryFiles(dir) == 0, "no temporary file is left");
}

void TestThreadedArrays() {
  std::string text = "#usda 1.0\n\ndef \"A\"\n{\n";
  for (const char *type : {"uchar", "timecode", "double", "uint", "half", "int64"}) {
    text += std::string("    ") + type + "[] " + type + "_v = [";
    for (int i = 0; i < 140000; ++i) text += (i ? ", " : "") + std::to_string(i % 251);
    text += "]\n";
  }
  text += "}\n";
  LoadResult r = LoadUSDAFromString(text);
  CHECK(r.success, "parse arrays: " + r.error_summary);
  if (!r.success) return;
  const Layer &layer = *r.stage.GetRootLayer();
  USDAWriteOptions options;
  options.num_threads = 1;
  const std::string serial = WriteLayerToString(layer, options);
  options.num_threads = 4;
  const std::string parallel = WriteLayerToString(layer, options);
  CHECK(serial == parallel, "threads do not change the written arrays");
  CHECK(parallel.size() > 6u * 140000u * 3u, "arrays keep their elements");
}

void TestAssetPathsWithAt(const std::string &dir) {
  const std::string arc = "@foo@bar.usd@</P>?layerOffset=0.1234567891:2";
  CHECK(ArcAssetEnd(arc) == 12, "closing @ of an asset path holding @");
  CHECK(ArcAssetEnd("@a@</P>\x1f{ string s = \"x@y\" }") == 2,
        "@ in customData is not part of the asset path");
  CHECK(ArcAssetEnd("</P>") == std::string::npos, "internal arc");
  const std::string text =
      "#usda 1.0\n\ndef \"P\" (\n    prepend references = "
      "@@@foo@bar.usd@@@</P> (offset = 0.1234567891; scale = 2)\n"
      "    prepend payload = @plain.usd@\n)\n{\n}\n";
  LoadResult r = LoadUSDAFromString(text);
  CHECK(r.success, "parse @ path");
  if (!r.success) return;
  const Layer &layer = *r.stage.GetRootLayer();
  const std::string want = "@@@foo@bar.usd@@@</P> (offset = 0.1234567891; scale = 2)";
  CHECK(Has(WriteLayerToString(layer), want), "USDA keeps the @ path and offset");
  CHECK(WriteLayerToUSDCFile(dir + "/at.usdc", layer).success, "write @ USDC");
  if (auto back = LoadLayer(dir + "/at.usdc")) {
    const std::string out = WriteLayerToString(*back);
    CHECK(Has(out, want) && Has(out, "@plain.usd@"), "USDC keeps the @ path: " + out);
  }
}

const char *kVariants = R"(#usda 1.0

def "T"
{
}

def "A"
{
    def "Q" (
        variants = {
            string v = "o"
        }
        prepend variantSets = "v"
    )
    {
        variantSet "v" = {
            "o" (
                """a comment"""
                prepend apiSchemas = ["MaterialBindingAPI"]
                customData = {
                    dictionary d = {
                        string s = "x; y"
                    }
                }
                displayName = "Disp"
                instanceable = false
                references = [@./a.usda@</A>, @./b.usda@</B>]
            ) {
                rel material:binding = </T> (
                    bindMaterialAs = "strongerThanDescendants"
                )
                rel sibling = <../U>
                rel bare
                rel blocked = None
                token outputs:out
                float x = 3
                float x.connect = </T.y>
                float c.connect = None
                double t.timeSamples = {
                    0: 1,
                    1: 2,
                }
                double s.spline = {
                    bezier,
                    1: 5; post held,
                }
                reorder nameChildren = ["k2", "k1"]

                def "k1"
                {
                    rel up = <../../T>
                }

                def "k2"
                {
                }
            }
        }
    }
}
)";

// Everything an ordinary prim can hold must survive in a variant option, from
// USDA to USDA, to USDC and back.
void TestVariantContents(const std::string &dir) {
  LoadResult r = LoadUSDAFromString(kVariants);
  CHECK(r.success, "parse variants: " + r.error_summary);
  if (!r.success) return;
  const Layer &layer = *r.stage.GetRootLayer();
  const auto check = [](const std::string &out, const std::string &where) {
    for (const char *want :
         {"\"a comment\"", "prepend apiSchemas = [\"MaterialBindingAPI\"]",
          "string s = \"x; y\"", "displayName = \"Disp\"", "instanceable = false",
          "                references = [", "@./a.usda@</A>", "@./b.usda@</B>",
          "rel material:binding = </T> (",
          "bindMaterialAs = \"strongerThanDescendants\"", "rel sibling = </A/U>",
          "rel bare", "rel blocked = None", "token outputs:out", "float x = 3",
          "float x.connect = </T.y>", "float c.connect = None",
          "double t.timeSamples", "double s.spline", "reorder nameChildren",
          // pxr counts the option as one level for its child prims.
          "rel up = </A/Q/T>"})
      CHECK(Has(out, want), where + " keeps `" + want + "`");
    CHECK(out.find("@./a.usda@") < out.find("@./b.usda@"), where + " keeps arc order");
  };
  const std::string first = WriteLayerToString(layer);
  check(first, "USDA");
  LoadResult again = LoadUSDAFromString(first);
  CHECK(again.success && WriteLayerToString(*again.stage.GetRootLayer()) == first,
        "the written USDA is stable");
  const USDCWriteResult w = WriteLayerToUSDCFile(dir + "/v.usdc", layer);
  CHECK(w.success, "write variants to USDC: " + w.error);
  if (auto back = LoadLayer(dir + "/v.usdc")) check(WriteLayerToString(*back), "USDC");
}

void TestVariantComposition(const std::string &dir) {
  std::string source = kVariants;
  const std::string arcs = "references = [@./a.usda@</A>, @./b.usda@</B>]";
  source.erase(source.find(arcs), arcs.size());
  WriteAll(dir + "/asset.usda", source);
  WriteAll(dir + "/root.usda",
           "#usda 1.0\ndef \"W\" (\n    references = @./asset.usda@</A>\n)\n{\n}\n");
  Stage stage;
  std::string warn, err;
  CHECK(LoadUSDComposed(dir + "/root.usda", &stage, &warn, &err), "compose: " + err);
  const std::string out = WriteLayerToString(*stage.GetRootLayer());
  CHECK(Has(out, "MaterialBindingAPI"), "apiSchemas compose from an option");
  CHECK(Has(out, "strongerThanDescendants"), "binding strength composes");
  CHECK(Has(out, "rel sibling = </W/U>"), "relative option target is remapped: " + out);
  CHECK(Has(out, "rel up = </W/Q/T>"), "relative child target is remapped");
}

void TestMalformedVariantValue() {
  const std::string head =
      "#usda 1.0\ndef \"P\" (\n    prepend variantSets = \"v\"\n)\n{\n"
      "    variantSet \"v\" = {\n        \"o\" ";
  const std::string tail = "\n    }\n}\n";
  CHECK(LoadUSDAFromString(head + "{\n int a = 1\n }" + tail).success, "valid option");
  CHECK(!LoadUSDAFromString(head + "{\n int a = \"x\"\n }" + tail).success,
        "a malformed value in an option is an error");
  CHECK(!LoadUSDAFromString(head + "(\n references = 3\n ) {\n }" + tail).success,
        "a malformed arc in an option is an error");
}

void TestCrateExpansion(const std::string &dir) {
  // 18 levels of dictionaries sharing one value: 2^18 entries when printed.
  const USDCLoadResult r =
      LoadUSDCFromMemory(kNestedDictionaryUsdc, sizeof(kNestedDictionaryUsdc));
  std::string errors = r.error_summary;
  for (const auto &e : r.errors) errors += e.message;
  CHECK(!r.success && Has(errors, "expands to too many entries"),
        "a shared nested dictionary is rejected: " + errors);

  // Each nested path repeats its ancestors' names.
  std::string text = "#usda 1.0\n";
  const int kDepth = 200;
  const std::string name(1000, 'n');
  for (int i = 0; i < kDepth; ++i) text += "def \"" + name + "\"\n{\n";
  for (int i = 0; i < kDepth; ++i) text += "}\n";
  LoadResult deep = LoadUSDAFromString(text);
  CHECK(deep.success, "parse deep names");
  if (!deep.success) return;
  const std::string path = dir + "/deep.usdc";
  CHECK(WriteLayerToUSDCFile(path, *deep.stage.GetRootLayer()).success, "write deep names");
  USDCLoadOptions options;
  CHECK(LoadUSDCFromFile(path, options).success, "default limits accept deep names");
  options.crate_options.max_memory = 8u << 20;
  CHECK(!LoadUSDCFromFile(path, options).success,
        "the path table is charged to the allocation budget");
}

// 65 distinct wide deltas cancel out of the 64-entry summary, leaving no
// candidate while the small deltas win.
void TestDeltaColumn() {
  std::vector<uint32_t> values(400, 7);
  uint32_t v = 7;
  for (uint32_t i = 0; i < 65; ++i) values.push_back(v += 100000 + i * 7);
  const std::vector<uint8_t> bytes = EncodeDeltaU32Projected(
      values.size(), [&](size_t i) { return values[i]; });
  std::vector<uint32_t> back(values.size());
  CHECK(DecodeDeltaU32(bytes.data(), bytes.size(), back.data(), back.size()) &&
            back == values,
        "delta column round trip");
}

}  // namespace

int main() {
  const std::string dir = "data_loss_" + std::to_string(getpid());
  if (::mkdir(dir.c_str(), 0755) != 0) {
    std::cerr << "FAIL: cannot create " << dir << "\n";
    return 1;
  }
  TestSaveOverItself(dir);
  TestThreadedArrays();
  TestAssetPathsWithAt(dir);
  TestVariantContents(dir);
  TestVariantComposition(dir);
  TestMalformedVariantValue();
  TestCrateExpansion(dir);
  TestDeltaColumn();
  for (const char *f : {"self.usda", "self.usdc", "at.usdc", "v.usdc", "asset.usda",
                        "root.usda", "deep.usdc"})
    std::remove((dir + "/" + f).c_str());
  ::rmdir(dir.c_str());
  if (g_failures) return 1;
  std::cout << "data loss tests passed\n";
  return 0;
}
