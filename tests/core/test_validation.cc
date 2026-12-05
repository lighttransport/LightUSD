// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Light Transport Entertainment Inc.
//
// AOUSD Core validation tests for src/validation: a valid USDA passes;
// specific rule violations are flagged with the expected rule ids; option
// group toggling controls which rules run.

#include "validation/usd-validation.hh"
#include "validation/validation-context.hh"
#include "schema/schema-registry.hh"
#include "load-usd.hh"
#include "parser/lexer.hh"
#include "parser/value-parser.hh"
#include "writer/value-printer.hh"
#include "../../src/pcp/layer-registry.hh"

#include <cstring>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <string>

using namespace lightusd;

static int g_fail = 0;
#define CHECK(cond, msg)                                                    \
  do {                                                                      \
    if (!(cond)) { std::cerr << "  FAIL: " << msg << "\n"; ++g_fail; }      \
    else { std::cout << "  ok: " << msg << "\n"; }                          \
  } while (0)

// Validate a USDA snippet (from memory) with the given options.
static bool Validate(const std::string &usda, const ValidationOptions &options,
                     USDValidationResult *result) {
  std::string warn;
  std::string err;
  const bool ok = ValidateUSDFromMemoryAgainstAOUSDCore(
      reinterpret_cast<const uint8_t *>(usda.data()), usda.size(),
      "input.usda", options, result, &warn, &err);
  if (!ok) {
    std::cerr << "  parse error: " << err << "\n";
  }
  return ok;
}

static size_t CountRule(const USDValidationResult &result,
                        const std::string &rule_id,
                        USDValidationSeverity severity) {
  size_t n = 0;
  for (const auto &issue : result.issues) {
    if (issue.rule_id == rule_id && issue.severity == severity) {
      n++;
    }
  }
  return n;
}

static size_t CountErrors(const USDValidationResult &result,
                          const std::string &rule_id) {
  return CountRule(result, rule_id, USDValidationSeverity::Error);
}

static size_t CountWarnings(const USDValidationResult &result,
                            const std::string &rule_id) {
  return CountRule(result, rule_id, USDValidationSeverity::Warning);
}

static void DumpIssues(const USDValidationResult &result) {
  for (const USDValidationIssue *issue : GetOrderedValidationIssues(result)) {
    std::cerr << "    ["
              << (issue->severity == USDValidationSeverity::Error ? "E" : "W")
              << "] " << issue->rule_id << " @ " << issue->location << ": "
              << issue->message << "\n";
  }
}

// ---------------------------------------------------------------------------

static void test_lean_registry_fallbacks() {
  struct Probe {
    const char *prim_type;
    const char *applied;
    const char *name;
    const char *type;
    const char *fallback;
  };
  static const Probe probes[] = {
#define LIGHTUSD_REGISTRY_KIND(name, kind, parent)
#define LIGHTUSD_REGISTRY_PROBE(prim, applied, name, type, fallback) \
    {prim, applied, name, type, fallback},
#define LIGHTUSD_REGISTRY_BUILTIN(owner, kind, api)
#include "generated/lean/domain-registry-vectors.inc"
#undef LIGHTUSD_REGISTRY_BUILTIN
#undef LIGHTUSD_REGISTRY_PROBE
#undef LIGHTUSD_REGISTRY_KIND
  };
  struct SchemaKind {
    const char *name;
    const char *kind;
    const char *parent;
  };
  static const SchemaKind schemas[] = {
#define LIGHTUSD_REGISTRY_KIND(name, kind, parent) {name, kind, parent},
#define LIGHTUSD_REGISTRY_PROBE(prim, applied, name, type, fallback)
#define LIGHTUSD_REGISTRY_BUILTIN(owner, kind, api)
#include "generated/lean/domain-registry-vectors.inc"
#undef LIGHTUSD_REGISTRY_BUILTIN
#undef LIGHTUSD_REGISTRY_PROBE
#undef LIGHTUSD_REGISTRY_KIND
  };

  struct BuiltinAPI {
    const char *owner;
    const char *kind;
    const char *api;
  };
  static const BuiltinAPI builtins[] = {
#define LIGHTUSD_REGISTRY_KIND(name, kind, parent)
#define LIGHTUSD_REGISTRY_PROBE(prim, applied, name, type, fallback)
#define LIGHTUSD_REGISTRY_BUILTIN(owner, kind, api) {owner, kind, api},
#include "generated/lean/domain-registry-vectors.inc"
#undef LIGHTUSD_REGISTRY_BUILTIN
#undef LIGHTUSD_REGISTRY_PROBE
#undef LIGHTUSD_REGISTRY_KIND
  };

  const SchemaRegistry &registry = GetSchemaRegistry();
  for (const SchemaKind &schema : schemas) {
    const std::string name = schema.name;
    const std::string kind = schema.kind;
    CHECK(registry.IsKnownSchema(name), name + " is registered");
    CHECK(registry.IsConcreteTypedSchemaName(name) == (kind == "concreteTyped"),
          name + " concrete type classification");
    if (*schema.parent) {
      CHECK(registry.InheritsFrom(name, schema.parent), name + " inherits " + schema.parent);
    }
    if (kind == "multipleApplyAPI") {
      PrimSpec prim("Subject", "Xform");
      prim.meta().apiSchemas().push_back(name);
      CHECK(!registry.HasAPI(prim, name), name + " requires an instance");
      prim.meta().apiSchemas()[0] += ":conformance";
      CHECK(registry.HasAPI(prim, name, "conformance") &&
                !registry.HasAPI(prim, name, "different"),
            name + " resolves the applied instance");
    }
  }

  std::map<std::string, std::vector<std::string>> expected_builtins;
  for (const BuiltinAPI &builtin : builtins) {
    auto &list = expected_builtins[builtin.owner];
    if (list.empty() && std::strcmp(builtin.kind, "singleApplyAPI") == 0) {
      list.emplace_back(builtin.owner);
    }
    list.emplace_back(builtin.api);
  }
  for (const SchemaKind &schema : schemas) {
    const auto expected = expected_builtins.find(schema.name);
    if (expected == expected_builtins.end()) continue;
    // Abstract typed bases (e.g. BoundableLightBase) carry built-ins too;
    // author them as the prim type, never as an applied API.
    const bool typed = std::strcmp(schema.kind, "concreteTyped") == 0 ||
                       std::strcmp(schema.kind, "abstractTyped") == 0;
    PrimSpec prim("Subject", typed ? schema.name : "");
    if (!typed) prim.meta().apiSchemas().push_back(schema.name);
    CHECK(registry.AppliedSchemas(prim) == expected->second,
          std::string(schema.name) + " resolved built-in API order");
  }

  std::map<std::pair<std::string, std::string>, Stage> stages;
  const Path path("/Subject");
  for (const Probe &probe : probes) {
    const std::string label = std::string(*probe.prim_type ? probe.prim_type : probe.applied) +
                              "." + probe.name;
    auto entry = stages.try_emplace(std::make_pair(probe.prim_type, probe.applied));
    Stage &stage = entry.first->second;
    if (entry.second) {
      std::string source = "#usda 1.0\ndef ";
      if (*probe.prim_type) source += std::string(probe.prim_type) + " ";
      source += "\"Subject\"";
      if (*probe.applied) {
        source += " (prepend apiSchemas = [\"" + std::string(probe.applied) + "\"])";
      }
      source += " {}\n";
      std::string error;
      if (!LoadUSDFromMemory(reinterpret_cast<const uint8_t *>(source.data()),
                             source.size(), &stage, nullptr, &error)) {
        CHECK(false, label + " fixture failed to parse: " + error);
        continue;
      }
    }
    const Layer *layer = stage.GetRootLayer();
    const PrimSpec *spec = layer ? layer->prim_at_path(path.str()) : nullptr;
    if (!spec) {
      CHECK(false, label + " missing fixture prim");
      continue;
    }
    const auto *definition = registry.FindProperty(*spec, probe.name);
    if (!definition || definition->type_name != probe.type) {
      CHECK(false, label + " expected type " + probe.type + ", got " +
                       (definition ? definition->type_name : "<missing>"));
      continue;
    }

    const UsdPrim prim = stage.GetPrimAtPath(path);
    CHECK(prim.HasProperty(probe.name) && !prim.HasAuthoredProperty(probe.name),
          label + " schema property is visible and unauthored");
    const Value *actual = prim.GetPropertyValue(probe.name);
    if (!probe.fallback) {
      CHECK(!actual, label + " has no fallback");
      continue;
    }

    const std::string type = probe.type;
    const bool array = type.size() > 2 && type.compare(type.size() - 2, 2, "[]") == 0;
    const TypeId id = GetTypeIdFromName(type.data(), type.size() - (array ? 2 : 0));
    Lexer lexer(probe.fallback, std::strlen(probe.fallback));
    ParseResult expected = array ? ParseArrayValue(lexer, id) : ParseValue(lexer, id);
    CHECK(expected.success && actual && *actual == expected.value,
          label + " expected fallback " + probe.fallback + ", got " +
              (actual ? PrintValue(*actual) : "<missing>"));
  }
}

