// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include "binding-core-api.h"

extern "C" int FlattenEmitChunk(uint32_t callback_id, const uint8_t* data, uint32_t size);

class FlattenSession {
 public:
  FlattenSession() = default;

  bool beginBytes(const uint8_t* root_bytes, uint32_t root_size,
                  const uint8_t* root_name, uint32_t root_name_size,
                  bool lazyArrays) {
    // Variant overrides are session configuration: the documented workflow
    // sets them before begin(), so keep them across the reset (end() clears).
    std::map<std::string, std::string> variant_overrides =
        std::move(variant_overrides_);
    reset_();
    variant_overrides_ = std::move(variant_overrides);
    if (root_size > (uint32_t{1} << 30) ||
        (root_size && !root_bytes) || (root_name_size && !root_name)) {
      error_ = "Invalid root layer buffer";
      return false;
    }
    if (root_size > max_input_bytes_) {
      error_ = "Root exceeds configured aggregate input byte limit";
      return false;
    }
    if (root_size) root_.assign(reinterpret_cast<const char*>(root_bytes), root_size);
    if (root_.empty()) {
      error_ = "empty root layer buffer";
      return false;
    }
    if (root_name_size) {
      root_name_.assign(reinterpret_cast<const char*>(root_name), root_name_size);
    }
    lazy_arrays_ = lazyArrays;
    began_ = true;
    return true;
  }

  // Key is a variant-set name ("shape", applies stage-wide) or the
  // prim-scoped form "<primPath>{<set>}" (wins over the bare-set key).
  void setVariantOverride(const std::string& set_or_scoped_key,
                          const std::string& selection) {
    variant_overrides_[set_or_scoped_key] = selection;
  }

  int setCompositionMask(uint32_t mask) {
    if (!began_ || mask > 63) {
      error_ = "invalid composition mask or session not started";
      return 0;
    }
    composition_mask_ = mask;
    return 1;
  }

  int setRebaseAssetPaths(bool enabled) {
    if (!began_) {
      error_ = "session not started (call begin first)";
      return 0;
    }
    rebase_asset_paths_ = enabled;
    return 1;
  }

  int setCollectPrimInfo(bool enabled) {
    if (!began_) { error_ = "session not started (call begin first)"; return 0; }
    collect_prim_info_ = enabled;
    return 1;
  }

  int setAssetPathRemapJSON(const uint8_t* data, uint32_t size) {
    if (!began_) {
      error_ = "session not started (call begin first)";
      return 0;
    }
    if ((!data && size) || size > (uint32_t{1} << 30)) {
      error_ = "Invalid asset path remap input";
      return 0;
    }
    lightusd::minijson::Value parsed;
    lightusd::minijson::ParseOptions options;
    options.reject_duplicate_keys = false;
    if (!lightusd::minijson::Parse(
            size ? std::string(reinterpret_cast<const char*>(data), size)
                 : std::string("{}"),
            &parsed, nullptr, options) || !parsed.is_object()) {
      error_ = "Asset path remap must be a JSON object of strings";
      return 0;
    }
    std::map<std::string, std::string> candidate;
    size_t candidate_bytes = 0;
    const auto* members = parsed.object_items();
    if (!members) {
      error_ = "Asset path remap must be a JSON object";
      return 0;
    }
    for (const auto& member : *members) {
      const std::string* replacement = member.value().string_ptr();
      if (member.key.empty() || !replacement ||
          replacement->empty() ||
          member.key.find('\0') != std::string::npos ||
          replacement->find('\0') != std::string::npos ||
          member.key.size() > (1u << 20) || replacement->size() > (1u << 20)) {
        error_ = "Asset remap keys must be non-empty and paths must be bounded";
        return 0;
      }
      const size_t pair_bytes = member.key.size() + replacement->size();
      auto existing = candidate.find(member.key);
      if (existing != candidate.end()) {
        candidate_bytes -= existing->first.size() + existing->second.size();
      }
      if (pair_bytes > max_input_bytes_ ||
          candidate_bytes > max_input_bytes_ - pair_bytes) {
        error_ = "Asset path remap exceeds aggregate input byte limit";
        return 0;
      }
      candidate_bytes += pair_bytes;
      candidate[member.key] = *replacement;
    }
    const size_t retained = root_.size() + provided_layer_bytes_;
    if (retained > max_input_bytes_ ||
        candidate_bytes > max_input_bytes_ - retained) {
      error_ = "Asset path remap exceeds aggregate input byte limit";
      return 0;
    }
    asset_path_remap_.swap(candidate);
    asset_path_remap_bytes_ = candidate_bytes;
    error_.clear();
    return 1;
  }

