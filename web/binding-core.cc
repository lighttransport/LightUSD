// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
//
// Lean Emscripten binding for the core + Tydra render path.
// This intentionally avoids the lightusd_legacy_static library and exposes the
// RenderStream contract consumed by web/js/src/lightusd/LightUSDLoader.js for
// first-stage `backend=core` browser coverage.

#include <new>
#include "binding-core-api.h"
#include "usdz/material-optimize.hh"
#include "usdz/material-atlas.hh"
#include "usdz/geometry-optimize.hh"
#include "binding-core-udim.hh"
#include "binding-core-assets.hh"
#include "binding-core-layer.hh"
#include "binding-core-render.hh"
#include "binding-core-common.hh"
#include <emscripten/emscripten.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iomanip>
#include <iterator>
#include <limits>
#include <map>
#include <set>
#include <cmath>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "diff/layer-diff.hh"
#include "../src/pcp/layer-registry.hh"
#include "pipeline/flatten.hh"
#include "crate/crate-reader.hh"

#include "core/minijson.hh"
#include "binding-core-scene.hh"
#include "load-usd.hh"
#include "resolver/asset-resolver.hh"
#include "writer/usdc-writer.hh"
#include "writer/usdz-writer.hh"
#include "schema/geom-mesh.hh"
#include "schema/geom-xform.hh"
#include "schema/color-space.hh"
#include "schema/usd-shade.hh"
#include "stage/stage.hh"
#include "writer/usda-writer.hh"
#include "writer/usdc-writer.hh"
#include "writer/usdz-writer.hh"
#include "writer/value-printer.hh"
#include "tydra/render-converter.hh"
#include "../src/tydra/render-data.hh"
#include "tydra/render-extract.hh"
#include "../src/tydra/urdf-to-usd.hh"

namespace tn = lightusd;
namespace tr = lightusd::tydra;
using lightusd::web_core::PropertyConnections;
using lightusd::web_core::ConnectionPrimPath;
using lightusd::web_core::BuildNodeGraphJson;
using lightusd::web_core::CanonicalMaterialGraph;
using lightusd::web_core::AppendPhysicsPrimJSON;

using namespace lightusd::web_core;
#include "binding-core-flatten.hh"

class USDZConverterNative {
 public:
  USDZConverterNative() = default;

  std::string error() const { return error_; }
  std::string warn() const { return warn_; }

  void clearURDFMeshBuffers() { urdf_mesh_buffers_.clear(); mesh_bytes_ = 0; }

  bool setMeshBuffer(const std::string& name,
                     const float* positions, uint32_t position_count,
                     const float* normals, uint32_t normal_count,
                     const float* uvs, uint32_t uv_count,
                     const uint32_t* indices, uint32_t index_count) {
    return setURDFMeshBuffer(name, positions, position_count, normals,
                             normal_count, uvs, uv_count, indices, index_count);
  }

  bool createURDFPhysicsScene(const std::string& robot_json) {
    if (!canReplaceRootBytes_(robot_json.size())) return false;
    tn::Stage stage;
    std::string warn;
    std::string err;
    if (!tr::ConvertURDFJsonToUSDStage(robot_json, &urdf_mesh_buffers_,
                                       &stage, &warn, &err)) {
      warn_ = std::move(warn);
      error_ = err.empty() ? "URDF/MJCF conversion failed" : std::move(err);
      has_stage_ = false;
      return false;
    }
    stage_ = std::move(stage);
    root_bytes_ = robot_json.size();
    warn_ = std::move(warn);
    error_.clear();
    has_stage_ = true;
    return true;
  }

  bool loadFromBinary(const uint8_t* bytes, uint32_t size,
                      const std::string& filename) {
    if (!canReplaceRootBytes_(size)) return false;
    std::string input;
    if (size) input.assign(reinterpret_cast<const char*>(bytes), size);
    tn::LoadUSDOptions options;
    options.usda_options.parse_options.enable_usda_lazy_arrays = true;
    tn::Stage stage;
    std::string warn;
    std::string err;
    if (!tn::LoadUSDFromMemoryOwned(std::move(input), &stage, options,
                                    &warn, &err)) {
      error_ = err.empty() ? "Failed to load " + filename : std::move(err);
      warn_ = std::move(warn);
      has_stage_ = false;
      return false;
    }
    stage_ = std::move(stage);
    root_bytes_ = size;
    warn_ = std::move(warn);
    error_.clear();
    has_stage_ = true;
    return true;
  }

  bool setAsset(const std::string& name, const uint8_t* bytes, uint32_t size) {
    const auto existing = assets_.find(name);
    const size_t old_size = existing == assets_.end() ? 0 : existing->second.size();
    const size_t retained = asset_bytes_ - old_size;
    if (retained > max_asset_bytes_ || size > max_asset_bytes_ - retained) {
      error_ = "Packaged assets exceed configured aggregate byte limit";
      return false;
    }
    if (!canReplaceRetainedPayload_(old_size, size)) return false;
    std::vector<uint8_t> replacement;
    if (size) replacement.assign(bytes, bytes + size);
    assets_[name] = std::move(replacement);
    asset_bytes_ = retained + size;
    error_.clear();
    return true;
  }