static void test_lean_domain_catalog() {
  struct Vector {
    const char *prim_type;
    const char *applied_api;
    const char *property;
    const char *type;
  };
  static const Vector vectors[] = {
#include "generated/lean/domain-catalog-vectors.inc"
  };
  const auto &registry = GetSchemaRegistry();
  for (const auto &vector : vectors) {
    PrimSpec prim("Subject", vector.prim_type);
    if (*vector.applied_api) {
      prim.meta().apiSchemas().push_back(vector.applied_api);
      const std::string applied(vector.applied_api);
      const size_t separator = applied.find(':');
      const std::string instance = separator == std::string::npos
                                       ? "" : applied.substr(separator + 1);
      CHECK(registry.HasAPI(prim, applied.substr(0, separator), instance),
            vector.applied_api);
    }
    const auto *property = registry.FindProperty(prim, vector.property);
    CHECK(property && property->type_name == vector.type, vector.property);
  }
  PrimSpec material("Subject", "Material");
  CHECK(!registry.FindProperty(material, "config:mtlx:version"),
        "MaterialX config fallback requires the applied API");
  material.meta().apiSchemas().push_back("MaterialXConfigAPI");
  const auto *version = registry.FindProperty(material, "config:mtlx:version");
  CHECK(version && version->fallback.as_string() &&
            *version->fallback.as_string() == "1.38",
        "MaterialXConfigAPI publishes the OpenUSD fallback");
}

static void test_lean_domain_validation() {
  struct Vector {
    const char *schema;
    const char *property;
    const char *rule;
    size_t errors;
    size_t warnings;
  };
  static const Vector vectors[] = {
#include "generated/lean/domain-validation-vectors.inc"
  };
  ValidationOptions options;
  options.geom = options.physics = options.shade = true;
  for (const auto &vector : vectors) {
    const std::string usda = std::string("#usda 1.0\n") +
        "def Scope \"Scene\" {\n" +
        "def " + vector.schema + " \"Subject\" {\n" + vector.property +
        "\n}\ndef OpenVDBAsset \"F\" {\n"
        "token fieldDataType = \"float\"\nasset filePath = @frame-f.vdb@\n}\n"
        "def OpenVDBAsset \"G\" {\n"
        "token fieldDataType = \"float\"\nasset filePath = @frame-g.vdb@\n}\n"
        "def Xform \"NotAField\" {}\n}\n";
    USDValidationResult result;
    CHECK(Validate(usda, options, &result), vector.schema);
    size_t errors = 0;
    size_t warnings = 0;
    for (const auto &issue : result.issues) {
      if (issue.rule_id != vector.rule) continue;
      if (issue.severity == USDValidationSeverity::Error) ++errors;
      else ++warnings;
      CHECK(issue.location == "/Scene/Subject" ||
                issue.location.compare(0, 15, "/Scene/Subject.") == 0,
            issue.location);
    }
    CHECK(errors == vector.errors && warnings == vector.warnings,
          std::string(vector.rule) + " for " + vector.schema + ": " + vector.property +
              " (errors " + std::to_string(errors) + ", warnings " +
              std::to_string(warnings) + ")");
  }
}

static void test_valid_usda_passes() {
  std::cout << "[valid usda passes]\n";
  const std::string usda = R"(#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 1
    upAxis = "Y"
    timeCodesPerSecond = 24
)

def Xform "World"
{
    float3 xformOp:translate = (0, 0, 0)
    uniform token[] xformOpOrder = ["xformOp:translate"]

    def Mesh "Quad"
    {
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(0, 0, 0), (1, 0, 0), (1, 1, 0), (0, 1, 0)]
        float3[] extent = [(0, 0, 0), (1, 1, 0)]
        token visibility = "inherited"
        token purpose = "default"
    }
}
)";
  USDValidationResult result;
  CHECK(Validate(usda, MakeValidateAllOptions(), &result), "parses");
  if (!result.ok()) {
    DumpIssues(result);
  }
  CHECK(result.ok(), "no errors on a valid layer");
  CHECK(result.error_count() == 0, "error_count is 0");
  CHECK(result.checked_groups.core && result.checked_groups.geom &&
            result.checked_groups.shade && result.checked_groups.lux &&
            result.checked_groups.physics,
        "all requested groups ran");
  CHECK(!result.checked_groups.crate,
        "crate group never runs on the next validator");
}

static void test_layer_metadata_rules() {
  std::cout << "[core.layer.*]\n";
  const std::string usda = R"(#usda 1.0
(
    defaultPrim = "Missing"
    metersPerUnit = 0
    timeCodesPerSecond = -1
    framesPerSecond = 0
    kilogramsPerUnit = -2
    startTimeCode = 10
    endTimeCode = 1
)

def Xform "Root"
{
}
)";
  USDValidationResult result;
  CHECK(Validate(usda, ValidationOptions(), &result), "parses");
  CHECK(CountErrors(result, "core.layer.defaultPrim") == 1,
        "missing defaultPrim root flagged");
  CHECK(CountErrors(result, "core.layer.metersPerUnit") == 1,
        "metersPerUnit <= 0 flagged");
  CHECK(CountErrors(result, "core.layer.timeCodesPerSecond") == 1,
        "timeCodesPerSecond <= 0 flagged");
  CHECK(CountErrors(result, "core.layer.framesPerSecond") == 1,
        "framesPerSecond <= 0 flagged");
  CHECK(CountErrors(result, "core.layer.kilogramsPerUnit") == 1,
        "kilogramsPerUnit <= 0 flagged");
  CHECK(CountWarnings(result, "core.layer.timeCodeRange") == 1,
        "startTimeCode > endTimeCode warns");
  CHECK(!result.ok(), "layer with metadata errors fails");
}

static void test_xform_op_order() {
  std::cout << "[core.xformOp.order]\n";
  const std::string usda = R"(#usda 1.0

def Xform "Root"
{
    uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:rotateXYZ"]
    float3 xformOp:translate = (1, 2, 3)
}
)";
  USDValidationResult result;
  CHECK(Validate(usda, ValidationOptions(), &result), "parses");
  CHECK(CountErrors(result, "core.xformOp.order") == 1,
        "missing xformOp attribute flagged");
}

static void test_api_schema_rules() {
  std::cout << "[core.apiSchema.* / core.schema.CollectionAPI.*]\n";
  const std::string usda = R"(#usda 1.0

def Xform "Root" (
    prepend apiSchemas = ["CollectionAPI", "MaterialBindingAPI", "MaterialBindingAPI"]
)
{
    uniform token collection:render:expansionRule = "bogusRule"
    rel collection:render:includes = </Root>
}
)";
  USDValidationResult result;
  CHECK(Validate(usda, ValidationOptions(), &result), "parses");
  CHECK(CountErrors(result, "core.apiSchema.instance") == 1,
        "multiple-apply CollectionAPI without instance name flagged");
  CHECK(CountWarnings(result, "core.apiSchema.duplicate") == 1,
        "duplicate apiSchemas entry warns");
  CHECK(CountErrors(result, "core.schema.CollectionAPI.applied") >= 1,
        "collection property without applied instance flagged");
  CHECK(CountErrors(result, "core.schema.CollectionAPI.expansionRule") == 1,
        "invalid expansionRule token flagged");
}

static void test_attr_metadata_rules() {
  std::cout << "[core.attr.*]\n";
  const std::string usda = R"(#usda 1.0

def Mesh "M"
{
    token mode = "banana" (
        allowedTokens = ["apple", "orange"]
    )
    float[] primvars:foo = [1, 2, 3] (
        elementSize = 0
        interpolation = "sideways"
    )
    float bad:conn = 1 (
        connectability = "sometimes"
    )
}
)";
  USDValidationResult result;
  CHECK(Validate(usda, ValidationOptions(), &result), "parses");
  CHECK(CountErrors(result, "core.attr.allowedTokens") == 1,
        "token outside allowedTokens flagged");
  CHECK(CountErrors(result, "core.attr.elementSize") == 1,
        "elementSize 0 flagged");
  CHECK(CountErrors(result, "core.attr.interpolation") == 1,
        "invalid interpolation flagged");
  CHECK(CountErrors(result, "core.attr.connectability") == 1,
        "invalid connectability flagged");
}