  int remapLayerAssetPathsJSON(const uint8_t* data, uint32_t size) {
    if (!began_) {
      error_ = "session not started (call begin first)";
      return -1;
    }
    auto retained_remap = std::move(asset_path_remap_);
    const size_t retained_remap_bytes = asset_path_remap_bytes_;
    asset_path_remap_bytes_ = 0;
    const int parsed = setAssetPathRemapJSON(data, size);
    if (parsed != 1) {
      asset_path_remap_ = std::move(retained_remap);
      asset_path_remap_bytes_ = retained_remap_bytes;
      return -1;
    }
    const size_t input_without_root = provided_layer_bytes_ +
        retained_remap_bytes + asset_path_remap_bytes_;
    if (root_.size() > max_input_bytes_ ||
        input_without_root > max_input_bytes_ - root_.size()) {
      asset_path_remap_ = std::move(retained_remap);
      asset_path_remap_bytes_ = retained_remap_bytes;
      error_ = "Asset path remap exceeds aggregate input byte limit";
      return -1;
    }

    tn::CrateReadOptions read_options;
    std::string parse_error;
    std::unique_ptr<tn::Layer> layer = ParseLayerBytes(
        reinterpret_cast<const uint8_t*>(root_.data()), root_.size(), root_name_,
        read_options, &parse_error);
    if (!layer) {
      asset_path_remap_ = std::move(retained_remap);
      asset_path_remap_bytes_ = retained_remap_bytes;
      error_ = parse_error.empty() ? "Failed to parse root layer" : parse_error;
      return -1;
    }
    size_t remapped = 0;
    for (uint32_t i = 0; i < layer->prim_count(); ++i) {
      tn::PrimSpec* prim = layer->prim_mutable(i);
      if (prim) remapped += prim->remap_asset_paths(asset_path_remap_);
    }
    if (remapped > static_cast<size_t>((std::numeric_limits<int>::max)())) {
      asset_path_remap_ = std::move(retained_remap);
      asset_path_remap_bytes_ = retained_remap_bytes;
      error_ = "Asset path remap count exceeds int range";
      return -1;
    }
    if (remapped == 0) {
      asset_path_remap_ = std::move(retained_remap);
      asset_path_remap_bytes_ = retained_remap_bytes;
      error_.clear();
      return 0;
    }
    std::string replacement = tn::WriteLayerToString(*layer);
    asset_path_remap_ = std::move(retained_remap);
    asset_path_remap_bytes_ = retained_remap_bytes;
    if (replacement.size() > max_input_bytes_ ||
        provided_layer_bytes_ + asset_path_remap_bytes_ >
            max_input_bytes_ - replacement.size()) {
      error_ = "Remapped root exceeds configured aggregate input byte limit";
      return -1;
    }
    root_.swap(replacement);
    error_.clear();
    return static_cast<int>(remapped);
  }