  int preflightAsset(const std::string& name, uint32_t size) {
    const auto existing = assets_.find(name);
    const size_t old_size = existing == assets_.end() ? 0 : existing->second.size();
    const size_t retained = asset_bytes_ - old_size;
    if (retained > max_asset_bytes_ || size > max_asset_bytes_ - retained) {
      error_ = "Packaged assets exceed configured aggregate byte limit";
      return -1;
    }
    if (!canReplaceRetainedPayload_(old_size, size)) return -1;
    error_.clear();
    return 0;
  }
  int preflightAsset(const uint8_t* name, uint32_t name_size,
                     uint32_t size) {
    if (name_size && !name) {
      error_ = "Invalid packaged asset name";
      return -1;
    }
    const std::string key = name_size
        ? std::string(reinterpret_cast<const char*>(name), name_size)
        : std::string();
    return preflightAsset(key, size);
  }

  int setMaxAssetBytes(uint32_t limit) {
    if (limit == 0 || limit > (uint32_t{1} << 30) || limit < asset_bytes_) {
      error_ = "Asset byte limit is invalid or below retained payload bytes";
      return -1;
    }
    max_asset_bytes_ = limit;
    error_.clear();
    return 0;
  }
  uint32_t maxAssetBytes() const { return max_asset_bytes_; }
  uint32_t assetBytes() const { return static_cast<uint32_t>(asset_bytes_); }

  int setMaxRetainedPayloadBytes(uint32_t limit) {
    if (limit == 0 || limit > (uint32_t{1} << 30) ||
        retainedPayloadBytes() > limit) {
      error_ = "Retained payload limit is invalid or below current payload bytes";
      return -1;
    }
    max_retained_payload_bytes_ = limit;
    error_.clear();
    return 0;
  }
  uint32_t maxRetainedPayloadBytes() const { return max_retained_payload_bytes_; }
  uint32_t retainedPayloadBytes() const {
    return static_cast<uint32_t>(root_bytes_ + asset_bytes_ + mesh_bytes_);
  }
  int preflightRoot(uint32_t size) {
    return canReplaceRootBytes_(size) ? 0 : -1;
  }

  int setMaxMeshBytes(uint32_t limit) {
    if (limit == 0 || limit > (uint32_t{1} << 30) || limit < mesh_bytes_) {
      error_ = "Mesh byte limit is invalid or below retained payload bytes";
      return -1;
    }
    max_mesh_bytes_ = limit;
    error_.clear();
    return 0;
  }
  uint32_t maxMeshBytes() const { return max_mesh_bytes_; }
  uint32_t meshBytes() const { return static_cast<uint32_t>(mesh_bytes_); }
  int preflightMesh(const uint8_t* name, uint32_t name_size,
                    uint32_t position_count, uint32_t normal_count,
                    uint32_t uv_count, uint32_t index_count) {
    if (name_size && !name) {
      error_ = "Invalid mesh name";
      return -1;
    }
    const std::string key = name_size
        ? std::string(reinterpret_cast<const char*>(name), name_size)
        : std::string();
    return preflightMesh(key, position_count, normal_count, uv_count,
                         index_count);
  }

  bool setUSDCExportLimitMB(int file_size_mb, int memory_mb) {
    usdc_max_file_size_bytes_ = file_size_mb > 0
        ? static_cast<uint64_t>(file_size_mb) * (uint64_t{1} << 20) : 0;
    usdc_max_memory_bytes_ = memory_mb > 0
        ? static_cast<uint64_t>(memory_mb) * (uint64_t{1} << 20) : 0;
    return true;
  }

  std::string extractPhysicsSceneJSON() {
    if (!has_stage_) {
      error_ = "No stage loaded";
      return std::string();
    }
    lightusd::minijson::Value root;
    root["name"] = stage_.GetMeta().defaultPrim;
    root["upAxis"] = stage_.GetMeta().upAxis;
    root["prims"] = lightusd::minijson::Value::array();
    for (const tn::UsdPrim& prim : stage_.GetRootPrims()) {
      AppendPhysicsPrimJSON(prim, &root["prims"]);
    }
    error_.clear();
    return root.dump();
  }

  std::string exportAsUSDA() {
    if (!has_stage_) {
      error_ = "No stage loaded";
      return std::string();
    }
    std::string output = tn::WriteUSDAToString(stage_);
    if (output.empty()) error_ = "USDA export failed";
    else error_.clear();
    return output;
  }

  bool exportAsUSDC(std::vector<uint8_t>* output) {
    if (!has_stage_) {
      error_ = "No stage loaded";
      return false;
    }
    tn::USDCWriteOptions options;
    options.crate_options.max_file_size_bytes = usdc_max_file_size_bytes_;
    options.crate_options.max_memory_bytes = usdc_max_memory_bytes_;
    tn::USDCWriteResult result = tn::WriteUSDCToMemory(*output, stage_, options);
    if (!result.success) {
      error_ = result.error.empty() ? "USDC export failed" : result.error;
      return false;
    }
    error_.clear();
    return true;
  }

  bool exportAsUSDZ(std::vector<uint8_t>* output, bool usda_root = false) {
    if (!has_stage_) {
      error_ = "No stage loaded";
      return false;
    }
    return exportAsUSDZFrom_(stage_, assets_, output, usda_root);
  }