static void test_empty_over_and_variant_selection() {
  std::cout << "[core.composition.*]\n";
  const std::string usda = R"(#usda 1.0

over "Empty"
{
}

def Xform "Root" (
    variants = {
        string shapeVariant = "nosuch"
    }
    prepend variantSets = "shapeVariant"
)
{
    variantSet "shapeVariant" = {
        "round" {
        }
    }
}
)";
  USDValidationResult result;
  CHECK(Validate(usda, ValidationOptions(), &result), "parses");
  CHECK(CountWarnings(result, "core.composition.over") == 1,
        "empty typeless over warns");
  CHECK(CountErrors(result, "core.composition.variantSelection") == 1,
        "selection of unauthored variant flagged");
}

static void test_reference_arc_rules() {
  std::cout << "[core.composition.reference]\n";
  const std::string usda = R"(#usda 1.0

def Xform "Root" (
    prepend references = </Root/child property/oops>
)
{
}
)";
  USDValidationResult result;
  CHECK(Validate(usda, ValidationOptions(), &result), "parses");
  CHECK(CountErrors(result, "core.composition.reference") >= 1,
        "invalid reference primPath flagged");
}

static void test_population_order_names() {
  std::cout << "[population order names]\n";
  Layer layer;
  layer.meta().rootPrimOrder = {"Missing", "é", "", "Root/Child", "ns:Root"};
  layer.meta().rootPrimOrder_set = true;
  PrimSpec prim("Root", "Xform");
  prim.set_path(Path("/Root"));
  prim.meta().editPrimOrder() = {"Missing", "é", "child.name", "ns:Child"};
  prim.meta().editPropertyOrder() = {"missing", "primvars:color", "é:valeur",
                                     "a::b", "a.b", ""};
  const uint32_t index = layer.add_prim(std::move(prim));
  layer.add_root(index);
  layer.finalize();
  const auto result = ValidateLayerAgainstAOUSDCore(layer);
  CHECK(CountWarnings(result, "core.layer.primOrder") == 3,
        "root order validates names while allowing speculative Unicode names");
  CHECK(CountWarnings(result, "core.prim.primOrder") == 2,
        "child order rejects paths and namespace separators");
  CHECK(CountWarnings(result, "core.prim.propertyOrder") == 3,
        "property order permits namespaces but rejects malformed names");
  CHECK(CountErrors(result, "core.layer.primOrder") == 0 &&
        CountErrors(result, "core.prim.primOrder") == 0 &&
        CountErrors(result, "core.prim.propertyOrder") == 0,
        "order name recommendations are warnings");
  CHECK(GetValidationRuleMetadata("core.prim.propertyOrder").category == "recommendation",
        "order name recommendation is not promoted to a normative constraint");
  CHECK(layer.meta().rootPrimOrder.size() == 5 &&
        layer.prim(index)->meta().propertyOrder().size() == 6,
        "validation preserves authored order opinions");
  ValidationOptions disabled;
  disabled.core = false;
  CHECK(ValidateLayerAgainstAOUSDCore(layer, disabled).issues.empty(),
        "core group toggle disables layer and prim order recommendations");
}

static void test_layer_relocate_validation() {
  std::cout << "[layer relocate validation]\n";
  Layer layer;
  layer.meta().relocates = {{"/P/A", "/P/A"}, {"/P/B", "/P/C"},
      {"/P/B", "/P/D"}, {"/P.attr", "/P/E"}, {"/P/F", "/"}};
  layer.meta().relocates_set = true;
  const auto invalid = ValidateLayerAgainstAOUSDCore(layer);
  CHECK(CountErrors(invalid, "core.layer.layerRelocates.identity") == 1,
        "layer relocate identity is validated");
  CHECK(CountErrors(invalid, "core.layer.layerRelocates.source") == 2,
        "layer relocate property source and duplicate source are validated");
  CHECK(CountErrors(invalid, "core.layer.layerRelocates.target") == 1,
        "pseudo-root relocate target is rejected");
  bool at_layer = true;
  for (const auto& issue : invalid.issues) {
    if (issue.rule_id.find("core.layer.layerRelocates.") == 0)
      at_layer = at_layer && issue.location == "<layer>";
  }
  CHECK(at_layer, "layer relocate findings report the layer location");
  CHECK(layer.meta().relocates.size() == 5,
        "relocate validation preserves invalid authored entries");
  layer.meta().relocates = {{"/P/A", "/Moved"}, {"/P/B", ""}};
  const auto controls = ValidateLayerAgainstAOUSDCore(layer);
  CHECK(CountErrors(controls, "core.layer.layerRelocates.target") == 0,
        "root-prim targets and empty deletion targets remain accepted");
  ValidationOptions disabled;
  disabled.core = false;
  CHECK(ValidateLayerAgainstAOUSDCore(layer, disabled).issues.empty(),
        "core validation group toggle controls layer metadata checks");
}

static void test_relocate_component_rules() {
  using Entries = std::vector<std::pair<std::string, std::string>>;
  struct Case { const char* rule; Entries entries; };
  const std::vector<Case> cases = {
      {"root", {{"/P", "/Moved"}}},
      {"root", {{"/P/A", "/"}}},
      {"ancestor", {{"/P/A/B", "/P/A"}}},
      {"targetUnderSource", {{"/P/A", "/P/A/B"}}},
      {"duplicateSource", {{"/P/A", "/P/X"}, {"/P/A", "/P/Y"}}},
      {"duplicateTarget", {{"/P/A", "/P/X"}, {"/P/B", "/P/X"}}},
      {"nestedSource", {{"/P/A", "/P/X"}, {"/P/A/B", "/P/Y"}}},
      {"targetIsSource", {{"/P/A", "/P/B"}, {"/P/B", "/P/C"}}},
      {"targetUnderOtherSource", {{"/P/A", "/P/X"}, {"/P/B", "/P/A/C"}}},
  };
  for (bool on_prim : {false, true}) {
    for (const auto& item : cases) {
      Layer layer;
      if (on_prim) {
        PrimSpec prim("P", "Xform");
        prim.set_path(Path("/P"));
        prim.meta().relocates() = item.entries;
        const auto index = layer.add_prim(std::move(prim));
        layer.add_root(index);
        layer.finalize();
      } else {
        layer.meta().relocates = item.entries;
        layer.meta().relocates_set = true;
      }
      const std::string rule = std::string("core.layer.layerRelocates.") + item.rule;
      const auto result = ValidateLayerAgainstAOUSDCore(layer);
      CHECK(CountErrors(result, rule) == 1, rule + " checks local authored entries");
      bool located = false;
      for (const auto& issue : result.issues)
        if (issue.rule_id == rule)
          located = issue.location == (on_prim ? "/P" : "<layer>");
      CHECK(located, "relocate component rule preserves its authored location");
    }
  }
  const std::vector<Entries> controls = {
      {{"/P/A", "/Moved"}},
      {{"/P/A", ""}, {"/P/B", ""}},
      {{"/P/A", "/P/X"}, {"/P/AB", "/P/XY"}},
      {{"/P/A", "/P/X"}, {"/P/X/B", "/P/X/C"}},
  };
  for (const auto& entries : controls) {
    Layer layer;
    layer.meta().relocates = entries;
    const auto result = ValidateLayerAgainstAOUSDCore(layer);
    size_t errors = 0;
    for (const auto& issue : result.issues)
      if (issue.rule_id.find("core.layer.layerRelocates.") == 0 &&
          issue.severity == USDValidationSeverity::Error) ++errors;
    CHECK(errors == 0, "root targets, multiple deletes and relocated namespaces are valid controls");
  }
  const auto root = GetValidationRuleMetadata("core.layer.layerRelocates.root");
  CHECK(root.category == "normative" && root.lean_ref == "UsdSpec.Relocates.OkRootOpenUsd",
        "normative root-source errors retain the explicit root-target compatibility predicate");
  CHECK(GetValidationRuleMetadata("core.layer.layerRelocates.targetIsSource").category == "compatibility",
        "cross-entry policy is not presented as literal per-entry semantics");
  CHECK(GetValidationRuleMetadata("core.layer.layerRelocates.ancestor").lean_ref == "UsdSpec.Relocates.OkAncestor",
        "ancestor rule reflects its component instead of the whole relocates checker");
  Layer filtered;
  filtered.meta().relocates = {{"/P", "/Moved"}, {"/Q/A", "/Q/B"}, {"/Q/B", "/Q/C"}};
  ValidationOptions normative;
  normative.normative_only = true;
  const auto literal = ValidateLayerAgainstAOUSDCore(filtered, normative);
  CHECK(CountErrors(literal, "core.layer.layerRelocates.root") == 1 &&
        CountErrors(literal, "core.layer.layerRelocates.targetIsSource") == 0,
        "normative-only mode retains source-root errors and excludes compatibility-only conflicts");
}