  bool addSublayerBytes(const uint8_t* path_bytes, uint32_t path_size) {
    if (!began_) {
      error_ = "session not started (call begin first)";
      return false;
    }
    if (!path_bytes || path_size == 0 || path_size > (1u << 20) ||
        std::memchr(path_bytes, 0, path_size)) {
      error_ = "Invalid sublayer path";
      return false;
    }
    const std::string path(reinterpret_cast<const char*>(path_bytes), path_size);
    tn::CrateReadOptions read_options;
    std::string parse_error;
    std::unique_ptr<tn::Layer> layer = ParseLayerBytes(
        reinterpret_cast<const uint8_t*>(root_.data()), root_.size(), root_name_,
        read_options, &parse_error);
    if (!layer) {
      error_ = parse_error.empty() ? "Failed to parse root layer" : parse_error;
      return false;
    }
    layer->meta().subLayers.push_back(path);
    layer->meta().subLayers_set = true;
    std::string replacement = tn::WriteLayerToString(*layer);
    const size_t retained_limit =
        max_input_bytes_ - provided_layer_bytes_ - asset_path_remap_bytes_;
    if (replacement.size() > retained_limit) {
      error_ = "Authored root exceeds configured aggregate input byte limit";
      return false;
    }
    root_.swap(replacement);
    error_.clear();
    return true;
  }

  bool addPrimArcBytes(uint8_t kind, uint8_t list_op,
                       const uint8_t* prim_bytes,
                       uint32_t prim_size, const uint8_t* asset_bytes,
                       uint32_t asset_size, const uint8_t* target_bytes,
                       uint32_t target_size) {
    if (!began_) {
      error_ = "session not started (call begin first)";
      return false;
    }
    if (kind > 3 || list_op > 5 || !prim_bytes || prim_size == 0 || !target_bytes ||
        target_size == 0 || (asset_size && !asset_bytes) ||
        prim_size > (1u << 20) || asset_size > (1u << 20) ||
        target_size > (1u << 20) ||
        std::memchr(prim_bytes, 0, prim_size) ||
        (asset_size && std::memchr(asset_bytes, 0, asset_size)) ||
        std::memchr(target_bytes, 0, target_size)) {
      error_ = "Invalid prim composition arc";
      return false;
    }
    if ((kind <= 1 && asset_size &&
         std::memchr(asset_bytes, '@', asset_size)) ||
        (kind >= 2 && asset_size != 0)) {
      error_ = "Invalid asset path for prim composition arc";
      return false;
    }
    const std::string prim_path(reinterpret_cast<const char*>(prim_bytes), prim_size);
    const std::string asset = asset_size
        ? std::string(reinterpret_cast<const char*>(asset_bytes), asset_size)
        : std::string();
    const std::string target(reinterpret_cast<const char*>(target_bytes), target_size);
    const tn::Path site = tn::Path::Parse(prim_path);
    const tn::Path target_path = tn::Path::Parse(target);
    if (!site.is_absolute() || site.is_root() || site.has_property() ||
        !target_path.is_absolute() || target_path.is_root() ||
        target_path.has_property()) {
      error_ = "Prim composition arc paths must be absolute prim paths";
      return false;
    }
    tn::CrateReadOptions read_options;
    std::string parse_error;
    std::unique_ptr<tn::Layer> layer = ParseLayerBytes(
        reinterpret_cast<const uint8_t*>(root_.data()), root_.size(), root_name_,
        read_options, &parse_error);
    if (!layer) {
      error_ = parse_error.empty() ? "Failed to parse root layer" : parse_error;
      return false;
    }
    tn::PrimSpec* prim = layer->prim_at_path_mutable(prim_path);
    if (!prim) {
      error_ = "Prim composition arc site does not exist: " + prim_path;
      return false;
    }
    std::string encoded;
    if (!asset.empty()) encoded = "@" + asset + "@";
    encoded += "<" + target + ">";
    tn::PrimMetadata& meta = prim->meta();
    std::vector<std::string>* arcs = nullptr;
    tn::ArcListOp* edit = nullptr;
    tn::ArcListOps& all_edits = meta.ensure_arc_edits();
    if (kind == 0) { arcs = &meta.references.mut(); edit = &all_edits.references; }
    else if (kind == 1) { arcs = &meta.payloads.mut(); edit = &all_edits.payloads; }
    else if (kind == 2) { arcs = &meta.inherits.mut(); edit = &all_edits.inherits; }
    else { arcs = &meta.specializes.mut(); edit = &all_edits.specializes; }
    if (list_op != 0 && edit->authored && edit->is_explicit) {
      error_ = "Cannot mix explicit and qualified list-op edits for one arc field";
      return false;
    }
    if (list_op == 0) {
      *arcs = {encoded};
      *edit = tn::ArcListOp();
      edit->authored = true;
    } else {
      edit->authored = true;
      edit->is_explicit = false;
      std::vector<std::string>* authored = nullptr;
      switch (list_op) {
        case 1: authored = &edit->added; break;
        case 2: authored = &edit->prepended; break;
        case 3: authored = &edit->appended; break;
        case 4: authored = &edit->deleted; break;
        default: authored = &edit->ordered; break;
      }
      authored->push_back(encoded);
      if (list_op == 1 || list_op == 3) {
        arcs->push_back(encoded);
      } else if (list_op == 2) {
        arcs->insert(arcs->begin(), encoded);
      } else if (list_op == 4) {
        arcs->erase(std::remove(arcs->begin(), arcs->end(), encoded), arcs->end());
      } else {
        tn::ApplyStringListOrder(edit->ordered, arcs);
      }
    }
    std::string replacement = tn::WriteLayerToString(*layer);
    const size_t retained_limit =
        max_input_bytes_ - provided_layer_bytes_ - asset_path_remap_bytes_;
    if (replacement.size() > retained_limit) {
      error_ = "Authored root exceeds configured aggregate input byte limit";
      return false;
    }
    root_.swap(replacement);
    error_.clear();
    return true;
  }