  bool exportConfiguredJSON(const uint8_t* data, uint32_t size) {
    lightusd::minijson::Value config;
    if (!data || size == 0 || size > max_retained_payload_bytes_ ||
        !lightusd::minijson::Parse(
            std::string(reinterpret_cast<const char*>(data), size), &config) ||
        !config.is_object()) {
      error_ = "Invalid converter export options";
      return false;
    }
    for (const char* key : {"optimizeMaterials", "optimizeGeometry", "rootLayerFormat"}) {
      const auto* value = config.find(key);
      if (value && !value->is_string()) {
        error_ = "Converter export modes must be strings";
        return false;
      }
    }
    const auto* arkit_value = config.find("arkitCompatible");
    if (arkit_value && !arkit_value->is_boolean()) {
      error_ = "ARKit compatibility must be a boolean";
      return false;
    }
    const bool arkit = arkit_value && arkit_value->get_bool();
    const std::string material = config.value("optimizeMaterials", std::string("off"));
    const std::string geometry = config.value("optimizeGeometry", std::string("off"));
    const std::string format = config.value("rootLayerFormat", std::string("usdc"));
    if ((material != "off" && material != "dedupe" && material != "preview" && material != "atlas") ||
        (geometry != "off" && geometry != "mergeMeshes") ||
        (format != "usda" && format != "usdc")) {
      error_ = "Unsupported converter export option";
      return false;
    }
    lightusd::usdz::MeshMergeOptions merge;
    const std::pair<const char*, size_t*> limits[] = {
      {"meshMergeMaxInputFaces", &merge.max_input_faces},
      {"meshMergeMaxInputPoints", &merge.max_input_points},
      {"meshMergeMaxAggregateFaces", &merge.max_aggregate_faces},
      {"meshMergeMinGroupSize", &merge.min_group_size}};
    for (const auto& limit : limits) {
      const auto* value = config.find(limit.first);
      if (!value) continue;
      const double number = value->get<double>();
      if (!value->is_number() || !std::isfinite(number) || number < 1 ||
          number > 2147483647 || std::floor(number) != number) {
        error_ = "Mesh merge limits must be positive bounded integers";
        return false;
      }
      *limit.second = static_cast<size_t>(number);
    }
    if (merge.min_group_size < 2) {
      error_ = "Mesh merge minimum group size must be at least two";
      return false;
    }
    merge.memory_budget_bytes = max_retained_payload_bytes_;
    lightusd::usdz::MaterialAtlasOptions atlas;
    if (material == "atlas") {
      const std::pair<const char*, int*> limits[] = {
          {"materialAtlasSize", &atlas.edge},
          {"materialAtlasTileSize", &atlas.tile},
          {"materialAtlasPadding", &atlas.padding},
          {"materialAtlasMinGroupSize", &atlas.minimum}};
      for (const auto& limit : limits) {
        const auto* value = config.find(limit.first);
        if (!value) continue;
        const double number = value->is_number() ? value->get<double>() : -1;
        if (!std::isfinite(number) || number < 0 || number > 32768 ||
            std::floor(number) != number) {
          error_ = "Material atlas options must be bounded integers";
          return false;
        }
        *limit.second = static_cast<int>(number);
      }
    }
    const auto* remap = config.find("remap");
    const std::string json = remap ? remap->dump() : "{}";
    return exportAsUSDZWithRemapJSON(
        reinterpret_cast<const uint8_t*>(json.data()),
        static_cast<uint32_t>(json.size()), format == "usda" && !arkit, material != "off",
        geometry == "mergeMeshes" ? &merge : nullptr, material == "preview" || material == "atlas", arkit,
        material == "atlas" ? &atlas : nullptr);
  }

