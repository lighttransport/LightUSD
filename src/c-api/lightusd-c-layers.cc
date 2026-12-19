// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
//
// Layer-authoring C API: sublayer list editing, customLayerData setters,
// layer stitching / sublayer squashing, and layer-stack edit targets.

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <cmath>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <set>
#include <string>
#include <vector>

#include "c-internal.hh"
#include "external/filesystem/include/ghc/filesystem.hpp"
#include "layer/layer-stitch.hh"
#include "load-usd.hh"
#include "pcp/prim-index.hh"
#include "resolver/asset-resolver.hh"
#include "sha256.hh"
#include "writer/usdc-writer.hh"

namespace n = lightusd;
namespace fs = ghc::filesystem;
using lightusd_internal::Fail;

// ============================================================
// Edit-target state
// ============================================================

namespace lightusd_internal {

struct EditLayers {
  std::string filename;  // absolute root file
  std::string dir;
  n::LoadUSDOptions load_options;
  n::pcp::CompositionOptions compose_options;
  std::mutex mutex;
  lightusd_stage* root = nullptr;  // retained; uncomposed root layer
  // Opened sublayer edit layers keyed by the authored asset path.
  std::map<std::string, lightusd_stage*> sublayers;

  ~EditLayers() {
    if (root) lightusd_stage_destroy(root);
    for (auto& kv : sublayers) lightusd_stage_destroy(kv.second);
  }
};

std::shared_ptr<EditLayers> NewEditLayers(
    const std::string& filename, const n::LoadUSDOptions& load_options,
    const void* composition_options) {
  std::shared_ptr<EditLayers> e(new (std::nothrow) EditLayers());
  if (!e) return e;
  e->filename = filename;
  const size_t slash = filename.find_last_of("/\\");
  e->dir = slash == std::string::npos ? "." :
           slash == 0 ? filename.substr(0, 1) : filename.substr(0, slash);
  e->load_options = load_options;
  e->compose_options =
      *static_cast<const n::pcp::CompositionOptions*>(composition_options);
  return e;
}

}  // namespace lightusd_internal

