// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
//
// Layer JSON: what WriteLayerToJSON writes for metadata, variants, list edits,
// splines and typed values, and that the WASM importer
// (web/binding-core-layer-json-import.cc, compiled natively here) reads all of
// it back.
#include <cstdint>
#include <iostream>
#include <memory>
#include <string>

#include "../../web/binding-core-layer.hh"
#include "core/minijson.hh"
#include "crate/variant-holders.hh"
#include "layer/int64-listop.hh"
#include "layer/layer.hh"
#include "writer/layer-json.hh"

using namespace lightusd;
using JSON = minijson::Value;

namespace {

int g_failures = 0;
#define CHECK(cond, msg)                                                 \
  do {                                                                   \
    if (!(cond)) {                                                       \
      std::cerr << "FAIL: " << (msg) << "  (line " << __LINE__ << ")\n"; \
      ++g_failures;                                                      \
    }                                                                    \
  } while (0)

const uint8_t *Bytes(const std::string &text) {
  return reinterpret_cast<const uint8_t *>(text.data());
}

std::string Error(const web_core::LayerDocument &doc) {
  std::string text(static_cast<size_t>(doc.errorSize()), '\0');
  if (!text.empty())
    doc.errorCopy(reinterpret_cast<uint8_t *>(&text[0]),
                  static_cast<uint32_t>(text.size()));
  return text;
}

std::string ExportJSON(web_core::LayerDocument *doc) {
  const int32_t size = doc->exportJSONSize();
  CHECK(size > 0, "export JSON: " + Error(*doc));
  if (size <= 0) return {};
  return std::string(reinterpret_cast<const char *>(doc->exportJSONData()),
                     static_cast<size_t>(size));
}

std::string ExportUSDA(web_core::LayerDocument *doc) {
  const int32_t size = doc->exportUsdaSize();
  CHECK(size > 0, "export USDA: " + Error(*doc));
  if (size <= 0) return {};
  return std::string(reinterpret_cast<const char *>(doc->exportUsdaData()),
                     static_cast<size_t>(size));
}

// USDA -> JSON -> layer keeps both the USDA text and the JSON. Returns the JSON.
JSON RoundTrip(const std::string &body, const char *what) {
  JSON out;
  const std::string usda = "#usda 1.0\n" + body;
  web_core::LayerDocument source, copy;
  CHECK(source.load(Bytes(usda), static_cast<uint32_t>(usda.size())) == 0,
        std::string(what) + ": load: " + Error(source));
  const std::string json = ExportJSON(&source);
  if (json.empty()) return out;
  minijson::ParseOptions options;
  options.max_depth = 1024;
  CHECK(minijson::Parse(json, &out, nullptr, options),
        std::string(what) + ": parse");
  CHECK(copy.loadJSON(Bytes(json), static_cast<uint32_t>(json.size())) == 0,
        std::string(what) + ": import: " + Error(copy));
  const std::string before = ExportUSDA(&source), after = ExportUSDA(&copy);
  CHECK(before == after, std::string(what) + ": USDA changed\n--- before\n" +
                             before + "--- after\n" + after);
  const std::string again = ExportJSON(&copy);
  CHECK(again == json, std::string(what) + ": JSON changed\n--- before\n" +
                           json + "\n--- after\n" + again);
  return out;
}

void TestPrimMetadata() {
  const JSON json = RoundTrip(R"usda(
def Xform "P" (
    active = false
    hidden = true
    instanceable = false
    kind = "component"
    doc = "about\nP"
    "a comment"
    displayName = "Pee"
    permission = private
    displayGroupOrder = ["b", "a"]
    prepend apiSchemas = ["X"]
    delete apiSchemas = ["Y"]
    customData = {
        int n = 7
        string s = "seven"
        dictionary nested = { float f = 0.5 }
    }
    assetInfo = { asset identifier = @p.usda@ }
    sdrMetadata = { string role = "input" }
    clips = { dictionary default = { double2[] active = [(0, 0)] } }
    prepend clipSets = ["default"]
    relocates = { </P/Old>: </P/New> }
    sceneName = "Scene"
)
{
    reorder properties = ["b", "a"]
    reorder nameChildren = ["D", "C"]
    float a = 1
    float b = 2
    def "C" {}
    def "D" {}
}
def "Plain" {}
)usda", "prim metadata");
  const JSON &specs = json["primSpecs"];
  const JSON &metas = specs["P"]["metas"];
  CHECK(metas["active"].is_boolean() && !metas["active"].get_bool(), "active");
  CHECK(metas["hidden"].get_bool(), "hidden");
  CHECK(metas["instanceable"].is_boolean(), "instanceable = false is kept");
  CHECK(metas["kind"].get_string() == "component", "kind");
  CHECK(metas["doc"].get_string() == "about\nP", "doc");
  CHECK(metas["apiSchemas"].size() == 2, "both apiSchemas edits");
  CHECK(metas["customData"]["n"].get_int() == 7, "customData keeps its shape");
  CHECK(metas["customDataTypes"]["n"].get_string() == "int", "customData type");
  CHECK(metas["customDataTypes"]["nested"]["f"].get_string() == "float",
        "nested type");
  CHECK(!metas["customDataTypes"].contains("s"), "strings need no hint");
  CHECK(metas["unregisteredMetas"]["sceneName"].is_string(), "unknown metadata");
  CHECK(!specs["Plain"].contains("metas"), "nothing is added to a plain prim");
}

void TestVariants() {
  const JSON json = RoundTrip(R"usda(
def Xform "P" (
    prepend variantSets = ["lod", "1"]
    variants = { string lod = "hi" }
)
{
    variantSet "lod" = {
        "hi" (
            kind = "component"
            active = false
            prepend references = @hi.usda@</Geom>
            delete payload = @old.usda@
            customData = { int n = 1 }
            variants = { string inner = "x" }
        ) {
            int secret = 7
            custom uniform token t = "a" (doc = "kept")
            float w.timeSamples = { 0: 1, 1: 2 }
            rel r = </P/Child>
            append rel q = </P/Child>
            float s.spline = { 1: 5, 2: 6 }
            float blocked = None
            def Mesh "Child" (kind = "subcomponent") {
                float x = 1
                variantSet "deep" = {
                    "d" {
                        int y = 2
                    }
                }
            }
            variantSet "inner" = {
                "x" {
                    int z = 3
                }
                "a" {}
            }
        }
        "2" {}
        "1" {
            int secret = 8
        }
    }
    variantSet "1" = {
        "only" {
            over "Child" {
                float x = 2
            }
        }
    }
}
)usda", "variants");
  const JSON &sets = json["primSpecs"]["P"]["variantSetOptions"];
  CHECK(sets.size() == 2 && sets[0]["name"].get_string() == "lod", "sets");
  const JSON &options = sets[0]["options"];
  CHECK(options.size() == 3 && options[1]["name"].get_string() == "2" &&
            options[2]["name"].get_string() == "1", "option order");
  const JSON &hi = options[0];
  CHECK(hi["properties"]["secret"]["attribute"]["value"].get_string() == "7",
        "option property");
  CHECK(!hi["metas"]["active"].get_bool(), "option metadata");
  CHECK(hi["references"][0]["op"].get_string() == "prepend", "option arcs");
  CHECK(hi["children"]["Child"]["variantSetOptions"][0]["options"][0]
          ["properties"].contains("y"), "variants inside an option's child");
  CHECK(hi["variantSetOptions"][0]["options"].size() == 2, "nested sets");
}

void TestVariantHolders() {
  // The crate writer's form: options as `/P/{set=option}` prims.
  const std::string usda = R"usda(#usda 1.0
def "P" {
    variantSet "v" = {
        "a" {
            int x = 1
            def "C" {
            }
        }
    }
}
)usda";
  web_core::LayerDocument source;
  CHECK(source.load(Bytes(usda), static_cast<uint32_t>(usda.size())) == 0,
        "load");
  const std::string expected = ExportJSON(&source);
  Layer layer;
  LayerBuilder builder(layer);
  builder.begin_prim("P", "");
  builder.begin_prim("{v=a}", "", PrimSpecifier::Over);
  builder.add_property("x", Value(int32_t(1)));
  builder.begin_prim("C", "");
  builder.end_prim();
  builder.end_prim();
  builder.end_prim();
  builder.finalize();
  const auto json = WriteLayerToJSON(layer);
  CHECK(json, "holder export");
  JSON parsed;
  CHECK(json && minijson::Parse(json.value(), &parsed), "holder JSON");
  const JSON &prim = parsed["primSpecs"]["P"];
  CHECK(!prim.contains("children"), "a holder is not a child prim");
  CHECK(prim["variantSetOptions"][0]["options"][0]["properties"].contains("x"),
        "holder contents");
  CHECK(json && json.value() == expected, "holders and inline options agree:\n" +
        (json ? json.value() : std::string()) + "\n---\n" + expected);
}