  bool exportAsUSDZWithRemapJSON(const uint8_t* data, uint32_t size,
                                 bool usda_root, bool dedupe = false,
                                 const lightusd::usdz::MeshMergeOptions* merge = nullptr, bool preview = false, bool arkit = false,
                                 const lightusd::usdz::MaterialAtlasOptions* atlas = nullptr) {
    if (!has_stage_) {
      error_ = "No stage loaded";
      return false;
    }
    if ((!data && size) || size > max_retained_payload_bytes_) {
      error_ = "Invalid asset path remap input";
      return false;
    }
    lightusd::minijson::Value parsed;
    lightusd::minijson::ParseOptions parse_options;
    parse_options.reject_duplicate_keys = false;
    if (!lightusd::minijson::Parse(
            size ? std::string(reinterpret_cast<const char*>(data), size)
                 : std::string("{}"),
            &parsed, nullptr, parse_options) || !parsed.is_object()) {
      error_ = "Asset path remap must be a JSON object of strings";
      return false;
    }
    std::map<std::string, std::string> remap;
    const auto* members = parsed.object_items();
    if (!members) {
      error_ = "Asset path remap must be a JSON object";
      return false;
    }
    size_t remap_bytes = 0;
    for (const auto& member : *members) {
      const std::string* replacement = member.value().string_ptr();
      if (member.key.empty() || !replacement ||
          member.key.find('\0') != std::string::npos ||
          replacement->find('\0') != std::string::npos ||
          member.key.size() > (1u << 20) || replacement->size() > (1u << 20)) {
        error_ = "Asset remap keys must be non-empty and paths must be bounded";
        return false;
      }
      const size_t pair_bytes = member.key.size() + replacement->size();
      if (pair_bytes > max_retained_payload_bytes_ ||
          remap_bytes > max_retained_payload_bytes_ - pair_bytes) {
        error_ = "Asset path remap exceeds aggregate input byte limit";
        return false;
      }
      remap_bytes += pair_bytes;
      remap.emplace(member.key, *replacement);
    }

    // Selecting only a root format needs no clone or renamed asset map. Keep
    // the direct export contract when callers cap retained input at its size.
    if (remap.empty() && !dedupe && !merge && !arkit)
      return exportData(3, usda_root ? 1 : 0);

    size_t estimated_working_set = stage_.GetMemoryUsage();
    const size_t working_budget = max_retained_payload_bytes_;
    const auto charge = [&](size_t bytes) {
      if (estimated_working_set > working_budget ||
          bytes > working_budget - estimated_working_set) {
        return false;
      }
      estimated_working_set += bytes;
      return true;
    };
    // The remap export keeps the original stage/assets alive while cloning the
    // stage and constructing a renamed asset map for the writer.
    if (!charge(asset_bytes_) || !charge(mesh_bytes_) ||
        !charge(asset_bytes_) || !charge(remap_bytes)) {
      error_ = "USDZ remap working set exceeds configured retained-payload limit";
      return false;
    }

    tn::Stage remapped = stage_.Clone();
    tn::Layer* root = remapped.GetRootLayer();
    if (arkit) {
      remapped.GetMeta().upAxis = "Y";
      remapped.GetMeta().upAxis_set = true;
      if (root) {
        root->meta().upAxis = "Y";
        root->meta().upAxis_set = true;
      }
    }
    std::map<std::string, std::vector<uint8_t>> generated;
    if (dedupe && root) lightusd::usdz::DedupeMaterials(root, preview);
    if (atlas && root) {
      auto options = *atlas;
      options.memory_budget = working_budget - estimated_working_set;
      const lightusd::udim::Fetch fetch = [&](const std::string& path,
          std::vector<uint8_t>* bytes, std::string* message, size_t limit) {
        const auto found = assets_.find(path);
        if (found == assets_.end() || found->second.size() > limit) {
          *message = "missing image or image exceeds budget: " + path;
          return false;
        }
        *bytes = found->second;
        return true;
      };
      if (!lightusd::usdz::BakeMaterialAtlases(*root, options, fetch, &generated,
                                               &warn_, &error_)) return false;
    }
    if (merge && !lightusd::usdz::MergeMeshes(&remapped, *merge, nullptr, &warn_, &error_))
      return false;
    if (root) {
      for (size_t i = 0; i < root->prim_count(); ++i) {
        if (tn::PrimSpec* prim = root->prim(static_cast<uint32_t>(i))) {
          prim->remap_asset_paths(remap);
        }
      }
    }
    auto remapped_assets = std::move(generated);
    for (const auto& asset : assets_) {
      const auto mapped = remap.find(asset.first);
      const std::string& name = mapped == remap.end() ? asset.first : mapped->second;
      if (!remapped_assets.emplace(name, asset.second).second) {
        error_ = "Asset path remap creates duplicate packaged asset names";
        return false;
      }
    }
    export_data_.clear();
    if (!exportAsUSDZFrom_(remapped, remapped_assets, &export_data_, usda_root)) {
      export_data_.clear();
      return false;
    }
    if (export_data_.size() >
        static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
      error_ = "USDZ output exceeds 2 GiB";
      export_data_.clear();
      return false;
    }
    return true;
  }

 private:
  bool exportAsUSDZFrom_(
      tn::Stage& stage,
      const std::map<std::string, std::vector<uint8_t>>& assets,
      std::vector<uint8_t>* output, bool usda_root) {
    tn::USDZWriteOptions usdz_options;
    usdz_options.max_file_size_bytes = usdc_max_file_size_bytes_;
    usdz_options.max_memory_bytes = usdc_max_memory_bytes_;
    tn::USDZWriteResult result;
    if (usda_root) {
      const std::string usda = tn::WriteUSDAToString(stage);
      if (usda.empty()) {
        error_ = "USDA export failed";
        return false;
      }
      result = tn::WriteUSDZFromUSDAAndAssetsToMemory(
          *output, reinterpret_cast<const uint8_t*>(usda.data()), usda.size(),
          assets, usdz_options);
    } else {
      std::vector<uint8_t> usdc;
      tn::USDCWriteOptions usdc_options;
      usdc_options.crate_options.max_file_size_bytes = usdc_max_file_size_bytes_;
      usdc_options.crate_options.max_memory_bytes = usdc_max_memory_bytes_;
      tn::USDCWriteResult usdc_result =
          tn::WriteUSDCToMemory(usdc, stage, usdc_options);
      if (!usdc_result.success) {
        error_ = usdc_result.error.empty() ? "USDC export failed"
                                           : usdc_result.error;
        return false;
      }
      result = tn::WriteUSDZFromUSDCAndAssetsToMemory(
          *output, usdc.data(), usdc.size(), assets, usdz_options);
    }
    if (!result.success) {
      error_ = result.error.empty() ? "USDZ export failed" : result.error;
      return false;
    }
    error_.clear();
    return true;
  }

 public:

  bool exportData(uint8_t kind, uint8_t root_format = 0) {
    export_data_.clear();
    if (kind == 0 || kind == 1) {
      const std::string output = kind == 0 ? extractPhysicsSceneJSON()
                                            : exportAsUSDA();
      if (!error_.empty()) return false;
      if (output.size() > static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
        error_ = "Converter output exceeds 2 GiB";
        return false;
      }
      export_data_.assign(output.begin(), output.end());
      return true;
    }
    const bool ok = kind == 2 ? exportAsUSDC(&export_data_)
        : exportAsUSDZ(&export_data_, kind == 3 && root_format == 1);
    if (!ok) {
      export_data_.clear();
      return false;
    }
    if (export_data_.size() >
        static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
      error_ = "Converter output exceeds 2 GiB";
      export_data_.clear();
      return false;
    }
    return true;
  }
  const std::vector<uint8_t>& exportBytes() const { return export_data_; }

  int udimLayer(bool apply, const uint8_t* input, uint32_t size) {
    if (!has_stage_ || !stage_.GetRootLayer()) { error_ = "No layer loaded"; return -1; }
    udim_json_ = lightusd::web_core::UDIMLayerJSON(*stage_.GetRootLayer(), apply,
        size ? std::string(reinterpret_cast<const char*>(input), size) : std::string());
    return static_cast<int>(udim_json_.size());
  }
  int udimCopy(uint8_t* out, uint32_t cap) const {
    if (out && cap >= udim_json_.size()) std::memcpy(out, udim_json_.data(), udim_json_.size());
    return static_cast<int>(udim_json_.size());
  }
  bool rewriteRoot(const uint8_t* bytes, uint32_t size,
                   const lightusd_wasm_rewrite_options& options,
                   lightusd_wasm_rewrite_info* out) {
    error_.clear();
    warn_.clear();
    rewrite_data_.clear();
    out->format = options.format;
    out->data_size = 0;
    out->reserved = 0;
    out->token_count = 0;
    out->path_count = 0;
    out->spec_count = 0;
    std::string input;
    if (size) input.assign(reinterpret_cast<const char*>(bytes), size);

    tn::Stage stage;
    tn::LoadUSDOptions load_opts;
    load_opts.usda_options.parse_options.enable_usda_lazy_arrays =
        options.usda_lazy != 0;
    // Zero retains finite library defaults, matching the historical sentinel.
    if (options.max_memory > 0) {
      const size_t limit = static_cast<size_t>(options.max_memory);
      load_opts.limits.max_input_bytes = limit;
      load_opts.limits.max_asset_bytes = limit;
      load_opts.limits.max_resident_bytes = limit;
    }

    const bool ok = tn::LoadUSDFromMemoryOwned(
        std::move(input), &stage, load_opts, &warn_, &error_);
    if (!ok) {
      if (error_.empty()) error_ = "core USD load failed";
      return false;
    }

    if (options.format == 1) {
      std::string text = tn::WriteUSDAToString(stage);
      if (text.size() > static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
        error_ = "USDA rewrite output exceeds 2 GiB";
        return false;
      }
      rewrite_data_.assign(text.begin(), text.end());
      out->data_size = static_cast<uint32_t>(rewrite_data_.size());
      return true;
    }

    tn::USDCWriteOptions write_options;
    write_options.crate_options.max_file_size_bytes = usdc_max_file_size_bytes_;
    write_options.crate_options.max_memory_bytes = usdc_max_memory_bytes_;
    tn::USDCWriteResult wr =
        tn::WriteUSDCToMemory(rewrite_data_, stage, write_options);
    if (!wr.success) {
      error_ = wr.error.empty() ? "core USDC write failed" : wr.error;
      rewrite_data_.clear();
      return false;
    }
    if (rewrite_data_.size() >
        static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
      error_ = "USDC rewrite output exceeds 2 GiB";
      rewrite_data_.clear();
      return false;
    }
    out->data_size = static_cast<uint32_t>(rewrite_data_.size());
    out->token_count = static_cast<double>(wr.token_count);
    out->path_count = static_cast<double>(wr.path_count);
    out->spec_count = static_cast<double>(wr.spec_count);
    return true;
  }

  std::string udim_json_;
  const std::vector<uint8_t>& rewriteData() const { return rewrite_data_; }

 private:
  bool setURDFMeshBuffer(const std::string& name,
                         const float* positions, uint32_t position_count,
                         const float* normals, uint32_t normal_count,
                         const float* uvs, uint32_t uv_count,
                         const uint32_t* indices, uint32_t index_count) {
    if (preflightMesh(name, position_count, normal_count, uv_count,
                      index_count) != 0) return false;
    for (uint32_t i = 0; i < index_count; ++i) {
      if (indices[i] > static_cast<uint32_t>(INT32_MAX)) {
        error_ = "Mesh index exceeds int32 range";
        return false;
      }
    }
    tr::URDFMeshBuffer buffer;
    if (position_count) buffer.positions.assign(positions, positions + position_count);
    if (normal_count) buffer.normals.assign(normals, normals + normal_count);
    if (uv_count) buffer.uvs.assign(uvs, uvs + uv_count);
    buffer.indices.reserve(index_count);
    for (uint32_t i = 0; i < index_count; ++i) {
      buffer.indices.push_back(static_cast<int32_t>(indices[i]));
    }
    if (buffer.positions.size() < 9 || buffer.positions.size() % 3 != 0) {
      error_ = "Mesh positions must contain at least three xyz points";
      return false;
    }
    if (!buffer.normals.empty() &&
        buffer.normals.size() != buffer.positions.size()) {
      error_ = "Mesh normals length must match positions length";
      return false;
    }
    if (!buffer.uvs.empty() &&
        buffer.uvs.size() != (buffer.positions.size() / 3) * 2) {
      error_ = "Mesh UV length must equal vertex count * 2";
      return false;
    }
    if (!buffer.indices.empty() && buffer.indices.size() % 3 != 0) {
      error_ = "Mesh indices must contain triangles";
      return false;
    }
    const auto existing = urdf_mesh_buffers_.find(name);
    const uint64_t old_size = existing == urdf_mesh_buffers_.end()
        ? 0 : meshBufferBytes_(existing->second);
    const uint64_t new_size = meshBufferBytes_(buffer);
    urdf_mesh_buffers_[name] = std::move(buffer);
    mesh_bytes_ = mesh_bytes_ - old_size + new_size;
    error_.clear();
    return true;
  }