namespace {

n::Layer* MutableRoot(lightusd_stage* stage, lightusd_status* st) {
  *st = LIGHTUSD_OK;
  if (!stage) {
    *st = Fail(LIGHTUSD_ERR_INVALID_ARG, "stage is null");
    return nullptr;
  }
  if (stage->snapshot_stage) {
    *st = Fail(LIGHTUSD_ERR_UNSUPPORTED, "snapshot stage is read-only");
    return nullptr;
  }
  n::Layer* layer = stage->stage.GetRootLayer();
  if (!layer) *st = Fail(LIGHTUSD_ERR_INTERNAL, "stage has no root layer");
  return layer;
}

// Re-derive Stage metadata from the (edited) root layer.
void RefreshStage(lightusd_stage* stage) {
  std::unique_ptr<n::Layer> root = stage->stage.ReleaseRootLayer();
  if (root) stage->stage.SetRootLayer(std::move(*root));
  stage->generation.fetch_add(1, std::memory_order_acq_rel);
}

lightusd_status ReturnWarnings(const std::vector<std::string>& warnings,
                               lightusd_string** out) {
  if (!out) return LIGHTUSD_OK;
  *out = nullptr;
  if (warnings.empty()) return LIGHTUSD_OK;
  lightusd_string* s = new (std::nothrow) lightusd_string();
  if (!s) return Fail(LIGHTUSD_ERR_OUT_OF_MEMORY, "alloc failed");
  for (size_t i = 0; i < warnings.size(); ++i) {
    if (i) s->s += '\n';
    s->s += warnings[i];
  }
  *out = s;
  return LIGHTUSD_OK;
}

std::string JoinLines(const std::vector<std::string>& lines) {
  std::string out;
  for (size_t i = 0; i < lines.size(); ++i) {
    if (i) out += '\n';
    out += lines[i];
  }
  return out;
}

std::vector<std::string> SplitKeyPath(const char* key_path) {
  std::vector<std::string> keys;
  std::string cur;
  for (const char* p = key_path; *p; ++p) {
    if (*p == '.') {
      keys.push_back(cur);
      cur.clear();
    } else {
      cur += *p;
    }
  }
  keys.push_back(cur);
  return keys;
}

// Copy of dictionary `dict` without the entry at keys[i..]. Sets *found.
n::Value WithoutKey(const n::Value& dict, const std::vector<std::string>& keys,
                    size_t i, bool* found) {
  n::Value out = n::Value::MakeDictionary();
  auto src = dict.as_dictionary();
  for (const auto& entry : src.entries()) {
    const std::string key(entry.first.data(), entry.first.size());
    if (key == keys[i]) {
      if (i + 1 == keys.size()) {
        *found = true;
        continue;
      }
      if (entry.second.is_dictionary()) {
        n::Value child(entry.second);
        out.as_dictionary().set(key, WithoutKey(child, keys, i + 1, found));
        continue;
      }
    }
    out.as_dictionary().set(key, entry.second);
  }
  return out;
}

bool IsAbsolutePath(const std::string& p) {
  if (p.empty()) return false;
  if (p[0] == '/' || p[0] == '\\') return true;
  return p.size() > 1 && p[1] == ':';
}

std::string JoinPath(const std::string& dir, const std::string& rel) {
  if (IsAbsolutePath(rel)) return rel;
  fs::path joined = fs::path(dir.empty() ? "." : dir) / fs::path(rel);
  return joined.lexically_normal().string();
}

std::string DirOf(const std::string& file) {
  const fs::path p(file);
  return p.has_parent_path() ? p.parent_path().string() : std::string(".");
}

// ------------------------------------------------------------
// Squash
// ------------------------------------------------------------

struct SquashContext {
  n::LoadUSDOptions load_options;
  n::StitchReport report;
  std::vector<std::string> stack;  // resolved files being squashed (cycles)
  std::string root_dir;
  double root_tcps = 24.0;
};

lightusd_status SquashInto(n::Layer& layer, const std::string& dir,
                           SquashContext* ctx);

lightusd_status LoadSquashed(const std::string& resolved, SquashContext* ctx,
                             n::Layer* out) {
  if (std::find(ctx->stack.begin(), ctx->stack.end(), resolved) !=
      ctx->stack.end()) {
    return Fail(LIGHTUSD_ERR_UNSUPPORTED, "sublayer cycle at " + resolved);
  }
  if (ctx->stack.size() > 64) {
    return Fail(LIGHTUSD_ERR_UNSUPPORTED, "sublayer nesting too deep");
  }
  n::Stage st;
  std::string warn, err;
  if (!n::LoadUSD(resolved, &st, ctx->load_options, &warn, &err)) {
    const bool io = err.find("not found") != std::string::npos ||
                    err.find("Failed to open") != std::string::npos ||
                    err.find("Failed to read") != std::string::npos;
    return Fail(io ? LIGHTUSD_ERR_IO : LIGHTUSD_ERR_PARSE,
                "sublayer " + resolved + ": " + err);
  }
  std::unique_ptr<n::Layer> layer = st.ReleaseRootLayer();
  if (!layer) return Fail(LIGHTUSD_ERR_INTERNAL, "sublayer has no layer");
  ctx->stack.push_back(resolved);
  const lightusd_status sst = SquashInto(*layer, DirOf(resolved), ctx);
  ctx->stack.pop_back();
  if (sst != LIGHTUSD_OK) return sst;
  *out = std::move(*layer);
  return LIGHTUSD_OK;
}

lightusd_status SquashInto(n::Layer& layer, const std::string& dir,
                           SquashContext* ctx) {
  n::LayerMeta& meta = layer.meta();
  const std::vector<std::string> subs = meta.subLayers;
  const auto offsets = meta.subLayerOffsets;
  if (subs.empty()) return LIGHTUSD_OK;
  meta.subLayers.clear();
  meta.subLayerOffsets.clear();
  meta.subLayers_set = false;
  for (size_t i = 0; i < subs.size(); ++i) {
    if (!IsAbsolutePath(subs[i]) && dir.empty()) {
      return Fail(LIGHTUSD_ERR_UNSUPPORTED,
                  "relative sublayer `" + subs[i] +
                      "` on a stage that is not file-backed");
    }
    const std::string resolved = JoinPath(dir, subs[i]);
    n::Layer sub;
    const lightusd_status st = LoadSquashed(resolved, ctx, &sub);
    if (st != LIGHTUSD_OK) return st;
    const std::string sub_dir = DirOf(resolved);
    if (fs::path(sub_dir).lexically_normal() !=
        fs::path(ctx->root_dir).lexically_normal()) {
      ctx->report.warnings.push_back(
          "sublayer " + subs[i] + " lives in another directory; its relative "
          "asset paths are not re-anchored");
    }
    if (std::fabs(sub.effective_timeCodesPerSecond() - ctx->root_tcps) >
        1e-9) {
      ctx->report.warnings.push_back(
          "sublayer " + subs[i] + " has a different timeCodesPerSecond; "
          "its time samples are not rescaled");
    }
    if (i < offsets.size() &&
        (offsets[i].first != 0.0 || offsets[i].second != 1.0)) {
      for (size_t p = 0; p < sub.prim_count(); ++p) {
        if (n::PrimSpec* spec = sub.prim_mutable(static_cast<uint32_t>(p))) {
          spec->remap_time_sample_times(offsets[i].first, offsets[i].second);
        }
      }
    }
    // Sublayer stage metadata must not re-introduce its (already squashed)
    // stack.
    sub.meta().subLayers.clear();
    sub.meta().subLayerOffsets.clear();
    sub.meta().subLayers_set = false;
    n::StitchLayers(layer, sub, &ctx->report);
  }
  return LIGHTUSD_OK;
}

}  // namespace