void TestListEdits() {
  const JSON json = RoundTrip(R"usda(
def "P" {
    prepend rel r = </A>
    append rel r = [</B>, </C>]
    delete rel gone = </A>
    custom rel c = </A>
    rel none = None
    rel empty = []
    rel plain = </A>
    append rel one = </A>
    rel material:binding = </M> (
        bindMaterialAs = "strongerThanDescendants"
        customData = { int n = 1 }
    )
    rel d
    rel d.default = </A>
    prepend float x.connect = </A.a>
    delete float x.connect = </B.b>
    float y = 1
    append float y.connect = </A.a>
    float z.connect = None
    delete float w.connect = </A.a>
}
)usda", "list edits");
  const JSON &props = json["primSpecs"]["P"]["properties"];
  const JSON &r = props["r"]["relationship"];
  CHECK(r["listEditQual"].get_string() == "prepend" &&
            r["targets"][0].get_string() == "/A", "the first edit is unchanged");
  CHECK(r["listEdits"].size() == 2 &&
            r["listEdits"][1]["op"].get_string() == "append" &&
            r["listEdits"][1]["items"].size() == 2, "every edit is listed");
  CHECK(!props["one"]["relationship"].contains("listEdits"),
        "single edits keep their old form");
  CHECK(props["c"]["isCustom"].get_bool() && !props["plain"]["isCustom"].get_bool(),
        "custom relationship");
  CHECK(props["material:binding"]["relationship"]["metadata"]["bindMaterialAs"]
            .get_string() == "\"strongerThanDescendants\"", "relationship metadata");
  CHECK(props["x"]["attribute"]["connectionEdits"].size() == 2,
        "connection edits");
  CHECK(props["z"]["attribute"]["connectionBlocked"].get_bool(),
        "connection block");
}

