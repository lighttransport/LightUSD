// SPDX-License-Identifier: Apache-2.0
#include "lightrt_mtlx_bridge.hh"
#include "lightrt_mtlx_graph_phases.hh"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "external/jsonhpp/nlohmann/json.hpp"

// Closure lowering is driven by authored topology and takes minutes to compile
// optimized; it runs only while importing MaterialX graphs. Only this file's own
// code is left unoptimized: with -O0 for the whole file, the linker could pick
// its std::string/std::vector copies for the entire program.
#if defined(__clang__)
#pragma clang optimize off
#elif defined(__GNUC__)
#pragma GCC optimize("O0")
#endif

namespace lusdview {

namespace {

bool IsMtlxTypeName(const std::string& s) {
  return s == "float" || s == "color3" || s == "color4" ||
         s == "vector2" || s == "vector3" || s == "vector4" ||
         s == "matrix33" || s == "matrix44" ||
         s == "integer" || s == "boolean" || s == "string" ||
         s == "filename";
}

std::string NormalizeMtlxType(const std::string& type) {
  if (IsMtlxTypeName(type)) return type;
  if (type == "float2") return "vector2";
  if (type == "float3") return "vector3";
  if (type == "float4") return "vector4";
  if (type == "color3f") return "color3";
  if (type == "color4f") return "color4";
  if (type == "asset") return "filename";
  if (type.rfind("ND_", 0) == 0) {
    const size_t last = type.rfind('_');
    if (last != std::string::npos && last + 1 < type.size()) {
      const std::string suffix = type.substr(last + 1);
      if (IsMtlxTypeName(suffix)) return suffix;
    }
  }
  return "float";
}
std::string JsonString(const nlohmann::json& obj, const char* key,
                       const std::string& fallback = std::string()) {
  const auto it = obj.find(key);
  if (it == obj.end() || !it->is_string()) return fallback;
  return it->get<std::string>();
}

bool ScatterModeHas(const std::string& mode, char component) {
  if (mode == "R") return component == 'R';
  if (mode == "T") return component == 'T';
  if (mode == "RT") return component == 'R' || component == 'T';
  return false;
}

std::string NormalizeMtlxCategory(const std::string& category,
                                  const std::string& type) {
  if (category == "MaterialXMultiply") return "multiply";
  if (category == "MaterialXMix") return "mix";
  if (category == "MaterialXNoise") return "noise3d";
  if (category == "MaterialXConstant") return "constant";

  if (category.rfind("ND_", 0) == 0) {
    std::string stem = category.substr(3);
    const std::string normalized_type = NormalizeMtlxType(type);
    if (!normalized_type.empty()) {
      const std::string suffix = "_" + normalized_type;
      if (stem.size() > suffix.size() &&
          stem.compare(stem.size() - suffix.size(), suffix.size(), suffix) == 0) {
        stem.resize(stem.size() - suffix.size());
      }
    }
    if (stem == "gltf_colorimage") return "gltf_colorimage";
    if (stem == "gltf_image") return "gltf_image";
    if (stem == "gltf_normalmap") return "gltf_normalmap";
    // Swizzle nodedef names carry both input and output types (for example
    // ND_swizzle_color4_color3). Removing only the output suffix leaves the
    // input type in the stem; the runtime operation itself is type-agnostic.
    if (stem.rfind("swizzle_", 0) == 0) return "swizzle";
    if (stem == "open_pbr_surface_surfaceshader") return "open_pbr_surface";
    if (stem == "standard_surface_surfaceshader") return "standard_surface";
    if (stem == "UsdPreviewSurface_surfaceshader") return "UsdPreviewSurface";
    return stem;
  }

  return category;
}

}  // namespace

bool CompileMaterialXGraphRuntime(DrawMaterialCPU* mat, std::string* err) {
  if (err) err->clear();
  if (!mat || mat->materialXNodeGraphJson.empty()) {
    if (err) *err = "MaterialX graph JSON is empty";
    return false;
  }
  MaterialXGraphRuntimeCPU graph;
  nlohmann::json j = nlohmann::json::parse(
      mat->materialXNodeGraphJson.begin(), mat->materialXNodeGraphJson.end(),
      nullptr, false);
  if (j.is_discarded() || !j.is_object()) {
    if (err) *err = "MaterialX graph JSON is invalid";
    return false;
  }
  const auto ngIt = j.find("nodegraph");
  if (ngIt == j.end() || !ngIt->is_object()) {
    if (err) *err = "MaterialX graph has no nodegraph";
    return false;
  }
  const nlohmann::json& ng = *ngIt;
  const auto nodesIt = ng.find("nodes");
  if (nodesIt == ng.end() || !nodesIt->is_array()) {
    if (err) *err = "MaterialX graph has no nodes";
    return false;
  }
  // Lower high-arity standard nodes into the bounded primitive runtime ABI.
  // The original node name is retained by the final primitive, so graph
  // outputs and downstream connections require no rewriting.
  nlohmann::json runtimeNodes = nlohmann::json::array();
  // Lowering commonly expands terminal nodes into several bounded runtime
  // records. Reserve the JSON array's backing storage once so closure and
  // procedural lowering do not repeatedly reallocate a large node list.
  runtimeNodes.get_ref<nlohmann::json::array_t&>().reserve(nodesIt->size());
  auto inputNamed = [](const nlohmann::json& node, const char* name,
                       const nlohmann::json& fallback) {
    const auto it = node.find("inputs");
    if (it != node.end() && it->is_array())
      for (const auto& input : *it)
        if (JsonString(input, "name") == name) return input;
    return fallback;
  };
  auto renamedInput = [](nlohmann::json input, const char* name) {
    input["name"] = name;
    return input;
  };
  using ClosureLaneMap = std::map<std::string, std::string>;
  std::map<std::string, ClosureLaneMap> closureLanes;
  std::map<std::string, nlohmann::json> sourceNodes;
  for (const nlohmann::json& node : *nodesIt) {
    const std::string name = JsonString(node, "name");
    if (!name.empty()) sourceNodes[name] = node;
  }
  auto isClosureType = [](const std::string& type) {
    return type == "BSDF" || type == "EDF" || type == "VDF" ||
           type == "bsdf" || type == "edf" || type == "vdf";
  };
  auto nodeInput = [&](const nlohmann::json& node, const char* name,
                       const nlohmann::json& value) {
    return inputNamed(node, name,
                      nlohmann::json{{"name", name}, {"value", value}});
  };
  auto emitClosureLane = [&](const std::string& owner, const std::string& lane,
                             nlohmann::json input, const char* type) {
    const std::string output = owner + "__closure_" + lane;
    runtimeNodes.push_back({{"name", output}, {"category", "convert"},
                            {"type", type},
                            {"inputs", nlohmann::json::array(
                                {renamedInput(std::move(input), "in")})}});
    closureLanes[owner][lane] = output;
  };
  std::set<std::string> closureVisiting;
  std::function<const ClosureLaneMap&(const std::string&)> lowerClosure;
  lowerClosure = [&](const std::string& name) -> const ClosureLaneMap& {
    auto ready = closureLanes.find(name);
    if (ready != closureLanes.end()) return ready->second;
    ClosureLaneMap& lanes = closureLanes[name];
    const auto sourceIt = sourceNodes.find(name);
    if (sourceIt == sourceNodes.end() || !closureVisiting.insert(name).second)
      return lanes;
    const nlohmann::json& node = sourceIt->second;
    const std::string rawType = JsonString(node, "type");
    const std::string type = NormalizeMtlxType(rawType);
    const std::string cat = NormalizeMtlxCategory(JsonString(node, "category"),
                                                  JsonString(node, "type"));
    auto connectedClosure = [&](const char* inputName) -> std::string {
      const nlohmann::json input = nodeInput(node, inputName, 0.0);
      return JsonString(input, "nodename");
    };
    auto emitLeaf = [&](const char* lane, const char* inputName,
                        const nlohmann::json& fallback, const char* laneType) {
      nlohmann::json input = nodeInput(node, inputName, fallback);
      const auto valueIt = input.find("value");
      const std::string inputType = NormalizeMtlxType(JsonString(input, "type"));
      const bool vector2Scalar = std::strcmp(laneType, "float") == 0 &&
          (inputType == "vector2" ||
           (valueIt != input.end() && valueIt->is_array() &&
            valueIt->size() == 2));
      if (vector2Scalar) {
        const std::string extracted = name + "__closure_" + inputName + "_x";
        runtimeNodes.push_back({
            {"name", extracted}, {"category", "extract"}, {"type", "float"},
            {"inputs", nlohmann::json::array({
                renamedInput(input, "in"),
                nlohmann::json{{"name", "index"}, {"value", 0}}})}});
        input = nlohmann::json{{"name", inputName}, {"nodename", extracted}};
      }
      emitClosureLane(name, lane, std::move(input), laneType);
    };
    const bool closureTyped = isClosureType(type) || isClosureType(rawType) ||
        rawType.find("_bsdf") != std::string::npos ||
        rawType.find("_edf") != std::string::npos ||
        rawType.find("_vdf") != std::string::npos;
    if ((cat == "add" || cat == "mix" || cat == "multiply" || cat == "layer") &&
        closureTyped) {
      std::string aName, bName;
      if (cat == "layer") { aName = connectedClosure("base"); bName = connectedClosure("top"); }
      else if (cat == "mix") { aName = connectedClosure("bg"); bName = connectedClosure("fg"); }
      else { aName = connectedClosure("in1"); bName = connectedClosure("in2"); }
      const ClosureLaneMap& a = lowerClosure(aName);
      const ClosureLaneMap& b = lowerClosure(bName);
      std::set<std::string> keys;
      for (const auto& item : a) keys.insert(item.first);
      for (const auto& item : b) keys.insert(item.first);
      const char* scalarInput = nullptr;
      if (cat == "mix") scalarInput = "mix";
      else if (cat == "multiply") {
        // MaterialX permits the scalar factor on either side of a typed
        // closure multiply. Identify the closure operand before selecting the
        // factor; assuming in1 is the closure silently feeds a closure graph
        // into the scalar multiply when the operands are reversed.
        scalarInput = aName.empty() ? "in1" : "in2";
      }
      nlohmann::json factor = cat == "mix"
          ? nodeInput(node, scalarInput, 0.5)
          : nodeInput(node, scalarInput ? scalarInput : "in2", 1.0);
      std::string inverseFactor;
      if (cat == "mix") {
        const std::string clampedFactor = name + "__closure_mix_factor";
        runtimeNodes.push_back({
            {"name", clampedFactor}, {"category", "clamp"},
            {"type", "float"}, {"inputs", nlohmann::json::array({
                renamedInput(factor, "in"),
                nlohmann::json{{"name", "low"}, {"value", 0.0}},
                nlohmann::json{{"name", "high"}, {"value", 1.0}}})}});
        factor = nlohmann::json{{"nodename", clampedFactor}};
        inverseFactor = name + "__closure_mix_inverse";
        runtimeNodes.push_back({
            {"name", inverseFactor}, {"category", "subtract"},
            {"type", "float"}, {"inputs", nlohmann::json::array({
                nlohmann::json{{"name", "in1"}, {"value", 1.0}},
                renamedInput(factor, "in2")})}});
      }
      auto roughnessWeightLane = [](const std::string& lane) -> const char* {
        if (lane == "base_diffuse_roughness") return "base_weight";
        if (lane == "specular_roughness") return "specular_weight";
        if (lane == "sheen_roughness") return "sheen_weight";
        return nullptr;
      };
      auto colorWeightLane = [](const std::string& lane) -> const char* {
        if (lane == "base_color") return "base_weight";
        if (lane == "specular_color") return "specular_weight";
        if (lane == "transmission_color") return "transmission_weight";
        if (lane == "subsurface_color") return "subsurface_weight";
        if (lane == "sheen_color") return "sheen_weight";
        return nullptr;
      };
      for (const std::string& lane : keys) {
        const auto ai = a.find(lane), bi = b.find(lane);
        const std::string output = name + "__closure_" + lane;
        const char* laneType = lane.find("color") != std::string::npos ||
                               lane.find("radius") != std::string::npos ||
                               lane.find("albedo") != std::string::npos
                                   ? "color3" : "float";
        nlohmann::json inputs = nlohmann::json::array();
        if (cat == "multiply") {
          const bool closureA = !aName.empty();
          const std::string& source = closureA && ai != a.end()
              ? ai->second : bi->second;
          if (roughnessWeightLane(lane) || colorWeightLane(lane)) {
            lanes[lane] = source;
            continue;
          }
          inputs.push_back({{"name", "in1"}, {"nodename", source}});
          inputs.push_back(renamedInput(factor, "in2"));
        } else if ((roughnessWeightLane(lane) || colorWeightLane(lane)) &&
                   ai != a.end() && bi != b.end()) {
          const char* weightLane = roughnessWeightLane(lane);
          if (!weightLane) weightLane = colorWeightLane(lane);
          const auto aw = a.find(weightLane), bw = b.find(weightLane);
          if (aw != a.end() && bw != b.end()) {
            std::string effectiveA = aw->second;
            std::string effectiveB = bw->second;
            if (cat == "mix") {
              effectiveA = output + "__mix_weight_a";
              effectiveB = output + "__mix_weight_b";
              runtimeNodes.push_back({
                  {"name", effectiveA}, {"category", "multiply"},
                  {"type", "float"}, {"inputs", nlohmann::json::array({
                      nlohmann::json{{"name", "in1"}, {"nodename", aw->second}},
                      nlohmann::json{{"name", "in2"}, {"nodename", inverseFactor}}})}});
              runtimeNodes.push_back({
                  {"name", effectiveB}, {"category", "multiply"},
                  {"type", "float"}, {"inputs", nlohmann::json::array({
                      nlohmann::json{{"name", "in1"}, {"nodename", bw->second}},
                      renamedInput(factor, "in2")})}});
            }
            const std::string weightedA = output + "__weighted_a";
            const std::string weightedB = output + "__weighted_b";
            const std::string numerator = output + "__weighted_sum";
            const std::string denominator = output + "__weight_sum";
            runtimeNodes.push_back({
                {"name", weightedA}, {"category", "multiply"},
                {"type", laneType}, {"inputs", nlohmann::json::array({
                    nlohmann::json{{"name", "in1"}, {"nodename", ai->second}},
                    nlohmann::json{{"name", "in2"}, {"nodename", effectiveA}}})}});
            runtimeNodes.push_back({
                {"name", weightedB}, {"category", "multiply"},
                {"type", laneType}, {"inputs", nlohmann::json::array({
                    nlohmann::json{{"name", "in1"}, {"nodename", bi->second}},
                    nlohmann::json{{"name", "in2"}, {"nodename", effectiveB}}})}});
            runtimeNodes.push_back({
                {"name", numerator}, {"category", "add"},
                {"type", laneType}, {"inputs", nlohmann::json::array({
                    nlohmann::json{{"name", "in1"}, {"nodename", weightedA}},
                    nlohmann::json{{"name", "in2"}, {"nodename", weightedB}}})}});
            runtimeNodes.push_back({
                {"name", denominator}, {"category", "add"},
                {"type", "float"}, {"inputs", nlohmann::json::array({
                    nlohmann::json{{"name", "in1"}, {"nodename", effectiveA}},
                    nlohmann::json{{"name", "in2"}, {"nodename", effectiveB}}})}});
            const std::string safeDenominator = output + "__safe_weight_sum";
            runtimeNodes.push_back({
                {"name", safeDenominator}, {"category", "ifgreater"},
                {"type", "float"}, {"inputs", nlohmann::json::array({
                    nlohmann::json{{"name", "value1"}, {"nodename", denominator}},
                    nlohmann::json{{"name", "value2"}, {"value", 1.0e-8}},
                    nlohmann::json{{"name", "in1"}, {"nodename", denominator}},
                    nlohmann::json{{"name", "in2"}, {"value", 1.0}}})}});
            runtimeNodes.push_back({
                {"name", output}, {"category", "divide"},
                {"type", laneType}, {"inputs", nlohmann::json::array({
                    nlohmann::json{{"name", "in1"}, {"nodename", numerator}},
                    nlohmann::json{{"name", "in2"}, {"nodename", safeDenominator}}})}});
            lanes[lane] = output;
            continue;
          }
          inputs.push_back({{"name", "in1"}, {"nodename", ai->second}});
          inputs.push_back({{"name", "in2"}, {"nodename", bi->second}});
        } else {
          inputs.push_back(ai != a.end()
              ? nlohmann::json{{"name", "in1"}, {"nodename", ai->second}}
              : nlohmann::json{{"name", "in1"}, {"value", 0.0}});
          inputs.push_back(bi != b.end()
              ? nlohmann::json{{"name", "in2"}, {"nodename", bi->second}}
              : nlohmann::json{{"name", "in2"}, {"value", 0.0}});
          if (cat == "mix") inputs.push_back(renamedInput(factor, "mix"));
        }
        runtimeNodes.push_back({{"name", output},
                                {"category", cat == "layer" ? "add" : cat},
                                {"type", laneType}, {"inputs", std::move(inputs)}});
        lanes[lane] = output;
      }
    } else if (cat == "standard_surface" || cat == "open_pbr_surface") {
      // Imported graphs may expose a complete surface shader directly as a
      // Shader-to-Shader output.  Treat the schema node as a closure wrapper
      // and preserve its authored lanes instead of leaving it as an unknown
      // runtime operation.  Standard Surface names are normalized to the
      // bounded OpenPBR ABI here; OpenPBR names pass through unchanged.
      const bool standard = cat == "standard_surface";
      emitLeaf("base_weight", standard ? "base" : "base_weight", 1.0,
               "float");
      emitLeaf("base_color", "base_color",
               nlohmann::json::array({0.18, 0.18, 0.18}), "color3");
      emitLeaf("base_diffuse_roughness",
               standard ? "diffuse_roughness" : "base_diffuse_roughness",
               0.0, "float");
      emitLeaf("base_metalness", standard ? "metalness" : "base_metalness",
               0.0, "float");
      emitLeaf("specular_weight", standard ? "specular" : "specular_weight",
               1.0, "float");
      emitLeaf("specular_color", "specular_color",
               nlohmann::json::array({1, 1, 1}), "color3");
      const nlohmann::json primaryRoughness = inputNamed(
          node, "specular_roughness", nlohmann::json());
      const char* roughnessName =
          !primaryRoughness.is_null() ? "specular_roughness" :
          (standard ? "roughness" : "base_roughness");
      emitLeaf("specular_roughness", roughnessName, standard ? 0.2 : 0.3,
               "float");
      const nlohmann::json primaryIor = inputNamed(
          node, standard ? "specular_IOR" : "specular_ior",
          nlohmann::json());
      if (!primaryIor.is_null()) {
        emitLeaf("specular_ior", standard ? "specular_IOR" : "specular_ior",
                 1.5, "float");
      } else {
        emitLeaf("specular_ior", "specular_ior", 1.5, "float");
      }
      emitLeaf("specular_anisotropy", "specular_anisotropy", 0.0, "float");
      emitLeaf("specular_rotation", "specular_rotation", 0.0, "float");
      emitLeaf("specular_roughness_anisotropy",
               "specular_roughness_anisotropy", 0.0, "float");
      emitLeaf("transmission_weight",
               standard ? "transmission" : "transmission_weight", 0.0,
               "float");
      emitLeaf("transmission_color", "transmission_color",
               nlohmann::json::array({1, 1, 1}), "color3");
      emitLeaf("transmission_depth", "transmission_depth", 0.0, "float");
      emitLeaf("transmission_scatter", "transmission_scatter",
               nlohmann::json::array({0, 0, 0}), "color3");
      emitLeaf("transmission_scatter_anisotropy",
               "transmission_scatter_anisotropy", 0.0, "float");
      emitLeaf("transmission_dispersion", "transmission_dispersion", 0.0,
               "float");
      emitLeaf("transmission_dispersion_abbe_number",
               "transmission_dispersion_abbe_number", 0.0, "float");
      emitLeaf("transmission_dispersion_scale",
               "transmission_dispersion_scale", 1.0, "float");
      emitLeaf("coat_weight", standard ? "coat" : "coat_weight", 0.0,
               "float");
      emitLeaf("coat_color", "coat_color",
               nlohmann::json::array({1, 1, 1}), "color3");
      emitLeaf("coat_roughness", "coat_roughness", standard ? 0.1 : 0.0,
               "float");
      emitLeaf("coat_ior", standard ? "coat_IOR" : "coat_ior",
               standard ? 1.5 : 1.6,
               "float");
      emitLeaf("coat_anisotropy", "coat_anisotropy", 0.0, "float");
      emitLeaf("coat_rotation", "coat_rotation", 0.0, "float");
      emitLeaf("coat_roughness_anisotropy", "coat_roughness_anisotropy",
               0.0, "float");
      emitLeaf("coat_affect_color", "coat_affect_color",
               nlohmann::json::array({1, 1, 1}), "color3");
      emitLeaf("coat_affect_roughness", "coat_affect_roughness", 0.0,
               "float");
      // OpenPBR's nodedef default is 1.0 (open_pbr_surface.mtlx); Standard
      // Surface has no darkening control.
      emitLeaf("coat_darkening", "coat_darkening", standard ? 0.0 : 1.0, "float");
      emitLeaf("subsurface_weight", standard ? "subsurface" : "subsurface_weight",
               0.0, "float");
      emitLeaf("subsurface_color", "subsurface_color",
               nlohmann::json::array({0.18, 0.18, 0.18}), "color3");
      emitLeaf("subsurface_radius", "subsurface_radius",
               nlohmann::json::array({1, 1, 1}), "color3");
      emitLeaf("subsurface_scale", "subsurface_scale", 1.0, "float");
      emitLeaf("subsurface_anisotropy", "subsurface_anisotropy", 0.0,
               "float");
      const char* sheenWeightName = standard ? "sheen" :
          (inputNamed(node, "fuzz_weight", nlohmann::json()).is_null()
               ? "sheen_weight" : "fuzz_weight");
      const char* sheenColorName = standard ? "sheen_color" :
          (inputNamed(node, "fuzz_color", nlohmann::json()).is_null()
               ? "sheen_color" : "fuzz_color");
      const char* sheenRoughnessName = standard ? "sheen_roughness" :
          (inputNamed(node, "fuzz_roughness", nlohmann::json()).is_null()
               ? "sheen_roughness" : "fuzz_roughness");
      emitLeaf("sheen_weight", sheenWeightName, 0.0, "float");
      emitLeaf("sheen_color", sheenColorName,
               nlohmann::json::array({1, 1, 1}), "color3");
      emitLeaf("sheen_roughness", sheenRoughnessName, 0.3, "float");
      emitLeaf("emission_luminance",
               standard ? "emission" : "emission_luminance", 0.0, "float");
      emitLeaf("emission_color", "emission_color",
               nlohmann::json::array({1, 1, 1}), "color3");
      if (standard) {
        const std::string thickness = name + "__closure_thin_film_thickness";
        const std::string weight = name + "__closure_thin_film_weight";
        runtimeNodes.push_back({
            {"name", weight}, {"category", "ifgreater"}, {"type", "float"},
            {"inputs", nlohmann::json::array({
                nlohmann::json{{"name", "value1"}, {"nodename", thickness}},
                nlohmann::json{{"name", "value2"}, {"value", 0.0}},
                nlohmann::json{{"name", "in1"}, {"value", 1.0}},
                nlohmann::json{{"name", "in2"}, {"value", 0.0}}})}});
        lanes["thin_film_weight"] = weight;
      } else {
        emitLeaf("thin_film_weight", "thin_film_weight", 0.0, "float");
      }
      const char* thinFilmThicknessName = "thin_film_thickness";
      const char* thinFilmIorName = "thin_film_ior";
      if (standard) {
        // MaterialX standard_surface documents commonly use thinfilm_*;
        // evaluator-generated graphs use the schema's thin_film_* spelling.
        // Accept both, preferring the canonical schema spelling when both
        // are authored.
        thinFilmThicknessName =
            inputNamed(node, "thin_film_thickness", nlohmann::json()).is_null()
                ? "thinfilm_thickness" : "thin_film_thickness";
        thinFilmIorName =
            inputNamed(node, "thin_film_IOR", nlohmann::json()).is_null()
                ? "thinfilm_IOR" : "thin_film_IOR";
      }
      emitLeaf("thin_film_thickness", thinFilmThicknessName, standard ? 0.0 : 0.5, "float");
      if (!standard) {
        const std::string thicknessNm = name + "__closure_thin_film_thickness_nm";
        runtimeNodes.push_back({
            {"name", thicknessNm}, {"category", "multiply"}, {"type", "float"},
            {"inputs", nlohmann::json::array({
                nlohmann::json{{"name", "in1"}, {"nodename", lanes["thin_film_thickness"]}},
                nlohmann::json{{"name", "in2"}, {"value", 1000.0}}})}});
        lanes["thin_film_thickness"] = thicknessNm;
      }
      emitLeaf("thin_film_ior", thinFilmIorName, standard ? 1.5 : 1.4,
               "float");
      emitLeaf("geometry_opacity", standard ? "opacity" : "geometry_opacity",
               1.0, "float");
      emitLeaf("geometry_normal", "normal",
               nlohmann::json::array({0, 0, 1}), "color3");
    } else if (cat == "volume" || cat == "volumeshader") {
      // Volume shaders are Shader-to-Shader wrappers around VDF/EDF
      // terminals. Preserve both closure lane sets when a graph exposes the
      // volume node directly instead of going through the XML volume bake.
      const ClosureLaneMap& vdf = lowerClosure(connectedClosure("vdf"));
      const ClosureLaneMap& edf = lowerClosure(connectedClosure("edf"));
      for (const auto& lane : vdf) lanes[lane.first] = lane.second;
      for (const auto& lane : edf) lanes[lane.first] = lane.second;
    } else if (cat == "volumematerial") {
      // A volumematerial adds a material-level wrapper around the actual
      // volumeshader. Preserve that terminal when the JSON graph exposes the
      // material node directly.
      const ClosureLaneMap& volume = lowerClosure(connectedClosure("volumeshader"));
      for (const auto& lane : volume) lanes[lane.first] = lane.second;
    } else if (cat == "surfacematerial") {
      // A surfacematerial is the surface analogue of volumematerial.  JSON
      // graph exports may retain this material-level node in the direct
      // Shader-to-Shader output, so forward its nested surface wrapper rather
      // than treating the material node as an empty closure.
      const ClosureLaneMap& surface =
          lowerClosure(connectedClosure("surfaceshader"));
      for (const auto& lane : surface) lanes[lane.first] = lane.second;
    } else if (cat == "surface") {
      // A surface shader is a closure wrapper: forward both terminal
      // connections so Shader-to-Shader graphs retain their BSDF and EDF
      // lanes instead of silently becoming an empty material.
      const ClosureLaneMap& bsdf = lowerClosure(connectedClosure("bsdf"));
      const ClosureLaneMap& edf = lowerClosure(connectedClosure("edf"));
      for (const auto& lane : bsdf) lanes[lane.first] = lane.second;
      for (const auto& lane : edf) lanes[lane.first] = lane.second;
      emitLeaf("geometry_opacity", "opacity", 1.0, "float");
    } else if (cat == "surface_unlit") {
      // surface_unlit is a terminal shader, not a closure node.  Its direct
      // schema inputs still need to become bounded OpenPBR lanes when a JSON
      // nodegraph exposes the shader itself as an output.
      emitLeaf("emission_luminance", "emission", 0.0, "float");
      emitLeaf("emission_color", "emission_color",
               nlohmann::json::array({1, 1, 1}), "color3");
      emitLeaf("transmission_weight", "transmission", 0.0, "float");
      emitLeaf("transmission_color", "transmission_color",
               nlohmann::json::array({1, 1, 1}), "color3");
      emitLeaf("geometry_opacity", "opacity", 1.0, "float");
      emitLeaf("geometry_normal", "normal",
               nlohmann::json::array({0, 0, 1}), "color3");
    } else if (cat == "light") {
      // A MaterialX light is a wrapper around an EDF. Preserve the closure
      // lanes and apply the light's color intensity plus EV exposure in the
      // same bounded arithmetic used by the direct EDF path.
      const ClosureLaneMap& edf = lowerClosure(connectedClosure("edf"));
      for (const auto& item : edf) lanes[item.first] = item.second;
      const std::string gain = name + "__light_gain";
      const std::string exposure = name + "__light_exposure";
      runtimeNodes.push_back({{"name", exposure}, {"category", "power"},
                              {"type", "float"}, {"inputs", nlohmann::json::array({
                                  nlohmann::json{{"name", "in1"}, {"value", 2.0}},
                                  renamedInput(nodeInput(node, "exposure", 0.0), "in2")})}});
      runtimeNodes.push_back({{"name", gain}, {"category", "multiply"},
                              {"type", "color3"}, {"inputs", nlohmann::json::array({
                                  renamedInput(nodeInput(node, "intensity", nlohmann::json::array({1, 1, 1})), "in1"),
                                  nlohmann::json{{"name", "in2"}, {"nodename", exposure}}})}});
      auto multiplyLane = [&](const char* lane, const char* laneType,
                              const std::string& factor) {
        const auto source = lanes.find(lane);
        if (source == lanes.end()) return;
        const std::string output = name + "__light_" + lane;
        runtimeNodes.push_back({{"name", output}, {"category", "multiply"},
                                {"type", laneType}, {"inputs", nlohmann::json::array({
                                    nlohmann::json{{"name", "in1"}, {"nodename", source->second}},
                                    nlohmann::json{{"name", "in2"}, {"nodename", factor}}})}});
        lanes[lane] = output;
      };
      multiplyLane("emission_color", "color3", gain);
      multiplyLane("volume_emission_color", "color3", gain);
      multiplyLane("emission_luminance", "float", exposure);
      multiplyLane("volume_emission_scale", "float", exposure);
    } else if (cat == "diffuse_bsdf" ||
               cat == "oren_nayar_diffuse_bsdf" ||
               cat == "burley_diffuse_bsdf") {
      emitLeaf("base_weight", "weight", 1.0, "float");
      emitLeaf("base_color", "color", nlohmann::json::array({0.18,0.18,0.18}), "color3");
      emitLeaf("base_diffuse_roughness", "roughness", 0.0, "float");
    } else if (cat == "translucent_bsdf") {
      emitLeaf("transmission_weight", "weight", 1.0, "float");
      emitLeaf("transmission_color", "color", nlohmann::json::array({1,1,1}), "color3");
    } else if (cat == "dielectric_bsdf") {
      const std::string mode = JsonString(nodeInput(node, "scatter_mode", "R"), "value", "R");
      if (ScatterModeHas(mode, 'R')) {
        emitLeaf("specular_weight", "weight", 1.0, "float");
        emitLeaf("specular_color", "tint", nlohmann::json::array({1,1,1}), "color3");
      }
      if (ScatterModeHas(mode, 'T')) {
        emitLeaf("transmission_weight", "weight", 1.0, "float");
        emitLeaf("transmission_color", "tint", nlohmann::json::array({1,1,1}), "color3");
      }
      emitLeaf("specular_ior", "ior", 1.5, "float");
      emitLeaf("specular_roughness", "roughness", 0.05, "float");
      const char* thinFilmThicknessName =
          inputNamed(node, "thin_film_thickness", nlohmann::json()).is_null()
              ? "thinfilm_thickness" : "thin_film_thickness";
      const char* thinFilmIorName =
          inputNamed(node, "thin_film_ior", nlohmann::json()).is_null()
              ? "thinfilm_ior" : "thin_film_ior";
      emitLeaf("thin_film_thickness", thinFilmThicknessName, 0.0, "float");
      emitLeaf("thin_film_ior", thinFilmIorName, 1.5, "float");
    } else if (cat == "conductor_bsdf") {
      emitLeaf("base_weight", "weight", 1.0, "float");
      const nlohmann::json eta = nodeInput(
          node, "ior", nlohmann::json::array({0.183, 0.421, 1.373}));
      const nlohmann::json k = nodeInput(
          node, "extinction", nlohmann::json::array({3.424, 2.346, 1.770}));
      auto closureBinary = [&](const std::string& suffix,
                               const char* category,
                               nlohmann::json in1, nlohmann::json in2) {
        const std::string result = name + "__closure_conductor_" + suffix;
        runtimeNodes.push_back({
            {"name", result}, {"category", category}, {"type", "color3"},
            {"inputs", nlohmann::json::array({
                renamedInput(std::move(in1), "in1"),
                renamedInput(std::move(in2), "in2")})}});
        return result;
      };
      const std::string etaMinus = closureBinary(
          "eta_minus", "subtract", eta, nlohmann::json{{"value", 1.0}});
      const std::string etaPlus = closureBinary(
          "eta_plus", "add", eta, nlohmann::json{{"value", 1.0}});
      const std::string etaMinus2 = closureBinary(
          "eta_minus2", "multiply", nlohmann::json{{"nodename", etaMinus}},
          nlohmann::json{{"nodename", etaMinus}});
      const std::string etaPlus2 = closureBinary(
          "eta_plus2", "multiply", nlohmann::json{{"nodename", etaPlus}},
          nlohmann::json{{"nodename", etaPlus}});
      const std::string k2 = closureBinary(
          "k2", "multiply", k, k);
      const std::string numerator = closureBinary(
          "numerator", "add", nlohmann::json{{"nodename", etaMinus2}},
          nlohmann::json{{"nodename", k2}});
      const std::string denominator = closureBinary(
          "denominator", "add", nlohmann::json{{"nodename", etaPlus2}},
          nlohmann::json{{"nodename", k2}});
      const std::string safeDenominator = closureBinary(
          "safe_denominator", "max", nlohmann::json{{"nodename", denominator}},
          nlohmann::json{{"value", 1.0e-8}});
      const std::string f0 = closureBinary(
          "f0", "divide", nlohmann::json{{"nodename", numerator}},
          nlohmann::json{{"nodename", safeDenominator}});
      emitClosureLane(name, "base_color",
                      nlohmann::json{{"nodename", f0}}, "color3");
      emitClosureLane(name, "base_metalness", nlohmann::json{{"value",1.0}}, "float");
      emitLeaf("specular_roughness", "roughness", 0.05, "float");
    } else if (cat == "generalized_schlick_bsdf") {
      const std::string mode = JsonString(
          nodeInput(node, "scatter_mode", "R"), "value", "R");
      if (ScatterModeHas(mode, 'R')) {
        emitLeaf("specular_weight", "weight", 1.0, "float");
        const nlohmann::json color90 = inputNamed(
            node, "color90", nlohmann::json());
        if (color90.is_null()) {
          emitLeaf("specular_color", "color0",
                   nlohmann::json::array({1,1,1}), "color3");
        } else {
          const std::string normal = name + "__schlick_normal";
          const std::string view = name + "__schlick_view";
          const std::string cosine = name + "__schlick_cosine";
          const std::string oneMinus = name + "__schlick_one_minus";
          const std::string factor = name + "__schlick_factor";
          const std::string tint = name + "__schlick_tint";
          runtimeNodes.push_back({{"name", normal}, {"category", "normal"},
                                  {"type", "vector3"},
                                  {"inputs", nlohmann::json::array()}});
          runtimeNodes.push_back({{"name", view},
                                  {"category", "viewdirection"},
                                  {"type", "vector3"},
                                  {"inputs", nlohmann::json::array()}});
          runtimeNodes.push_back({
              {"name", cosine}, {"category", "dotproduct"}, {"type", "float"},
              {"inputs", nlohmann::json::array({
                  nlohmann::json{{"name", "in1"}, {"nodename", normal}},
                  nlohmann::json{{"name", "in2"}, {"nodename", view}}})}});
          runtimeNodes.push_back({
              {"name", oneMinus}, {"category", "subtract"}, {"type", "float"},
              {"inputs", nlohmann::json::array({
                  nlohmann::json{{"name", "in1"}, {"value", 1.0}},
                  nlohmann::json{{"name", "in2"}, {"nodename", cosine}}})}});
          runtimeNodes.push_back({
              {"name", factor}, {"category", "power"}, {"type", "float"},
              {"inputs", nlohmann::json::array({
                  nlohmann::json{{"name", "in1"}, {"nodename", oneMinus}},
                  renamedInput(nodeInput(node, "exponent", 5.0), "in2")})}});
          runtimeNodes.push_back({
              {"name", tint}, {"category", "mix"}, {"type", "color3"},
              {"inputs", nlohmann::json::array({
                  renamedInput(nodeInput(node, "color0",
                                         nlohmann::json::array({1,1,1})), "in1"),
                  renamedInput(color90, "in2"),
                  nlohmann::json{{"name", "mix"}, {"nodename", factor}}})}});
          emitClosureLane(name, "specular_color",
                          nlohmann::json{{"nodename", tint}}, "color3");
        }
      }
      if (ScatterModeHas(mode, 'T')) {
        emitLeaf("transmission_weight", "weight", 1.0, "float");
        emitClosureLane(name, "transmission_color",
                        nlohmann::json{{"value", nlohmann::json::array({1,1,1})}},
                        "color3");
      }
      emitLeaf("specular_roughness", "roughness", 0.05, "float");
    } else if (cat == "subsurface_bsdf") {
      emitLeaf("subsurface_weight", "weight", 1.0, "float");
      emitLeaf("subsurface_color", "color", nlohmann::json::array({0.18,0.18,0.18}), "color3");
      emitLeaf("subsurface_radius", "radius", nlohmann::json::array({1,1,1}), "color3");
      emitLeaf("subsurface_scale", "scale", 1.0, "float");
      emitLeaf("subsurface_anisotropy", "anisotropy", 0.0, "float");
    } else if (cat == "sheen_bsdf") {
      emitLeaf("sheen_weight", "weight", 1.0, "float");
      emitLeaf("sheen_color", "color", nlohmann::json::array({1,1,1}), "color3");
      emitLeaf("sheen_roughness", "roughness", 0.3, "float");
    } else if (cat == "chiang_hair_bsdf") {
      emitLeaf("sheen_weight", "weight", 0.5, "float");
      emitLeaf("sheen_color", "tint_R", nlohmann::json::array({1,1,1}), "color3");
      emitLeaf("transmission_weight", "weight", 0.5, "float");
      emitLeaf("transmission_color", "tint_TT", nlohmann::json::array({1,1,1}), "color3");
      emitLeaf("specular_ior", "ior", 1.55, "float");
      emitLeaf("sheen_roughness", "roughness_R", 0.1, "float");
    } else if (cat == "generalized_schlick_edf") {
      const std::string baseName = connectedClosure("base");
      const ClosureLaneMap& base = lowerClosure(baseName);
      for (const auto& lane : base) {
        if (lane.first != "emission_color") lanes[lane.first] = lane.second;
      }
      const auto baseColor = base.find("emission_color");
      if (baseColor != base.end()) {
        const std::string normal = name + "__edf_normal";
        const std::string view = name + "__edf_view";
        const std::string cosine = name + "__edf_cosine";
        const std::string oneMinus = name + "__edf_one_minus";
        const std::string factor = name + "__edf_factor";
        const std::string tint = name + "__edf_tint";
        const std::string result = name + "__edf_result";
        runtimeNodes.push_back({{"name", normal}, {"category", "normal"},
                                {"type", "vector3"}, {"inputs", nlohmann::json::array()}});
        runtimeNodes.push_back({{"name", view}, {"category", "viewdirection"},
                                {"type", "vector3"}, {"inputs", nlohmann::json::array()}});
        runtimeNodes.push_back({{"name", cosine}, {"category", "dotproduct"},
                                {"type", "float"}, {"inputs", nlohmann::json::array({
                                    nlohmann::json{{"name", "in1"}, {"nodename", normal}},
                                    nlohmann::json{{"name", "in2"}, {"nodename", view}}})}});
        runtimeNodes.push_back({{"name", oneMinus}, {"category", "subtract"},
                                {"type", "float"}, {"inputs", nlohmann::json::array({
                                    nlohmann::json{{"name", "in1"}, {"value", 1.0}},
                                    nlohmann::json{{"name", "in2"}, {"nodename", cosine}}})}});
        runtimeNodes.push_back({{"name", factor}, {"category", "power"},
                                {"type", "float"}, {"inputs", nlohmann::json::array({
                                    nlohmann::json{{"name", "in1"}, {"nodename", oneMinus}},
                                    renamedInput(nodeInput(node, "exponent", 5.0), "in2")})}});
        runtimeNodes.push_back({{"name", tint}, {"category", "mix"},
                                {"type", "color3"}, {"inputs", nlohmann::json::array({
                                    renamedInput(nodeInput(node, "color0", nlohmann::json::array({1,1,1})), "in1"),
                                    renamedInput(nodeInput(node, "color90", nlohmann::json::array({1,1,1})), "in2"),
                                    nlohmann::json{{"name", "mix"}, {"nodename", factor}}})}});
        runtimeNodes.push_back({{"name", result}, {"category", "multiply"},
                                {"type", "color3"}, {"inputs", nlohmann::json::array({
                                    nlohmann::json{{"name", "in1"}, {"nodename", baseColor->second}},
                                    nlohmann::json{{"name", "in2"}, {"nodename", tint}}})}});
        emitClosureLane(name, "emission_color", nlohmann::json{{"nodename", result}}, "color3");
      }
    } else if (cat == "conical_edf") {
      // MaterialX's conical EDF uses full cone angles, converted to half-angle
      // cosine boundaries. Keep its hard-cutoff and smoothstep behavior in the
      // bounded graph instead of collapsing the closure to uniform emission.
      const std::string normal = name + "__conical_normal";
      const std::string view = name + "__conical_view";
      const std::string cosineRaw = name + "__conical_cosine_raw";
      const std::string cosine = name + "__conical_cosine";
      const std::string innerRadians = name + "__conical_inner_radians";
      const std::string outerRadians = name + "__conical_outer_radians";
      const std::string innerCosine = name + "__conical_inner_cosine";
      const std::string outerCosine = name + "__conical_outer_cosine";
      const std::string hardFalloff = name + "__conical_hard_falloff";
      const std::string smoothFalloff = name + "__conical_smooth_falloff";
      const std::string falloff = name + "__conical_falloff";
      const std::string color = name + "__conical_color";
      const std::string result = name + "__conical_result";
      const auto authoredNormal = nodeInput(node, "normal", nlohmann::json::object());
      const bool hasAuthoredNormal =
          authoredNormal.is_object() &&
          (authoredNormal.find("value") != authoredNormal.end() ||
           authoredNormal.find("nodename") != authoredNormal.end() ||
           authoredNormal.find("nodegraph") != authoredNormal.end());
      if (hasAuthoredNormal) {
        runtimeNodes.push_back({
            {"name", normal}, {"category", "convert"}, {"type", "vector3"},
            {"inputs", nlohmann::json::array({
                renamedInput(authoredNormal, "in")})}});
      } else {
        // MaterialX defaults the conical direction to the world-space normal.
        runtimeNodes.push_back({{"name", normal}, {"category", "normal"},
                                {"type", "vector3"},
                                {"inputs", nlohmann::json::array()}});
      }
      runtimeNodes.push_back({{"name", view}, {"category", "viewdirection"},
                              {"type", "vector3"},
                              {"inputs", nlohmann::json::array()}});
      runtimeNodes.push_back({{"name", cosineRaw}, {"category", "dotproduct"},
                              {"type", "float"}, {"inputs", nlohmann::json::array({
                                  nlohmann::json{{"name", "in1"}, {"nodename", normal}},
                                  nlohmann::json{{"name", "in2"}, {"nodename", view}}})}});
      runtimeNodes.push_back({{"name", cosine}, {"category", "clamp"},
                              {"type", "float"}, {"inputs", nlohmann::json::array({
                                  nlohmann::json{{"name", "in"}, {"nodename", cosineRaw}},
                                  nlohmann::json{{"name", "low"}, {"value", 0.0}},
                                  nlohmann::json{{"name", "high"}, {"value", 1.0}}})}});
      const nlohmann::json inner = nodeInput(node, "inner_angle", 60.0);
      const nlohmann::json outer = nodeInput(node, "outer_angle", 0.0);
      const nlohmann::json degreesToRadians = nlohmann::json{{"name", "in2"},
                                                               {"value", 0.008726646259971648}};
      runtimeNodes.push_back({{"name", innerRadians}, {"category", "multiply"},
                              {"type", "float"}, {"inputs", nlohmann::json::array({
                                  renamedInput(inner, "in1"), degreesToRadians})}});
      runtimeNodes.push_back({{"name", outerRadians}, {"category", "multiply"},
                              {"type", "float"}, {"inputs", nlohmann::json::array({
                                  renamedInput(outer, "in1"), degreesToRadians})}});
      runtimeNodes.push_back({{"name", innerCosine}, {"category", "cos"},
                              {"type", "float"}, {"inputs", nlohmann::json::array({
                                  nlohmann::json{{"name", "in"}, {"nodename", innerRadians}}})}});
      runtimeNodes.push_back({{"name", outerCosine}, {"category", "cos"},
                              {"type", "float"}, {"inputs", nlohmann::json::array({
                                  nlohmann::json{{"name", "in"}, {"nodename", outerRadians}}})}});
      runtimeNodes.push_back({{"name", hardFalloff}, {"category", "ifgreatereq"},
                              {"type", "float"}, {"inputs", nlohmann::json::array({
                                  nlohmann::json{{"name", "value1"}, {"nodename", cosine}},
                                  nlohmann::json{{"name", "value2"}, {"nodename", innerCosine}},
                                  nlohmann::json{{"name", "in1"}, {"value", 1.0}},
                                  nlohmann::json{{"name", "in2"}, {"value", 0.0}}})}});
      runtimeNodes.push_back({{"name", smoothFalloff}, {"category", "smoothstep"},
                              {"type", "float"}, {"inputs", nlohmann::json::array({
                                  nlohmann::json{{"name", "in"}, {"nodename", cosine}},
                                  nlohmann::json{{"name", "low"}, {"nodename", outerCosine}},
                                  nlohmann::json{{"name", "high"}, {"nodename", innerCosine}}})}});
      runtimeNodes.push_back({{"name", falloff}, {"category", "ifgreater"},
                              {"type", "float"}, {"inputs", nlohmann::json::array({
                                  renamedInput(outer, "value1"),
                                  renamedInput(inner, "value2"),
                                  nlohmann::json{{"name", "in1"}, {"nodename", smoothFalloff}},
                                  nlohmann::json{{"name", "in2"}, {"nodename", hardFalloff}}})}});
      runtimeNodes.push_back({{"name", color}, {"category", "constant"},
                              {"type", "color3"}, {"inputs", nlohmann::json::array({
                                  renamedInput(nodeInput(node, "color", nlohmann::json::array({1, 1, 1})), "value")})}});
      runtimeNodes.push_back({{"name", result}, {"category", "multiply"},
                              {"type", "color3"}, {"inputs", nlohmann::json::array({
                                  nlohmann::json{{"name", "in1"}, {"nodename", color}},
                                  nlohmann::json{{"name", "in2"}, {"nodename", falloff}}})}});
      emitClosureLane(name, "emission_color", nlohmann::json{{"nodename", result}}, "color3");
      emitClosureLane(name, "emission_luminance", nlohmann::json{{"value", 1.0}}, "float");
      emitClosureLane(name, "volume_emission_color", nlohmann::json{{"nodename", result}}, "color3");
      emitClosureLane(name, "volume_emission_scale", nlohmann::json{{"value", 1.0}}, "float");
    } else if (cat == "uniform_edf" || cat == "measured_edf") {
      emitLeaf("emission_color", "color", nlohmann::json::array({1,1,1}), "color3");
      emitClosureLane(name, "emission_luminance", nlohmann::json{{"value",1.0}}, "float");
      emitClosureLane(name, "volume_emission_color", nodeInput(node, "color", nlohmann::json::array({1,1,1})), "color3");
      emitClosureLane(name, "volume_emission_scale", nlohmann::json{{"value",1.0}}, "float");
    } else if (cat == "absorption_vdf" || cat == "anisotropic_vdf" ||
               cat == "subsurface_vdf") {
      const nlohmann::json absorption = nodeInput(node, "absorption", nlohmann::json::array({0,0,0}));
      const nlohmann::json scattering = nodeInput(node, "scattering", nlohmann::json::array({0,0,0}));
      const std::string extinction = name + "__closure_extinction";
      runtimeNodes.push_back({{"name",extinction},{"category","add"},{"type","color3"},
                              {"inputs",nlohmann::json::array({renamedInput(absorption,"in1"),renamedInput(scattering,"in2")})}});
      const std::string density = name + "__closure_volume_density";
      runtimeNodes.push_back({{"name",density},{"category","maxcomponent"},{"type","float"},
                              {"inputs",nlohmann::json::array({nlohmann::json{{"name","in"},{"nodename",extinction}}})}});
      lanes["volume_density"] = density;
      const std::string albedo = name + "__closure_volume_albedo";
      const std::string safeExtinction =
          name + "__closure_safe_extinction";
      runtimeNodes.push_back({{"name", safeExtinction}, {"category", "max"},
                              {"type", "color3"}, {"inputs", nlohmann::json::array({
                                  nlohmann::json{{"name", "in1"}, {"nodename", extinction}},
                                  nlohmann::json{{"name", "in2"}, {"value", 1.0e-8}}})}});
      runtimeNodes.push_back({{"name",albedo},{"category","divide"},{"type","color3"},
                              {"inputs",nlohmann::json::array({renamedInput(scattering,"in1"),nlohmann::json{{"name","in2"},{"nodename",safeExtinction}}})}});
      lanes["volume_albedo"] = albedo;
      emitClosureLane(name, "transmission_scatter_anisotropy",
                      nodeInput(node, "anisotropy", 0.0), "float");
    }
    // MaterialX closure nodes may carry a normal input themselves (for
    // example a diffuse or dielectric closure fed by a normalmap).  The
    // evaluator applies that input while traversing the closure; preserve it
    // in the fixed runtime geometry-normal lane as well.  Schema wrappers
    // already emit their terminal normal explicitly above.
    const bool schemaWrapper =
        cat == "standard_surface" || cat == "open_pbr_surface" ||
        cat == "surface_unlit";
    if (closureTyped && !schemaWrapper) {
      const nlohmann::json normal =
          inputNamed(node, "normal", nlohmann::json());
      if (normal.is_object() &&
          (normal.find("value") != normal.end() ||
           normal.find("nodename") != normal.end() ||
           normal.find("nodegraph") != normal.end())) {
        emitLeaf("geometry_normal", "normal",
                 nlohmann::json::array({0, 0, 1}), "color3");
      }
    }
    closureVisiting.erase(name);
    return lanes;
  };
  std::map<std::string, std::string> sourceOutputs;
  const auto sourceOutputsIt = ng.find("outputs");
  if (sourceOutputsIt != ng.end() && sourceOutputsIt->is_array()) {
    for (const nlohmann::json& output : *sourceOutputsIt) {
      const std::string outputName = JsonString(output, "name");
      const std::string nodeName = JsonString(output, "nodename");
      if (!outputName.empty() && !nodeName.empty())
        sourceOutputs[outputName] = nodeName;
    }
  }
  const auto sourceConnectionsIt = j.find("connections");
  if (sourceConnectionsIt != j.end() && sourceConnectionsIt->is_array()) {
    for (const nlohmann::json& connection : *sourceConnectionsIt) {
      const std::string terminalInput = JsonString(connection, "input");
      const auto output = sourceOutputs.find(JsonString(connection, "output"));
      if (output == sourceOutputs.end()) continue;
      const auto sourceNode = sourceNodes.find(output->second);
      if (terminalInput == "bsdf" || terminalInput == "edf" ||
          terminalInput == "vdf" || terminalInput == "volumeshader" ||
          terminalInput == "surfaceshader" || terminalInput == "material" ||
          (sourceNode != sourceNodes.end() &&
           (NormalizeMtlxCategory(JsonString(sourceNode->second, "category"),
                                  JsonString(sourceNode->second, "type")) ==
                "surface_unlit"))) {
        lowerClosure(output->second);
      }
    }
  }
  auto emitMatrixInput = [&](const nlohmann::json& node,const char* inputName,
                             const std::string& owner,int dim)->std::string {
    nlohmann::json input=inputNamed(node,inputName,nlohmann::json::object());
    const std::string source=JsonString(input,"nodename");
    if(!source.empty())return source+"__col0";
    nlohmann::json values=nlohmann::json::array();
    const auto valueIt=input.find("value");
    if(valueIt!=input.end()&&valueIt->is_array())values=*valueIt;
    for(int col=0;col<dim;col++){
      nlohmann::json column=nlohmann::json::array();
      for(int row=0;row<dim;row++){
        const size_t index=static_cast<size_t>(col*dim+row);
        column.push_back(index<values.size()&&values[index].is_number()
                             ?values[index]:nlohmann::json(col==row?1:0));
      }
      runtimeNodes.push_back({{"name",owner+"__literal_col"+std::to_string(col)},
          {"category","constant"},{"type",dim==3?"vector3":"vector4"},
          {"inputs",nlohmann::json::array({nlohmann::json{{"name","value"},{"value",column}}})}});
    }
    return owner+"__literal_col0";
  };
  auto emitRandomFloat = [&](const std::string& base, nlohmann::json input,
                             nlohmann::json seed, nlohmann::json minimum,
                             nlohmann::json maximum, bool scaleInput) {
    const std::string scaled=base+"__scaled_input",pair=base+"__pair";
    const std::string cell=base+"__cell",span=base+"__span";
    const std::string ranged=base+"__ranged";
    nlohmann::json randomInput = input;
    if (scaleInput) {
      runtimeNodes.push_back({{"name",scaled},{"category","multiply"},{"type","float"},{"inputs",nlohmann::json::array({renamedInput(input,"in1"),nlohmann::json{{"name","in2"},{"value",4096}}})}});
      randomInput={{"nodename",scaled}};
    }
    runtimeNodes.push_back({{"name",pair},{"category","combine2"},{"type","vector2"},{"inputs",nlohmann::json::array({renamedInput(randomInput,"in1"),renamedInput(seed,"in2")})}});
    runtimeNodes.push_back({{"name",cell},{"category","cellnoise2d"},{"type","float"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","texcoord"},{"nodename",pair}}})}});
    runtimeNodes.push_back({{"name",span},{"category","subtract"},{"type","float"},{"inputs",nlohmann::json::array({renamedInput(maximum,"in1"),renamedInput(minimum,"in2")})}});
    runtimeNodes.push_back({{"name",ranged},{"category","multiply"},{"type","float"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"nodename",cell}},nlohmann::json{{"name","in2"},{"nodename",span}}})}});
    runtimeNodes.push_back({{"name",base},{"category","add"},{"type","float"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"nodename",ranged}},renamedInput(minimum,"in2")})}});
  };
  auto emitSwitch4 = [&](const std::string& result, const std::string& type,
                         nlohmann::json which,
                         const std::array<std::string,4>& choices) {
    std::string previous;
    for(int choice=3;choice>=0;--choice){
      const std::string lowered=choice==0?result:result+"__choice"+std::to_string(choice);
      nlohmann::json other=previous.empty()?nlohmann::json{{"name","in2"},{"value",0}}:
          nlohmann::json{{"name","in2"},{"nodename",previous}};
      runtimeNodes.push_back({{"name",lowered},{"category","ifequal"},{"type",type},
          {"inputs",nlohmann::json::array({renamedInput(which,"value1"),
          nlohmann::json{{"name","value2"},{"value",choice}},
          nlohmann::json{{"name","in1"},{"nodename",choices[choice]}},other})}});
      previous=lowered;
    }
  };
  auto emitUnifiedRange = [&](const std::string& name,const std::string& selected,
                              nlohmann::json outmin,nlohmann::json outmax,
                              nlohmann::json doclamp){
    const std::string span=name+"__span",scaled=name+"__scaled",fitted=name+"__fitted",clamped=name+"__clamped";
    runtimeNodes.push_back({{"name",span},{"category","subtract"},{"type","float"},{"inputs",nlohmann::json::array({renamedInput(outmax,"in1"),renamedInput(outmin,"in2")})}});
    runtimeNodes.push_back({{"name",scaled},{"category","multiply"},{"type","float"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"nodename",selected}},nlohmann::json{{"name","in2"},{"nodename",span}}})}});
    runtimeNodes.push_back({{"name",fitted},{"category","add"},{"type","float"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"nodename",scaled}},renamedInput(outmin,"in2")})}});
    runtimeNodes.push_back({{"name",clamped},{"category","clamp"},{"type","float"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in"},{"nodename",fitted}},renamedInput(outmin,"low"),renamedInput(outmax,"high")})}});
    runtimeNodes.push_back({{"name",name},{"category","ifequal"},{"type","float"},{"inputs",nlohmann::json::array({renamedInput(doclamp,"value1"),nlohmann::json{{"name","value2"},{"value",true}},nlohmann::json{{"name","in1"},{"nodename",clamped}},nlohmann::json{{"name","in2"},{"nodename",fitted}}})}});
  };
  for (const nlohmann::json& node : *nodesIt) {
    const std::string name = JsonString(node, "name");
    const std::string type = JsonString(node, "type");
    const std::string cat = NormalizeMtlxCategory(JsonString(node, "category"), type);
    if(cat.rfind("creatematrix",0)==0&&!name.empty()){
      const int dim=type=="matrix33"?3:4;
      for(int col=0;col<dim;col++){
        const std::string inputName="in"+std::to_string(col+1);
        nlohmann::json source=inputNamed(node,inputName.c_str(),
            {{"name",inputName},{"value",nlohmann::json::array()}});
        const auto valueIt=source.find("value");
        if(valueIt!=source.end()&&valueIt->is_array()){
          nlohmann::json value=*valueIt;
          while(value.size()<static_cast<size_t>(dim))
            value.push_back(dim==4&&col==3&&value.size()==3?1:0);
          source["value"]=std::move(value);
        }
        runtimeNodes.push_back({{"name",name+"__col"+std::to_string(col)},
            {"category","convert"},{"type",dim==3?"vector3":"vector4"},
            {"inputs",nlohmann::json::array({renamedInput(source,"in")})}});
      }
      continue;
    }
    if((cat.rfind("transpose",0)==0||cat.rfind("invertmatrix",0)==0)&&!name.empty()){
      const int dim=type=="matrix33"?3:4;
      const std::string source=emitMatrixInput(node,"in",name,dim);
      for(int col=0;col<dim;col++)runtimeNodes.push_back({
          {"name",name+"__col"+std::to_string(col)},
          {"category",cat.rfind("transpose",0)==0?"matrixtransposecore":"matrixinversecore"},
          {"type",dim==3?"vector3":"vector4"},{"inputs",nlohmann::json::array()},
          {"matrix_source",source},{"matrix_dim",dim},{"matrix_column",col}});
      continue;
    }
    if(cat.rfind("determinant",0)==0&&!name.empty()){
      int dim=4;const nlohmann::json input=inputNamed(node,"in",nlohmann::json::object());
      if(JsonString(input,"type")=="matrix33")dim=3;
      const std::string source=emitMatrixInput(node,"in",name,dim);
      runtimeNodes.push_back({{"name",name},{"category","matrixdeterminantcore"},
          {"type","float"},{"inputs",nlohmann::json::array()},
          {"matrix_source",source},{"matrix_dim",dim}});continue;
    }
    if(cat.rfind("transformmatrix",0)==0&&!name.empty()){
      const nlohmann::json matrix=inputNamed(node,"mat",nlohmann::json::object());
      int dim=JsonString(matrix,"type")=="matrix33"?3:4;
      const std::string source=emitMatrixInput(node,"mat",name,dim);
      runtimeNodes.push_back({{"name",name},{"category","matrixtransformcore"},
          {"type",type},{"inputs",nlohmann::json::array({renamedInput(
              inputNamed(node,"in",{{"value",0}}),"in")})},
          {"matrix_source",source},{"matrix_dim",dim}});continue;
    }
    if (cat == "latlongimage" && !name.empty()) {
      // MaterialX stdlib NG_latlongimage.  Keep this as ordinary bounded graph
      // arithmetic so connected view directions and rotations execute on all
      // CPU/GPU interpreters without adding another packed-ABI opcode.
      const std::string x = name + "__view_x";
      const std::string y = name + "__view_y";
      const std::string z = name + "__view_z";
      const std::string angle = name + "__angle_xz";
      const std::string scaledLongitude = name + "__scaled_longitude";
      const std::string longitude = name + "__longitude";
      const std::string rotation = name + "__rotation";
      const std::string u = name + "__u";
      const std::string latitude = name + "__latitude";
      const std::string uv = name + "__uv";
      nlohmann::json view = inputNamed(node, "viewdir", nlohmann::json::object());
      if (view.empty() || (JsonString(view, "nodename").empty() &&
                           view.find("value") == view.end())) {
        const std::string viewNode = name + "__viewdirection";
        runtimeNodes.push_back({{"name", viewNode}, {"category", "viewdirection"},
            {"type", "vector3"}, {"inputs", nlohmann::json::array()}});
        view = nlohmann::json{{"nodename", viewNode}};
      }
      auto extract = [&](const std::string& dst, int lane) {
        runtimeNodes.push_back({{"name", dst}, {"category", "extract"},
            {"type", "float"}, {"inputs", nlohmann::json::array({
                renamedInput(view, "in"),
                nlohmann::json{{"name", "index"}, {"value", lane}}})}});
      };
      extract(x, 0); extract(y, 1); extract(z, 2);
      runtimeNodes.push_back({{"name", angle}, {"category", "atan2"},
          {"type", "float"}, {"inputs", nlohmann::json::array({
              nlohmann::json{{"name", "iny"}, {"nodename", x}},
              nlohmann::json{{"name", "inx"}, {"nodename", z}}})}});
      runtimeNodes.push_back({{"name", scaledLongitude}, {"category", "multiply"},
          {"type", "float"}, {"inputs", nlohmann::json::array({
              nlohmann::json{{"name", "in1"}, {"nodename", angle}},
              nlohmann::json{{"name", "in2"}, {"value", -0.15915494}}})}});
      runtimeNodes.push_back({{"name", longitude}, {"category", "add"},
          {"type", "float"}, {"inputs", nlohmann::json::array({
              nlohmann::json{{"name", "in1"}, {"nodename", scaledLongitude}},
              nlohmann::json{{"name", "in2"}, {"value", 0.5}}})}});
      runtimeNodes.push_back({{"name", rotation}, {"category", "multiply"},
          {"type", "float"}, {"inputs", nlohmann::json::array({
              renamedInput(inputNamed(node, "rotation", {{"value", 0.0}}), "in1"),
              nlohmann::json{{"name", "in2"}, {"value", 0.00277778}}})}});
      runtimeNodes.push_back({{"name", u}, {"category", "add"},
          {"type", "float"}, {"inputs", nlohmann::json::array({
              nlohmann::json{{"name", "in1"}, {"nodename", longitude}},
              nlohmann::json{{"name", "in2"}, {"nodename", rotation}}})}});
      const std::string asinY = name + "__asin_y";
      runtimeNodes.push_back({{"name", asinY}, {"category", "asin"},
          {"type", "float"}, {"inputs", nlohmann::json::array({
              nlohmann::json{{"name", "in"}, {"nodename", y}}})}});
      runtimeNodes.push_back({{"name", latitude}, {"category", "multiply"},
          {"type", "float"}, {"inputs", nlohmann::json::array({
              nlohmann::json{{"name", "in1"}, {"nodename", asinY}},
              nlohmann::json{{"name", "in2"}, {"value", 0.31830989}}})}});
      const std::string v = name + "__v";
      runtimeNodes.push_back({{"name", v}, {"category", "add"},
          {"type", "float"}, {"inputs", nlohmann::json::array({
              nlohmann::json{{"name", "in1"}, {"nodename", latitude}},
              nlohmann::json{{"name", "in2"}, {"value", 0.5}}})}});
      runtimeNodes.push_back({{"name", uv}, {"category", "combine2"},
          {"type", "vector2"}, {"inputs", nlohmann::json::array({
              nlohmann::json{{"name", "in1"}, {"nodename", u}},
              nlohmann::json{{"name", "in2"}, {"nodename", v}}})}});
      runtimeNodes.push_back({{"name", name}, {"category", "image"},
          {"type", "color3"}, {"inputs", nlohmann::json::array({
              renamedInput(inputNamed(node, "file", {{"value", ""}}), "file"),
              renamedInput(inputNamed(node, "default", {{"value", nlohmann::json::array({0.0, 0.0, 0.0})}}), "default"),
              nlohmann::json{{"name", "texcoord"}, {"nodename", uv}},
              nlohmann::json{{"name", "uaddressmode"}, {"value", "periodic"}},
              nlohmann::json{{"name", "vaddressmode"}, {"value", "mirror"}}})}});
      continue;
    }
    if (cat == "triplanarprojection" && !name.empty()) {
      // Compact form of the MaterialX stdlib triplanar nodegraph.  Three image
      // nodes retain independent files while ordinary graph arithmetic builds
      // the axis projections and normalized blend weights.
      const std::string posName=name+"__position",normalName=name+"__normal";
      nlohmann::json position=inputNamed(node,"position",{{"nodename",posName}});
      nlohmann::json normal=inputNamed(node,"normal",{{"nodename",normalName}});
      if(JsonString(position,"nodename")==posName)runtimeNodes.push_back({{"name",posName},{"category","position"},{"type","vector3"},{"inputs",nlohmann::json::array()}});
      if(JsonString(normal,"nodename")==normalName)runtimeNodes.push_back({{"name",normalName},{"category","normal"},{"type","vector3"},{"inputs",nlohmann::json::array()}});
      std::string axis[3]={name+"__x",name+"__y",name+"__z"};
      for(int lane=0;lane<3;lane++)runtimeNodes.push_back({{"name",axis[lane]},{"category","extract"},{"type","float"},{"inputs",nlohmann::json::array({renamedInput(position,"in"),nlohmann::json{{"name","index"},{"value",lane}}})}});
      const std::string negY=name+"__neg_y";
      runtimeNodes.push_back({{"name",negY},{"category","multiply"},{"type","float"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"nodename",axis[1]}},nlohmann::json{{"name","in2"},{"value",-1}}})}});
      auto combine2=[&](const std::string& dst,const std::string& a,const std::string& b){runtimeNodes.push_back({{"name",dst},{"category","combine2"},{"type","vector2"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"nodename",a}},nlohmann::json{{"name","in2"},{"nodename",b}}})}});};
      const std::string yz=name+"__yz",xz=name+"__xz",xy=name+"__xy",xyX=name+"__xy_xup",xzX=name+"__xz_xup",yzY=name+"__yz_yup";
      combine2(yz,axis[1],axis[2]);combine2(xz,axis[0],axis[2]);combine2(xy,axis[0],axis[1]);
      combine2(xyX,negY,axis[0]);combine2(xzX,axis[2],axis[0]);combine2(yzY,axis[2],axis[1]);
      const nlohmann::json upaxis=inputNamed(node,"upaxis",{{"value",1}});
      auto choose=[&](const std::string& dst,int target,const std::string& yes,const std::string& no){runtimeNodes.push_back({{"name",dst},{"category","ifequal"},{"type","vector2"},{"inputs",nlohmann::json::array({renamedInput(upaxis,"value1"),nlohmann::json{{"name","value2"},{"value",target}},nlohmann::json{{"name","in1"},{"nodename",yes}},nlohmann::json{{"name","in2"},{"nodename",no}}})}});};
      const std::string uvX=name+"__uv_x",uvY=name+"__uv_y",uvZ=name+"__uv_z";
      choose(uvX,2,yz,yzY);choose(uvY,0,xzX,xz);choose(uvZ,0,xyX,xy);
      std::string imageName[3]={name+"__image_x",name+"__image_y",name+"__image_z"};
      const char* fileName[3]={"filex","filey","filez"};const std::string* uvName[3]={&uvX,&uvY,&uvZ};
      const nlohmann::json defaultValue=inputNamed(node,"default",{{"value",0.0}});
      for(int lane=0;lane<3;lane++)runtimeNodes.push_back({{"name",imageName[lane]},{"category","image"},{"type",type},{"inputs",nlohmann::json::array({renamedInput(inputNamed(node,fileName[lane],{{"value",""}}),"file"),renamedInput(defaultValue,"default"),nlohmann::json{{"name","texcoord"},{"nodename",*uvName[lane]}},nlohmann::json{{"name","uaddressmode"},{"value","periodic"}},nlohmann::json{{"name","vaddressmode"},{"value","periodic"}}})}});
      const std::string norm=name+"__normalized_normal",absn=name+"__abs_normal",sum0=name+"__weight_sum",w0=name+"__weights0",blendClamp=name+"__blend_clamp",exponent=name+"__exponent",powered=name+"__powered",sum1=name+"__powered_sum",weights=name+"__weights";
      runtimeNodes.push_back({{"name",norm},{"category","normalize"},{"type","vector3"},{"inputs",nlohmann::json::array({renamedInput(normal,"in")})}});
      runtimeNodes.push_back({{"name",absn},{"category","abs"},{"type","vector3"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in"},{"nodename",norm}}})}});
      auto dotOnes=[&](const std::string& dst,const std::string& src){runtimeNodes.push_back({{"name",dst},{"category","dotproduct"},{"type","float"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"nodename",src}},nlohmann::json{{"name","in2"},{"value",nlohmann::json::array({1,1,1})}}})}});};
      dotOnes(sum0,absn);
      runtimeNodes.push_back({{"name",w0},{"category","divide"},{"type","vector3"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"nodename",absn}},nlohmann::json{{"name","in2"},{"nodename",sum0}}})}});
      runtimeNodes.push_back({{"name",blendClamp},{"category","clamp"},{"type","float"},{"inputs",nlohmann::json::array({renamedInput(inputNamed(node,"blend",{{"value",0.5}}),"in"),nlohmann::json{{"name","low"},{"value",0.03}},nlohmann::json{{"name","high"},{"value",1.0e30}}})}});
      runtimeNodes.push_back({{"name",exponent},{"category","divide"},{"type","float"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"value",1}},nlohmann::json{{"name","in2"},{"nodename",blendClamp}}})}});
      runtimeNodes.push_back({{"name",powered},{"category","power"},{"type","vector3"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"nodename",w0}},nlohmann::json{{"name","in2"},{"nodename",exponent}}})}});dotOnes(sum1,powered);
      runtimeNodes.push_back({{"name",weights},{"category","divide"},{"type","vector3"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"nodename",powered}},nlohmann::json{{"name","in2"},{"nodename",sum1}}})}});
      std::string weighted[3];for(int lane=0;lane<3;lane++){const std::string weight=name+"__weight_"+std::to_string(lane);weighted[lane]=name+"__weighted_"+std::to_string(lane);runtimeNodes.push_back({{"name",weight},{"category","extract"},{"type","float"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in"},{"nodename",weights}},nlohmann::json{{"name","index"},{"value",lane}}})}});runtimeNodes.push_back({{"name",weighted[lane]},{"category","multiply"},{"type",type},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"nodename",imageName[lane]}},nlohmann::json{{"name","in2"},{"nodename",weight}}})}});}
      const std::string first=name+"__xy_blend";runtimeNodes.push_back({{"name",first},{"category","add"},{"type",type},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"nodename",weighted[0]}},nlohmann::json{{"name","in2"},{"nodename",weighted[1]}}})}});runtimeNodes.push_back({{"name",name},{"category","add"},{"type",type},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"nodename",first}},nlohmann::json{{"name","in2"},{"nodename",weighted[2]}}})}});
      continue;
    }
    if (cat == "ramp4" && !name.empty()) {
      const std::string st = name + "__st";
      const std::string u = name + "__u";
      const std::string v = name + "__v";
      const std::string top = name + "__top";
      const std::string bottom = name + "__bottom";
      nlohmann::json tc = inputNamed(node, "texcoord",
          {{"name", "texcoord"}, {"nodename", st}});
      if (JsonString(tc, "nodename").empty() && tc.find("value") == tc.end())
        tc["nodename"] = st;
      if (JsonString(tc, "nodename") == st)
        runtimeNodes.push_back({{"name", st}, {"category", "texcoord"},
                                {"type", "vector2"}, {"inputs", nlohmann::json::array()}});
      runtimeNodes.push_back({{"name", u}, {"category", "extract"}, {"type", "float"},
          {"inputs", nlohmann::json::array({renamedInput(tc, "in"),
              nlohmann::json{{"name", "index"}, {"value", 0}}})}});
      runtimeNodes.push_back({{"name", v}, {"category", "extract"}, {"type", "float"},
          {"inputs", nlohmann::json::array({renamedInput(tc, "in"),
              nlohmann::json{{"name", "index"}, {"value", 1}}})}});
      runtimeNodes.push_back({{"name", top}, {"category", "mix"}, {"type", type},
          {"inputs", nlohmann::json::array({
              renamedInput(inputNamed(node, "valuetl", {{"value", 0.0}}), "bg"),
              renamedInput(inputNamed(node, "valuetr", {{"value", 0.0}}), "fg"),
              nlohmann::json{{"name", "mix"}, {"nodename", u}}})}});
      runtimeNodes.push_back({{"name", bottom}, {"category", "mix"}, {"type", type},
          {"inputs", nlohmann::json::array({
              renamedInput(inputNamed(node, "valuebl", {{"value", 0.0}}), "bg"),
              renamedInput(inputNamed(node, "valuebr", {{"value", 0.0}}), "fg"),
              nlohmann::json{{"name", "mix"}, {"nodename", u}}})}});
      runtimeNodes.push_back({{"name", name}, {"category", "mix"}, {"type", type},
          {"inputs", nlohmann::json::array({
              nlohmann::json{{"name", "bg"}, {"nodename", top}},
              nlohmann::json{{"name", "fg"}, {"nodename", bottom}},
              nlohmann::json{{"name", "mix"}, {"nodename", v}}})}});
      continue;
    }
    if (cat == "switch" && !name.empty()) {
      const nlohmann::json which = inputNamed(node, "which", {{"value", 0.0}});
      nlohmann::json fallback = inputNamed(node, "in10", {{"value", 0.0}});
      for (int choice = 8; choice >= 0; --choice) {
        const std::string lowered = choice == 0 ? name :
            name + "__choice" + std::to_string(choice);
        const std::string previous = choice == 8 ? std::string() :
            name + "__choice" + std::to_string(choice + 1);
        nlohmann::json other = choice == 8 ? renamedInput(fallback, "in2") :
            nlohmann::json{{"name", "in2"}, {"nodename", previous}};
        runtimeNodes.push_back({{"name", lowered}, {"category", "ifequal"},
            {"type", type}, {"inputs", nlohmann::json::array({
                renamedInput(which, "value1"),
                nlohmann::json{{"name", "value2"}, {"value", choice}},
                renamedInput(inputNamed(node, ("in" + std::to_string(choice + 1)).c_str(),
                                        {{"value", 0.0}}), "in1"), other})}});
      }
      continue;
    }
    if (cat == "trianglewave" && !name.empty()) {
      const nlohmann::json input = inputNamed(node, "in", {{"value", 0.0}});
      const std::string abs1 = name + "__abs1";
      const std::string mod = name + "__mod";
      const std::string sub = name + "__sub";
      const std::string abs2 = name + "__abs2";
      runtimeNodes.push_back({{"name", abs1}, {"category", "absval"}, {"type", "float"},
          {"inputs", nlohmann::json::array({renamedInput(input, "in")})}});
      runtimeNodes.push_back({{"name", mod}, {"category", "modulo"}, {"type", "float"},
          {"inputs", nlohmann::json::array({
              nlohmann::json{{"name", "in1"}, {"nodename", abs1}},
              nlohmann::json{{"name", "in2"}, {"value", 1.0}}})}});
      runtimeNodes.push_back({{"name", sub}, {"category", "subtract"}, {"type", "float"},
          {"inputs", nlohmann::json::array({
              nlohmann::json{{"name", "in1"}, {"nodename", mod}},
              nlohmann::json{{"name", "in2"}, {"value", 0.5}}})}});
      runtimeNodes.push_back({{"name", abs2}, {"category", "absval"}, {"type", "float"},
          {"inputs", nlohmann::json::array({
              nlohmann::json{{"name", "in"}, {"nodename", sub}}})}});
      runtimeNodes.push_back({{"name", name}, {"category", "subtract"}, {"type", "float"},
          {"inputs", nlohmann::json::array({
              nlohmann::json{{"name", "in1"}, {"value", 0.5}},
              nlohmann::json{{"name", "in2"}, {"nodename", abs2}}})}});
      continue;
    }
    if (cat == "blur" && !name.empty()) {
      // A point-sampled shading context has no neighbouring samples to
      // filter: pass "in" through, as MaterialX's code generators do outside
      // image-space filtering.
      runtimeNodes.push_back(
          {{"name", name}, {"category", "convert"}, {"type", type.empty() ? "color3" : type},
           {"inputs", nlohmann::json::array({renamedInput(
                          inputNamed(node, "in", {{"value", nlohmann::json::array({0, 0, 0})}}),
                          "in")})}});
      continue;
    }
    if ((cat == "transformpoint" || cat == "transformvector" ||
         cat == "transformnormal") && !name.empty()) {
      // Space conversions. This graph's geometric nodes (position, normal,
      // tangent, bitangent) ignore their space input and give world space,
      // so every space is the same frame here: pass "in" through (add zero,
      // folded away by mtlx_graph_opt) for any fromspace/tospace.
      runtimeNodes.push_back(
          {{"name", name}, {"category", "add"}, {"type", type.empty() ? "vector3" : type},
           {"inputs", nlohmann::json::array(
                          {renamedInput(inputNamed(node, "in",
                                                   {{"value", nlohmann::json::array({0, 0, 0})}}),
                                        "in1"),
                           nlohmann::json{{"name", "in2"},
                                          {"value", nlohmann::json::array({0, 0, 0})}}})}});
      continue;
    }
    if (cat == "place2d" && !name.empty()) {
      // MaterialX place2d (stdlib NG_place2d_vector2): SRT (operationorder 0)
      // subtracts the pivot, divides by scale, rotates (rotate2d: clockwise
      // in USD's uv), subtracts the offset and adds the pivot back; TRS
      // subtracts the offset before rotating and divides by scale last.
      // Graph texcoords are flipped (v = 1 - v_usd) and this graph's
      // rotate2d turns the other way to match, so the chain runs on USD's uv:
      // flip in, transform, flip out, with the rotation negated for the
      // flipped rotate2d. Constant parts fold away (mtlx_graph_opt).
      const std::string pre = name + "__p2d_";
      const auto arr2 = [](float x, float y) { return nlohmann::json::array({x, y}); };
      const auto ref = [](const std::string& slot, const std::string& node) {
        return nlohmann::json{{"name", slot}, {"nodename", node}};
      };
      const auto val = [](const std::string& slot, const nlohmann::json& v) {
        return nlohmann::json{{"name", slot}, {"value", v}};
      };
      auto push = [&](const std::string& n, const char* category, const std::string& t,
                      nlohmann::json inputs) {
        runtimeNodes.push_back({{"name", n}, {"category", category}, {"type", t},
                                {"inputs", std::move(inputs)}});
      };
      // USD-space input uv (texcoord defaults to 0,0 per the nodedef).
      push(pre + "in_m", "multiply", "vector2",
           nlohmann::json::array({renamedInput(inputNamed(node, "texcoord",
                                                           {{"value", arr2(0, 0)}}), "in1"),
                                  val("in2", arr2(1, -1))}));
      push(pre + "in", "add", "vector2",
           nlohmann::json::array({ref("in1", pre + "in_m"), val("in2", arr2(0, 1))}));
      const nlohmann::json pivot = inputNamed(node, "pivot", {{"value", arr2(0, 0)}});
      const nlohmann::json scale = inputNamed(node, "scale", {{"value", arr2(1, 1)}});
      const nlohmann::json offset = inputNamed(node, "offset", {{"value", arr2(0, 0)}});
      push(pre + "amount", "multiply", "float",
           nlohmann::json::array({renamedInput(inputNamed(node, "rotate", {{"value", 0}}), "in1"),
                                  val("in2", -1)}));
      push(pre + "subpivot", "subtract", "vector2",
           nlohmann::json::array({ref("in1", pre + "in"), renamedInput(pivot, "in2")}));
      // One order's chain from subpivot to (before) the pivot is added back.
      auto chain = [&](const std::string& tag, bool trs) {
        const std::string sc = pre + tag + "scale", ro = pre + tag + "rot",
                          of = pre + tag + "offset", ad = pre + tag + "pivot";
        if (!trs) {
          push(sc, "divide", "vector2",
               nlohmann::json::array({ref("in1", pre + "subpivot"), renamedInput(scale, "in2")}));
          push(ro, "rotate2d", "vector2",
               nlohmann::json::array({ref("in", sc), ref("amount", pre + "amount")}));
          push(of, "subtract", "vector2",
               nlohmann::json::array({ref("in1", ro), renamedInput(offset, "in2")}));
          push(ad, "add", "vector2",
               nlohmann::json::array({ref("in1", of), renamedInput(pivot, "in2")}));
        } else {
          push(of, "subtract", "vector2",
               nlohmann::json::array({ref("in1", pre + "subpivot"), renamedInput(offset, "in2")}));
          push(ro, "rotate2d", "vector2",
               nlohmann::json::array({ref("in", of), ref("amount", pre + "amount")}));
          push(sc, "divide", "vector2",
               nlohmann::json::array({ref("in1", ro), renamedInput(scale, "in2")}));
          push(ad, "add", "vector2",
               nlohmann::json::array({ref("in1", sc), renamedInput(pivot, "in2")}));
        }
        return ad;
      };
      const nlohmann::json order = inputNamed(node, "operationorder", {{"value", 0}});
      std::string usdOut;
      const auto orderValue = order.find("value");
      if (order.find("nodename") == order.end() && orderValue != order.end() &&
          orderValue->is_number()) {
        usdOut = chain("", orderValue->get<float>() >= 0.5f);
      } else {
        // Connected order: both chains, select by it (select: in >= 0.5 ->
        // in1, as MaterialX's switch which = 1 -> in2, the TRS chain).
        const std::string srt = chain("srt_", false), trs = chain("trs_", true);
        usdOut = pre + "order";
        push(usdOut, "select", "vector2",
             nlohmann::json::array({renamedInput(order, "in"), ref("in1", trs), ref("in2", srt)}));
      }
      push(pre + "out_m", "multiply", "vector2",
           nlohmann::json::array({ref("in1", usdOut), val("in2", arr2(1, -1))}));
      push(name, "add", "vector2",
           nlohmann::json::array({ref("in1", pre + "out_m"), val("in2", arr2(0, 1))}));
      continue;
    }
    if (cat == "checkerboard" && !name.empty()) {
      const std::string st=name+"__st",mul=name+"__mul",add=name+"__add";
      const std::string flr=name+"__floor",ux=name+"__x",vy=name+"__y";
      const std::string sum=name+"__sum",parity=name+"__parity";
      nlohmann::json tc=inputNamed(node,"texcoord",{{"name","texcoord"},{"nodename",st}});
      if (JsonString(tc,"nodename")==st)
        runtimeNodes.push_back({{"name",st},{"category","texcoord"},{"type","vector2"},{"inputs",nlohmann::json::array()}});
      runtimeNodes.push_back({{"name",mul},{"category","multiply"},{"type","vector2"},{"inputs",nlohmann::json::array({renamedInput(tc,"in1"),renamedInput(inputNamed(node,"uvtiling",{{"value",nlohmann::json::array({8,8})}}),"in2")})}});
      runtimeNodes.push_back({{"name",add},{"category","add"},{"type","vector2"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"nodename",mul}},renamedInput(inputNamed(node,"uvoffset",{{"value",nlohmann::json::array({0,0})}}),"in2")})}});
      runtimeNodes.push_back({{"name",flr},{"category","floor"},{"type","vector2"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in"},{"nodename",add}}})}});
      for (const auto& lane : {std::pair<std::string,int>{ux,0},{vy,1}})
        runtimeNodes.push_back({{"name",lane.first},{"category","extract"},{"type","float"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in"},{"nodename",flr}},nlohmann::json{{"name","index"},{"value",lane.second}}})}});
      runtimeNodes.push_back({{"name",sum},{"category","add"},{"type","float"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"nodename",ux}},nlohmann::json{{"name","in2"},{"nodename",vy}}})}});
      runtimeNodes.push_back({{"name",parity},{"category","modulo"},{"type","float"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"nodename",sum}},nlohmann::json{{"name","in2"},{"value",2}}})}});
      runtimeNodes.push_back({{"name",name},{"category","select"},{"type",type},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in"},{"nodename",parity}},renamedInput(inputNamed(node,"color2",{{"value",nlohmann::json::array({0,0,0})}}),"in1"),renamedInput(inputNamed(node,"color1",{{"value",nlohmann::json::array({1,1,1})}}),"in2")})}});
      continue;
    }
    if (cat == "circle" && !name.empty()) {
      const std::string st = name + "__st";
      const std::string delta = name + "__delta";
      const std::string distance2 = name + "__distance2";
      const std::string radius2 = name + "__radius2";
      nlohmann::json tc = inputNamed(
          node, "texcoord", {{"name", "texcoord"}, {"nodename", st}});
      if (JsonString(tc, "nodename") == st)
        runtimeNodes.push_back({{"name", st}, {"category", "texcoord"},
            {"type", "vector2"}, {"inputs", nlohmann::json::array()}});
      runtimeNodes.push_back({{"name", delta}, {"category", "subtract"},
          {"type", "vector2"}, {"inputs", nlohmann::json::array({
              renamedInput(tc, "in1"),
              renamedInput(inputNamed(node, "center",
                  {{"value", nlohmann::json::array({0.0, 0.0})}}), "in2")})}});
      runtimeNodes.push_back({{"name", distance2}, {"category", "dotproduct"},
          {"type", "float"}, {"inputs", nlohmann::json::array({
              nlohmann::json{{"name", "in1"}, {"nodename", delta}},
              nlohmann::json{{"name", "in2"}, {"nodename", delta}}})}});
      const nlohmann::json radius = inputNamed(node, "radius", {{"value", 0.5}});
      runtimeNodes.push_back({{"name", radius2}, {"category", "multiply"},
          {"type", "float"}, {"inputs", nlohmann::json::array({
              renamedInput(radius, "in1"), renamedInput(radius, "in2")})}});
      runtimeNodes.push_back({{"name", name}, {"category", "ifgreater"},
          {"type", "float"}, {"inputs", nlohmann::json::array({
              nlohmann::json{{"name", "value1"}, {"nodename", distance2}},
              nlohmann::json{{"name", "value2"}, {"nodename", radius2}},
              nlohmann::json{{"name", "in1"}, {"value", 0.0}},
              nlohmann::json{{"name", "in2"}, {"value", 1.0}}})}});
      continue;
    }
    if (cat == "line" && !name.empty()) {
      const std::string st=name+"__st",delta=name+"__delta",pa=name+"__pa";
      const std::string ba=name+"__ba",dotpa=name+"__dotpa",dotba=name+"__dotba";
      const std::string ratio=name+"__ratio",bounded=name+"__bounded";
      const std::string nearest=name+"__nearest",distance=name+"__distance";
      nlohmann::json tc=inputNamed(node,"texcoord",{{"name","texcoord"},{"nodename",st}});
      if(JsonString(tc,"nodename")==st)
        runtimeNodes.push_back({{"name",st},{"category","texcoord"},{"type","vector2"},{"inputs",nlohmann::json::array()}});
      const nlohmann::json center=inputNamed(node,"center",{{"value",nlohmann::json::array({0,0})}});
      const nlohmann::json p1=inputNamed(node,"point1",{{"value",nlohmann::json::array({0.25,0.25})}});
      const nlohmann::json p2=inputNamed(node,"point2",{{"value",nlohmann::json::array({0.75,0.75})}});
      runtimeNodes.push_back({{"name",delta},{"category","subtract"},{"type","vector2"},{"inputs",nlohmann::json::array({renamedInput(tc,"in1"),renamedInput(center,"in2")})}});
      runtimeNodes.push_back({{"name",pa},{"category","subtract"},{"type","vector2"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"nodename",delta}},renamedInput(p1,"in2")})}});
      runtimeNodes.push_back({{"name",ba},{"category","subtract"},{"type","vector2"},{"inputs",nlohmann::json::array({renamedInput(p2,"in1"),renamedInput(p1,"in2")})}});
      runtimeNodes.push_back({{"name",dotpa},{"category","dotproduct"},{"type","float"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"nodename",pa}},nlohmann::json{{"name","in2"},{"nodename",ba}}})}});
      runtimeNodes.push_back({{"name",dotba},{"category","dotproduct"},{"type","float"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"nodename",ba}},nlohmann::json{{"name","in2"},{"nodename",ba}}})}});
      runtimeNodes.push_back({{"name",ratio},{"category","divide"},{"type","float"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"nodename",dotpa}},nlohmann::json{{"name","in2"},{"nodename",dotba}}})}});
      runtimeNodes.push_back({{"name",bounded},{"category","clamp"},{"type","float"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in"},{"nodename",ratio}}})}});
      runtimeNodes.push_back({{"name",nearest},{"category","multiply"},{"type","vector2"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"nodename",ba}},nlohmann::json{{"name","in2"},{"nodename",bounded}}})}});
      runtimeNodes.push_back({{"name",distance},{"category","distance"},{"type","float"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"nodename",pa}},nlohmann::json{{"name","in2"},{"nodename",nearest}}})}});
      runtimeNodes.push_back({{"name",name},{"category","ifgreater"},{"type","float"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","value1"},{"nodename",distance}},renamedInput(inputNamed(node,"radius",{{"value",0.1}}),"value2"),nlohmann::json{{"name","in1"},{"value",0}},nlohmann::json{{"name","in2"},{"value",1}}})}});
      continue;
    }
    if (cat == "colorcorrect" && !name.empty()) {
      const std::string amount=name+"__hsv_amount",hsv=name+"__hsv";
      const std::string saturation=name+"__saturation",gamma=name+"__gamma";
      const std::string gammaReciprocal=name+"__gamma_reciprocal";
      const std::string gammaAbsolute=name+"__gamma_absolute";
      const std::string gammaPower=name+"__gamma_power";
      const std::string gammaSign=name+"__gamma_sign";
      const std::string liftSubtract=name+"__lift_subtract";
      const std::string liftMultiply=name+"__lift_multiply";
      const std::string liftAdd=name+"__lift_add",gain=name+"__gain";
      const std::string contrast=name+"__contrast",exposurePower=name+"__exposure_power";
      const bool preserveAlpha = type == "color4" || type == "vector4";
      const std::string corrected = preserveAlpha ? name+"__corrected" : name;
      const nlohmann::json source=inputNamed(node,"in",{{"value",nlohmann::json::array({1,1,1,0})}});
      runtimeNodes.push_back({{"name",amount},{"category","combine3"},{"type","vector3"},{"inputs",nlohmann::json::array({renamedInput(inputNamed(node,"hue",{{"value",0}}),"in1"),nlohmann::json{{"name","in2"},{"value",1}},nlohmann::json{{"name","in3"},{"value",1}}})}});
      runtimeNodes.push_back({{"name",hsv},{"category","hsvadjust"},{"type",type},{"inputs",nlohmann::json::array({renamedInput(source,"in"),nlohmann::json{{"name","amount"},{"nodename",amount}}})}});
      runtimeNodes.push_back({{"name",saturation},{"category","saturate"},{"type",type},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in"},{"nodename",hsv}},renamedInput(inputNamed(node,"saturation",{{"value",1}}),"amount")})}});
      runtimeNodes.push_back({{"name",gammaReciprocal},{"category","divide"},{"type","float"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"value",1}},renamedInput(inputNamed(node,"gamma",{{"value",1}}),"in2")})}});
      runtimeNodes.push_back({{"name",gammaAbsolute},{"category","absval"},{"type",type},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in"},{"nodename",saturation}}})}});
      runtimeNodes.push_back({{"name",gammaPower},{"category","power"},{"type",type},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"nodename",gammaAbsolute}},nlohmann::json{{"name","in2"},{"nodename",gammaReciprocal}}})}});
      runtimeNodes.push_back({{"name",gammaSign},{"category","sign"},{"type",type},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in"},{"nodename",saturation}}})}});
      runtimeNodes.push_back({{"name",gamma},{"category","multiply"},{"type",type},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"nodename",gammaPower}},nlohmann::json{{"name","in2"},{"nodename",gammaSign}}})}});
      runtimeNodes.push_back({{"name",liftSubtract},{"category","subtract"},{"type","float"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"value",1}},renamedInput(inputNamed(node,"lift",{{"value",0}}),"in2")})}});
      runtimeNodes.push_back({{"name",liftMultiply},{"category","multiply"},{"type",type},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"nodename",gamma}},nlohmann::json{{"name","in2"},{"nodename",liftSubtract}}})}});
      runtimeNodes.push_back({{"name",liftAdd},{"category","add"},{"type",type},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"nodename",liftMultiply}},renamedInput(inputNamed(node,"lift",{{"value",0}}),"in2")})}});
      runtimeNodes.push_back({{"name",gain},{"category","multiply"},{"type",type},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"nodename",liftAdd}},renamedInput(inputNamed(node,"gain",{{"value",1}}),"in2")})}});
      runtimeNodes.push_back({{"name",contrast},{"category","contrast"},{"type",type},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in"},{"nodename",gain}},renamedInput(inputNamed(node,"contrast",{{"value",1}}),"amount"),renamedInput(inputNamed(node,"contrastpivot",{{"value",0.5}}),"pivot")})}});
      runtimeNodes.push_back({{"name",exposurePower},{"category","power"},{"type","float"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"value",2}},renamedInput(inputNamed(node,"exposure",{{"value",0}}),"in2")})}});
      runtimeNodes.push_back({{"name",corrected},{"category","multiply"},{"type",type},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"nodename",contrast}},nlohmann::json{{"name","in2"},{"nodename",exposurePower}}})}});
      if(preserveAlpha){const std::string alpha=name+"__alpha";runtimeNodes.push_back({{"name",alpha},{"category","extract"},{"type","float"},{"inputs",nlohmann::json::array({renamedInput(source,"in"),nlohmann::json{{"name","index"},{"value",3}}})}});runtimeNodes.push_back({{"name",name},{"category","setalpha"},{"type",type},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in"},{"nodename",corrected}},nlohmann::json{{"name","alpha"},{"nodename",alpha}}})}});}
      continue;
    }
    if ((cat == "cellnoise2d" || cat == "cellnoise3d" ||
         cat == "worleynoise2d" || cat == "worleynoise3d") && !name.empty()) {
      const bool is3d = cat == "cellnoise3d" || cat == "worleynoise3d";
      const char* inputName = is3d ? "position" : "texcoord";
      const std::string sourceName = name + (is3d ? "__position" : "__st");
      nlohmann::json source = inputNamed(
          node, inputName, {{"name", inputName}, {"nodename", sourceName}});
      if (JsonString(source, "nodename") == sourceName) {
        runtimeNodes.push_back({{"name", sourceName},
            {"category", is3d ? "position" : "texcoord"},
            {"type", is3d ? "vector3" : "vector2"},
            {"inputs", nlohmann::json::array()}});
      }
      nlohmann::json lowered = node;
      nlohmann::json inputs = nlohmann::json::array({renamedInput(source, inputName)});
      if (cat == "worleynoise2d" || cat == "worleynoise3d") {
        inputs.push_back(renamedInput(inputNamed(node,"jitter",{{"value",1}}),"jitter"));
        inputs.push_back(renamedInput(inputNamed(node,"style",{{"value",0}}),"style"));
      }
      lowered["inputs"] = std::move(inputs);
      runtimeNodes.push_back(std::move(lowered));
      continue;
    }
    if ((cat == "cloverleaf" || cat == "hexagon") && !name.empty()) {
      const std::string st=name+"__st";
      nlohmann::json tc=inputNamed(node,"texcoord",{{"name","texcoord"},{"nodename",st}});
      if(JsonString(tc,"nodename")==st)runtimeNodes.push_back({{"name",st},{"category","texcoord"},{"type","vector2"},{"inputs",nlohmann::json::array()}});
      nlohmann::json lowered=node;lowered["inputs"]=nlohmann::json::array({renamedInput(tc,"texcoord"),renamedInput(inputNamed(node,"center",{{"value",nlohmann::json::array({0.5,0.5})}}),"center"),renamedInput(inputNamed(node,"radius",{{"value",0.5}}),"radius")});runtimeNodes.push_back(std::move(lowered));continue;
    }
    if ((cat=="grid"||cat=="crosshatch"||cat=="tiledcircles"||
         cat=="tiledcloverleafs"||cat=="tiledhexagons")&&!name.empty()){
      const std::string st=name+"__st",regular=name+"__regular",staggered=name+"__staggered";
      nlohmann::json tc=inputNamed(node,"texcoord",{{"name","texcoord"},{"nodename",st}});
      if(JsonString(tc,"nodename")==st)runtimeNodes.push_back({{"name",st},{"category","texcoord"},{"type","vector2"},{"inputs",nlohmann::json::array()}});
      const char* parameter=(cat=="grid"||cat=="crosshatch")?"thickness":"size";
      const double parameterDefault=(cat=="grid"||cat=="crosshatch")?0.05:0.5;
      auto emitCore=[&](const std::string& core,bool stagger){runtimeNodes.push_back({{"name",core},{"category",cat+(stagger?"staggeredcore":"core")},{"type","color3"},{"inputs",nlohmann::json::array({renamedInput(tc,"texcoord"),renamedInput(inputNamed(node,"uvtiling",{{"value",nlohmann::json::array({1,1})}}),"uvtiling"),renamedInput(inputNamed(node,"uvoffset",{{"value",nlohmann::json::array({0,0})}}),"uvoffset"),renamedInput(inputNamed(node,parameter,{{"value",parameterDefault}}),parameter)})}});};
      emitCore(regular,false);emitCore(staggered,true);
      runtimeNodes.push_back({{"name",name},{"category","ifequal"},{"type","color3"},{"inputs",nlohmann::json::array({renamedInput(inputNamed(node,"staggered",{{"value",false}}),"value1"),nlohmann::json{{"name","value2"},{"value",true}},nlohmann::json{{"name","in1"},{"nodename",staggered}},nlohmann::json{{"name","in2"},{"nodename",regular}}})}});continue;
    }
    if (cat=="ramp"&&!name.empty()){
      const std::string st=name+"__st",coord=name+"__coord";
      nlohmann::json tc=inputNamed(node,"texcoord",{{"name","texcoord"},{"nodename",st}});
      if(JsonString(tc,"nodename")==st)runtimeNodes.push_back({{"name",st},{"category","texcoord"},{"type","vector2"},{"inputs",nlohmann::json::array()}});
      runtimeNodes.push_back({{"name",coord},{"category","rampcoord"},{"type","float"},{"inputs",nlohmann::json::array({renamedInput(tc,"texcoord"),renamedInput(inputNamed(node,"type",{{"value",0}}),"type")})}});
      for(int stop=1;stop<=10;stop++){
        const std::string suffix=std::to_string(stop),interval=name+"__interval"+suffix,color=name+"__color"+suffix;
        runtimeNodes.push_back({{"name",interval},{"category","convert"},{"type","float"},{"inputs",nlohmann::json::array({renamedInput(inputNamed(node,("interval"+suffix).c_str(),{{"value",stop==1?0:1}}),"in")})}});
        runtimeNodes.push_back({{"name",color},{"category","convert"},{"type","color4"},{"inputs",nlohmann::json::array({renamedInput(inputNamed(node,("color"+suffix).c_str(),{{"value",stop==1?nlohmann::json::array({0,0,0,1}):nlohmann::json::array({1,1,1,1})}}),"in")})}});
      }
      runtimeNodes.push_back({{"name",name},{"category","rampcore"},{"type","color4"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","x"},{"nodename",coord}},renamedInput(inputNamed(node,"interpolation",{{"value",1}}),"interpolation"),renamedInput(inputNamed(node,"num_intervals",{{"value",2}}),"num_intervals")})}});continue;
    }
    if((cat=="rampgradient"||cat=="ramp_gradient")&&!name.empty()){
      const char* fields[6]={"interval1","interval2","color1","color2","prev_color","interval_num"};
      const char* types[6]={"float","float","color4","color4","color4","float"};
      const nlohmann::json defaults[6]={0,1,nlohmann::json::array({0,0,0,1}),nlohmann::json::array({1,1,1,1}),nlohmann::json::array({0,0,0,1}),1};
      for(int i=0;i<6;i++){const std::string data=name+"__"+fields[i];runtimeNodes.push_back({{"name",data},{"category","convert"},{"type",types[i]},{"inputs",nlohmann::json::array({renamedInput(inputNamed(node,fields[i],{{"value",defaults[i]}}),"in")})}});}
      runtimeNodes.push_back({{"name",name},{"category","rampgradientcore"},{"type","color4"},{"inputs",nlohmann::json::array({renamedInput(inputNamed(node,"x",{{"value",0}}),"x"),renamedInput(inputNamed(node,"interpolation",{{"value",1}}),"interpolation"),renamedInput(inputNamed(node,"num_intervals",{{"value",2}}),"num_intervals")})}});continue;
    }
    // MaterialX 1.39's stdlib implementation of blur is intentionally a
    // pass-through. Preserve its live input connection with a bounded op.
    if(cat=="blur"&&!name.empty()){
      runtimeNodes.push_back({{"name",name},{"category","convert"},{"type",type},
          {"inputs",nlohmann::json::array({renamedInput(
              inputNamed(node,"in",{{"value",0}}),"in")})}});
      continue;
    }
    if((cat=="flake2d"||cat=="flake3d")&&!name.empty()){
      const bool is3d=cat=="flake3d";
      const char* fields[7]={"size","roughness","coverage",is3d?"position":"texcoord",
                             "normal","tangent","bitangent"};
      const char* types[7]={"float","float","float",is3d?"vector3":"vector2",
                            "vector3","vector3","vector3"};
      const nlohmann::json defaults[7]={0.01,0.1,0.5,nlohmann::json(),
          nlohmann::json(),nlohmann::json(),nlohmann::json()};
      const char* geomCats[7]={nullptr,nullptr,nullptr,is3d?"position":"texcoord",
                               "normal","tangent","bitangent"};
      for(int i=0;i<7;i++){
        nlohmann::json source;
        if(geomCats[i]){
          const std::string geom=name+"__geom_"+fields[i];
          source=inputNamed(node,fields[i],{{"name",fields[i]},{"nodename",geom}});
          if(JsonString(source,"nodename")==geom)
            runtimeNodes.push_back({{"name",geom},{"category",geomCats[i]},
                {"type",types[i]},{"inputs",nlohmann::json::array()}});
        }else source=inputNamed(node,fields[i],{{"name",fields[i]},{"value",defaults[i]}});
        runtimeNodes.push_back({{"name",name+"__"+fields[i]},{"category","convert"},
            {"type",types[i]},{"inputs",nlohmann::json::array({renamedInput(source,"in")})}});
      }
      const char* outputs[4]={"id","rand","presence","flakenormal"};
      const char* outputTypes[4]={"integer","float","float","vector3"};
      for(int i=0;i<4;i++)runtimeNodes.push_back({
          {"name",name+"__"+outputs[i]},{"category","flakecore"},
          {"type",outputTypes[i]},{"inputs",nlohmann::json::array()},
          {"flake_output",i},{"flake_3d",is3d}});
      runtimeNodes.push_back({{"name",name},{"category","convert"},{"type","vector3"},
          {"inputs",nlohmann::json::array({nlohmann::json{{"name","in"},
              {"nodename",name+"__flakenormal"}}})}});
      continue;
    }
    if (cat == "randomfloat" && !name.empty()) {
      const nlohmann::json input=inputNamed(node,"in",{{"value",0}});
      emitRandomFloat(name, input, inputNamed(node,"seed",{{"value",0}}),
                      inputNamed(node,"min",{{"value",0}}),
                      inputNamed(node,"max",{{"value",1}}),
                      JsonString(input,"type") != "integer");
      continue;
    }
    if (cat == "bump" && !name.empty()) {
      const std::string heightNormal=name+"__height_normal";
      runtimeNodes.push_back({{"name",heightNormal},{"category","heighttonormal"},
          {"type","vector3"},{"inputs",nlohmann::json::array({
              renamedInput(inputNamed(node,"height",{{"value",0.0}}),"in"),
              renamedInput(inputNamed(node,"scale",{{"value",1.0}}),"scale")})}});
      runtimeNodes.push_back({{"name",name},{"category","normalmap"},
          {"type","vector3"},{"inputs",nlohmann::json::array({
              nlohmann::json{{"name","in"},{"nodename",heightNormal}},
              renamedInput(inputNamed(node,"normal",{{"value",nlohmann::json::array({0,0,1})}}),"normal"),
              nlohmann::json{{"name","scale"},{"value",1.0}},
              renamedInput(inputNamed(node,"tangent",{{"value",nlohmann::json::array({1,0,0})}}),"tangent"),
              renamedInput(inputNamed(node,"bitangent",{{"value",nlohmann::json::array({0,1,0})}}),"bitangent")})}});
      continue;
    }
    if ((cat=="geompropvalue"||cat=="geompropvalueuniform")&&!name.empty()) {
      const std::string prop=JsonString(inputNamed(node,"geomprop",{}),"value");
      const std::string valueType = NormalizeMtlxType(JsonString(node, "type"));
      if ((valueType == "matrix33" || valueType == "matrix44") &&
          !prop.empty()) {
        const int dim = valueType == "matrix33" ? 3 : 4;
        for (int column = 0; column < dim; ++column) {
          nlohmann::json columnNode = node;
          columnNode["name"] = name + "__col" + std::to_string(column);
          columnNode["type"] = dim == 3 ? "vector3" : "vector4";
          columnNode["matrix_column"] = column;
          columnNode["matrix_components"] = dim * dim;
          runtimeNodes.push_back(std::move(columnNode));
        }
        continue;
      }
      if(prop!="st"&&prop!="uv"&&prop!="texcoord"&&
         prop!="displayColor"&&prop!="Cd"&&prop!="color"&&
         prop!="P"&&prop!="position"&&prop!="N"&&prop!="normal"&&
         prop!="tangent"&&prop!="bitangent") {
        // Keep arbitrary geompropvalue nodes live. The scene/backend supplies
        // the named stream; the graph evaluator applies the authored default
        // only when that stream is unavailable.
        runtimeNodes.push_back(node);
        continue;
      }
    }
    if(cat=="artistic_ior"&&!name.empty()){
      for(int output=0;output<2;++output)
        runtimeNodes.push_back({{"name",name+(output==0?"__ior":"__extinction")},
            {"category","artisticiorcore"},{"type","color3"},
            {"inputs",nlohmann::json::array({
                inputNamed(node,"reflectivity",{{"value",nlohmann::json::array({.944,.776,.373})}}),
                inputNamed(node,"edge_color",{{"value",nlohmann::json::array({1,1,1})}})})},
            {"artistic_output",output}});
      runtimeNodes.push_back({{"name",name},{"category","convert"},{"type","color3"},
          {"inputs",nlohmann::json::array({nlohmann::json{{"name","in"},{"nodename",name+"__ior"}}})}});
      continue;
    }
    if(cat=="glossiness_anisotropy"&&!name.empty()){
      const std::string rough=name+"__roughness";
      runtimeNodes.push_back({{"name",rough},{"category","invert"},{"type","float"},
          {"inputs",nlohmann::json::array({renamedInput(inputNamed(node,"glossiness",{{"value",1.0}}),"in")})}});
      runtimeNodes.push_back({{"name",name},{"category","roughness_anisotropy"},
          {"type","vector2"},{"inputs",nlohmann::json::array({
              nlohmann::json{{"name","roughness"},{"nodename",rough}},
              inputNamed(node,"anisotropy",{{"value",0.0}})})}});
      continue;
    }
    if(cat=="deon_hair_absorption_from_melanin"&&!name.empty()){
      const std::string euLog=name+"__eu_log",euAbs=name+"__eu_abs",
                        phLog=name+"__ph_log",phAbs=name+"__ph_abs",
                        blend=name+"__blend",result=name+"__absorption";
      runtimeNodes.push_back({{"name",euLog},{"category","ln"},{"type","color3"},{"inputs",nlohmann::json::array({renamedInput(inputNamed(node,"eumelanin_color",{{"value",nlohmann::json::array({.657704,.498077,.254107})}}),"in")})}});
      runtimeNodes.push_back({{"name",euAbs},{"category","multiply"},{"type","color3"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"nodename",euLog}},nlohmann::json{{"name","in2"},{"value",-1.0}}})}});
      runtimeNodes.push_back({{"name",phLog},{"category","ln"},{"type","color3"},{"inputs",nlohmann::json::array({renamedInput(inputNamed(node,"pheomelanin_color",{{"value",nlohmann::json::array({.829444,.67032,.349938})}}),"in")})}});
      runtimeNodes.push_back({{"name",phAbs},{"category","multiply"},{"type","color3"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"nodename",phLog}},nlohmann::json{{"name","in2"},{"value",-1.0}}})}});
      runtimeNodes.push_back({{"name",blend},{"category","mix"},{"type","color3"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"nodename",euAbs}},nlohmann::json{{"name","in2"},{"nodename",phAbs}},renamedInput(inputNamed(node,"melanin_redness",{{"value",.5}}),"mix")})}});
      runtimeNodes.push_back({{"name",result},{"category","multiply"},{"type","color3"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"nodename",blend}},renamedInput(inputNamed(node,"melanin_concentration",{{"value",.25}}),"in2")})}});
      runtimeNodes.push_back({{"name",name},{"category","convert"},{"type","vector3"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in"},{"nodename",result}}})}});
      continue;
    }
    if(cat=="chiang_hair_roughness"&&!name.empty()){
      const auto longitudinal = inputNamed(node,"longitudinal",{{"value",.1}});
      const auto azimuthal = inputNamed(node,"azimuthal",{{"value",.2}});
      const auto scaleTT = inputNamed(node,"scale_TT",{{"value",.5}});
      const auto scaleTRT = inputNamed(node,"scale_TRT",{{"value",2.0}});
      auto scalarOp = [&](const std::string& suffix, const char* category,
                          nlohmann::json in1, nlohmann::json in2) {
        const std::string result = name + "__" + suffix;
        runtimeNodes.push_back({{"name",result},{"category",category},
          {"type","float"},{"inputs",nlohmann::json::array({
            renamedInput(std::move(in1),"in1"),
            renamedInput(std::move(in2),"in2")})}});
        return result;
      };
      const std::string l2 = scalarOp("l2","power",longitudinal,{{"value",2.0}});
      const std::string l20 = scalarOp("l20","power",longitudinal,{{"value",20.0}});
      const std::string lt1 = scalarOp("lt1","multiply",longitudinal,{{"value",.726}});
      const std::string lt2 = scalarOp("lt2","multiply",{{"nodename",l2}},{{"value",.812}});
      const std::string lt3 = scalarOp("lt3","multiply",{{"nodename",l20}},{{"value",3.7}});
      const std::string lsum = scalarOp("lsum","add",{{"nodename",lt1}},{{"nodename",lt2}});
      const std::string lsum2 = scalarOp("lsum2","add",{{"nodename",lsum}},{{"nodename",lt3}});
      const std::string variance = scalarOp("variance","power",{{"nodename",lsum2}},{{"value",2.0}});
      const std::string a2 = scalarOp("a2","power",azimuthal,{{"value",2.0}});
      const std::string a22 = scalarOp("a22","power",azimuthal,{{"value",22.0}});
      const std::string at1 = scalarOp("at1","multiply",azimuthal,{{"value",.265}});
      const std::string at2 = scalarOp("at2","multiply",{{"nodename",a2}},{{"value",1.194}});
      const std::string at3 = scalarOp("at3","multiply",{{"nodename",a22}},{{"value",5.372}});
      const std::string asum = scalarOp("asum","add",{{"nodename",at1}},{{"nodename",at2}});
      const std::string asum2 = scalarOp("asum2","add",{{"nodename",asum}},{{"nodename",at3}});
      const char* outputs[3]={"roughness_R","roughness_TT","roughness_TRT"};
      const std::string ttScale = scalarOp("tt_scale2","multiply",{{"nodename",scaleTT}},{{"nodename",scaleTT}});
      const std::string trtScale = scalarOp("trt_scale2","multiply",{{"nodename",scaleTRT}},{{"nodename",scaleTRT}});
      const std::string ttVariance = scalarOp("tt_variance_scaled","multiply",{{"nodename",variance}},{{"nodename",ttScale}});
      const std::string trtVariance = scalarOp("trt_variance_scaled","multiply",{{"nodename",variance}},{{"nodename",trtScale}});
      const std::string values[3]={variance,ttVariance,trtVariance};
      for(int i=0;i<3;i++)runtimeNodes.push_back({{"name",name+"__"+outputs[i]},
        {"category","combine2"},{"type","vector2"},{"inputs",nlohmann::json::array({
          nlohmann::json{{"name","in1"},{"nodename",values[i]}},
          nlohmann::json{{"name","in2"},{"nodename",asum2}}})}});
      runtimeNodes.push_back({{"name",name},{"category","convert"},{"type","vector2"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in"},{"nodename",name+"__roughness_R"}}})}});
      continue;
    }
    if(cat=="chiang_hair_absorption_from_color"&&!name.empty()){
      const std::string result=name+"__absorption";
      runtimeNodes.push_back({{"name",result},{"category","chianghairabsorptioncore"},
          {"type","vector3"},{"inputs",nlohmann::json::array({
              inputNamed(node,"color",{{"value",nlohmann::json::array({1,1,1})}}),
              inputNamed(node,"azimuthal_roughness",{{"value",.2}})})}});
      runtimeNodes.push_back({{"name",name},{"category","convert"},{"type","vector3"},
          {"inputs",nlohmann::json::array({nlohmann::json{{"name","in"},{"nodename",result}}})}});
      continue;
    }
    if (cat == "randomcolor" && !name.empty()) {
      const nlohmann::json input=inputNamed(node,"in",{{"value",0}});
      const nlohmann::json seed=inputNamed(node,"seed",{{"value",0}});
      const char* labels[3]={"hue","saturation","brightness"};
      const double offsets[3]={413.3,1522.4,1813.8};
      const char* lows[3]={"huelow","saturationlow","brightnesslow"};
      const char* highs[3]={"huehigh","saturationhigh","brightnesshigh"};
      const double lowDefaults[3]={0.0,0.825,1.0};
      const double highDefaults[3]={1.0,1.0,1.0};
      std::string randomNames[3];
      for(int channel=0;channel<3;++channel){const std::string offset=name+"__seed_"+labels[channel]+"_offset";const std::string rounded=name+"__seed_"+labels[channel];randomNames[channel]=name+"__random_"+labels[channel];runtimeNodes.push_back({{"name",offset},{"category","add"},{"type","float"},{"inputs",nlohmann::json::array({renamedInput(seed,"in1"),nlohmann::json{{"name","in2"},{"value",offsets[channel]}}})}});runtimeNodes.push_back({{"name",rounded},{"category","ceil"},{"type","integer"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in"},{"nodename",offset}}})}});emitRandomFloat(randomNames[channel],input,nlohmann::json{{"nodename",rounded}},inputNamed(node,lows[channel],{{"value",lowDefaults[channel]}}),inputNamed(node,highs[channel],{{"value",highDefaults[channel]}}),true);}
      const std::string hsv=name+"__hsv";
      runtimeNodes.push_back({{"name",hsv},{"category","combine3"},{"type","color3"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"nodename",randomNames[0]}},nlohmann::json{{"name","in2"},{"nodename",randomNames[1]}},nlohmann::json{{"name","in3"},{"nodename",randomNames[2]}}})}});
      runtimeNodes.push_back({{"name",name},{"category","hsvtorgb"},{"type","color3"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in"},{"nodename",hsv}}})}});
      continue;
    }
    if (cat == "fractal2d" && !name.empty()) {
      const std::string st=name+"__st",core=name+"__core";
      nlohmann::json tc=inputNamed(node,"texcoord",{{"name","texcoord"},{"nodename",st}});
      if(JsonString(tc,"nodename")==st)
        runtimeNodes.push_back({{"name",st},{"category","texcoord"},{"type","vector2"},{"inputs",nlohmann::json::array()}});
      runtimeNodes.push_back({{"name",core},{"category","fractal2dcore"},{"type",type},{"inputs",nlohmann::json::array({renamedInput(tc,"texcoord"),renamedInput(inputNamed(node,"octaves",{{"value",3}}),"octaves"),renamedInput(inputNamed(node,"lacunarity",{{"value",2}}),"lacunarity"),renamedInput(inputNamed(node,"diminish",{{"value",0.5}}),"diminish")})}});
      runtimeNodes.push_back({{"name",name},{"category","multiply"},{"type",type},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"nodename",core}},renamedInput(inputNamed(node,"amplitude",{{"value",1}}),"in2")})}});
      continue;
    }
    if ((cat == "fractal3d" || cat == "fractal") && !name.empty()) {
      const std::string pos=name+"__position",core=name+"__core";
      nlohmann::json position=inputNamed(node,"position",{{"name","position"},{"nodename",pos}});
      if(JsonString(position,"nodename")==pos)
        runtimeNodes.push_back({{"name",pos},{"category","position"},{"type","vector3"},{"inputs",nlohmann::json::array()}});
      runtimeNodes.push_back({{"name",core},{"category","fractal3dcore"},{"type",type},{"inputs",nlohmann::json::array({renamedInput(position,"position"),renamedInput(inputNamed(node,"octaves",{{"value",3}}),"octaves"),renamedInput(inputNamed(node,"lacunarity",{{"value",2}}),"lacunarity"),renamedInput(inputNamed(node,"diminish",{{"value",0.5}}),"diminish")})}});
      runtimeNodes.push_back({{"name",name},{"category","multiply"},{"type",type},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"nodename",core}},renamedInput(inputNamed(node,"amplitude",{{"value",1}}),"in2")})}});
      continue;
    }
    if ((cat == "unifiednoise2d" || cat == "unifiednoise3d") && !name.empty()) {
      const bool d3=cat=="unifiednoise3d";const char* coordInput=d3?"position":"texcoord";
      const std::string coord=name+"__coord",applyFreq=name+"__freq",applyOffset=name+"__offset";
      nlohmann::json source=inputNamed(node,coordInput,{{"name",coordInput},{"nodename",coord}});
      if(JsonString(source,"nodename")==coord)runtimeNodes.push_back({{"name",coord},{"category",d3?"position":"texcoord"},{"type",d3?"vector3":"vector2"},{"inputs",nlohmann::json::array()}});
      runtimeNodes.push_back({{"name",applyFreq},{"category","multiply"},{"type",d3?"vector3":"vector2"},{"inputs",nlohmann::json::array({renamedInput(source,"in1"),renamedInput(inputNamed(node,"freq",{{"value",d3?nlohmann::json::array({1,1,1}):nlohmann::json::array({1,1})}}),"in2")})}});
      runtimeNodes.push_back({{"name",applyOffset},{"category","add"},{"type",d3?"vector3":"vector2"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"nodename",applyFreq}},renamedInput(inputNamed(node,"offset",{{"value",d3?nlohmann::json::array({0,0,0}):nlohmann::json::array({0,0})}}),"in2")})}});
      const std::string jitterMinus=name+"__jitter_minus_one",angle=name+"__jitter_angle",jittered=name+"__jittered";
      const nlohmann::json jitter=inputNamed(node,"jitter",{{"value",1}});
      runtimeNodes.push_back({{"name",jitterMinus},{"category","subtract"},{"type","float"},{"inputs",nlohmann::json::array({renamedInput(jitter,"in1"),nlohmann::json{{"name","in2"},{"value",1}}})}});
      runtimeNodes.push_back({{"name",angle},{"category","multiply"},{"type","float"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"nodename",jitterMinus}},nlohmann::json{{"name","in2"},{"value",90000}}})}});
      nlohmann::json rotateInputs=nlohmann::json::array({nlohmann::json{{"name","in"},{"nodename",applyOffset}},nlohmann::json{{"name","amount"},{"nodename",angle}}});
      if(d3)rotateInputs.push_back(nlohmann::json{{"name","axis"},{"value",nlohmann::json::array({0.1,1,0})}});
      runtimeNodes.push_back({{"name",jittered},{"category",d3?"rotate3d":"rotate2d"},{"type",d3?"vector3":"vector2"},{"inputs",std::move(rotateInputs)}});
      const std::string perlin=name+"__perlin",cell=name+"__cell",worley=name+"__worley",fractal=name+"__fractal";
      runtimeNodes.push_back({{"name",perlin},{"category",d3?"noise3d":"noise2d"},{"type","float"},{"inputs",nlohmann::json::array({nlohmann::json{{"name",coordInput},{"nodename",jittered}},nlohmann::json{{"name","amplitude"},{"value",0.5}},nlohmann::json{{"name","pivot"},{"value",0.5}}})}});
      runtimeNodes.push_back({{"name",cell},{"category",d3?"cellnoise3d":"cellnoise2d"},{"type","float"},{"inputs",nlohmann::json::array({nlohmann::json{{"name",coordInput},{"nodename",jittered}}})}});
      runtimeNodes.push_back({{"name",worley},{"category",d3?"worleynoise3d":"worleynoise2d"},{"type","float"},{"inputs",nlohmann::json::array({nlohmann::json{{"name",coordInput},{"nodename",applyOffset}},renamedInput(jitter,"jitter"),renamedInput(inputNamed(node,"style",{{"value",0}}),"style")})}});
      std::string fractalPosition=jittered;
      if(!d3){const std::string x=name+"__x",y=name+"__y";fractalPosition=name+"__fractal_position";runtimeNodes.push_back({{"name",x},{"category","extract"},{"type","float"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in"},{"nodename",applyOffset}},nlohmann::json{{"name","index"},{"value",0}}})}});runtimeNodes.push_back({{"name",y},{"category","extract"},{"type","float"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in"},{"nodename",applyOffset}},nlohmann::json{{"name","index"},{"value",1}}})}});runtimeNodes.push_back({{"name",fractalPosition},{"category","combine3"},{"type","vector3"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","in1"},{"nodename",x}},nlohmann::json{{"name","in2"},{"nodename",y}},nlohmann::json{{"name","in3"},{"nodename",angle}}})}});}
      runtimeNodes.push_back({{"name",fractal},{"category","fractal3dcore"},{"type","float"},{"inputs",nlohmann::json::array({nlohmann::json{{"name","position"},{"nodename",fractalPosition}},renamedInput(inputNamed(node,"octaves",{{"value",3}}),"octaves"),renamedInput(inputNamed(node,"lacunarity",{{"value",2}}),"lacunarity"),renamedInput(inputNamed(node,"diminish",{{"value",0.5}}),"diminish")})}});
      const std::string selected=name+"__selected";emitSwitch4(selected,"float",inputNamed(node,"type",{{"value",0}}),{perlin,cell,worley,fractal});
      emitUnifiedRange(name,selected,inputNamed(node,"outmin",{{"value",0}}),inputNamed(node,"outmax",{{"value",1}}),inputNamed(node,"clampoutput",{{"value",true}}));
      continue;
    }
    // Closure nodes reached from terminal BSDF/EDF/VDF inputs were expanded
    // above into ordinary scalar/color utility nodes and renderer lanes.
    if (closureLanes.find(name) != closureLanes.end()) continue;
    runtimeNodes.push_back(node);
  }
  if (!PackMaterialXGraphRuntimePhase(j, ng, runtimeNodes, closureLanes, &graph, err))
    return false;
  mat->materialXGraph = std::move(graph);
  return true;
}

}  // namespace lusdview