  bool canReplaceRetainedPayload_(uint64_t old_size, uint64_t new_size) {
    const uint64_t retained = root_bytes_ + asset_bytes_ + mesh_bytes_;
    if (old_size > retained || retained - old_size > max_retained_payload_bytes_ ||
        new_size > max_retained_payload_bytes_ - (retained - old_size)) {
      error_ = "Payload exceeds configured aggregate retained byte limit";
      return false;
    }
    return true;
  }

  bool canReplaceRootBytes_(uint64_t new_size) {
    if (new_size > (uint32_t{1} << 30) ||
        !canReplaceRetainedPayload_(root_bytes_, new_size)) {
      if (error_.empty()) error_ = "Root input exceeds 1 GiB limit";
      return false;
    }
    return true;
  }

  uint64_t meshBufferBytes_(const tr::URDFMeshBuffer& buffer) const {
    return (static_cast<uint64_t>(buffer.positions.size()) +
            buffer.normals.size() + buffer.uvs.size() +
            buffer.indices.size()) * sizeof(uint32_t);
  }

  int preflightMesh(const std::string& name, uint32_t position_count,
                    uint32_t normal_count, uint32_t uv_count,
                    uint32_t index_count) {
    if (name.empty()) {
      error_ = "setVisualMesh/setCollisionMesh requires a non-empty name";
      return -1;
    }
    if (position_count < 9 || position_count % 3 != 0) {
      error_ = "Mesh positions must contain at least three xyz points";
      return -1;
    }
    if (normal_count != 0 && normal_count != position_count) {
      error_ = "Mesh normals length must match positions length";
      return -1;
    }
    if (uv_count != 0 && uv_count != (position_count / 3) * 2) {
      error_ = "Mesh UV length must equal vertex count * 2";
      return -1;
    }
    if (index_count % 3 != 0) {
      error_ = "Mesh indices must contain triangles";
      return -1;
    }
    const auto existing = urdf_mesh_buffers_.find(name);
    const uint64_t old_size = existing == urdf_mesh_buffers_.end()
        ? 0 : meshBufferBytes_(existing->second);
    const uint64_t retained = mesh_bytes_ - old_size;
    const uint64_t new_size =
        (static_cast<uint64_t>(position_count) + normal_count + uv_count +
         index_count) * sizeof(uint32_t);
    if (retained > max_mesh_bytes_ || new_size > max_mesh_bytes_ - retained) {
      error_ = "URDF mesh buffers exceed configured aggregate byte limit";
      return -1;
    }
    if (!canReplaceRetainedPayload_(old_size, new_size)) return -1;
    error_.clear();
    return 0;
  }

  std::string error_;
  std::string warn_;
  std::vector<uint8_t> rewrite_data_;
  std::vector<uint8_t> export_data_;
  uint64_t usdc_max_file_size_bytes_{0};
  uint64_t usdc_max_memory_bytes_{0};
  uint32_t max_mesh_bytes_{uint32_t{1} << 29};
  uint64_t mesh_bytes_{0};
  uint64_t root_bytes_{0};
  tn::Stage stage_;
  bool has_stage_ = false;
  std::map<std::string, tr::URDFMeshBuffer> urdf_mesh_buffers_;
  std::map<std::string, std::vector<uint8_t>> assets_;
  uint32_t max_asset_bytes_{uint32_t{1} << 29};
  size_t asset_bytes_{0};
  uint32_t max_retained_payload_bytes_{uint32_t{1} << 30};
};