static void test_relocate_anchored_validation() {
  Layer layer;
  layer.meta().relocates = {{"P/A", "P/B"}, {"P/C", ""}};
  PrimSpec parent("P", "Xform");
  parent.set_path(Path("/P"));
  const auto parent_index = layer.add_prim(std::move(parent));
  layer.add_root(parent_index);
  PrimSpec prim("Sub", "Xform");
  prim.set_path(Path("/P/Sub"));
  prim.meta().relocates() = {{"../A", "../B"}};
  const auto index = layer.add_prim(std::move(prim));
  layer.set_parent(index, parent_index);
  layer.prim(parent_index)->add_child_index(index);
  layer.finalize();
  auto result = ValidateLayerAgainstAOUSDCore(layer);
  CHECK(CountErrors(result, "core.layer.layerRelocates.source") == 0 &&
        CountErrors(result, "core.layer.layerRelocates.target") == 0,
        "relative relocates validate in their layer/prim namespace");
  CHECK(layer.meta().relocates[0].first == "P/A" &&
        layer.prim(index)->meta().relocates()[0].first == "../A",
        "anchored validation does not mutate authored metadata");
  layer.meta().relocates = {{"/P/A", "../Gone"}};
  result = ValidateLayerAgainstAOUSDCore(layer);
  CHECK(CountErrors(result, "core.layer.layerRelocates.target") == 1,
        "above-root relative target is invalid rather than deletion");
}

static void test_layer_offset_rules() {
  std::cout << "[layer offset validation]\n";
  Layer layer;
  layer.meta().subLayers = {"zero.usda", "negative.usda", "offset.usda",
                            "nan.usda"};
  const double inf = std::numeric_limits<double>::infinity();
  const double nan = std::numeric_limits<double>::quiet_NaN();
  layer.meta().subLayerOffsets = {
      {0.0, 0.0}, {0.0, -1.0}, {inf, 1.0}, {0.0, nan}};

  PrimSpec prim("Root", "Xform");
  prim.set_path(Path("/Root"));
  prim.meta().layer_offset = {inf, nan};
  prim.meta().references.push_back(
      "@asset.usda@</Root>?layerOffset=1:0");
  const uint32_t index = layer.add_prim(std::move(prim));
  layer.add_root(index);
  layer.finalize();

  const USDValidationResult result = ValidateLayerAgainstAOUSDCore(layer);
  CHECK(CountErrors(result, "core.layer.subLayerOffset") == 4,
        "zero/negative/non-finite sublayer offsets flagged");
  CHECK(CountErrors(result, "core.composition.reference") >= 3,
        "arc and prim layer offsets reject zero/non-finite components");
}

static void test_geom_group_toggle() {
  std::cout << "[geom group toggle]\n";
  const std::string usda = R"(#usda 1.0

def Mesh "Broken"
{
    int[] faceVertexCounts = [4]
    int[] faceVertexIndices = [0, 1, 9]
    point3f[] points = [(0, 0, 0), (1, 0, 0), (1, 1, 0)]
}
)";
  // core-only: geom rules must NOT run.
  USDValidationResult core_only;
  CHECK(Validate(usda, ValidationOptions(), &core_only), "parses (core)");
  CHECK(CountErrors(core_only, "geom.mesh.topology.size") == 0,
        "geom rules skipped when geom group is off");
  CHECK(core_only.ok(), "core-only validation passes the broken mesh");

  // geom on: the topology mismatch and out-of-range index are flagged.
  ValidationOptions geom_opts;
  geom_opts.geom = true;
  USDValidationResult with_geom;
  CHECK(Validate(usda, geom_opts, &with_geom), "parses (geom)");
  CHECK(CountErrors(with_geom, "geom.mesh.topology.size") == 1,
        "faceVertexCounts/Indices mismatch flagged");
  CHECK(CountErrors(with_geom, "geom.mesh.topology.index") == 1,
        "out-of-range faceVertexIndices flagged");
  CHECK(with_geom.checked_groups.geom && with_geom.checked_groups.core,
        "checked groups reflect the requested options");
}

static void test_geom_primitive_and_subset() {
  std::cout << "[geom.primitive / geom.subset]\n";
  const std::string usda = R"(#usda 1.0

def Sphere "Ball"
{
    double radius = -5
}

def Mesh "M"
{
    int[] faceVertexCounts = [3, 3]
    int[] faceVertexIndices = [0, 1, 2, 0, 2, 1]
    point3f[] points = [(0, 0, 0), (1, 0, 0), (1, 1, 0)]

    def GeomSubset "Sub"
    {
        uniform token elementType = "face"
        int[] indices = [0, 5]
    }
}
)";
  ValidationOptions opts;
  opts.geom = true;
  USDValidationResult result;
  CHECK(Validate(usda, opts, &result), "parses");
  CHECK(CountErrors(result, "geom.primitive.size") == 1,
        "negative sphere radius flagged");
  CHECK(CountErrors(result, "geom.subset.indices") == 1,
        "GeomSubset face index outside parent range flagged");
}

static void test_shade_rules() {
  std::cout << "[shade.*]\n";
  const std::string usda = R"(#usda 1.0

def Material "Mat"
{
    token outputs:surface
    token material:binding = "not_a_rel"

    def Shader "Preview"
    {
        uniform token info:id = "UsdPreviewSurface"
        float inputs:roughness = 2.5
        color3f inputs:notAnInput = (1, 0, 0)
        float inputs:occlusion = 1
    }

    def Shader "Textured"
    {
        uniform token info:id = "UsdPreviewSurface"
        float inputs:occlusion = 0.5
        float inputs:occlusion.connect = </Mat/Tex.outputs:r>
    }

    def Shader "Tex"
    {
        uniform token info:id = "UsdUVTexture"
        asset inputs:file = @ao.png@
        float outputs:r
    }
}
)";
  ValidationOptions opts;
  opts.shade = true;
  USDValidationResult result;
  CHECK(Validate(usda, opts, &result), "parses");
  CHECK(CountErrors(result, "shade.material.outputConnection") == 1,
        "unconnected Material terminal output flagged");
  CHECK(CountErrors(result, "shade.material.binding") == 1,
        "material:binding authored as attribute flagged");
  CHECK(CountWarnings(result, "shade.preview.inputRange") == 1,
        "out-of-range UsdPreviewSurface input warns");
  CHECK(CountWarnings(result, "shade.preview.unknownInput") == 1,
        "unknown UsdPreviewSurface input warns");
  CHECK(CountWarnings(result, "shade.preview.constantOcclusion") == 0,
        "occlusion = 1 (fallback) and connected occlusion do not warn");
}

static void test_constant_occlusion_rule() {
  std::cout << "[shade.preview.constantOcclusion]\n";
  const auto count = [](const std::string &input, bool compat) {
    const std::string usda = "#usda 1.0\n"
        "def Shader \"S\"\n{\n"
        "    uniform token info:id = \"UsdPreviewSurface\"\n    " + input +
        "\n}\n";
    ValidationOptions opts;
    opts.shade = true;
    opts.usdchecker_compat = compat;
    USDValidationResult result;
    if (!Validate(usda, opts, &result)) return -1;
    return static_cast<int>(
        CountWarnings(result, "shade.preview.constantOcclusion"));
  };
  CHECK(count("float inputs:occlusion = 0.5", false) == 1,
        "constant occlusion below 1 warns");
  CHECK(count("float inputs:occlusion = 0", false) == 1,
        "constant occlusion 0 warns");
  CHECK(count("float inputs:occlusion = 1", false) == 0,
        "occlusion 1 equals the fallback: silent by default");
  CHECK(count("float inputs:occlusion = 1", true) == 1,
        "occlusion 1 warns under usdchecker compat (Apple parity)");
  CHECK(count("float inputs:occlusion", true) == 0,
        "valueless occlusion declaration is silent");
  CHECK(count("float inputs:occlusion.timeSamples = { 0: 1, 10: 0.25 }",
              false) == 1,
        "animated occlusion dipping below 1 warns");
  CHECK(count("float inputs:occlusion.timeSamples = { 0: 1, 10: 1 }",
              false) == 0,
        "animated occlusion held at 1 is silent");
}