void TestDeclarations() {
  const JSON json = RoundTrip(R"usda(
def "P" {
    float s.spline = {
        bezier,
        1: 5; post held,
        2: 6,
    }
    uniform token decl (doc = "keep")
    float plain
    opaque op
    color5q[] ext (doc = "extension type")
    color5q ext2.connect = </P.ext>
    float none.timeSamples = {}
    float both = 1
    float both.timeSamples = {}
}
)usda", "declarations");
  const JSON &props = json["primSpecs"]["P"]["properties"];
  CHECK(props["s"]["spline"].get_string().find("bezier") != std::string::npos,
        "spline text");
  CHECK(props["decl"]["variability"].get_string() == "uniform", "variability");
  CHECK(props["decl"]["metadata"]["documentation"].is_string(), "metadata");
  CHECK(!props["plain"].contains("variability") &&
            !props["plain"].contains("metadata"), "plain declarations unchanged");
}

void TestArcTargets() {
  const JSON json = RoundTrip(R"usda((
    relocates = { </P/Old> : <>, </P/A> : </P/B> }
)
def "P" (references = <>) {
}
)usda", "arc targets");
  CHECK(json["metas"]["layerRelocates"].size() == 2, "relocation to nothing");
}

void TestTypedValues() {
  const JSON json = RoundTrip(R"usda((
    customLayerData = {
        int i = 1
        uint u = 1
        int64 i64 = 5
        int64 neg = -5
        uint64 u64 = 18446744073709551615
        uchar uc = 3
        float f = 0.5
        float finf = inf
        float[] fa = [1, -inf, nan]
        double d = 0.5
        double whole = 3
        half h = 0.5
        bool b = true
        string str = "tab\t \"quote\""
        token t = "x"
        asset a = @a.png@
        asset[] aa = [@a.png@, @b.png@]
        string[] sa = ["1", "\"2\""]
        token[] ta = ["x"]
        timecode tc = 1.5
        timecode[] tca = [1.5]
        pathExpression pe = "/World//"
        uint2 u2 = (1, 2)
        uint3 u3 = (1, 2, 3)
        uint4 u4 = (1, 2, 3, 4)
        uint3[] u3a = [(1, 2, 3)]
        uchar[] uca = [1, 2]
        int2[] i2a = [(1, 2)]
        texCoord3f uvw = (1, 2, 3)
        texCoord3d uvwd = (1, 2, 3)
        texCoord3h uvwh = (1, 2, 3)
        texCoord3f[] uvwa = [(1, 2, 3)]
        texCoord2f[] uva = [(1, 2)]
        half3[] h3a = [(1, 2, 3)]
        quatf q = (1, 0, 0, 0)
        quatd[] qa = [(1, 0, 0, 0)]
        matrix3d m3 = ((1, 0, 0), (0, 1, 0), (0, 0, 1))
        frame4d fr = ((1, 0, 0, 0), (0, 1, 0, 0), (0, 0, 1, 0), (0, 0, 0, 1))
        matrix4d[] m4a = [((1, 0, 0, 0), (0, 1, 0, 0), (0, 0, 1, 0), (0, 0, 0, 1))]
        bool[] ba = [true, false]
        int64[] i64a = [-1, 1]
        uint64[] u64a = [1]
        dictionary d1 = { string type = "abc"; int value = 3 }
        dictionary d2 = { string type = "int"; int value = 3 }
        dictionary d3 = { dictionary value = { asset x = @x@ }; string type = "" }
    }
    expressionVariables = { int64 N = 1 }
)
def "P" (
    prepend references = @r.usda@ (customData = { int n = 1 })
) {
}
)usda", "typed values");
  const JSON &data = json["metas"]["customLayerData"];
  CHECK(data["i"].get_int() == 1 && data["a"].get_string() == "a.png",
        "scalars stay plain JSON");
  const JSON &types = json["metas"]["customLayerDataTypes"];
  CHECK(types["i"].get_string() == "int" && types["f"].get_string() == "float" &&
            types["a"].get_string() == "asset" &&
            types["t"].get_string() == "token", "type hints");
  CHECK(!types.contains("b") && !types.contains("str") && !types.contains("d"),
        "no hint where the JSON type is enough");
  CHECK(data["uvw"]["value"].size() == 3 && data["u3"]["value"].size() == 3,
        "vector payloads");
  CHECK(data["d1"]["type"].get_string() == "dictionary",
        "a type/value dictionary is escaped");
}