  bool provideLayerBytes(const uint8_t* key_bytes, uint32_t key_size,
                         const uint8_t* data, uint32_t data_size) {
    if (!began_) {
      error_ = "session not started (call begin first)";
      return false;
    }
    if ((key_size && !key_bytes) || (data_size && !data) ||
        data_size > (uint32_t{1} << 30)) {
      error_ = "Invalid layer buffer";
      return false;
    }
    std::string key;
    if (key_size) key.assign(reinterpret_cast<const char*>(key_bytes), key_size);
    if (!data_size) {
      error_ = "Invalid or empty layer data for: " + key;
      return false;
    }
    if (preflightLayerBytes(key_bytes, key_size, data_size) != 0) return false;
    const std::string norm_key = tn::AssetResolver::NormalizePath(key);
    std::string normalized = norm_key;
    while (normalized.rfind("./", 0) == 0) normalized = normalized.substr(2);
    const auto old = layers_.find(normalized);
    const size_t old_size = old == layers_.end() ? 0 : old->second.size();
    const size_t retained = root_.size() + provided_layer_bytes_ +
                            asset_path_remap_bytes_ - old_size;
    std::string bytes(reinterpret_cast<const char*>(data), data_size);
    provided_layer_bytes_ = provided_layer_bytes_ - old_size + data_size;
    layers_[normalized] = std::move(bytes);
    parsed_layers_.erase(normalized);
    return true;
  }