static void test_color_space_rules() {
  std::cout << "[core.schema.ColorSpace*]\n";
  const std::string usda = R"(#usda 1.0
def Scope "Alias" (
    prepend apiSchemas = ["ColorSpaceAPI"]
)
{
    uniform token colorSpace:name = "sRGB"
}
def Scope "Definitions" (
    prepend apiSchemas = ["ColorSpaceDefinitionAPI:bad",
        "ColorSpaceDefinitionAPI:dupA", "ColorSpaceDefinitionAPI:dupB"]
)
{
    uniform token colorSpaceDefinition:bad:name = "bad"
    float2 colorSpaceDefinition:bad:redChroma = (0, 0)
    float2 colorSpaceDefinition:bad:greenChroma = (0, 0)
    float2 colorSpaceDefinition:bad:blueChroma = (0, 0)
    float2 colorSpaceDefinition:bad:whitePoint = (0, 0)
    float colorSpaceDefinition:bad:gamma = 0
    uniform token colorSpaceDefinition:dupA:name = "duplicated"
    uniform token colorSpaceDefinition:dupB:name = "duplicated"
}
)";
  USDValidationResult result;
  CHECK(Validate(usda, ValidationOptions(), &result), "parses");
  CHECK(CountErrors(result, "core.schema.ColorSpaceAPI.name") == 0,
        "runtime-supported alias is accepted");
  CHECK(CountErrors(result,
                    "core.schema.ColorSpaceDefinitionAPI.invalid") == 1,
        "invalid chromaticities and curve are rejected");
  CHECK(CountErrors(result,
                    "core.schema.ColorSpaceDefinitionAPI.duplicate") == 1,
        "duplicate resolved definition names are rejected");
}

static void test_materialx_rules() {
  std::cout << "[shade.materialX.*]\n";
  const std::string usda = R"(#usda 1.0

def Material "BadMtlx"
{
    token config:mtlx:version = "2.0"
    token outputs:mtlx:surface

    def Shader "Node"
    {
        uniform token info:id = "ND_test_color3"
    }
}
)";
  ValidationOptions opts;
  opts.shade = true;
  USDValidationResult result;
  CHECK(Validate(usda, opts, &result), "parses");
  CHECK(CountWarnings(result, "shade.materialX.configAPI") == 1,
        "MaterialX properties without MaterialXConfigAPI flagged");
  CHECK(CountErrors(result, "shade.materialX.version") == 1,
        "non-string MaterialX version flagged");
  CHECK(CountErrors(result, "shade.material.outputConnection") == 1,
        "unconnected MaterialX terminal flagged");
  CHECK(CountWarnings(result, "shade.materialX.output") == 1,
        "MaterialX shader without an output flagged");

  const std::string references = R"(#usda 1.0
def Xform "Root" (prepend references = @look.mtlx@</MaterialX>) {}
def Material "Nested" (prepend references = @look.mtlx@</MaterialX/Materials/Paint>) {}
def Material "Wrong" (prepend references = @look.mtlx@</MaterialXOther/Paint>) {}
)";
  USDValidationResult reference_result;
  CHECK(Validate(references, opts, &reference_result), "references parse");
  CHECK(CountWarnings(reference_result, "shade.materialX.referencePrimPath") == 1,
        "only paths outside the MaterialX namespace are flagged");

  const std::string synthesized = R"(#usda 1.0
def Scope "MaterialX" {
    def Scope "Materials" {
        def Material "Missing" {
            rel mtlx:surface:source = None
        }
        def Material "Bound" {
            rel mtlx:surface:source = None
            rel mtlx:volume:source = </MaterialX/Graph>
        }
    }
    def NodeGraph "Graph" {}
}
)";
  USDValidationResult synthesized_result;
  CHECK(Validate(synthesized, opts, &synthesized_result), "synthetic materials parse");
  CHECK(CountErrors(synthesized_result, "shade.materialX.nodeReference") == 1,
        "a material with only empty terminal relationships has no shader reference");
}

static void test_lux_rules() {
  std::cout << "[lux.*]\n";
  const std::string usda = R"(#usda 1.0

def SphereLight "Sun"
{
    float inputs:intensity = -100
    float inputs:radius = 0
}
)";
  ValidationOptions opts;
  opts.lux = true;
  USDValidationResult result;
  CHECK(Validate(usda, opts, &result), "parses");
  CHECK(CountErrors(result, "lux.light.inputs") == 1,
        "negative light intensity flagged");
  CHECK(CountErrors(result, "lux.light.size") == 1,
        "non-positive light radius flagged");
}

static void test_physics_rules() {
  std::cout << "[physics.*]\n";
  const std::string usda = R"(#usda 1.0

def Cube "Body" (
    prepend apiSchemas = ["PhysicsRigidBodyAPI", "PhysicsMassAPI"]
)
{
    double size = 1
    float physics:mass = -3
}

def PhysicsRevoluteJoint "Hinge"
{
    uniform token physics:axis = "W"
    float physics:lowerLimit = 90
    float physics:upperLimit = -90
}
)";
  ValidationOptions opts;
  opts.physics = true;
  USDValidationResult result;
  CHECK(Validate(usda, opts, &result), "parses");
  CHECK(CountErrors(result, "physics.value.range") == 1,
        "negative physics:mass flagged");
  CHECK(CountErrors(result, "physics.joint.axis") == 1,
        "invalid physics:axis token flagged");
  CHECK(CountErrors(result, "physics.joint.limit") == 1,
        "lowerLimit > upperLimit flagged");
}

static void test_prim_name_and_kind() {
  std::cout << "[core.prim.*]\n";
  // Invalid prim names cannot be authored through the USDA parser, so build
  // the layer programmatically for core.prim.name.
  Layer layer;
  PrimSpec bad("123bad", "Xform");
  bad.set_path(Path("/123bad"));
  bad.meta().kind() = "not a token";
  uint32_t idx = layer.add_prim(std::move(bad));
  layer.add_root(idx);
  layer.finalize();

  const USDValidationResult result = ValidateLayerAgainstAOUSDCore(layer);
  CHECK(CountErrors(result, "core.prim.name") == 1,
        "invalid prim name flagged");
  CHECK(CountErrors(result, "core.prim.kind") == 1,
        "invalid kind token flagged");
}

static void test_arkit_rules() {
  std::cout << "[arkit.*]\n";
  const std::string usda = R"(#usda 1.0
(
    upAxis = "Z"
    subLayers = [
        @notes.txt@
    ]
)

def Xform "Asset"
{
    def BasisCurves "Hair"
    {
    }

    def Mesh "Body" (
        prepend apiSchemas = ["MaterialBindingAPI"]
    )
    {
        rel material:binding = </Asset/Hair>
    }

    def Material "Mat"
    {
        token outputs:surface.connect = </Asset/Mat/Surface.outputs:surface>

        def Shader "Surface"
        {
            uniform token info:id = "UsdPreviewSurface"
            normal3f inputs:normal.connect = </Asset/Mat/Normal.outputs:rgb>
            color3f inputs:diffuseColor.connect = [
                </Asset/Mat/Normal.outputs:rgb>,
                </Asset/Mat/Tex.outputs:rgb>
            ]
            token outputs:surface
        }

        def Shader "Normal"
        {
            uniform token info:id = "UsdUVTexture"
            asset inputs:file = @normal.png@
            float3 outputs:rgb
        }

        def Shader "Tex"
        {
            uniform token info:implementationSource = "sourceCode"
            uniform token info:id = "MyBrdf"
            asset inputs:file = @albedo.tga@
            float3 outputs:rgb
        }
    }
}
)";

  // The arkit group is opt-in: none of it runs under MakeValidateAllOptions().
  USDValidationResult all_groups;
  CHECK(Validate(usda, MakeValidateAllOptions(), &all_groups), "parses (all)");
  CHECK(!all_groups.checked_groups.arkit,
        "arkit is not part of MakeValidateAllOptions()");
  size_t arkit_issues = 0;
  for (const auto &issue : all_groups.issues) {
    if (issue.rule_id.rfind("arkit.", 0) == 0) {
      arkit_issues++;
    }
  }
  CHECK(arkit_issues == 0, "no arkit.* rules run when the group is off");

  ValidationOptions opts;
  opts.core = false;
  opts.arkit = true;
  USDValidationResult result;
  CHECK(Validate(usda, opts, &result), "parses (arkit)");
  if (result.error_count() == 0) {
    DumpIssues(result);
  }
  CHECK(result.checked_groups.arkit, "arkit group reported as checked");
  CHECK(CountErrors(result, "arkit.stage.upAxis") == 1, "Z-up flagged");
  CHECK(CountErrors(result, "arkit.stage.metersPerUnit") == 1,
        "unauthored metersPerUnit flagged");
  CHECK(CountErrors(result, "arkit.stage.defaultPrim") == 1,
        "unauthored defaultPrim flagged");
  CHECK(CountErrors(result, "arkit.prim.type") == 1,
        "BasisCurves is outside the ARKit prim-type set");
  CHECK(CountErrors(result, "arkit.material.binding") == 1,
        "material:binding to a non-Material flagged");
  CHECK(CountErrors(result, "arkit.shader.implementationSource") == 1,
        "non-id implementation source flagged");
  CHECK(CountErrors(result, "arkit.shader.id") == 1,
        "unknown shader id flagged");
  CHECK(CountErrors(result, "arkit.shader.connection") == 1,
        "multiple connections on one input flagged");
  CHECK(CountErrors(result, "arkit.texture.format") == 1,
        "non-portable tga texture flagged");
  // scale, bias and sourceColorSpace are all missing on the normal texture.
  CHECK(CountErrors(result, "arkit.normalMap.scaleBias") == 3,
        "8-bit normal map without scale/bias/raw flagged");
  CHECK(CountErrors(result, "arkit.layer.extension") == 1,
        "non-layer subLayer extension flagged");

  const std::vector<std::string> groups =
      GetValidationGroupNames(result.checked_groups);
  CHECK(groups.size() == 1 && groups[0] == "arkit",
        "arkit appears last in the stable group-name order");

  // An ARKit-clean asset reports nothing.
  const std::string clean = R"(#usda 1.0