// ============================================================
// Sublayers
// ============================================================

lightusd_status lightusd_stage_insert_sublayer_path(lightusd_stage* stage,
                                                    size_t index,
                                                    const char* asset_path) {
  if (!stage || !asset_path) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "stage/path is null");
  }
  lightusd_status st;
  n::Layer* layer = MutableRoot(stage, &st);
  if (!layer) return st;
  n::LayerMeta& m = layer->meta();
  if (index > m.subLayers.size()) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "sublayer index out of range");
  }
  if (index < m.subLayerOffsets.size()) {
    m.subLayerOffsets.insert(m.subLayerOffsets.begin() +
                                 static_cast<std::ptrdiff_t>(index),
                             std::make_pair(0.0, 1.0));
  }
  m.subLayers.insert(m.subLayers.begin() + static_cast<std::ptrdiff_t>(index),
                     asset_path);
  m.subLayers_set = true;
  return LIGHTUSD_OK;
}

lightusd_status lightusd_stage_remove_sublayer(lightusd_stage* stage,
                                               size_t index) {
  lightusd_status st;
  n::Layer* layer = MutableRoot(stage, &st);
  if (!layer) return st;
  n::LayerMeta& m = layer->meta();
  if (index >= m.subLayers.size()) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "sublayer index out of range");
  }
  m.subLayers.erase(m.subLayers.begin() + static_cast<std::ptrdiff_t>(index));
  if (index < m.subLayerOffsets.size()) {
    m.subLayerOffsets.erase(m.subLayerOffsets.begin() +
                            static_cast<std::ptrdiff_t>(index));
  }
  m.subLayers_set = true;
  return LIGHTUSD_OK;
}

lightusd_status lightusd_stage_remove_sublayer_path(lightusd_stage* stage,
                                                    const char* asset_path) {
  if (!stage || !asset_path) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "stage/path is null");
  }
  lightusd_status st;
  n::Layer* layer = MutableRoot(stage, &st);
  if (!layer) return st;
  const auto& subs = layer->meta().subLayers;
  auto it = std::find(subs.begin(), subs.end(), std::string(asset_path));
  if (it == subs.end()) {
    return Fail(LIGHTUSD_ERR_NOT_FOUND,
                std::string("no sublayer: ") + asset_path);
  }
  return lightusd_stage_remove_sublayer(
      stage, static_cast<size_t>(it - subs.begin()));
}