void TestErrorsAndLimits() {
  // A value without an encoding is an error, not a null.
  Layer layer;
  Dict dict;
  dict.set("bad", Value::MakeBlock());
  layer.meta().customLayerData = Value::MakeDictionary(std::move(dict));
  layer.meta().customLayerData_set = true;
  const auto json = WriteLayerToJSON(layer);
  CHECK(!json && json.error().find("customLayerData") != std::string::npos,
        "unencodable metadata must fail the export");

  Layer scalar;
  scalar.meta().customLayerData = Value(int32_t(1));
  scalar.meta().customLayerData_set = true;
  CHECK(!WriteLayerToJSON(scalar), "a dictionary field without a dictionary");
  Layer utf8;
  utf8.meta().doc = "\xff";
  utf8.meta().doc_set = true;
  CHECK(!WriteLayerToJSON(utf8), "invalid UTF-8 must not truncate the output");

  // Type hints describe the value they were written for.
  const auto import = [](const std::string &text) {
    web_core::LayerDocument doc;
    if (doc.loadJSON(Bytes(text), static_cast<uint32_t>(text.size())) != 0)
      return std::string();
    return ExportUSDA(&doc);
  };
  CHECK(import(R"({"metas":{"customLayerData":{"n":1.5},
                   "customLayerDataTypes":{"n":"int"}}})")
                .find("double n = 1.5") != std::string::npos,
        "an edited value outweighs a stale hint");
  CHECK(import(R"({"metas":{"customLayerData":{"n":1}}})").find("n = 1") !=
            std::string::npos, "files without hints still import");
  const std::string prim =
      R"({"primSpecs":{"P":{"name":"P","typeName":"","specifier":"def",)";
  CHECK(import(prim + R"("variantSetOptions":[{"name":"v"}]}}})").empty(),
        "malformed variantSetOptions");
  CHECK(import(prim + R"("variantSetOptions":[{"name":"v","options":[3]}]}}})")
            .empty(), "malformed option");
  CHECK(import(prim + R"("metas":{"apiSchemas":["X"]}}}})").empty(),
        "malformed apiSchemas");
  CHECK(import(prim + R"("properties":{"s":{"propertyType":"emptyAttribute",
        "typeName":"float","spline":"{} int x = 1"}}}}})").empty(),
        "spline text cannot smuggle other statements");

  CHECK(import(prim + R"("properties":{"s":{"propertyType":"emptyAttribute",
        "typeName":"float x; int"}}}}})").empty(),
        "type names cannot smuggle other statements");

  // More JSON levels than MiniJSON's default serialization limit (256).
  std::string body, end;
  for (int i = 0; i < 125; ++i) {
    body += "def \"P\" {\n";
    end += "}\n";
  }
  RoundTrip(body + "variantSet \"v\" = {\n\"o\" {\nint x = 1\n}\n}\n" + end,
            "deep prims");
  Layer too_deep;
  LayerBuilder deep_builder(too_deep);
  for (int i = 0; i < 700; ++i) deep_builder.begin_prim("P", "");
  for (int i = 0; i < 700; ++i) deep_builder.end_prim();
  deep_builder.finalize();
  CHECK(!WriteLayerToJSON(too_deep), "output beyond the importer's depth");

  // Deep nesting ends in an error.
  std::string deep = "#usda 1.0\ndef \"P\" {\n", close;
  for (int i = 0; i < 60; ++i) {
    deep += "variantSet \"v\" = { \"o\" {\n";
    close += "} }\n";
  }
  deep += "int x = 1\n" + close + "}\n";
  web_core::LayerDocument doc;
  if (doc.load(Bytes(deep), static_cast<uint32_t>(deep.size())) == 0) {
    const int32_t size = doc.exportJSONSize();
    if (size > 0) {
      const std::string text(
          reinterpret_cast<const char *>(doc.exportJSONData()),
          static_cast<size_t>(size));
      CHECK(!import(text).empty(), "an accepted export must import");
    } else {
      CHECK(!Error(doc).empty(), "nesting error");
    }
  }
}