(
    defaultPrim = "Asset"
    metersPerUnit = 1
    upAxis = "Y"
)

def Xform "Asset"
{
    def Mesh "Body" (
        prepend apiSchemas = ["MaterialBindingAPI"]
    )
    {
        rel material:binding = </Asset/Mat>
    }

    def Material "Mat"
    {
        token outputs:surface.connect = </Asset/Mat/Surface.outputs:surface>

        def Shader "Surface"
        {
            uniform token info:id = "UsdPreviewSurface"
            normal3f inputs:normal.connect = </Asset/Mat/Normal.outputs:rgb>
            token outputs:surface
        }

        def Shader "Normal"
        {
            uniform token info:id = "UsdUVTexture"
            asset inputs:file = @normal.png@
            float4 inputs:scale = (2, 2, 2, 1)
            float4 inputs:bias = (-1, -1, -1, 0)
            token inputs:sourceColorSpace = "raw"
            float3 outputs:rgb
        }
    }
}
)";
  USDValidationResult clean_result;
  CHECK(Validate(clean, opts, &clean_result), "parses (clean)");
  if (!clean_result.ok()) {
    DumpIssues(clean_result);
  }
  CHECK(clean_result.ok(), "ARKit-clean asset has no errors");
}

// UsdVol / UsdRender structural checks (product parity).
static void test_vol_render_rules() {
  std::cout << "[vol/render rules]\n";
  const std::string usda = R"(#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 1
    upAxis = "Y"
)
def Xform "World"
{
    def Volume "Smoke"
    {
        token field:density = "oops"
        rel field:temperature
        rel field:velocity = </World/VelField>
    }
    def OpenVDBAsset "VelField"
    {
        token fieldDataType = "banana"
        token fieldClass = "levelSet"
    }
    def OpenVDBAsset "Animated"
    {
        asset filePath.timeSamples = {
            1: @./smoke.0001.vdb@,
            2: @./smoke.0002.vdb@,
        }
        token fieldDataType = "float"
    }
    def OpenVDBAsset "NoDataType"
    {
        asset filePath = @./still.vdb@
    }
    def OpenVDBAsset "DeclaredOnlyDataType"
    {
        asset filePath = @./still2.vdb@
        token fieldDataType
    }
    def Field3DAsset "F3D"
    {
        asset filePath = @./vol.f3d@
        token fieldDataType = "float"
    }
    def RenderSettings "Rs"
    {
        token aspectRatioConformPolicy = "bogusPolicy"
        rel products = </World/Rp>
        string orderedVars = "customAttrNotASchemaProperty"
    }
    def RenderProduct "Rp"
    {
        rel orderedVars = </World/Rv>
        rel camera = </World/Rv>
    }
    def RenderVar "Rv"
    {
        token sourceType = "telepathy"
    }
    def RenderVar "DeclaredOnly"
    {
        token sourceType
    }
    def RenderVar "AnimatedBad"
    {
        token sourceType.timeSamples = {
            1: "telepathy",
        }
    }
    def RenderVar "AnimatedGood"
    {
        token sourceType.timeSamples = {
            1: "lpe",
            2: "raw",
        }
    }
    def ParticleField3DGaussianSplat "Splats"
    {
        uniform token projectionModeHint = "fisheye"
        uniform token sortingModeHint = "random"
        point3f[] positions = [(0, 0, 0), (1, 0, 0)]
        float3[] scales = [(1, 1, 1)]
    }
    def Camera "PlateCamera" (
        prepend apiSchemas = ["BackPlateAPI:plate"]
    )
    {
        token backPlate:plate:plateVisibility = "sometimes"
    }
    def Xform "CardModel" (
        prepend apiSchemas = ["GeomModelAPI"]
    )
    {
        uniform token model:cardVisibility = "complex"
    }
    def RenderPass "Pass"
    {
        string renderSource = "/World/Rs"
    }
    def RenderPass "PassTargets"
    {
        rel renderSource = </World/Rv>
        rel inputPasses = </World/Rp>
    }
}
)";
  ValidationOptions options;
  options.geom = true;
  options.render = true;
  USDValidationResult result;
  CHECK(Validate(usda, options, &result), "vol/render usda parses");
  CHECK(CountErrors(result, "vol.volume.fieldRel") == 1,
        "field:* attribute (not relationship) is an error");
  CHECK(CountWarnings(result, "vol.volume.fieldRel") == 1,
        "targetless field relationship warns");
  CHECK(CountWarnings(result, "vol.fieldAsset.filePath") == 1,
        "only the asset without any filePath warns (time-sampled filePath "
        "is valid animated-volume authoring)");
  CHECK(CountErrors(result, "vol.fieldAsset.dataType") == 1,
        "invalid fieldDataType is an error");
  CHECK(CountWarnings(result, "vol.fieldAsset.dataType") == 2,
        "missing and declared-only fieldDataType VALUES warn (per-layer "
        "check; the value may arrive from another layer)");
  CHECK(CountErrors(result, "vol.fieldAsset.fieldClass") == 0,
        "valid fieldClass is clean");
  CHECK(CountErrors(result, "render.settings.aspectRatioConformPolicy") == 1,
        "invalid aspectRatioConformPolicy is an error");
  CHECK(CountErrors(result, "render.var.sourceType") == 2,
        "invalid sourceType errors (authored default AND animated sample); "
        "declared-only and validly-animated sourceType are clean");
  CHECK(CountErrors(result, "render.settings.relationship") == 0,
        "authored relationships are clean; a custom `orderedVars` attribute "
        "on RenderSettings is not kind-checked");
  CHECK(CountErrors(result, "vol.particleField.projectionModeHint") == 1 &&
            CountErrors(result, "vol.particleField.sortingModeHint") == 1,
        "invalid Gaussian rendering hints are errors");
  CHECK(CountWarnings(result, "vol.particleField.arraySize") == 1,
        "short Gaussian auxiliary arrays warn about OpenUSD discard behavior");
  CHECK(CountErrors(result, "geom.backPlate.visibility") == 1,
        "invalid BackPlateAPI visibility is an error");
  CHECK(CountErrors(result, "geom.model.cardVisibility") == 1,
        "invalid GeomModelAPI cardVisibility is an error");
  CHECK(CountErrors(result, "render.pass.relationship") == 1,
        "RenderPass renderSource must be a relationship");
  CHECK(CountWarnings(result, "render.product.targetType") == 1,
        "RenderProduct camera target type is checked");
  CHECK(CountWarnings(result, "render.pass.targetType") == 2,
        "RenderPass source/input pass target types are checked");
  if (g_fail) DumpIssues(result);

  // render.* rules are their own group: geom alone must not run them.
  ValidationOptions geom_only;
  geom_only.geom = true;
  USDValidationResult geom_result;
  CHECK(Validate(usda, geom_only, &geom_result), "geom-only re-run parses");
  CHECK(CountErrors(geom_result, "render.settings.aspectRatioConformPolicy") ==
                0 &&
            CountErrors(geom_result, "render.var.sourceType") == 0,
        "render rules do not run under the geom group");
}