  int setMaxInputBytes(uint32_t value) {
    if (value == 0 || value > (uint32_t{1} << 30) ||
        value < root_.size() ||
        value - root_.size() < provided_layer_bytes_ + asset_path_remap_bytes_) {
      error_ = "Input byte limit is below retained root and layer bytes";
      return -1;
    }
    max_input_bytes_ = value;
    error_.clear();
    return 0;
  }
  uint32_t maxInputBytes() const { return max_input_bytes_; }
  int setMaxOutputBytes(uint32_t value) {
    if (value == 0 || value > (uint32_t{1} << 30)) {
      error_ = "Output byte limit must be between 1 and 1 GiB";
      return -1;
    }
    max_output_bytes_ = value;
    error_.clear();
    return 0;
  }
  uint32_t maxOutputBytes() const { return max_output_bytes_; }
  uint32_t inputBytes() const {
    return static_cast<uint32_t>(root_.size() + provided_layer_bytes_ +
                                 asset_path_remap_bytes_);
  }
  int preflightLayerBytes(const uint8_t* key_bytes, uint32_t key_size,
                          uint32_t data_size) {
    if (!began_) {
      error_ = "session not started (call begin first)";
      return -1;
    }
    if ((key_size && !key_bytes) || data_size == 0) {
      error_ = "Invalid layer input preflight";
      return -1;
    }
    const std::string key = key_size
        ? std::string(reinterpret_cast<const char*>(key_bytes), key_size)
        : std::string();
    std::string normalized = tn::AssetResolver::NormalizePath(key);
    while (normalized.rfind("./", 0) == 0) normalized = normalized.substr(2);
    const auto old = layers_.find(normalized);
    const size_t old_size = old == layers_.end() ? 0 : old->second.size();
    const size_t retained = root_.size() + provided_layer_bytes_ +
                            asset_path_remap_bytes_ - old_size;
    if (retained > max_input_bytes_ || data_size > max_input_bytes_ - retained) {
      error_ = "Layers exceed configured aggregate input byte limit";
      return -1;
    }
    error_.clear();
    return 0;
  }

  const std::string& error() const { return error_; }