void TestExtensionFields() {
  // Decoded crate fields, which USDA text cannot hold.
  Layer layer;
  LayerBuilder builder(layer);
  builder.begin_prim("P", "");
  PrimSpec *prim = builder.current();
  DecodedExtensionField field;
  field.name = "studioTag";
  field.unregistered = true;
  field.value = Value::MakeInt3(1, 2, 3);
  prim->meta().unknownFields().push_back(field);
  Int64ListOp op;
  op.bits = kInt64ListOpBits[2];
  op.items[2] = Value::MakeInt64Array({3, 4});
  prim->meta().unknownFields().push_back(MakeInt64ListOpField("inactiveIds", op));
  builder.end_prim();
  builder.finalize();
  layer.meta().unknownFields.push_back(field);
  const auto json = WriteLayerToJSON(layer);
  CHECK(json, "extension field export");
  if (!json) return;
  web_core::LayerDocument copy;
  CHECK(copy.loadJSON(Bytes(json.value()),
                      static_cast<uint32_t>(json.value().size())) == 0,
        "extension field import: " + Error(copy));
  CHECK(ExportJSON(&copy) == json.value(), "extension fields round trip");
  const std::string usda = ExportUSDA(&copy);
  CHECK(usda.find("prepend inactiveIds = [3, 4]") != std::string::npos &&
            usda.find("studioTag = (1, 2, 3)") != std::string::npos,
        "extension fields reach USDA:\n" + usda);
}

}  // namespace

int main() {
  TestPrimMetadata();
  TestVariants();
  TestVariantHolders();
  TestListEdits();
  TestDeclarations();
  TestTypedValues();
  TestErrorsAndLimits();
  TestExtensionFields();
  if (g_failures) {
    std::cerr << g_failures << " failure(s)\n";
    return 1;
  }
  std::cout << "PASS: layer JSON\n";
  return 0;
}