static void test_parse_failure() {
  std::cout << "[parse failure]\n";
  const std::string garbage = "this is not a USD file {{{";
  USDValidationResult result;
  std::string warn;
  std::string err;
  const bool ok = ValidateUSDFromMemoryAgainstAOUSDCore(
      reinterpret_cast<const uint8_t *>(garbage.data()), garbage.size(),
      "garbage.usda", ValidationOptions(), &result, &warn, &err);
  CHECK(!ok, "unparseable input returns false");
  CHECK(!err.empty(), "parse error message reported");
}

static void test_listop_rules() {
  std::cout << "[core.listop.*]\n";
  const std::string usda = R"(#usda 1.0

class "Base"
{
}

def Xform "Proto"
{
}

def Xform "Root" (
    add references = [</Proto>, </Proto>]
    prepend inherits = [</Base>, </Base>]
    reorder apiSchemas = ["MaterialBindingAPI"]
    prepend apiSchemas = ["MaterialBindingAPI", "CollectionAPI:a", "CollectionAPI:a"]
)
{
    rel targets = [</Proto>, </Proto>]
    float inputs:a = 1
    float inputs:b = 2
    float inputs:a.connect = [</Root.inputs:b>, </Root.inputs:b>]
}
)";
  USDValidationResult result;
  CHECK(Validate(usda, ValidationOptions(), &result), "parses");
  // references(added), inherits(prepended), apiSchemas(prepended),
  // relationship(explicit), connection(explicit): one error each.
  CHECK(CountErrors(result, "core.listop.duplicateItems") == 5,
        "repeated items in every list-op sequence flagged once each");
  CHECK(CountWarnings(result, "core.listop.deprecatedAdd") == 1,
        "deprecated `add` warns");
  CHECK(CountWarnings(result, "core.listop.deprecatedReorder") == 1,
        "deprecated `reorder` warns");
  if (CountErrors(result, "core.listop.duplicateItems") != 5) DumpIssues(result);

  const std::string clean = R"(#usda 1.0

def Xform "Root" (
    prepend references = [</A>, </B>]
    append apiSchemas = ["MaterialBindingAPI"]
    delete apiSchemas = ["MaterialBindingAPI"]
)
{
    rel targets = [</Root>]
}
def Xform "A" {}
def Xform "B" {}
)";
  USDValidationResult ok;
  CHECK(Validate(clean, ValidationOptions(), &ok), "clean parses");
  CHECK(CountErrors(ok, "core.listop.duplicateItems") == 0 &&
            CountWarnings(ok, "core.listop.deprecatedAdd") == 0 &&
            CountWarnings(ok, "core.listop.deprecatedReorder") == 0,
        "same item across different sequences is allowed; no false positives");
}

static void test_dict_duplicate_key() {
  std::cout << "[core.dict.duplicateKey]\n";
  const std::string usda = R"(#usda 1.0
(
    customLayerData = {
        string tool = "a"
        string tool = "b"
    }
)

def Xform "Root" (
    customData = {
        string a = "x"
        dictionary nested = {
            int k = 1
            int k = 2
        }
    }
)
{
    float v = 1 (
        customData = { int once = 1 }
    )
}
)";
  USDValidationResult result;
  std::string warn, err;
  const bool ok = ValidateUSDFromMemoryAgainstAOUSDCore(
      reinterpret_cast<const uint8_t *>(usda.data()), usda.size(),
      "input.usda", ValidationOptions(), &result, &warn, &err);
  CHECK(ok, "parses (duplicate keys collapse to the last value)");
  CHECK(warn.find("[core.dict.duplicateKey]") != std::string::npos,
        "parser reports the duplicate key as a tagged warning");
  CHECK(CountErrors(result, "core.dict.duplicateKey") == 2,
        "layer-level and nested prim-level duplicate keys flagged");
  if (CountErrors(result, "core.dict.duplicateKey") != 2) DumpIssues(result);
  bool located = false;
  for (const auto &issue : result.issues)
    if (issue.rule_id == "core.dict.duplicateKey" &&
        issue.location.rfind("<parser>:", 0) == 0 &&
        issue.message.find("`k`") != std::string::npos)
      located = true;
  CHECK(located, "duplicate key issue carries the parser line and key");
}

static void test_schema_family_rules() {
  std::cout << "[core.schema.familyVersion]\n";
  const std::string usda = R"(#usda 1.0

def Xform "Root" (
    prepend apiSchemas = ["MaterialBindingAPI", "Schéma_1", "CollectionAPI:a"]
)
{
}

def Xform_2 "Versioned"
{
}
)";
  USDValidationResult result;
  CHECK(Validate(usda, ValidationOptions(), &result), "parses");
  CHECK(CountErrors(result, "core.schema.familyVersion") == 1,
        "non-ASCII apiSchemas entry flagged; versioned typeName accepted");
  if (CountErrors(result, "core.schema.familyVersion") != 1) DumpIssues(result);

  Layer layer;
  PrimSpec prim("Root", "9Xform");
  prim.set_path(Path("/Root"));
  const uint32_t index = layer.add_prim(std::move(prim));
  layer.add_root(index);
  layer.finalize();
  const USDValidationResult typed = ValidateLayerAgainstAOUSDCore(layer);
  CHECK(CountErrors(typed, "core.schema.familyVersion") == 1,
        "typeName starting with a digit flagged");

  const auto meta = GetValidationRuleMetadata("core.schema.familyVersion");
  CHECK(meta.category == "normative" &&
            meta.lean_ref == "UsdSpec.Schema.parseFamilyVersion",
        "rule metadata carries category and Lean reference");
  CHECK(GetValidationRuleMetadata("core.layer.subLayerOffset").lean_ref ==
            "UsdSpec.LayerOffset.valid",
        "subLayerOffset reflects UsdSpec.LayerOffset.valid");
  CHECK(GetValidationRuleMetadata("core.prim.name").lean_ref.empty(),
        "rules without a formal counterpart have an empty lean_ref");
  CHECK(GetValidationRuleMetadata("core.prim.name").specification.find(
            "core/1.1.0/") != std::string::npos,
        "normative citation targets core 1.1.0");
}

static void test_report_formatting() {
  std::cout << "[report formatting]\n";
  const std::string usda = R"(#usda 1.0
(
    metersPerUnit = 0
)
def Xform "Root"
{
}
)";
  USDValidationResult result;
  CHECK(Validate(usda, ValidationOptions(), &result), "parses");
  const std::string report = FormatValidationResult(result);
  CHECK(report.find("AOUSD validation report") != std::string::npos,
        "report has a header");
  CHECK(report.find("core.layer.metersPerUnit") != std::string::npos,
        "report lists the rule id");
  CHECK(report.find("FAILED") != std::string::npos,
        "report states FAILED on errors");
  const std::vector<std::string> groups =
      GetValidationGroupNames(result.checked_groups);
  CHECK(groups.size() == 1 && groups[0] == "core",
        "default options report core group only");
}

static void test_drive_instance_dofs() {
  ValidationOptions options;
  options.physics = true;
  for (const std::string dof : {"linear", "angular", "transX", "rotZ"}) {
    const std::string text = "#usda 1.0\ndef PhysicsJoint \"Joint\" (prepend apiSchemas = [\"PhysicsDriveAPI:" +
        dof + "\"]) {\n float drive:" + dof + ":physics:stiffness = 1\n}\n";
    USDValidationResult result;
    CHECK(Validate(text, options, &result), "drive DOF snippet parses");
    CHECK(CountErrors(result, "physics.drive.dof") == 0,
          "valid DriveAPI instance accepted: " + dof);
  }
  for (const std::string dof : {"distance", "invalid"}) {
    const std::string text = "#usda 1.0\ndef PhysicsJoint \"Joint\" (prepend apiSchemas = [\"PhysicsDriveAPI:" +
        dof + "\"]) {\n float drive:" + dof + ":physics:stiffness = 1\n}\n";
    USDValidationResult result;
    CHECK(Validate(text, options, &result), "invalid drive snippet still parses");
    CHECK(CountErrors(result, "physics.drive.dof") >= 2,
          "invalid DriveAPI schema and property are rejected: " + dof);
  }
  USDValidationResult result;
  CHECK(Validate("#usda 1.0\ndef PhysicsJoint \"Joint\" (prepend apiSchemas = [\"PhysicsLimitAPI:distance\"]) {\n float limit:distance:physics:high = 1\n}\n", options, &result),
        "distance limit snippet parses");
  CHECK(CountErrors(result, "physics.limit.dof") == 0,
        "distance remains a valid LimitAPI instance");
}