  int step(uint32_t callback_id, lightusd_wasm_flatten_step_info* result) {
    releaseStep();
    error_.clear();
    *result = lightusd_wasm_flatten_step_info{};
    result->struct_size = sizeof(lightusd_wasm_flatten_step_info);
    if (!began_) {
      error_ = "session not started (call begin first)";
      result->status = -1;
      return 0;
    }

    tn::pipeline::FlattenOptions opts;
    opts.read.lazy_arrays = lazy_arrays_;
    opts.root_anchor_path = root_name_;
    opts.fail_on_composition_error = true;
    opts.composition.variant_overrides = variant_overrides_;
    opts.composition.resolve_sublayers = (composition_mask_ & 1) != 0;
    opts.composition.resolve_references = (composition_mask_ & 2) != 0;
    opts.composition.load_payloads = (composition_mask_ & 4) != 0;
    opts.composition.resolve_inherits = (composition_mask_ & 8) != 0;
    opts.composition.resolve_specializes = (composition_mask_ & 16) != 0;
    opts.composition.resolve_variants = (composition_mask_ & 32) != 0;
    opts.composition.preserve_unresolved_arcs = composition_mask_ != 63;
    struct ObservedVariant {
      std::string prim_path, set_name, selected;
      std::vector<std::string> names;
    };
    std::map<std::pair<std::string, std::string>, ObservedVariant> observed_variants;
    size_t observed_bytes = 0;
    size_t observed_names = 0;
    bool variants_truncated = false;
    std::vector<std::pair<std::string, std::string>> observed_prims;
    bool prims_truncated = false;
    if (collect_prim_info_) {
      opts.layer_observer = [&](const tn::Layer& layer) {
        size_t bytes = 0;
        for (const auto& prim : layer.prims()) {
          const std::string path = prim.path().str();
          const std::string& type = prim.type_name();
          if (observed_prims.size() >= 100000 || path.size() + type.size() > size_t(8 * 1024 * 1024) - bytes) {
            prims_truncated = true; break;
          }
          bytes += path.size() + type.size();
          observed_prims.emplace_back(path, type);
        }
      };
    }
    opts.composition.variant_observer = [&](const std::string& path,
        const tn::PrimVariantSetData& set, const std::string& selected) {
      const auto key = std::make_pair(path, set.name);
      if (observed_variants.count(key)) return;
      if (set.variants.size() > 4096 || observed_names > size_t(100000) - set.variants.size()) {
        variants_truncated = true; return;
      }
      size_t bytes = path.size() + set.name.size() + selected.size();
      for (const auto& variant : set.variants) {
        if (variant.name.size() > size_t(4 * 1024 * 1024) - std::min(bytes, size_t(4 * 1024 * 1024))) {
          variants_truncated = true; return;
        }
        bytes += variant.name.size();
      }
      if (observed_variants.size() >= 10000 || bytes > size_t(4 * 1024 * 1024) ||
          observed_bytes > size_t(4 * 1024 * 1024) - bytes) {
        variants_truncated = true; return;
      }
      ObservedVariant info{path, set.name, selected, {}};
      for (const auto& variant : set.variants) info.names.push_back(variant.name);
      observed_bytes += bytes;
      observed_names += set.variants.size();
      observed_variants.emplace(key, std::move(info));
    };
    opts.asset_path_remap = asset_path_remap_;
    opts.anchor_relative_asset_remap = rebase_asset_paths_ || !asset_path_remap_.empty();
    opts.write.max_file_size_bytes = max_output_bytes_;

    using tn::AssetResolver;
    AssetResolver resolver;
    std::string missing_key;
    auto consumed = std::make_shared<std::set<std::string>>();
    auto resolved_cache =
        std::make_shared<std::map<std::string, std::string>>();
    resolver.SetCustomResolver(
        [this, consumed, resolved_cache](
            const std::string& asset, const std::string& anchor) -> std::string {
          const std::string cache_key = anchor + "\n" + asset;
          auto hit = resolved_cache->find(cache_key);
          if (hit != resolved_cache->end()) return hit->second;
          auto try_key = [this, &consumed](std::string key) -> std::string {
            key = AssetResolver::NormalizePath(key);
            while (key.rfind("./", 0) == 0) key = key.substr(2);
            return (layers_.count(key) || consumed->count(key))
                       ? key
                       : std::string();
          };
          if (!anchor.empty()) {
            std::string k = try_key(AssetResolver::JoinPath(
                AssetResolver::GetDirectory(anchor), asset));
            if (!k.empty()) {
              (*resolved_cache)[cache_key] = k;
              return k;
            }
          }
          {
            std::string k = try_key(asset);
            if (!k.empty()) {
              (*resolved_cache)[cache_key] = k;
              return k;
            }
          }
          for (const auto& cand : AssetResolver::SuffixCandidates(asset)) {
            std::string k = try_key(cand);
            if (!k.empty()) {
              (*resolved_cache)[cache_key] = k;
              return k;
            }
          }
          // Return the best normalized candidate so the loader can surface
          // exactly which layer JS should fetch.
          std::string request = asset;
          if (!anchor.empty()) {
            request = AssetResolver::JoinPath(
                AssetResolver::GetDirectory(anchor), asset);
          }
          request = AssetResolver::NormalizePath(request);
          while (request.rfind("./", 0) == 0) request = request.substr(2);
          (*resolved_cache)[cache_key] = request;
          return request;
        });
    opts.resolver = &resolver;

    const tn::CrateReadOptions read_opts = opts.read;
    opts.layer_loader = [this, read_opts, consumed, &missing_key](
                            const std::string& key,
                            std::string* error) -> std::unique_ptr<tn::Layer> {
      auto cached = parsed_layers_.find(key);
      if (cached != parsed_layers_.end() && cached->second) {
        consumed->insert(key);
        std::unique_ptr<tn::Layer> layer(
            new tn::Layer(cached->second->Clone()));
        layer->build_path_index();
        return layer;
      }

      auto it = layers_.find(key);
      if (it == layers_.end()) {
        missing_key = key;
        if (error) *error = "NEED_LAYER:" + key;
        return nullptr;
      }
      consumed->insert(key);
      const std::string& src = it->second;
      std::unique_ptr<tn::Layer> layer = ParseLayerBytes(
          reinterpret_cast<const uint8_t*>(src.data()), src.size(), key,
          read_opts, error);
      if (!layer) return nullptr;
      parsed_layers_[key] =
          std::shared_ptr<tn::Layer>(new tn::Layer(layer->Clone()));
      return layer;
    };

    const bool buffered = callback_id == 0;
    tn::pipeline::FlattenStats stats;
    std::string err;
    bool ok = false;
    std::vector<uint8_t> output_bytes;
    bool aborted = false;
    const uint8_t* root_data = reinterpret_cast<const uint8_t*>(root_.data());
    const size_t root_size = root_.size();
    if (buffered) {
      ok = tn::pipeline::FlattenUSDMemoryToUSDC(root_name_, root_data,
                                                root_size, output_bytes, opts, &stats,
                                                &err);
    } else {
      opts.write.streaming = true;
      tn::CrateWriteSink sink = [&](const uint8_t* data, size_t size) -> bool {
        if (size > static_cast<size_t>((std::numeric_limits<uint32_t>::max)()) ||
            !FlattenEmitChunk(callback_id, data, static_cast<uint32_t>(size))) {
          aborted = true;
          return false;
        }
        return true;
      };
      ok = tn::pipeline::FlattenUSDMemoryToUSDCToSink(
          root_name_, root_data, root_size, sink, opts, &stats, &err);
    }
    last_step_layer_dependencies_ = std::move(consumed);

    if (!missing_key.empty()) {
      last_step_key_ = std::move(missing_key);
      result->status = 2;
      return 0;
    }
    if (!ok) {
      last_step_composition_errors_ = std::move(stats.composition_errors);
      if (last_step_composition_errors_.size() >
          static_cast<size_t>((std::numeric_limits<uint32_t>::max)()))
        return -1;
      result->composition_error_count =
          static_cast<uint32_t>(last_step_composition_errors_.size());
      if (aborted) {
        result->status = 1;
        return 0;
      }
      error_ = std::move(err);
      result->status = 0;
      return 0;
    }

    result->status = 3;
    {
      std::ostringstream json;
      json << "{\"truncated\":" << (variants_truncated ? "true" : "false") << ",\"sets\":[";
      bool first = true;
      for (const auto& pair : observed_variants) {
        const auto& info = pair.second;
        if (!first) json << ',';
        first = false;
        json << "{\"primPath\":\"" << lightusd::web_core::JsonEscape(info.prim_path)
             << "\",\"setName\":\"" << lightusd::web_core::JsonEscape(info.set_name)
             << "\",\"selected\":\"" << lightusd::web_core::JsonEscape(info.selected) << "\",\"variants\":[";
        for (size_t i = 0; i < info.names.size(); ++i) {
          if (i) json << ',';
          json << '"' << lightusd::web_core::JsonEscape(info.names[i]) << '"';
        }
        json << "]}";
      }
      json << ']';
      if (collect_prim_info_) {
        json << ",\"primsTruncated\":" << (prims_truncated ? "true" : "false") << ",\"prims\":[";
        for (size_t i = 0; i < observed_prims.size(); ++i) {
          if (i) json << ',';
          json << "{\"primPath\":\"" << lightusd::web_core::JsonEscape(observed_prims[i].first)
               << "\",\"typeName\":\"" << lightusd::web_core::JsonEscape(observed_prims[i].second) << "\"}";
        }
        json << ']';
      }
      json << '}';
      last_step_variants_ = json.str();
    }
    if (buffered) last_step_data_ = std::move(output_bytes);
    last_step_assets_ = std::move(stats.referenced_assets);
    last_step_composition_errors_ = std::move(stats.composition_errors);
    if (last_step_assets_.size() > static_cast<size_t>((std::numeric_limits<uint32_t>::max)()))
      return -1;
    if (last_step_composition_errors_.size() >
        static_cast<size_t>((std::numeric_limits<uint32_t>::max)()))
      return -1;
    result->asset_path_count = static_cast<uint32_t>(last_step_assets_.size());
    result->composition_error_count =
        static_cast<uint32_t>(last_step_composition_errors_.size());
    result->input_bytes = static_cast<double>(stats.input_bytes);
    result->output_bytes = static_cast<double>(stats.output_bytes);
    result->prim_count = static_cast<double>(stats.prim_count);
    result->arrays_passed_through = static_cast<double>(stats.arrays_passed_through);
    result->arrays_reencoded = static_cast<double>(stats.arrays_reencoded);
    result->read_ms = stats.read_ms;
    result->compose_ms = stats.compose_ms;
    result->write_ms = stats.write_ms;
    return 0;
  }