lightusd_status lightusd_stage_set_sublayer_paths(lightusd_stage* stage,
                                                  const char* const* paths,
                                                  size_t count) {
  if (!stage || (!paths && count)) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "stage/paths is null");
  }
  std::vector<std::string> items;
  items.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    if (!paths[i]) return Fail(LIGHTUSD_ERR_INVALID_ARG, "null sublayer path");
    items.emplace_back(paths[i]);
  }
  lightusd_status st;
  n::Layer* layer = MutableRoot(stage, &st);
  if (!layer) return st;
  n::LayerMeta& m = layer->meta();
  m.subLayers = std::move(items);
  m.subLayerOffsets.clear();
  m.subLayers_set = true;
  return LIGHTUSD_OK;
}

// ============================================================
// customLayerData
// ============================================================

lightusd_status lightusd_stage_set_custom_layer_data(lightusd_stage* stage,
                                                     const char* key_path,
                                                     lightusd_type type,
                                                     const void* data,
                                                     size_t count) {
  if (!stage || !key_path) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "stage/key is null");
  }
  const std::vector<std::string> keys = SplitKeyPath(key_path);
  for (const std::string& k : keys) {
    if (k.empty()) return Fail(LIGHTUSD_ERR_INVALID_ARG, "empty key in key path");
  }
  n::Value value;
  if (type == LIGHTUSD_TYPE_DICTIONARY) {
    if (data) {
      return Fail(LIGHTUSD_ERR_INVALID_ARG,
                  "dictionary values must be authored key by key (data = NULL)");
    }
    value = n::Value::MakeDictionary();
  } else if (!lightusd_internal::ValueFromRaw(type, count > 1 ? 1 : 0, data,
                                              count ? count : 1, &value)) {
    return LIGHTUSD_ERR_INVALID_ARG;
  }
  lightusd_status st;
  n::Layer* layer = MutableRoot(stage, &st);
  if (!layer) return st;
  n::LayerMeta& m = layer->meta();
  // Validate the path first so a type mismatch leaves the data unchanged.
  {
    n::ValueView cur = m.customLayerData.view();
    for (size_t i = 0; i + 1 < keys.size() && cur.is_dictionary(); ++i) {
      n::ValueView next = cur.as_dictionary().find(keys[i]);
      if (!next) break;
      if (!next.is_dictionary()) {
        return Fail(LIGHTUSD_ERR_TYPE_MISMATCH,
                    "customLayerData entry `" + keys[i] +
                        "` is not a dictionary");
      }
      cur = next;
    }
  }
  if (!m.customLayerData.is_dictionary()) {
    m.customLayerData = n::Value::MakeDictionary();
  }
  lu_value* cur = m.customLayerData.mutable_core();
  for (size_t i = 0; i + 1 < keys.size(); ++i) {
    lu_value* next =
        lu_value_dict_mutable_value(cur, keys[i].data(), keys[i].size());
    if (!next) {
      const n::Value empty = n::Value::MakeDictionary();
      if (!lu_value_dict_set(cur, keys[i].data(), keys[i].size(),
                             empty.view().core())) {
        return Fail(LIGHTUSD_ERR_OUT_OF_MEMORY, "dictionary insert failed");
      }
      next = lu_value_dict_mutable_value(cur, keys[i].data(), keys[i].size());
      if (!next) return Fail(LIGHTUSD_ERR_INTERNAL, "dictionary insert failed");
    }
    cur = next;
  }
  if (!lu_value_dict_set(cur, keys.back().data(), keys.back().size(),
                         value.view().core())) {
    return Fail(LIGHTUSD_ERR_OUT_OF_MEMORY, "dictionary insert failed");
  }
  m.customLayerData_set = true;
  RefreshStage(stage);  // `copyright` is mirrored into the stage metadata
  return LIGHTUSD_OK;
}