// Pre-composition layer diff, retaining the JS result fields as JSON.
static std::string usddiffJson(const uint8_t* left, size_t left_size,
                               const std::string& left_name,
                               const uint8_t* right, size_t right_size,
                               const std::string& right_name,
                               const lightusd_wasm_diff_options& options) {
  lightusd::minijson::Value result;
  tn::DiffOptions diff_opts;
  if (options.ulps >= 0) {
    diff_opts.floatUlps = static_cast<uint32_t>(options.ulps);
    diff_opts.doubleUlps = static_cast<uint64_t>(options.ulps);
  }
  diff_opts.absEps = options.abs_eps;
  diff_opts.compareMetadata = options.compare_metadata != 0;
  diff_opts.fuzzyAssetPaths = options.fuzzy_asset_paths != 0;

  std::string warn, err;
  std::shared_ptr<tn::Layer> lhs = tn::pcp::LoadLayerFromMemory(
      left_name, left, left_size, &warn, &err);
  if (!lhs) {
    result["success"] = false;
    result["error"] = "Error loading " + left_name + ": " + err;
    return result.dump();
  }
  err.clear();
  std::shared_ptr<tn::Layer> rhs = tn::pcp::LoadLayerFromMemory(
      right_name, right, right_size, &warn, &err);
  if (!rhs) {
    result["success"] = false;
    result["error"] = "Error loading " + right_name + ": " + err;
    return result.dump();
  }

  std::unordered_map<std::string, tn::PrimSpecDiff> prim_diffs;
  std::unordered_map<std::string, tn::PropDiff> property_diffs;
  tn::LayerMetaDiff layer_meta_diff;
  tn::Diff(*lhs, *rhs, prim_diffs, property_diffs, diff_opts,
           &layer_meta_diff);
  const bool has_diffs = !prim_diffs.empty() || !property_diffs.empty() ||
                         layer_meta_diff.changed();
  result["success"] = true;
  result["hasDiffs"] = has_diffs;
  if (!warn.empty()) result["warn"] = warn;
  if (options.format == 0 || options.format == 2) {
    result["text"] = has_diffs
        ? tn::DiffToText(*lhs, *rhs, left_name, right_name, diff_opts)
        : std::string("No differences found.\n");
  }
  if (options.format == 1 || options.format == 2) {
    result["json"] = tn::DiffToJSON(*lhs, *rhs, left_name, right_name,
                                     diff_opts);
  }
  return result.dump();
}