  int stepBuffer(uint8_t kind, uint32_t index, uint8_t* out,
                 uint32_t cap) const {
    const uint8_t* bytes = nullptr;
    size_t size = 0;
    const std::string* value = nullptr;
    if (kind == 0) {
      bytes = last_step_data_.data();
      size = last_step_data_.size();
    } else if (kind == 1) {
      value = &last_step_key_;
    } else if (kind == 2 && index < last_step_assets_.size()) {
      value = &last_step_assets_[index];
    } else if (kind == 3 && index < last_step_composition_errors_.size()) {
      value = &last_step_composition_errors_[index];
    } else if (kind == 4 && last_step_layer_dependencies_ &&
               index < last_step_layer_dependencies_->size()) {
      auto dependency = last_step_layer_dependencies_->begin();
      std::advance(dependency, index);
      value = &*dependency;
    } else if (kind == 5 && index == 0) {
      value = &last_step_variants_;
    } else {
      return -1;
    }
    if (value) {
      bytes = reinterpret_cast<const uint8_t*>(value->data());
      size = value->size();
    }
    if (size > static_cast<size_t>((std::numeric_limits<int>::max)())) return -1;
    if (out && cap >= size && size) std::memcpy(out, bytes, size);
    return static_cast<int>(size);
  }

  int layerDependencyCount() const {
    const size_t count = last_step_layer_dependencies_
        ? last_step_layer_dependencies_->size() : 0;
    if (count >
        static_cast<size_t>((std::numeric_limits<int>::max)())) return -1;
    return static_cast<int>(count);
  }