lightusd_status lightusd_stage_remove_custom_layer_data(lightusd_stage* stage,
                                                        const char* key_path) {
  if (!stage || !key_path) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "stage/key is null");
  }
  lightusd_status st;
  n::Layer* layer = MutableRoot(stage, &st);
  if (!layer) return st;
  n::LayerMeta& m = layer->meta();
  const std::vector<std::string> keys = SplitKeyPath(key_path);
  bool found = false;
  if (m.customLayerData.is_dictionary()) {
    n::Value updated = WithoutKey(m.customLayerData, keys, 0, &found);
    if (found) m.customLayerData = std::move(updated);
  }
  if (!found) {
    return Fail(LIGHTUSD_ERR_NOT_FOUND,
                std::string("no customLayerData entry: ") + key_path);
  }
  m.customLayerData_set = true;
  RefreshStage(stage);
  return LIGHTUSD_OK;
}

// ============================================================
// Stitch / squash
// ============================================================

lightusd_status lightusd_stage_stitch_layer(lightusd_stage* strong,
                                            const lightusd_stage* weak,
                                            lightusd_string** warnings) {
  if (warnings) *warnings = nullptr;
  if (!strong || !weak) return Fail(LIGHTUSD_ERR_INVALID_ARG, "stage is null");
  if (strong == weak) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "cannot stitch a stage into itself");
  }
  lightusd_status st;
  n::Layer* layer = MutableRoot(strong, &st);
  if (!layer) return st;
  const n::Layer* wl = weak->ReadStage().GetRootLayer();
  if (!wl) return Fail(LIGHTUSD_ERR_INVALID_ARG, "weak stage has no root layer");
  n::StitchReport report;
  n::StitchLayers(*layer, *wl, &report);
  RefreshStage(strong);
  const lightusd_status wst = ReturnWarnings(report.warnings, warnings);
  if (!report.errors.empty()) {
    return Fail(LIGHTUSD_ERR_UNSUPPORTED, JoinLines(report.errors));
  }
  return wst;
}

lightusd_status lightusd_stage_squash_sublayers(lightusd_stage* stage,
                                                lightusd_string** warnings) {
  if (warnings) *warnings = nullptr;
  lightusd_status st;
  n::Layer* layer = MutableRoot(stage, &st);
  if (!layer) return st;
  if (layer->meta().subLayers.empty()) {
    if (layer->meta().subLayers_set) {
      layer->meta().subLayers_set = false;
      layer->meta().subLayerOffsets.clear();
    }
    return LIGHTUSD_OK;
  }
  SquashContext ctx;
  if (stage->file_eval_options) ctx.load_options = *stage->file_eval_options;
  ctx.root_dir = stage->source_filename.empty() ? std::string()
                                                : stage->source_dir;
  ctx.root_tcps = layer->effective_timeCodesPerSecond();
  if (!stage->source_filename.empty()) ctx.stack.push_back(stage->source_filename);
  // Work on a copy so a failure leaves the root layer unchanged.
  n::Layer work = layer->Clone();
  st = SquashInto(work, ctx.root_dir, &ctx);
  if (st != LIGHTUSD_OK) return st;
  *layer = std::move(work);
  RefreshStage(stage);
  const lightusd_status wst = ReturnWarnings(ctx.report.warnings, warnings);
  if (!ctx.report.errors.empty()) {
    return Fail(LIGHTUSD_ERR_UNSUPPORTED, JoinLines(ctx.report.errors));
  }
  return wst;
}

// ============================================================
// Edit targets
// ============================================================