// Gaussian splat ParticleField value rules (doc/gsplat-rendering-spec.md).
static void test_gsplat_value_rules() {
  const std::string good = R"(#usda 1.0
def Xform "World"
{
    def ParticleField3DGaussianSplat "Deg0"
    {
        point3f[] positions = [(0, 0, 0), (1, 0, 0)]
        quatf[] orientations = [(1, 0, 0, 0), (0.7071068, 0, 0.7071068, 0)]
        float3[] scales = [(0.1, 0.1, 0.1), (0.2, 0.1, 0.05)]
        float[] opacities = [0.5, 1]
        int radiance:sphericalHarmonicsDegree = 0
        float3[] radiance:sphericalHarmonicsCoefficients = [(1, 0, 0), (0, 1, 0)]
    }
    def ParticleField3DGaussianSplat "Deg1Tangential"
    {
        uniform token projectionModeHint = "tangential"
        uniform token sortingModeHint = "rayHitDistance"
        point3f[] positions = [(0, 0, 0)]
        int radiance:sphericalHarmonicsDegree = 1
        float3[] radiance:sphericalHarmonicsCoefficients = [(1, 1, 1), (0, 0, 0), (0, 0, 0), (0, 0, 0)]
    }
    def ParticleField3DGaussianSplat "Half"
    {
        point3h[] positionsh = [(0, 0, 0), (1, 0, 0)]
        quath[] orientationsh = [(1, 0, 0, 0), (1, 0, 0, 0)]
        half3[] scalesh = [(0.1, 0.1, 0.1), (0.1, 0.1, 0.1)]
        half[] opacitiesh = [0.9, 0.75]
    }
    def ParticleField3DGaussianSplat "Motion"
    {
        point3f[] positions.timeSamples = {
            1: [(0, 0, 0), (1, 0, 0)],
            2: [(0, 1, 0), (1, 1, 0)],
        }
        quatf[] orientations.timeSamples = {
            1: [(1, 0, 0, 0), (1, 0, 0, 0)],
            2: [(0, 1, 0, 0), (0, 0, 1, 0)],
        }
    }
    def ParticleField "Surflet" (
        prepend apiSchemas = ["ParticleFieldPositionAttributeAPI", "ParticleFieldKernelGaussianSurfletAPI"]
    )
    {
        point3f[] positions = [(0, 0, 0)]
    }
}
)";
  ValidationOptions options;
  options.geom = true;
  USDValidationResult result;
  CHECK(Validate(good, options, &result), "valid gsplat usda parses");
  size_t gs_issues = 0;
  for (const auto &issue : result.issues) {
    if (issue.rule_id.rfind("vol.particleField", 0) == 0) gs_issues++;
  }
  CHECK(gs_issues == 0, "valid splats (deg 0/1, tangential, half, motion, "
                        "surflet) raise no particleField issues");
  if (g_fail) DumpIssues(result);

  const std::string bad = R"(#usda 1.0
def Xform "World"
{
    def ParticleField3DGaussianSplat "BadQuat"
    {
        point3f[] positions = [(0, 0, 0), (1, 0, 0), (2, 0, 0)]
        quatf[] orientations = [(0, 0, 0, 0), (2, 0, 0, 0), (1, 0, 0, 0)]
    }
    def ParticleField3DGaussianSplat "BadScaleOpacity"
    {
        point3f[] positions = [(0, 0, 0), (1, 0, 0)]
        float3[] scales = [(0, 1, 1), (-1, 1, 1)]
        float[] opacities = [1.5, -0.1]
    }
    def ParticleField3DGaussianSplat "NonFinite"
    {
        point3f[] positions = [(nan, 0, 0)]
    }
    def ParticleField3DGaussianSplat "BadHalfQuat"
    {
        point3h[] positionsh = [(0, 0, 0)]
        quath[] orientationsh = [(0, 0, 0, 0)]
    }
    def ParticleField3DGaussianSplat "BadSh"
    {
        point3f[] positions = [(0, 0, 0), (1, 0, 0)]
        int radiance:sphericalHarmonicsDegree = 1
        float3[] radiance:sphericalHarmonicsCoefficients = [(1, 1, 1), (0, 0, 0)]
    }
    def ParticleField3DGaussianSplat "Deg4"
    {
        point3f[] positions = [(0, 0, 0)]
        int radiance:sphericalHarmonicsDegree = 4
    }
    def ParticleField3DGaussianSplat "VaryingMotion"
    {
        point3f[] positions.timeSamples = {
            1: [(0, 0, 0), (1, 0, 0)],
            2: [(0, 1, 0)],
        }
        float[] opacities.timeSamples = {
            1: [0.5, 0.5],
            2: [0.5, 3],
        }
    }
}
)";
  USDValidationResult bres;
  CHECK(Validate(bad, options, &bres), "invalid gsplat usda parses");
  CHECK(CountErrors(bres, "vol.particleField.orientation") == 2,
        "zero quaternions (float and half) are errors");
  CHECK(CountWarnings(bres, "vol.particleField.orientation") == 1,
        "non-unit quaternions warn");
  CHECK(CountWarnings(bres, "vol.particleField.scale") == 1,
        "non-positive scales warn once per property");
  CHECK(CountWarnings(bres, "vol.particleField.opacity") == 2,
        "out-of-range opacities warn (default and time sample)");
  CHECK(CountErrors(bres, "vol.particleField.nonFinite") == 1,
        "NaN positions are errors");
  CHECK(CountWarnings(bres, "vol.particleField.shCount") == 1,
        "SH coefficient count must be N*(deg+1)^2");
  CHECK(CountWarnings(bres, "vol.particleField.shDegree") == 1,
        "SH degree above 3 warns");
  CHECK(CountWarnings(bres, "vol.particleField.sampleCount") == 1,
        "time samples with differing particle counts warn");
  if (g_fail) DumpIssues(bres);
}

int main() {
  size_t rule_count = 0;
  const ValidationRuleInfo* rules = GetValidationRuleTable(&rule_count);
  CHECK(rules && rule_count > 100, "borrowed validation registry is populated");
  CHECK(rules == GetValidationRuleTable(nullptr), "rule records have stable lifetime");
  bool complete_records = true;
  for (size_t i = 0; i < rule_count; ++i) {
    complete_records = complete_records && rules[i].id && rules[i].id[0] &&
        rules[i].group && rules[i].group[0] && rules[i].doc && rules[i].doc[0];
  }
  CHECK(complete_records, "rule records retain IDs, groups and descriptions");
  USDValidationResult compat;
  compat.issues.resize(2);
  compat.issues[0].rule_id = "geom.stage.upAxis";
  compat.issues[1].rule_id = "unlisted.rule";
  for (auto& issue : compat.issues) issue.severity = USDValidationSeverity::Warning;
  ApplyUsdcheckerCompatSeverities(&compat);
  ApplyUsdcheckerCompatSeverities(&compat);
  CHECK(compat.error_count() == 1 && compat.warning_count() == 1,
        "compatibility upgrades remain selective and idempotent");
  ApplyUsdcheckerCompatSeverities(nullptr);
  test_lean_domain_catalog();
  test_lean_registry_fallbacks();
  test_lean_domain_validation();
  test_valid_usda_passes();
  test_layer_metadata_rules();
  test_xform_op_order();
  test_api_schema_rules();
  test_attr_metadata_rules();
  test_empty_over_and_variant_selection();
  test_reference_arc_rules();
  test_layer_offset_rules();
  test_population_order_names();
  test_layer_relocate_validation();
  test_relocate_component_rules();
  test_relocate_anchored_validation();
  test_geom_group_toggle();
  test_geom_primitive_and_subset();
  test_shade_rules();
  test_constant_occlusion_rule();
  test_color_space_rules();
  test_materialx_rules();
  test_lux_rules();
  test_physics_rules();
  test_drive_instance_dofs();
  test_prim_name_and_kind();
  test_arkit_rules();
  test_parse_failure();
  test_vol_render_rules();
  test_gsplat_value_rules();
  test_listop_rules();
  test_dict_duplicate_key();
  test_schema_family_rules();
  test_report_formatting();

  if (g_fail) {
    std::cerr << g_fail << " check(s) FAILED\n";
    return 1;
  }
  std::cout << "All validation tests passed\n";
  return 0;
}