  void releaseStep() {
    std::vector<uint8_t>().swap(last_step_data_);
    std::vector<std::string>().swap(last_step_assets_);
    std::vector<std::string>().swap(last_step_composition_errors_);
    last_step_layer_dependencies_.reset();
    last_step_key_.clear();
    last_step_variants_.clear();
  }

  void end() { reset_(); }

 private:
  void reset_() {
    releaseStep();
    root_.clear();
    root_.shrink_to_fit();
    root_name_.clear();
    lazy_arrays_ = true;
    began_ = false;
    layers_.clear();
    provided_layer_bytes_ = 0;
    parsed_layers_.clear();
    variant_overrides_.clear();
    asset_path_remap_.clear();
    rebase_asset_paths_ = false;
    composition_mask_ = 63;
    collect_prim_info_ = false;
    asset_path_remap_bytes_ = 0;
    error_.clear();
  }

  std::string root_;
  std::string root_name_;
  bool lazy_arrays_ = true;
  bool began_ = false;
  uint32_t composition_mask_ = 63;
  bool collect_prim_info_ = false;
  std::string error_;
  uint32_t max_input_bytes_ = 512u * 1024u * 1024u;
  uint32_t max_output_bytes_ = 512u * 1024u * 1024u;
  size_t provided_layer_bytes_ = 0;
  std::vector<uint8_t> last_step_data_;
  std::vector<std::string> last_step_assets_;
  std::vector<std::string> last_step_composition_errors_;
  std::shared_ptr<std::set<std::string>> last_step_layer_dependencies_;
  std::string last_step_key_;
  std::string last_step_variants_;
  std::map<std::string, std::string> layers_;
  std::map<std::string, std::shared_ptr<tn::Layer>> parsed_layers_;
  std::map<std::string, std::string> variant_overrides_;
  std::map<std::string, std::string> asset_path_remap_;
  size_t asset_path_remap_bytes_ = 0;
  bool rebase_asset_paths_ = false;
};