namespace {

lightusd_status LoadEditLayer(const std::string& file,
                              const n::LoadUSDOptions& lo,
                              lightusd_stage** out) {
  auto stage = std::unique_ptr<lightusd_stage>(new (std::nothrow) lightusd_stage());
  if (!stage) return Fail(LIGHTUSD_ERR_OUT_OF_MEMORY, "alloc failed");
  std::string warn, err;
  if (!n::LoadUSD(file, &stage->stage, lo, &warn, &err)) {
    const bool io = err.find("not found") != std::string::npos ||
                    err.find("Failed to open") != std::string::npos ||
                    err.find("Failed to read") != std::string::npos;
    return Fail(io ? LIGHTUSD_ERR_IO : LIGHTUSD_ERR_PARSE, file + ": " + err);
  }
  stage->warnings = std::move(warn);
  stage->source_filename = file;
  stage->source_dir = DirOf(file);
  stage->file_eval_options = std::make_shared<n::LoadUSDOptions>(lo);
  *out = stage.release();
  return LIGHTUSD_OK;
}

lightusd_status EnsureEditRoot(lightusd_internal::EditLayers& e) {
  if (e.root) return LIGHTUSD_OK;
  return LoadEditLayer(e.filename, e.load_options, &e.root);
}

}  // namespace

lightusd_status lightusd_stage_edit_layer(lightusd_stage* stage, size_t index,
                                          lightusd_stage** out) {
  if (out) *out = nullptr;
  if (!stage || !out) return Fail(LIGHTUSD_ERR_INVALID_ARG, "stage/out is null");
  if (stage->snapshot_stage) {
    return Fail(LIGHTUSD_ERR_UNSUPPORTED, "snapshot stage is read-only");
  }
  if (!stage->edit_layers) {
    return Fail(LIGHTUSD_ERR_UNSUPPORTED,
                "edit layers need a stage composed by lightusd_stage_load "
                "from a file (without a custom resolver)");
  }
  lightusd_internal::EditLayers& e = *stage->edit_layers;
  std::lock_guard<std::mutex> lock(e.mutex);
  lightusd_status st = EnsureEditRoot(e);
  if (st != LIGHTUSD_OK) return st;
  if (index == 0) {
    lightusd_stage_retain(e.root);
    *out = e.root;
    return LIGHTUSD_OK;
  }
  const n::Layer* root = e.root->stage.GetRootLayer();
  const auto& subs = root ? root->meta().subLayers : std::vector<std::string>();
  if (index - 1 >= subs.size()) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "layer stack index out of range");
  }
  const std::string& asset = subs[index - 1];
  auto it = e.sublayers.find(asset);
  if (it == e.sublayers.end()) {
    lightusd_stage* sub = nullptr;
    st = LoadEditLayer(JoinPath(e.dir, asset), e.load_options, &sub);
    if (st != LIGHTUSD_OK) return st;
    it = e.sublayers.emplace(asset, sub).first;
  }
  lightusd_stage_retain(it->second);
  *out = it->second;
  return LIGHTUSD_OK;
}

lightusd_status lightusd_stage_recompose(lightusd_stage* stage) {
  if (!stage) return Fail(LIGHTUSD_ERR_INVALID_ARG, "stage is null");
  if (stage->snapshot_stage) {
    return Fail(LIGHTUSD_ERR_UNSUPPORTED, "snapshot stage is read-only");
  }
  if (!stage->edit_layers) {
    return Fail(LIGHTUSD_ERR_UNSUPPORTED,
                "recompose needs a stage composed by lightusd_stage_load "
                "from a file (without a custom resolver)");
  }
  lightusd_internal::EditLayers& e = *stage->edit_layers;
  std::lock_guard<std::mutex> lock(e.mutex);
  n::Stage composed;
  std::string warn, err;
  if (e.root) {
    composed = e.root->stage.Clone();
  } else if (!n::LoadUSD(e.filename, &composed, e.load_options, &warn, &err)) {
    return Fail(LIGHTUSD_ERR_PARSE, e.filename + ": " + err);
  }
  n::AssetResolver resolver;
  resolver.SetWorkingDirectory(e.dir);
  for (const auto& kv : e.sublayers) {
    std::vector<uint8_t> bytes;
    const n::USDCWriteResult w =
        n::WriteUSDCToMemory(bytes, kv.second->stage);
    if (!w.success) {
      return Fail(LIGHTUSD_ERR_INTERNAL,
                  "serializing edit layer " + kv.first + ": " + w.error);
    }
    const n::ResolvedAsset r = resolver.Resolve(kv.first, e.filename, false);
    const std::string id = r.resolved_path.empty() ? JoinPath(e.dir, kv.first)
                                                   : r.resolved_path;
    resolver.RegisterMemoryAsset(id, std::move(bytes));
  }
  if (!n::ComposeLoadedStage(&composed, resolver, e.filename, e.load_options,
                             &warn, &err, &e.compose_options)) {
    return Fail(LIGHTUSD_ERR_PARSE, err);
  }
  stage->stage = std::move(composed);
  stage->warnings = std::move(warn);
  stage->generation.fetch_add(1, std::memory_order_acq_rel);
  return LIGHTUSD_OK;
}