// Direct C dispatch: one compiled call boundary, no class_/function binding
// templates or per-signature invoker registration.
namespace lightusd {
namespace web_core {
int ConverterUDIM(void* object, bool apply, const uint8_t* data, uint32_t size) {
  return static_cast<USDZConverterNative*>(object)->udimLayer(apply, data, size);
}
int ConverterUDIMCopy(void* object, uint8_t* out, uint32_t cap) {
  return static_cast<USDZConverterNative*>(object)->udimCopy(out, cap);
}
int ConverterRewrite(void* object, const uint8_t* data, uint32_t size,
                         const lightusd_wasm_rewrite_options* options,
                         lightusd_wasm_rewrite_info* out) {
  return static_cast<USDZConverterNative*>(object)->rewriteRoot(
      data, size, *options, out) ? 1 : 0;
}
int ConverterRewriteBuffer(void* object, uint8_t* out, uint32_t cap) {
  const auto& data = static_cast<USDZConverterNative*>(object)->rewriteData();
  if (data.size() > static_cast<size_t>(std::numeric_limits<int32_t>::max()))
    return -1;
  if (out && cap >= data.size()) std::memcpy(out, data.data(), data.size());
  return static_cast<int>(data.size());
}
int ConverterString(void* object, uint8_t kind, uint8_t* out,
                        uint32_t cap) {
  const auto* converter = static_cast<USDZConverterNative*>(object);
  const std::string value = kind == 0 ? converter->error() : converter->warn();
  if (value.size() > static_cast<size_t>(std::numeric_limits<int32_t>::max()))
    return -1;
  if (out && cap >= value.size()) std::memcpy(out, value.data(), value.size());
  return static_cast<int>(value.size());
}
int ConverterSetBytes(void* object, uint8_t kind, const uint8_t* name,
                          uint32_t name_size, const uint8_t* data,
                          uint32_t size) {
  if (size > (uint32_t{1} << 30) || (name_size && !name) ||
      (size && !data)) return -1;
  auto* converter = static_cast<USDZConverterNative*>(object);
  if ((kind == 0 || kind == 2) && converter->preflightRoot(size) != 0) {
    return 0;
  }
  const std::string key = name_size
      ? std::string(reinterpret_cast<const char*>(name), name_size)
      : std::string();
  if (kind == 0) return converter->loadFromBinary(data, size, key) ? 1 : 0;
  if (kind == 1) {
    return converter->setAsset(key, data, size) ? 1 : 0;
  }
  const std::string json = size
      ? std::string(reinterpret_cast<const char*>(data), size)
      : std::string();
  return converter->createURDFPhysicsScene(json) ? 1 : 0;
}
int ConverterSetMesh(void* object, const uint8_t* name,
                         uint32_t name_size, const float* positions,
                         uint32_t position_count, const float* normals,
                         uint32_t normal_count, const float* uvs,
                         uint32_t uv_count, const uint32_t* indices,
                         uint32_t index_count) {
  const std::string key = name_size
      ? std::string(reinterpret_cast<const char*>(name), name_size)
      : std::string();
  return static_cast<USDZConverterNative*>(object)->setMeshBuffer(
      key, positions, position_count, normals, normal_count, uvs, uv_count,
      indices, index_count) ? 1 : 0;
}
int ConverterPreflightMesh(void* object, const uint8_t* name,
                               uint32_t name_size, uint32_t position_count,
                               uint32_t normal_count, uint32_t uv_count,
                               uint32_t index_count) {
  return static_cast<USDZConverterNative*>(object)->preflightMesh(
      name, name_size, position_count, normal_count, uv_count, index_count) == 0
      ? 1 : 0;
}
int ConverterControl(void* object, uint8_t kind, int32_t first,
                         int32_t second) {
  auto* converter = static_cast<USDZConverterNative*>(object);
  if (kind == 0) {
    converter->clearURDFMeshBuffers();
    return 0;
  }
  if (kind == 1)
    return converter->setUSDCExportLimitMB(first, second) ? 0 : -2;
  if (kind == 2) return converter->setMaxAssetBytes(static_cast<uint32_t>(first));
  if (kind == 3) {
    if (second != 0 || (first != 0 && first != 1)) return -1;
    return first == 0 ? static_cast<int>(converter->assetBytes())
                      : static_cast<int>(converter->maxAssetBytes());
  }
  if (kind == 4) return converter->setMaxMeshBytes(static_cast<uint32_t>(first));
  if (kind == 5) {
    if (second != 0 || (first != 0 && first != 1)) return -1;
    return first == 0 ? static_cast<int>(converter->meshBytes())
                      : static_cast<int>(converter->maxMeshBytes());
  }
  if (kind == 6) return converter->setMaxRetainedPayloadBytes(
      static_cast<uint32_t>(first));
  if (kind == 7) {
    if (second != 0 || (first != 0 && first != 1)) return -1;
    return first == 0 ? static_cast<int>(converter->retainedPayloadBytes())
                      : static_cast<int>(converter->maxRetainedPayloadBytes());
  }
  return -1;
}

int ConverterRootPreflight(void* object, uint32_t size) {
  return static_cast<USDZConverterNative*>(object)->preflightRoot(size);
}

int ConverterPreflightAsset(void* object, const uint8_t* name,
                                uint32_t name_size, uint32_t size) {
  return static_cast<USDZConverterNative*>(object)->preflightAsset(
      name, name_size, size);
}
int ConverterExport(void* object, uint8_t kind) {
  return static_cast<USDZConverterNative*>(object)->exportData(kind) ? 1 : 0;
}
int ConverterExportConfigured(void* object, const uint8_t* data, uint32_t size) {
  return static_cast<USDZConverterNative*>(object)->exportConfiguredJSON(data, size) ? 1 : 0;
}
int ConverterExportWithOptions(void* object, uint8_t kind,
                                   uint8_t root_format) {
  if (kind != 3 || root_format > 1) return -1;
  return static_cast<USDZConverterNative*>(object)->exportData(
      kind, root_format) ? 1 : 0;
}
int ConverterExportWithRemap(void* object, const uint8_t* data,
                                 uint32_t size, uint8_t root_format) {
  if (root_format > 1) return -1;
  return static_cast<USDZConverterNative*>(object)->
      exportAsUSDZWithRemapJSON(data, size, root_format == 1) ? 1 : 0;
}
int ConverterExportBuffer(void* object, uint8_t* out, uint32_t cap) {
  const auto& data = static_cast<USDZConverterNative*>(object)->exportBytes();
  if (data.size() > static_cast<size_t>(std::numeric_limits<int32_t>::max()))
    return -1;
  if (out && cap >= data.size()) std::memcpy(out, data.data(), data.size());
  return static_cast<int>(data.size());
}
const uint8_t* ConverterExportData(void* object) {
  const auto& data = static_cast<USDZConverterNative*>(object)->exportBytes();
  return data.empty() ? nullptr : data.data();
}

uint8_t* DiffJSON(const lightusd_wasm_diff_options* options,
                      const uint8_t* left, uint32_t left_size,
                      const uint8_t* left_name, uint32_t left_name_size,
                      const uint8_t* right, uint32_t right_size,
                      const uint8_t* right_name, uint32_t right_name_size) {
  if (!options || options->struct_size < sizeof(lightusd_wasm_diff_options) ||
      left_size > (uint32_t{1} << 30) || right_size > (uint32_t{1} << 30) ||
      (left_size && !left) || (right_size && !right) ||
      (left_name_size && !left_name) || (right_name_size && !right_name))
    return nullptr;
  const std::string lhs_name = left_name_size
      ? std::string(reinterpret_cast<const char*>(left_name), left_name_size)
      : std::string();
  const std::string rhs_name = right_name_size
      ? std::string(reinterpret_cast<const char*>(right_name), right_name_size)
      : std::string();
  const std::string json = usddiffJson(
      left, left_size, lhs_name, right, right_size, rhs_name, *options);
  uint8_t* result = static_cast<uint8_t*>(std::malloc(json.size() + 1));
  if (!result) return nullptr;
  std::memcpy(result, json.c_str(), json.size() + 1);
  return result;
}

void* CreateObject(uint32_t kind) {
  switch (kind) {
    case 1: return new (std::nothrow) USDZConverterNative;
#ifndef LIGHTUSD_WASM_CORE_ONLY
    // Render/flatten objects are created in the Tydra feature module, whose
    // heap owns them. The core module only serves converter/asset/layer kinds.
    case 3: return new (std::nothrow) FlattenSession;
    case 4: return new (std::nothrow) RenderStream;
#endif
    case 5: return new (std::nothrow) AssetStore;
    case 6: return new (std::nothrow) LayerDocument;
    default: return nullptr;
  }
}
void DestroyObject(uint32_t kind, void* object) {
  switch (kind) {
    case 1: delete static_cast<USDZConverterNative*>(object); return;
#ifndef LIGHTUSD_WASM_CORE_ONLY
    case 3: delete static_cast<FlattenSession*>(object); return;
    case 4: delete static_cast<RenderStream*>(object); return;
#endif
    case 5: delete static_cast<AssetStore*>(object); return;
    case 6: delete static_cast<LayerDocument*>(object); return;
    default: return;
  }
}
}  // namespace web_core
}  // namespace lightusd