// ------------------------------------------------------------
// Asset localization
// ------------------------------------------------------------
namespace {

void JsonEscape(const std::string& in, std::string* out) {
  *out += '"';
  for (unsigned char c : in) {
    if (c == '"' || c == '\\') {
      *out += '\\';
      *out += static_cast<char>(c);
    } else if (c < 0x20) {
      char buf[8];
      std::snprintf(buf, sizeof buf, "\\u%04x", c);
      *out += buf;
    } else {
      *out += static_cast<char>(c);
    }
  }
  *out += '"';
}

std::string LowerExtension(const std::string& path) {
  std::string base = path;
  const size_t slash = base.find_last_of("/\\");
  if (slash != std::string::npos) base = base.substr(slash + 1);
  const size_t dot = base.find_last_of('.');
  if (dot == std::string::npos || dot == 0) return "";
  std::string ext = base.substr(dot);
  for (char& ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  // keep plain extensions only (no "<UDIM>" / "[...]" decorations)
  for (char ch : ext.substr(1))
    if (!std::isalnum(static_cast<unsigned char>(ch))) return "";
  return ext;
}

std::string BaseName(const std::string& path) {
  const size_t slash = path.find_last_of("/\\");
  return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::shared_ptr<const std::vector<uint8_t>> AssetBytes(const lightusd_stage* stage,
                                                       const std::string& path,
                                                       uint64_t max_bytes) {
  auto g = stage->generated_assets.find(path);
  if (g != stage->generated_assets.end() && g->second) return g->second;
  auto r = stage->import_asset_paths.find(path);
  if (r != stage->import_asset_paths.end()) {
    auto b = stage->import_assets.find(r->second);
    if (b != stage->import_assets.end() && b->second) return b->second;
  }
  fs::path file(path);
  if (file.is_relative()) {
    if (stage->source_dir.empty()) return nullptr;
    file = fs::path(stage->source_dir) / file;
  }
  std::error_code ec;
  if (!fs::is_regular_file(file, ec)) return nullptr;
  const uintmax_t size = fs::file_size(file, ec);
  if (ec || size > max_bytes) return nullptr;
  std::ifstream in(file.string(), std::ios::binary);
  if (!in) return nullptr;
  auto bytes = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(size));
  if (size && !in.read(reinterpret_cast<char*>(bytes->data()), static_cast<std::streamsize>(size)))
    return nullptr;
  return bytes;
}

}  // namespace

lightusd_status lightusd_stage_localize_assets(lightusd_stage* stage, const char* prefix,
                                               int content_addressed, uint64_t max_bytes,
                                               lightusd_string** report_json) {
  if (report_json) *report_json = nullptr;
  lightusd_status st;
  n::Layer* layer = MutableRoot(stage, &st);
  if (!layer) return st;
  std::string dir = prefix ? prefix : "";
  while (!dir.empty() && (dir.back() == '/' || dir.back() == '\\')) dir.pop_back();
  if (dir.find("..") != std::string::npos || (!dir.empty() && (dir[0] == '/' || dir[0] == '\\')))
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "localize prefix must be a relative path without '..'");
  if (!max_bytes) max_bytes = 512ull * 1024ull * 1024ull;

  // Authored attribute asset paths (defaults; arrays included).
  std::set<std::string> paths;
  auto add = [&](n::StringView p) {
    if (!p.empty() && p.find("://") == n::StringView::npos) paths.emplace(p.data(), p.size());
  };
  stage->stage.Traverse([&](const n::UsdPrim& prim) {
    for (const std::string& name : prim.GetPropertyNames()) {
      const n::Value* v = prim.GetPropertyValue(name);
      if (!v || v->type_id() != n::TypeId::AssetPath) continue;
      if (v->is_array()) {
        if (const auto a = v->as_token_array())
          for (const auto p : *a) add(p);
      } else if (const auto p = v->as_asset_path()) {
        add(*p);
      }
    }
    return true;
  });

  std::map<std::string, std::string> remap;
  std::map<std::string, std::shared_ptr<const std::vector<uint8_t>>> added;
  std::set<std::string> taken;
  std::vector<std::string> missing;
  std::string json = "{\"assets\":[";
  bool first = true;
  for (const std::string& path : paths) {
    auto bytes = AssetBytes(stage, path, max_bytes);
    if (!bytes) {
      missing.push_back(path);
      continue;
    }
    std::string name;
    if (content_addressed) {
      name = n::sha256(reinterpret_cast<const char*>(bytes->data()), bytes->size()).substr(0, 32) +
             LowerExtension(path);
    } else {
      const std::string base = BaseName(path);
      name = base;
      for (int k = 2; taken.count(name) && added.find((dir.empty() ? "" : dir + "/") + name) == added.end(); ++k) {
        const size_t dot = base.find_last_of('.');
        name = (dot == std::string::npos ? base : base.substr(0, dot)) + "_" + std::to_string(k) +
               (dot == std::string::npos ? "" : base.substr(dot));
      }
    }
    const std::string target = dir.empty() ? name : dir + "/" + name;
    // the same base name with other bytes must not overwrite
    if (!content_addressed && added.count(target) && *added[target] != *bytes) {
      std::string base = BaseName(path), alt;
      const size_t dot = base.find_last_of('.');
      for (int k = 2;; ++k) {
        alt = (dir.empty() ? "" : dir + "/") +
              (dot == std::string::npos ? base : base.substr(0, dot)) + "_" + std::to_string(k) +
              (dot == std::string::npos ? "" : base.substr(dot));
        if (!added.count(alt)) break;
      }
      remap[path] = alt;
      added[alt] = bytes;
    } else {
      remap[path] = target;
      added[target] = bytes;
    }
    taken.insert(BaseName(remap[path]));
    if (!first) json += ',';
    first = false;
    json += "{\"from\":";
    JsonEscape(path, &json);
    json += ",\"to\":";
    JsonEscape(remap[path], &json);
    json += ",\"size\":" + std::to_string(bytes->size()) + "}";
  }
  json += "],\"missing\":[";
  for (size_t i = 0; i < missing.size(); ++i) {
    if (i) json += ',';
    JsonEscape(missing[i], &json);
  }
  json += "]}";

  if (!remap.empty()) {
    for (size_t i = 0; i < layer->prim_count(); ++i)
      if (n::PrimSpec* p = layer->prim_mutable(static_cast<uint32_t>(i))) p->remap_asset_paths(remap);
    for (const auto& kv : remap) {
      if (kv.first != kv.second) stage->generated_assets.erase(kv.first);
    }
    for (const auto& kv : added) {
      stage->generated_assets[kv.first] = kv.second;
      stage->import_asset_paths[kv.first] = kv.first;
    }
    RefreshStage(stage);
  }
  if (report_json) {
    lightusd_string* s = new (std::nothrow) lightusd_string();
    if (!s) return Fail(LIGHTUSD_ERR_OUT_OF_MEMORY, "alloc failed");
    s->s = std::move(json);
    *report_json = s;
  }
  return LIGHTUSD_OK;
}
