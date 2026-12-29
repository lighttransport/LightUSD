// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
//
// LightUSD C API implementation (core: stage/prim/attr/authoring).

#include "c/lightusd-core-c.h"
#include "core/native-io.hh"
#include "schema/schema-registry.hh"
#include "c-internal.hh"
#include "format-detect.hh"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <limits>
#include <map>

#include "external/filesystem/include/ghc/filesystem.hpp"
#include "prim/identifier.hh"
#include "schema/usd-geom-camera.hh"
#include "schema/usd-shade.hh"
#include "layer/layer.hh"
#include "layer/prim-spec.hh"
#include "load-usd.hh"
#include "types/type-info.hh"
#include "types/value-view.hh"
#include "crate/crate-data-source.hh"
#include "pipeline/flatten.hh"
#include "writer/usda-writer.hh"
#include "writer/usdc-writer.hh"
#include "writer/usdz-writer.hh"
#include "eval/xform-eval.hh"
#include "eval/value-clip.hh"
#include "eval/property-trace.hh"
#include "../pcp/cache.hh"
#include "resolver/asset-resolver.hh"

namespace n = lightusd;
namespace fs = ghc::filesystem;
using lightusd_internal::Fail;
using lightusd_internal::FromC;
using lightusd_internal::SpecFromC;
using lightusd_internal::MakeView;
using lightusd_internal::SetError;
using lightusd_internal::SV;
using lightusd_internal::EmptySV;
using lightusd_internal::ToC;
using lightusd_internal::ValueFromRaw;

struct lightusd_backplate {
  n::BackPlateData data;
};

lightusd_status lightusd_backplate_eval(
    const lightusd_stage* stage, lightusd_prim prim, const char* instance_name,
    double time, lightusd_backplate** out) {
  if (out) *out = nullptr;
  if (!stage || !out || !instance_name || prim._owner != stage ||
      !SpecFromC(prim) || !std::isfinite(time) ||
      !n::IsValidNamespacedIdentifier(instance_name))
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "invalid backplate evaluation arguments");
  auto* plate = new (std::nothrow) lightusd_backplate;
  if (!plate) return Fail(LIGHTUSD_ERR_OUT_OF_MEMORY, "backplate allocation failed");
  if (!n::GetBackPlateData(stage->ReadStage(), FromC(prim), instance_name,
                           &plate->data, time)) {
    delete plate;
    return Fail(LIGHTUSD_ERR_NOT_FOUND, "BackPlateAPI instance not applied");
  }
  *out = plate;
  return LIGHTUSD_OK;
}

lightusd_status lightusd_backplate_get_info(
    const lightusd_backplate* plate, lightusd_backplate_info* out) {
  if (out) *out = {};
  if (!plate || !out)
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "backplate/out is null");
  const auto& data = plate->data;
  out->image = SV(data.image);
  out->alpha_image = SV(data.alpha_image);
  out->depth_image = SV(data.depth_image);
  out->plate_visibility = SV(data.plate_visibility);
  out->depth_min_offset = data.depth_min_offset;
  out->depth_normalizing_factor = data.depth_normalizing_factor;
  out->depth_camera_space_offset = data.depth_camera_space_offset;
  std::copy_n(data.scale_tweak, 2, out->scale_tweak);
  std::copy_n(data.rotate_xyz_tweak, 3, out->rotate_xyz_tweak);
  std::copy_n(data.translate_tweak, 3, out->translate_tweak);
  std::copy_n(data.luma_gain, 3, out->luma_gain);
  std::copy_n(data.luma_lift, 3, out->luma_lift);
  std::copy_n(data.luma_gamma, 3, out->luma_gamma);
  return LIGHTUSD_OK;
}

void lightusd_backplate_destroy(lightusd_backplate* plate) { delete plate; }

// ============================================================
// Error handling / library info
// ============================================================

namespace lightusd_internal {

namespace {
thread_local std::string t_last_error;
// Serializes first-touch materialization of lazy crate arrays (logical-const
// mutation shared across threads reading one stage).
std::mutex g_materialize_mu;
}  // namespace

const n::PrimSpec* SpecFromC(lightusd_prim p) {
  if (!p._owner || !p._layer ||
      p._generation != p._owner->generation.load(std::memory_order_acquire))
    return nullptr;
  return static_cast<const n::Layer*>(p._layer)->prim(p._index);
}

n::UsdPrim FromC(lightusd_prim p) {
  const n::PrimSpec* spec = SpecFromC(p);
  if (!spec) return n::UsdPrim();
  if (p._pad) {
    std::lock_guard<std::mutex> lock(p._owner->proxy_mutex);
    if (p._owner->proxy_generation != p._generation ||
        p._pad > p._owner->proxy_ids.size()) return n::UsdPrim();
    const auto& proxy = *p._owner->proxy_ids[p._pad - 1];
    return proxy.GetLayer() == p._layer && proxy.GetIndex() == p._index
               ? proxy : n::UsdPrim();
  }
  return n::UsdPrim(spec, static_cast<const n::Layer*>(p._layer), p._index);
}

lightusd_prim ToC(const lightusd_stage* owner, const n::UsdPrim& prim) {
  lightusd_prim result{};
  if (owner && prim.IsValid()) {
    result._owner = owner;
    result._layer = prim.GetLayer();
    result._index = prim.GetIndex();
    result._generation = owner->generation.load(std::memory_order_acquire);
    const auto* spec = prim.GetLayer()->prim(prim.GetIndex());
    if (spec && prim.GetPath() != spec->path()) {
      std::lock_guard<std::mutex> lock(owner->proxy_mutex);
      if (owner->proxy_generation != result._generation) {
        owner->proxy_ids.clear();
        owner->proxy_prims.clear();
        owner->proxy_path_ids.clear();
        owner->proxy_generation = result._generation;
      }
      const std::string& path = prim.GetPath().str();
      auto id = owner->proxy_path_ids.find(path);
      if (id == owner->proxy_path_ids.end()) {
        if (owner->proxy_ids.size() >= UINT32_MAX) return lightusd_prim{};
        auto found = owner->proxy_prims.emplace(path, prim).first;
        owner->proxy_ids.push_back(&found->second);
        id = owner->proxy_path_ids.emplace(
            path, static_cast<uint32_t>(owner->proxy_ids.size())).first;
      }
      result._pad = id->second;
    }
  }
  return result;
}

void SetError(const std::string& msg) { t_last_error = msg; }
void SetError(const char* msg) { t_last_error = msg ? msg : ""; }

}  // namespace lightusd_internal

extern "C" {

uint32_t lightusd_api_version(void) {
  return (uint32_t(LIGHTUSD_API_VERSION_MAJOR) << 16) |
         (uint32_t(LIGHTUSD_API_VERSION_MINOR) << 8) |
         uint32_t(LIGHTUSD_API_VERSION_PATCH);
}

const char* lightusd_version_string(void) { return "1.1.0"; }

const char* lightusd_last_error(void) {
  return lightusd_internal::t_last_error.c_str();
}

// ============================================================
// Strings
// ============================================================

lightusd_status lightusd_sv_copy(lightusd_sv view, char* out, size_t cap,
                                 size_t* required) {
  if (!required) return LIGHTUSD_ERR_INVALID_ARG;
  *required = view.len;
  if (view.len == 0) return LIGHTUSD_OK;
  if (!view.data) return LIGHTUSD_ERR_INVALID_ARG;
  /* A size query is intentionally successful so bindings can allocate once. */
  if (!out && cap == 0) return LIGHTUSD_OK;
  if (!out || cap < view.len) return LIGHTUSD_ERR_INVALID_ARG;
  std::memmove(out, view.data, view.len);
  return LIGHTUSD_OK;
}

lightusd_sv lightusd_string_view(const lightusd_string* s) {
  if (!s) return EmptySV();
  return SV(s->s);
}

void lightusd_string_destroy(lightusd_string* s) { delete s; }

size_t lightusd_strlist_size(const lightusd_strlist* l) {
  return l ? l->items.size() : 0;
}

lightusd_sv lightusd_strlist_get(const lightusd_strlist* l, size_t index) {
  if (!l || index >= l->items.size()) return EmptySV();
  return SV(l->items[index]);
}

void lightusd_strlist_destroy(lightusd_strlist* l) { delete l; }

// ============================================================
// Types
// ============================================================

const char* lightusd_type_name(lightusd_type t) {
  const char* name = n::GetTypeName(static_cast<n::TypeId>(t));
  return name ? name : "";
}

lightusd_type lightusd_type_from_name(const char* name) {
  if (!name) return LIGHTUSD_TYPE_INVALID;
  return static_cast<lightusd_type>(n::GetTypeIdFromName(name));
}

size_t lightusd_type_size(lightusd_type t) {
  return n::GetTypeSize(static_cast<n::TypeId>(t));
}

size_t lightusd_type_component_count(lightusd_type t) {
  return n::GetComponentCount(static_cast<n::TypeId>(t));
}

}  // extern "C"

// ============================================================
// Value <-> view conversion helpers
// ============================================================

namespace lightusd_internal {

namespace {

lightusd_component_type StorageFor(n::TypeId t, bool array) {
  lu_type_descriptor desc{};
  lu_type_describe(static_cast<uint16_t>(t), array, &desc);
  return static_cast<lightusd_component_type>(desc.storage);
}
size_t CompSize(lightusd_component_type c) {
  const auto* info = lu_component_get(static_cast<uint8_t>(c));
  return info ? info->size : 0;
}

bool IsStringFamily(n::TypeId t) {
  return lu_value_uses_string_storage(static_cast<uint16_t>(t)) != 0;
}

}  // namespace

lightusd_status MakeView(n::ValueView v, lightusd_value_view* out) {
  if (!out) return Fail(LIGHTUSD_ERR_INVALID_ARG, "out view is null");
  std::memset(out, 0, sizeof(*out));

  out->_owner = v.core();
  const n::TypeId t = v.type_id();
  out->type = static_cast<lightusd_type>(t);
  out->is_array = v.is_array() ? 1 : 0;
  out->is_block = v.is_block() ? 1 : 0;
  out->count = v.is_array() ? v.array_size() : 1;

  if (v.is_block() || v.is_empty()) {
    out->count = 0;
    return LIGHTUSD_OK;
  }

  // String-family / dictionary values carry no POD buffer; fetch them through
  // the string / token-array / dict accessors.
  if (IsStringFamily(t) || t == n::TypeId::Dictionary) {
    return LIGHTUSD_OK;
  }

  // Preserve validated lazy POD storage instead of decoding a second copy.
  // Pinning the owner retains the LazyArrayRef and therefore its byte source.
  if (v.is_lazy() && n::CanBorrowLazyFlat(v)) {
    const auto* ref = v.lazy_ref();
    out->storage = static_cast<uint8_t>(StorageFor(t, true));
    out->components = static_cast<uint8_t>(n::GetComponentCount(t));
    out->nbytes = static_cast<size_t>(ref->element_count * ref->src_elem_stride);
    out->data = out->nbytes
        ? ref->source->base() + ref->block_offset +
              n::CrateArrayCountHeaderBytes(ref->source->version())
        : nullptr;
    return LIGHTUSD_OK;
  }

  size_t nbytes = 0;
  const uint8_t* bytes = nullptr;
  if (v.is_lazy()) {
    std::lock_guard<std::mutex> lk(g_materialize_mu);
    bytes = v.raw_bytes(&nbytes);  // materializes under the lock
    if (v.is_lazy()) {
      std::memset(out, 0, sizeof(*out));
      return Fail(LIGHTUSD_ERR_PARSE, "failed to materialize array value");
    }
  } else {
    bytes = v.raw_bytes(&nbytes);
  }
  lightusd_component_type storage = StorageFor(t, v.is_array());
  if (!bytes || nbytes == 0) {
    // No POD buffer (empty array, or unsupported storage); the view still
    // reports type/count/storage so callers can build an empty view.
    out->storage = static_cast<uint8_t>(storage);
    size_t comps0 = n::GetComponentCount(t);
    out->components = static_cast<uint8_t>(comps0 > 255 ? 0 : comps0);
    return LIGHTUSD_OK;
  }

  const size_t csize = CompSize(storage);
  size_t components = n::GetComponentCount(t);
  // Derive components from the actual byte size when the type table disagrees
  // (e.g. Extent = float3[2] = 6 floats). Check the divisor for overflow so a
  // 32-bit build cannot wrap it to zero.
  if (out->count > 0 && csize > 0 &&
      out->count <= (std::numeric_limits<size_t>::max)() / csize) {
    const size_t divisor = out->count * csize;
    const size_t derived = nbytes / divisor;
    if (derived > 0 && derived * divisor == nbytes) {
      components = derived;
    }
  }

  out->storage = static_cast<uint8_t>(storage);
  out->components = static_cast<uint8_t>(components > 255 ? 0 : components);
  out->data = bytes;
  out->nbytes = nbytes;
  return LIGHTUSD_OK;
}

bool ValueFromRaw(lightusd_type type, uint8_t is_array, const void* data,
                  size_t count, n::Value* out) {
  if (!out || type == LIGHTUSD_TYPE_INVALID) { SetError("invalid type"); return false; }
  const bool array = is_array || count > 1;
  if (lu_value_uses_string_storage(type)) {
    if (array || !data) { SetError("string arrays require the string-array setter"); return false; }
    const char* text = static_cast<const char*>(data);
    return lu_value_set_string(out->mutable_core(), type, text, std::strlen(text), nullptr) != 0;
  }
  if ((!data && count) || (!array && !count)) { SetError("value data is null/empty"); return false; }
  bool ok;
  if (array) ok = lu_value_set_array(out->mutable_core(), type, data, count, nullptr) != 0;
  else if (type == LIGHTUSD_TYPE_BOOL) {
    const bool value = *static_cast<const uint8_t*>(data) != 0;
    ok = lu_value_set_pod(out->mutable_core(), type, &value, sizeof(value), nullptr) != 0;
  } else ok = lu_value_set_pod(out->mutable_core(), type, data, lu_type_size(type), nullptr) != 0;
  if (!ok) SetError("unable to create typed value");
  return ok;
}

}  // namespace lightusd_internal

// ============================================================
// Local helpers
// ============================================================

namespace {

n::Layer* RootLayerOf(lightusd_stage* stage) {
  return stage && !stage->snapshot_stage ? stage->stage.GetRootLayer() : nullptr;
}

// Attribute/relationship names must be valid (possibly namespaced) identifiers
// -- the parser and usdcat both reject non-identifier names, so an API-created
// one would not round-trip. Reject it up front with a clear error.
bool IsValidAttrName(const char* name) {
  return name && n::IsValidNamespacedIdentifier(name);
}

n::PrimSpec* MutablePrimAt(lightusd_stage* stage, const char* prim_path,
                           lightusd_status* st) {
  *st = LIGHTUSD_OK;
  if (!stage || !prim_path) {
    *st = Fail(LIGHTUSD_ERR_INVALID_ARG, "stage/path is null");
    return nullptr;
  }
  if (stage->snapshot_stage) {
    *st = Fail(LIGHTUSD_ERR_UNSUPPORTED, "snapshot stage is read-only");
    return nullptr;
  }
  n::Layer* layer = RootLayerOf(stage);
  if (!layer) {
    *st = Fail(LIGHTUSD_ERR_INTERNAL, "stage has no root layer");
    return nullptr;
  }
  n::PrimSpec* spec = layer->prim_at_path_mutable(prim_path);
  if (!spec) {
    *st = Fail(LIGHTUSD_ERR_NOT_FOUND,
               std::string("no prim at path: ") + prim_path);
    return nullptr;
  }
  return spec;
}

// Record the declared USD type name so writers re-emit exact types.
void RecordTypeName(n::PrimSpec* spec, const char* name, lightusd_type type,
                    bool is_array) {
  const char* tn = lightusd_type_name(type);
  if (!tn || !tn[0]) return;
  std::string decl(tn);
  if (is_array) decl += "[]";
  spec->set_property_type_name(name, decl);
}

lightusd_value* NewValue(n::Value&& v) {
  lightusd_value* out = new (std::nothrow) lightusd_value();
  if (out) out->v = std::move(v);
  return out;
}

const n::Value* FindDefaultValue(lightusd_prim p, const char* name,
                                 lightusd_status* st) {
  *st = LIGHTUSD_OK;
  const n::PrimSpec* spec = SpecFromC(p);
  if (!spec || !name) {
    *st = Fail(LIGHTUSD_ERR_INVALID_ARG, "invalid prim/name");
    return nullptr;
  }
  const n::Value* v = spec->property_value(std::string(name));
  if (!v) {
    *st = Fail(LIGHTUSD_ERR_NOT_FOUND,
               std::string("no authored value for property: ") + name);
    return nullptr;
  }
  return v;
}

std::string ArcString(const char* asset_path, const char* target_prim_path) {
  // Canonical encoding: "@asset@</prim>" / "@asset@" / "</prim>"
  std::string s;
  if (asset_path && asset_path[0]) {
    s += "@";
    s += asset_path;
    s += "@";
  }
  if (target_prim_path && target_prim_path[0]) {
    s += "<";
    s += target_prim_path;
    s += ">";
  }
  return s;
}

bool HasSuffixCI(const std::string& s, const char* suffix) {
  const size_t n = std::strlen(suffix);
  if (s.size() < n) return false;
  for (size_t i = 0; i < n; ++i) {
    char a = s[s.size() - n + i];
    char b = suffix[i];
    if (a >= 'A' && a <= 'Z') a += 32;
    if (a != b) return false;
  }
  return true;
}

bool ToSizeLimit(uint64_t value, size_t* out) {
  if (!out || value == 0) return false;
  if (value == LIGHTUSD_LIMIT_UNLIMITED) {
    *out = (std::numeric_limits<size_t>::max)();
    return true;
  }
#if SIZE_MAX < UINT64_MAX
  if (value > static_cast<uint64_t>(SIZE_MAX)) return false;
#endif
  *out = static_cast<size_t>(value);
  return true;
}

lightusd_status LoadFailureStatus(const std::string& error,
                                  lightusd_status fallback) {
  if (error.find("overflow") != std::string::npos ||
      error.find("Overflow") != std::string::npos) {
    return LIGHTUSD_ERR_OVERFLOW;
  }
  if (error.find("exceeds max") != std::string::npos ||
      error.find("exceeded") != std::string::npos ||
      error.find("memory limit") != std::string::npos ||
      error.find("memory budget") != std::string::npos ||
      error.find("resource limit") != std::string::npos) {
    return LIGHTUSD_ERR_RESOURCE_LIMIT;
  }
  return fallback;
}

bool ApplyLoadOptions(const lightusd_load_options* opts, n::LoadUSDOptions* lo,
                      lightusd::pcp::CompositionOptions* co) {
  if (!opts) return true;
  constexpr uint32_t kPriorLoadOptionsSize =
      static_cast<uint32_t>(offsetof(lightusd_load_options, progress_callback));
  if (!lo || opts->struct_size < kPriorLoadOptionsSize ||
      opts->format > LIGHTUSD_FORMAT_USDZ ||
      opts->input_policy > LIGHTUSD_INPUT_TRUSTED ||
      opts->preserve_native_instances > 1 ||
      opts->max_threads < 0 ||
      !ToSizeLimit(opts->max_input_bytes, &lo->limits.max_input_bytes) ||
      !ToSizeLimit(opts->max_asset_bytes, &lo->limits.max_asset_bytes) ||
      !ToSizeLimit(opts->max_resident_bytes, &lo->limits.max_resident_bytes) ||
      !ToSizeLimit(opts->max_array_elements, &lo->limits.max_array_elements) ||
      !ToSizeLimit(opts->max_archive_entries,
                   &lo->limits.max_archive_entries) ||
      opts->max_parse_depth == 0 || opts->max_composition_depth == 0 ||
      opts->max_namespace_depth == 0) {
    return false;
  }
  lo->input_policy = opts->input_policy == LIGHTUSD_INPUT_TRUSTED
                         ? n::InputPolicy::Trusted
                         : n::InputPolicy::Untrusted;
  const bool untrusted = lo->input_policy == n::InputPolicy::Untrusted;
  lo->limits.max_parse_depth = opts->max_parse_depth;
  lo->limits.max_composition_depth = opts->max_composition_depth;
  lo->limits.max_namespace_depth = opts->max_namespace_depth;
  lo->usda_options.parse_options.max_file_size =
      lo->limits.max_input_bytes;
  lo->usda_options.parse_options.enable_usda_lazy_arrays =
      opts->enable_usda_lazy_arrays != 0;
  lo->usda_options.parse_options.max_usda_lazy_array_elements =
      lo->limits.max_array_elements;
  lo->usda_options.parse_options.max_depth = lo->limits.max_parse_depth;
  lo->usda_options.parse_options.num_threads = opts->max_threads;
  constexpr uint32_t kProgressOptionsSize = static_cast<uint32_t>(
      offsetof(lightusd_load_options, progress_userdata) +
      sizeof(void*));
  if (opts->struct_size >= kProgressOptionsSize && opts->progress_callback) {
    const auto callback = opts->progress_callback;
    void* const userdata = opts->progress_userdata;
    auto progress = [callback, userdata](const char* phase, size_t current,
                                         size_t total) {
      return callback(userdata, phase, current, total) != 0;
    };
    lo->usda_options.parse_options.progress_callback = progress;
    lo->usdc_options.crate_options.progress_callback = progress;
  }
  lo->usda_options.parse_options.strict_aousd_conformance = untrusted;
  lo->usdc_options.crate_options.max_memory = lo->limits.max_input_bytes;
  lo->usdc_options.crate_options.max_array_elements =
      lo->limits.max_array_elements;
  constexpr uint32_t kCrateLimitOptionsSize = static_cast<uint32_t>(
      offsetof(lightusd_load_options, max_crate_elements) +
      sizeof(((lightusd_load_options*)nullptr)->max_crate_elements));
  if (opts->struct_size >= kCrateLimitOptionsSize &&
      opts->max_crate_elements != 0) {
    size_t limit = 0;
    if (!ToSizeLimit(opts->max_crate_elements, &limit)) return false;
    lo->usdc_options.crate_options.max_tokens = limit;
    lo->usdc_options.crate_options.max_strings = limit;
    lo->usdc_options.crate_options.max_fields = limit;
    lo->usdc_options.crate_options.max_fieldset_indices = limit;
    lo->usdc_options.crate_options.max_specs = limit;
    lo->usdc_options.crate_options.max_paths = limit;
  }
  lo->usdc_options.crate_options.strict_aousd_conformance = untrusted;
  lo->usdc_options.crate_options.use_mmap = !untrusted;
  lo->usdz_options.max_archive_size = lo->limits.max_input_bytes;
  lo->usdz_options.max_entry_size = lo->limits.max_asset_bytes;
  lo->usdz_options.max_entries = lo->limits.max_archive_entries;
  constexpr uint32_t kResolverOptionsSize = static_cast<uint32_t>(
      offsetof(lightusd_load_options, resolver) +
      sizeof(((lightusd_load_options*)nullptr)->resolver));
  if (opts->struct_size >= kResolverOptionsSize && opts->resolver) {
    lo->resolver = lightusd_internal::AssetResolverForLoad(opts->resolver);
  }
  if (co) {
    if (opts->preserve_native_instances) {
      co->flatten_instances = false;
      co->instance_flatten_mode =
          lightusd::pcp::InstanceFlattenMode::Native;
    }
    co->load_payloads = opts->load_payloads != 0;
    co->max_depth = opts->max_composition_depth;
    co->max_namespace_depth = opts->max_namespace_depth;
    co->max_array_elements = lo->limits.max_array_elements;
    co->max_archive_entries = lo->limits.max_archive_entries;
    co->num_threads = opts->max_threads == 0 ? -1 : opts->max_threads;
    co->strict_aousd_conformance = untrusted;
    co->error_when_asset_not_found = untrusted;
    co->usdc_use_mmap = !untrusted;
    for (size_t i = 0; i < opts->variant_override_count; ++i) {
      if (opts->variant_sets && opts->variant_names && opts->variant_sets[i] &&
          opts->variant_names[i]) {
        co->variant_overrides[opts->variant_sets[i]] = opts->variant_names[i];
      }
    }
  }
  return true;
}

}  // namespace

// ============================================================
// Public API
// ============================================================

extern "C" {

// ------------------------------------------------------------
// Owned values
// ------------------------------------------------------------

lightusd_abi_info lightusd_abi_get(void) {
  return {lu_abi_get(), LIGHTUSD_API_VERSION_MAJOR, sizeof(lightusd_value_view),
    offsetof(lightusd_value_view, data), offsetof(lightusd_value_view, _owner)};
}
int lightusd_type_describe(lightusd_type type, uint8_t array, lu_type_descriptor* out) {
  return lu_type_describe(type, array, out);
}
const lu_component_info* lightusd_component_get(uint8_t storage) { return lu_component_get(storage); }
lightusd_status lightusd_value_from_numbers(lightusd_type type, uint8_t array, size_t count,
    lu_number_at read, void* context, lightusd_value** out) {
  if (!out) return Fail(LIGHTUSD_ERR_INVALID_ARG, "out is null");
  *out = nullptr;
  auto* value = new (std::nothrow) lightusd_value;
  if (!value) return Fail(LIGHTUSD_ERR_OUT_OF_MEMORY, "value allocation failed");
  if (!lu_value_set_numbers(value->v.mutable_core(), type, array, count, read, context, nullptr)) {
    delete value; return Fail(LIGHTUSD_ERR_INVALID_ARG, "numeric value has an invalid shape, range or component");
  }
  *out = value; return LIGHTUSD_OK;
}
lightusd_status lightusd_buffer_pin(lightusd_value_view view, lightusd_buffer** out) {
  if (!out) return Fail(LIGHTUSD_ERR_INVALID_ARG, "out is null");
  *out = nullptr;
  if (!view.storage || (view.nbytes && !view.data)) return Fail(LIGHTUSD_ERR_INVALID_ARG, "view has no numeric storage");
  auto* pin = static_cast<lightusd_buffer*>(std::calloc(1, sizeof(lightusd_buffer)));
  if (!pin) return Fail(LIGHTUSD_ERR_OUT_OF_MEMORY, "buffer pin allocation failed");
  if (view._owner) {
    lu_value_copy(&pin->value, static_cast<const lu_value*>(view._owner));
    if (MakeView(n::ValueView(&pin->value), &pin->view) != LIGHTUSD_OK) {
      lightusd_buffer_destroy(pin); return LIGHTUSD_ERR_INVALID_ARG;
    }
  } else {
    const auto* component = lu_component_get(view.storage);
    if (!component || !component->size) { std::free(pin); return LIGHTUSD_ERR_INVALID_ARG; }
    pin->copy = lu_buffer_copy(view.data, view.nbytes, component->alignment, nullptr);
    if (!pin->copy) { std::free(pin); return Fail(LIGHTUSD_ERR_OUT_OF_MEMORY, "buffer allocation failed"); }
    pin->view = view;
    pin->view.data = lu_buffer_data(pin->copy);
  }
  *out = pin; return LIGHTUSD_OK;
}
lightusd_value_view lightusd_buffer_get_view(const lightusd_buffer* pin) { return pin ? pin->view : lightusd_value_view{}; }
void lightusd_buffer_destroy(lightusd_buffer* pin) {
  if (pin) { lu_value_destroy(&pin->value); lu_buffer_release(pin->copy);
    if (pin->release_external) pin->release_external(pin->external);
    std::free(pin); }
}

void lightusd_value_destroy(lightusd_value* v) { delete v; }

lightusd_status lightusd_value_get_view(const lightusd_value* v, lightusd_value_view* out) {
  if (!v) return Fail(LIGHTUSD_ERR_INVALID_ARG, "value is null");
  return MakeView(v->v, out);
}

lightusd_status lightusd_value_get_string(const lightusd_value* v, lightusd_sv* out) {
  if (!v || !out) return Fail(LIGHTUSD_ERR_INVALID_ARG, "value/out is null");
  auto s = v->v.as_string();
  if (!s) s = v->v.as_token();
  if (!s) s = v->v.as_asset_path();
  if (!s) return Fail(LIGHTUSD_ERR_TYPE_MISMATCH, "value is not string-family");
  *out = SV(*s);
  return LIGHTUSD_OK;
}

lightusd_status lightusd_value_get_token_array(const lightusd_value* v,
                                       lightusd_strlist** out) {
  if (!v || !out) return Fail(LIGHTUSD_ERR_INVALID_ARG, "value/out is null");
  auto arr = v->v.as_token_array();
  if (!arr) return Fail(LIGHTUSD_ERR_TYPE_MISMATCH, "value is not a token array");
  lightusd_strlist* l = new (std::nothrow) lightusd_strlist();
  if (!l) return Fail(LIGHTUSD_ERR_OUT_OF_MEMORY, "alloc failed");
  l->items.assign(arr->begin(), arr->end());
  *out = l;
  return LIGHTUSD_OK;
}

// ------------------------------------------------------------
// Dictionary cursor
// ------------------------------------------------------------

int lightusd_dict_is_valid(lightusd_dict_ref d) { return d._dict != nullptr; }

lightusd_dict_ref lightusd_value_get_dictionary(const lightusd_value* v) {
  lightusd_dict_ref out{};
  if (v && v->v.is_dictionary()) out._dict = v->v.as_dictionary().core();
  return out;
}
size_t lightusd_dict_size(lightusd_dict_ref d) {
  n::DictView  dict = n::DictView(static_cast<const lu_value*>(d._dict));
  return dict ? dict->size() : 0;
}

static lightusd_status DictOut(n::StringView key, n::ValueView v,
                           lightusd_sv* out_key, lightusd_value_view* val,
                           lightusd_sv* sval, lightusd_dict_ref* subdict) {
  if (out_key) *out_key = key ? SV(key) : EmptySV();
  if (subdict) subdict->_dict = nullptr;
  if (sval) *sval = EmptySV();
  if (val) std::memset(val, 0, sizeof(*val));

  if (!v) return LIGHTUSD_OK;
  if (v->is_dictionary()) {
    if (subdict) subdict->_dict = v->as_dictionary().core();
    if (val) val->type = LIGHTUSD_TYPE_DICTIONARY;
    return LIGHTUSD_OK;
  }
  if (sval) {
    auto s = v->as_string();
    if (!s) s = v->as_token();
    if (!s) s = v->as_asset_path();
    if (s) *sval = SV(*s);
  }
  if (val) return MakeView(*v, val);
  return LIGHTUSD_OK;
}

lightusd_status lightusd_dict_entry(lightusd_dict_ref d, size_t index, lightusd_sv* key,
                            lightusd_value_view* val, lightusd_sv* sval,
                            lightusd_dict_ref* subdict) {
  n::DictView  dict = n::DictView(static_cast<const lu_value*>(d._dict));
  if (!dict) return Fail(LIGHTUSD_ERR_INVALID_ARG, "invalid dict");
  if (index >= dict->entries().size()) {
    return Fail(LIGHTUSD_ERR_NOT_FOUND, "dict index out of range");
  }
  const auto& kv = dict->entries()[index];
  return DictOut(kv.first, kv.second, key, val, sval, subdict);
}

lightusd_status lightusd_dict_find(lightusd_dict_ref d, const char* key,
                           lightusd_value_view* val, lightusd_sv* sval,
                           lightusd_dict_ref* subdict) {
  n::DictView  dict = n::DictView(static_cast<const lu_value*>(d._dict));
  if (!dict || !key) return Fail(LIGHTUSD_ERR_INVALID_ARG, "invalid dict/key");
  auto v = dict->find(key);
  if (!v) return Fail(LIGHTUSD_ERR_NOT_FOUND, std::string("no dict key: ") + key);
  return DictOut(nullptr, v, nullptr, val, sval, subdict);
}

lightusd_status lightusd_dict_get_token_array(
    lightusd_dict_ref d, const char* key, lightusd_strlist** out) {
  if (out) *out = nullptr;
  const auto dict = n::DictView(static_cast<const lu_value*>(d._dict));
  if (!dict || !key || !out) return Fail(LIGHTUSD_ERR_INVALID_ARG, "invalid dict/key/out");
  const auto value = dict->find(key);
  if (!value) return Fail(LIGHTUSD_ERR_NOT_FOUND, "dictionary key not found");
  auto strings = value->as_token_array();
  if (!strings) return Fail(LIGHTUSD_ERR_TYPE_MISMATCH, "dictionary entry is not a string-family array");
  auto* result = new (std::nothrow) lightusd_strlist();
  if (!result) return Fail(LIGHTUSD_ERR_OUT_OF_MEMORY, "string list alloc failed");
  result->items.assign(strings->begin(), strings->end());
  *out = result;
  return LIGHTUSD_OK;
}

// ------------------------------------------------------------
// Stage: load / create / save
// ------------------------------------------------------------

static void RetainLayerAssets(lightusd_stage* stage) {
  auto* root = stage->stage.GetRootLayer();
  if (!root || !root->meta().imported_assets) return;
  lightusd_internal::RetainImportedAssets(stage, *root->meta().imported_assets);
  root->meta().imported_assets.reset();
}

void lightusd_load_options_init(lightusd_load_options* opts) {
  if (!opts) return;
  std::memset(opts, 0, sizeof(*opts));
  opts->struct_size = sizeof(*opts);
  opts->format = LIGHTUSD_FORMAT_AUTO;
  opts->input_policy = LIGHTUSD_INPUT_UNTRUSTED;
  opts->max_threads = 0;
  opts->max_input_bytes = 512ull * 1024ull * 1024ull;
  opts->max_asset_bytes = 512ull * 1024ull * 1024ull;
  opts->max_resident_bytes = 1024ull * 1024ull * 1024ull;
  opts->max_array_elements = 16ull * 1024ull * 1024ull;
  opts->max_archive_entries = 65536;
  opts->max_parse_depth = 256;
  opts->max_composition_depth = 256;
  opts->max_namespace_depth = 1024;
  opts->composed = 1;
  opts->load_payloads = 1;
  opts->enable_usda_lazy_arrays = 0;
  opts->max_crate_elements = 0;
}

void lightusd_save_options_init(lightusd_save_options* opts) {
  if (!opts) return;
  std::memset(opts, 0, sizeof(*opts));
  opts->struct_size = sizeof(*opts);
  opts->format = LIGHTUSD_FORMAT_AUTO;
}

lightusd_status lightusd_stage_load(const char* filename,
                            const lightusd_load_options* opts, lightusd_stage** out) {
  if (!filename || !out) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "filename/out is null");
  }
  *out = nullptr;

  n::LoadUSDOptions lo;
  lightusd::pcp::CompositionOptions co;
  // The binding's composed stage is consumed by value readers AND by
  // export/save round-trips: Native instancing would export instance prims as
  // empty husks (no prototype linkage in usda text). Holder mode keeps the
  // flattened layer self-contained: the prototype member holds the content,
  // other members reference it internally.
  co.flatten_instances = true;
  co.instance_flatten_mode = lightusd::pcp::InstanceFlattenMode::Holder;
  if (!ApplyLoadOptions(opts, &lo, &co)) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG,
                "invalid v2 load options or zero resource limit");
  }
  const bool composed = opts ? opts->composed != 0 : true;
  const uint32_t format =
      opts ? opts->format : uint32_t(LIGHTUSD_FORMAT_AUTO);

  auto stage = std::unique_ptr<lightusd_stage>(new (std::nothrow) lightusd_stage());
  if (!stage) return Fail(LIGHTUSD_ERR_OUT_OF_MEMORY, "alloc failed");

  std::string warn, err;
  bool ok = false;
  n::ResolvedAsset root_asset;
  const bool typed_resolver = lo.resolver &&
      (format == LIGHTUSD_FORMAT_USDA || format == LIGHTUSD_FORMAT_USDC);
  if (typed_resolver) {
    root_asset = lo.resolver->Resolve(filename, "", false);
    if (!root_asset.exists || root_asset.resolved_path.empty()) {
      err = "asset resolver could not resolve root";
    } else if (lo.resolver->NativeFilesystemEnabled() &&
        !lo.resolver->NeedsResolverRead(root_asset.resolved_path) &&
        !lo.resolver->HasMemoryAsset(root_asset.resolved_path) &&
        n::AssetResolver::GetIdentifierScheme(root_asset.resolved_path).empty()) {
      ok = format == LIGHTUSD_FORMAT_USDA
          ? n::LoadUSDA(root_asset.resolved_path, &stage->stage, lo.usda_options, &warn, &err)
          : n::LoadUSDC(root_asset.resolved_path, &stage->stage, lo.usdc_options, &warn, &err);
      if (ok && !lo.resolver->FileIdentityUnchanged(root_asset)) {
        ok = false; err = "root file changed during load";
      }
    } else {
      std::vector<uint8_t> bytes;
      if (lo.resolver->ReadAsset(root_asset, &bytes, &err)) {
        if (bytes.size() > lo.limits.max_input_bytes) err = "root asset exceeds max input bytes";
        else if (n::DetectFormat(bytes.data(), bytes.size()) !=
            (format == LIGHTUSD_FORMAT_USDA ? n::FileFormat::USDA : n::FileFormat::USDC))
          err = "root asset does not match the requested format";
        else ok = n::LoadUSDFromMemory(bytes.data(), bytes.size(), &stage->stage, lo, &warn, &err);
      }
    }
  } else if (format == LIGHTUSD_FORMAT_USDA) {
    ok = n::LoadUSDA(filename, &stage->stage, lo.usda_options, &warn, &err);
  } else if (format == LIGHTUSD_FORMAT_USDC) {
    ok = n::LoadUSDC(filename, &stage->stage, lo.usdc_options, &warn, &err);
  } else if (composed) {
    ok = n::LoadUSDComposed(filename, &stage->stage, lo, &warn, &err, &co);
  } else {
    ok = n::LoadUSD(filename, &stage->stage, lo, &warn, &err);
  }
  if (ok && composed &&
      (format == LIGHTUSD_FORMAT_USDA || format == LIGHTUSD_FORMAT_USDC)) {
    n::AssetResolver resolver = lo.resolver ? *lo.resolver : n::AssetResolver();
    if (lo.resolver) {
      auto config = resolver.GetConfig();
      config.context = lo.resolver->GetCurrentContext();
      resolver.SetConfig(config);
    } else {
      const std::string fn(filename);
      const size_t slash = fn.find_last_of("/\\");
      resolver.SetWorkingDirectory(slash == std::string::npos ? "." :
                                   slash == 0 ? fn.substr(0, 1) : fn.substr(0, slash));
    }
    ok = n::ComposeLoadedStage(&stage->stage, resolver, typed_resolver
        ? root_asset.resolved_path : std::string(filename), lo,
                               &warn, &err, &co);
  }
  if (ok) {
    const std::string fn(filename ? filename : "");
    stage->source_filename = fn;
    const size_t slash = fn.find_last_of("/\\");
    stage->source_dir = slash == std::string::npos ? "." :
                        slash == 0 ? fn.substr(0, 1) : fn.substr(0, slash);
    if (!lo.resolver) {
      n::LoadUSDOptions eval_options(lo);
      // Progress userdata is borrowed only for the original load call.
      eval_options.usda_options.parse_options.progress_callback = {};
      eval_options.usdc_options.crate_options.progress_callback = {};
      stage->file_eval_options.reset(
          new (std::nothrow) n::LoadUSDOptions(std::move(eval_options)));
      if (!stage->file_eval_options)
        return Fail(LIGHTUSD_ERR_OUT_OF_MEMORY, "clip load options allocation failed");
      std::error_code ec;
      const fs::path absolute = fs::absolute(fs::path(fn), ec);
      if (!ec) {
        stage->source_filename = absolute.string();
        stage->source_dir = absolute.parent_path().string();
      }
      if (composed) {
        stage->edit_layers = lightusd_internal::NewEditLayers(
            stage->source_filename, *stage->file_eval_options, &co);
      }
    }
  }
  if (!ok) {
    // Distinguish IO from parse errors coarsely.
    const bool io = err.find("Failed to open") != std::string::npos ||
                    err.find("not found") != std::string::npos ||
                    err.find("Failed to read") != std::string::npos;
    const lightusd_status fallback = io ? LIGHTUSD_ERR_IO : LIGHTUSD_ERR_PARSE;
    return Fail(LoadFailureStatus(err, fallback), err);
  }
  stage->warnings = std::move(warn);
  RetainLayerAssets(stage.get());
  *out = stage.release();
  return LIGHTUSD_OK;
}

lightusd_status lightusd_stage_load_from_memory(const uint8_t* data, size_t size,
                                        const lightusd_load_options* opts,
                                        lightusd_stage** out) {
  if (!data || !size || !out) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "data/out is null or empty");
  }
  *out = nullptr;

  n::LoadUSDOptions lo;
  lightusd::pcp::CompositionOptions co;
  // Same instancing policy as lightusd_stage_load (see comment there).
  co.flatten_instances = true;
  co.instance_flatten_mode = lightusd::pcp::InstanceFlattenMode::Holder;
  if (!ApplyLoadOptions(opts, &lo, &co)) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG,
                "invalid v2 load options or zero resource limit");
  }
  const bool composed = opts ? opts->composed != 0 : true;

  auto stage = std::unique_ptr<lightusd_stage>(new (std::nothrow) lightusd_stage());
  if (!stage) return Fail(LIGHTUSD_ERR_OUT_OF_MEMORY, "alloc failed");

  std::string warn, err;
  if (!n::LoadUSDFromMemory(data, size, &stage->stage, lo, &warn, &err)) {
    return Fail(LoadFailureStatus(err, LIGHTUSD_ERR_PARSE), err);
  }
  // Resolve internal arcs (inherits/references/specializes/variants) like the
  // disk path; external arcs resolve only via resolver callbacks.
  if (composed && n::StageNeedsComposition(stage->stage) &&
      !n::ComposeLoadedStage(&stage->stage, &warn, &err, &co, "<memory>")) {
    return Fail(LoadFailureStatus(err, LIGHTUSD_ERR_PARSE), err);
  }
  stage->warnings = std::move(warn);
  RetainLayerAssets(stage.get());
  *out = stage.release();
  return LIGHTUSD_OK;
}

lightusd_status lightusd_stage_create(lightusd_stage** out) {
  if (!out) return Fail(LIGHTUSD_ERR_INVALID_ARG, "out is null");
  lightusd_stage* stage = new (std::nothrow) lightusd_stage();
  if (!stage) return Fail(LIGHTUSD_ERR_OUT_OF_MEMORY, "alloc failed");
  n::Layer layer;
  layer.meta().metersPerUnit = 1.0;
  stage->stage.SetRootLayer(std::move(layer));
  *out = stage;
  return LIGHTUSD_OK;
}

void lightusd_stage_retain(lightusd_stage* stage) {
  if (stage) stage->references.fetch_add(1, std::memory_order_relaxed);
}

void lightusd_stage_destroy(lightusd_stage* stage) {
  if (stage && stage->references.fetch_sub(1, std::memory_order_acq_rel) == 1)
    delete stage;
}

int lightusd_stage_is_read_only(const lightusd_stage* stage) {
  return stage && bool(stage->snapshot_stage);
}

lightusd_status lightusd_stage_take_warnings(lightusd_stage* stage, lightusd_string** out) {
  if (!stage || !out) return Fail(LIGHTUSD_ERR_INVALID_ARG, "stage/out is null");
  lightusd_string* s = new (std::nothrow) lightusd_string();
  if (!s) return Fail(LIGHTUSD_ERR_OUT_OF_MEMORY, "alloc failed");
  s->s = std::move(stage->warnings);
  stage->warnings.clear();
  *out = s;
  return LIGHTUSD_OK;
}

uint64_t lightusd_stage_generation(const lightusd_stage* stage) {
  return stage ? stage->generation.load(std::memory_order_acquire) : 0;
}

}  // extern "C"

namespace {
n::Stage ImportedPackageStage(const lightusd_stage* stage) {
  n::Stage copy = stage->ReadStage().Clone();
  auto* layer = copy.GetRootLayer();
  copy.Traverse([&](const n::UsdPrim& prim) {
    for (const std::string& name : prim.GetPropertyNames()) {
      const auto* value = prim.GetPropertyValue(name);
      if (!value) continue;
      const auto asset = value->as_asset_path();
      if (!asset) continue;
      auto found = stage->import_asset_paths.find(std::string(*asset));
      if (found != stage->import_asset_paths.end())
        if (auto* spec = layer->prim_at_path_mutable(prim.GetPath().str()))
          spec->set_property_value(n::GetPropNameTable().find(name),
                                   n::Value::MakeAssetPath(found->second));
    }
    return true;
  });
  return copy;
}
}  // namespace

extern "C" {

lightusd_status lightusd_stage_save(const lightusd_stage* stage, const char* filename,
                            const lightusd_save_options* opts) {
  if (!::lightusd::NativeIOEnabled()) return Fail(LIGHTUSD_ERR_UNSUPPORTED, ::lightusd::NativeIOUnavailableMessage());

  if (!stage || !filename) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "stage/filename is null");
  }
  uint32_t format = opts ? opts->format : uint32_t(LIGHTUSD_FORMAT_AUTO);
  if (format == LIGHTUSD_FORMAT_AUTO) {
    const std::string fn(filename);
    if (HasSuffixCI(fn, ".usda")) {
      format = LIGHTUSD_FORMAT_USDA;
    } else if (HasSuffixCI(fn, ".usdz")) {
      format = LIGHTUSD_FORMAT_USDZ;
    } else {
      format = LIGHTUSD_FORMAT_USDC;  // .usdc / .usd default
    }
  }

  std::string err;
  bool ok = false;
  if (format == LIGHTUSD_FORMAT_USDA) {
    ok = n::WriteUSDA(stage->ReadStage(), filename, &err);
  } else if (format == LIGHTUSD_FORMAT_USDC) {
    ok = n::WriteUSDC(stage->ReadStage(), filename, &err);
  } else if (format == LIGHTUSD_FORMAT_USDZ) {
    if (!stage->import_assets.empty())
      return lightusd_stage_save_usdz_with_assets(stage, filename, nullptr,
                                                  nullptr, nullptr, 0);
    n::USDZWriteResult r = n::WriteUSDZToFile(filename, stage->ReadStage());
    ok = r.success;
    err = r.error;
  } else {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "unknown save format");
  }
  if (!ok) return Fail(LIGHTUSD_ERR_IO, err);
  if (format != LIGHTUSD_FORMAT_USDZ && !stage->generated_assets.empty()) {
    const fs::path dir = fs::path(filename).parent_path();
    for (const auto& asset : stage->generated_assets) {
      if (!asset.second) continue;
      const fs::path target = dir / fs::path(asset.first);
      std::error_code ec;
      fs::create_directories(target.parent_path(), ec);
      std::ofstream out(target.string(), std::ios::binary | std::ios::trunc);
      out.write(reinterpret_cast<const char*>(asset.second->data()),
                static_cast<std::streamsize>(asset.second->size()));
      if (!out) return Fail(LIGHTUSD_ERR_IO, "Cannot write generated asset: " + target.string());
    }
  }
  return LIGHTUSD_OK;
}

size_t lightusd_stage_generated_asset_count(const lightusd_stage* stage) {
  return stage ? stage->generated_assets.size() : 0;
}

lightusd_status lightusd_stage_generated_asset(const lightusd_stage* stage, size_t index,
                                               lightusd_sv* path, const uint8_t** data,
                                               size_t* size) {
  if (!stage || !path || !data || !size)
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "invalid generated-asset arguments");
  if (index >= stage->generated_assets.size())
    return Fail(LIGHTUSD_ERR_NOT_FOUND, "generated asset index out of range");
  auto it = stage->generated_assets.begin();
  std::advance(it, static_cast<std::ptrdiff_t>(index));
  *path = {it->first.c_str(), it->first.size()};
  *data = it->second ? it->second->data() : nullptr;
  *size = it->second ? it->second->size() : 0;
  return LIGHTUSD_OK;
}

lightusd_status lightusd_stage_save_usdz_with_assets(
    const lightusd_stage* stage, const char* filename,
    const char* const* asset_names, const uint8_t* const* asset_data,
    const size_t* asset_sizes, size_t asset_count) {
  if (!::lightusd::NativeIOEnabled()) return Fail(LIGHTUSD_ERR_UNSUPPORTED, ::lightusd::NativeIOUnavailableMessage());

  if (!stage || !filename || (asset_count && (!asset_names || !asset_data || !asset_sizes))) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "invalid USDZ asset arguments");
  }
  n::Stage packaged;
  const n::Stage* source = &stage->ReadStage();
  if (!stage->import_assets.empty()) {
    packaged = ImportedPackageStage(stage);
    source = &packaged;
  }
  std::vector<uint8_t> usdc;
  n::USDCWriteResult usdc_result = n::WriteUSDCToMemory(usdc, *source);
  if (!usdc_result.success) return Fail(LIGHTUSD_ERR_IO, usdc_result.error);
  n::USDZAssetViews assets;
  for (const auto& asset : stage->import_assets)
    if (asset.second) assets[asset.first] = {asset.second->data(), asset.second->size()};
  for (size_t i = 0; i < asset_count; ++i) {
    if (!asset_names[i] || (!asset_data[i] && asset_sizes[i] != 0)) {
      return Fail(LIGHTUSD_ERR_INVALID_ARG, "invalid USDZ asset");
    }
    assets[asset_names[i]] = {asset_data[i], asset_sizes[i]};
  }
  std::vector<uint8_t> buffer;
  n::USDZWriteResult result = n::WriteUSDZFromUSDCAndAssetViewsToMemory(
      buffer, usdc.data(), usdc.size(), assets);
  if (!result.success) return Fail(LIGHTUSD_ERR_IO, result.error);
  std::ofstream ofs(filename, std::ios::binary);
  if (!ofs) return Fail(LIGHTUSD_ERR_IO, "failed to open USDZ output");
  ofs.write(reinterpret_cast<const char*>(buffer.data()),
            static_cast<std::streamsize>(buffer.size()));
  if (!ofs) return Fail(LIGHTUSD_ERR_IO, "failed to write USDZ output");
  return LIGHTUSD_OK;
}

lightusd_status lightusd_stage_export_usda(const lightusd_stage* stage,
                                   lightusd_string** out) {
  if (!stage || !out) return Fail(LIGHTUSD_ERR_INVALID_ARG, "stage/out is null");
  lightusd_string* s = new (std::nothrow) lightusd_string();
  if (!s) return Fail(LIGHTUSD_ERR_OUT_OF_MEMORY, "alloc failed");
  n::USDAWriteOptions options;
  options.emit_custom = true;  // Editable layers must preserve authored flags.
  s->s = n::WriteUSDAToString(stage->ReadStage(), options);
  *out = s;
  return LIGHTUSD_OK;
}

lightusd_status lightusd_stage_export_usdc(const lightusd_stage* stage,
                                   lightusd_string** out) {
  if (!stage || !out) return Fail(LIGHTUSD_ERR_INVALID_ARG, "stage/out is null");
  std::vector<uint8_t> buf;
  n::USDCWriteResult r = n::WriteUSDCToMemory(buf, stage->ReadStage());
  if (!r.success) return Fail(LIGHTUSD_ERR_INTERNAL, r.error);
  lightusd_string* s = new (std::nothrow) lightusd_string();
  if (!s) return Fail(LIGHTUSD_ERR_OUT_OF_MEMORY, "alloc failed");
  s->s.assign(reinterpret_cast<const char*>(buf.data()), buf.size());
  *out = s;
  return LIGHTUSD_OK;
}

lightusd_status lightusd_stage_explain_property(
    const lightusd_stage* stage, const char* prim_path, const char* property,
    double time, lightusd_string** out) {
  if (!stage || !prim_path || !property || !out) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "stage/path/property/out is null");
  }
  *out = nullptr;
  const n::Layer* root = stage->ReadStage().GetRootLayer();
  if (!root) return Fail(LIGHTUSD_ERR_NOT_FOUND, "stage has no root layer");

  // A composed stage intentionally contains flattened specs. Reload the
  // original file-backed layer for provenance-sensitive explanations; this
  // preserves variant/arc source paths while the PCP cache still resolves the
  // same composition. In-memory stages retain the existing root layer.
  n::Stage source_stage;
  std::string source_warn, source_err;
  if (!stage->source_filename.empty() &&
      n::LoadUSD(stage->source_filename, &source_stage, &source_warn,
                 &source_err)) {
    root = source_stage.GetRootLayer();
  }

  n::ResolverConfig resolver_config;
  resolver_config.working_directory = stage->source_dir;
  resolver_config.enable_suffix_fallback = false;
  n::AssetResolver resolver(resolver_config);
  std::shared_ptr<n::Layer> root_copy =
      std::make_shared<n::Layer>(root->Clone());
  auto cache = n::pcp::Cache::Open(
      resolver, std::move(root_copy), stage->source_filename);
  if (!cache) return Fail(LIGHTUSD_ERR_COMPOSITION, cache.error());

  n::EvalOptions options;
  options.time = std::isnan(time) ? n::TimeQuery::Default()
                                  : n::TimeQuery::Numeric(time);
  n::PropertyResolutionTrace trace = n::TraceProperty(
      *cache, n::Path(prim_path), property, options);
  lightusd_string* result = new (std::nothrow) lightusd_string();
  if (!result) return Fail(LIGHTUSD_ERR_OUT_OF_MEMORY, "alloc failed");
  result->s = n::PropertyResolutionTraceToJSON(trace);
  *out = result;
  return LIGHTUSD_OK;
}

lightusd_status lightusd_stage_flatten(const lightusd_stage* stage, lightusd_stage** out) {
  if (!stage || !out) return Fail(LIGHTUSD_ERR_INVALID_ARG, "stage/out is null");
  lightusd_stage* flat = new (std::nothrow) lightusd_stage();
  if (!flat) return Fail(LIGHTUSD_ERR_OUT_OF_MEMORY, "alloc failed");
  n::Layer layer = stage->ReadStage().Flatten();
  flat->stage.SetRootLayer(std::move(layer));
  flat->stage.GetMeta() = stage->ReadStage().GetMeta();
  *out = flat;
  return LIGHTUSD_OK;
}

lightusd_status lightusd_flatten_file_to_usdc(const char* in_filename,
                                      const char* out_filename,
                                      const lightusd_load_options* opts) {
  if (!::lightusd::NativeIOEnabled()) return Fail(LIGHTUSD_ERR_UNSUPPORTED, ::lightusd::NativeIOUnavailableMessage());

  if (!in_filename || !out_filename) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "filenames are null");
  }
  n::pipeline::FlattenOptions fo;
  n::LoadUSDOptions load_options;
  if (!ApplyLoadOptions(opts, &load_options, nullptr)) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG,
                "invalid v2 load options or zero resource limit");
  }
  fo.read.max_memory = load_options.limits.max_input_bytes;
  fo.read.max_array_elements = load_options.limits.max_array_elements;
  fo.read.strict_aousd_conformance =
      load_options.input_policy == n::InputPolicy::Untrusted;
  fo.read.use_mmap = load_options.input_policy == n::InputPolicy::Trusted;
  fo.composition.strict_aousd_conformance =
      load_options.input_policy == n::InputPolicy::Untrusted;
  fo.composition.max_layer_memory = load_options.limits.max_asset_bytes;
  fo.composition.max_array_elements = load_options.limits.max_array_elements;
  fo.composition.max_archive_entries =
      load_options.limits.max_archive_entries;
  fo.composition.max_depth = static_cast<int>(std::min<size_t>(
      load_options.limits.max_composition_depth,
      static_cast<size_t>((std::numeric_limits<int>::max)())));
  fo.composition.usda_parse_options.max_file_size =
      load_options.limits.max_asset_bytes;
  fo.composition.usda_parse_options.max_usda_lazy_array_elements =
      load_options.limits.max_array_elements;
  fo.composition.usda_parse_options.max_depth =
      load_options.limits.max_parse_depth;
  fo.composition.usda_parse_options.strict_aousd_conformance =
      load_options.input_policy == n::InputPolicy::Untrusted;

  std::FILE* fp = std::fopen(out_filename, "wb");
  if (!fp) {
    return Fail(LIGHTUSD_ERR_IO,
                std::string("failed to open for write: ") + out_filename);
  }
  if (opts) {
    fo.composition.load_payloads = opts->load_payloads != 0;
    fo.composition.max_layer_memory = load_options.limits.max_asset_bytes;
    fo.composition.usda_parse_options.enable_usda_lazy_arrays =
        opts->enable_usda_lazy_arrays != 0;
    fo.composition.usda_parse_options.max_usda_lazy_array_elements =
        load_options.limits.max_array_elements;
    fo.composition.usda_parse_options.max_depth =
        load_options.limits.max_parse_depth;
    fo.composition.usda_parse_options.num_threads = opts->max_threads;
  }
  auto sink = [fp](const uint8_t* data, size_t size) -> bool {
    return std::fwrite(data, 1, size, fp) == size;
  };
  std::string err;
  const bool ok = n::pipeline::FlattenUSDFileToUSDCToSink(in_filename, sink,
                                                          fo, nullptr, &err);
  std::fclose(fp);
  if (!ok) {
    std::remove(out_filename);
    return Fail(LoadFailureStatus(err, LIGHTUSD_ERR_PARSE), err);
  }
  return LIGHTUSD_OK;
}

// ------------------------------------------------------------
// Stage metadata & stats
// ------------------------------------------------------------

int lightusd_stage_metadata_is_authored(const lightusd_stage* stage, const char* key) {
  if (!stage || !key) return 0;
  const auto& meta = stage->ReadStage().GetMeta();
  if (std::strcmp(key, "defaultPrim") == 0) return meta.defaultPrim_set;
  if (std::strcmp(key, "upAxis") == 0) return meta.upAxis_set;
  if (std::strcmp(key, "metersPerUnit") == 0) return meta.metersPerUnit_set;
  if (std::strcmp(key, "timeCodesPerSecond") == 0) return meta.timeCodesPerSecond_set;
  if (std::strcmp(key, "startTimeCode") == 0) return meta.startTimeCode_set;
  if (std::strcmp(key, "endTimeCode") == 0) return meta.endTimeCode_set;
  if (std::strcmp(key, "framesPerSecond") == 0) return meta.framesPerSecond_set;
  if (std::strcmp(key, "kilogramsPerUnit") == 0) return meta.kilogramsPerUnit_set;
  if (std::strcmp(key, "colorConfiguration") == 0) return meta.colorConfiguration_set;
  if (std::strcmp(key, "colorManagementSystem") == 0) return meta.colorManagementSystem_set;
  if (std::strcmp(key, "doc") == 0) return meta.doc_set;
  if (std::strcmp(key, "comment") == 0) return meta.comment_set;
  return 0;
}

lightusd_status lightusd_stage_get_metadata(const lightusd_stage* stage, const char* key,
                                    lightusd_value** out) {
  if (!stage || !key || !out) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "stage/key/out is null");
  }
  const n::StageMeta& m = stage->ReadStage().GetMeta();
  const std::string k(key);
  n::Value v;
  if (k == "defaultPrim") {
    v = n::Value::MakeToken(m.defaultPrim);
  } else if (k == "upAxis") {
    v = n::Value::MakeToken(m.upAxis);
  } else if (k == "metersPerUnit") {
    v = n::Value(m.metersPerUnit);
  } else if (k == "timeCodesPerSecond") {
    v = n::Value(m.timeCodesPerSecond);
  } else if (k == "startTimeCode") {
    v = n::Value(m.startTimeCode);
  } else if (k == "endTimeCode") {
    v = n::Value(m.endTimeCode);
  } else if (k == "framesPerSecond") {
    v = n::Value(m.framesPerSecond);
  } else if (k == "kilogramsPerUnit") {
    v = n::Value(m.kilogramsPerUnit);
  } else if (k == "doc") {
    v = n::Value(m.doc);
  } else if (k == "comment") {
    v = n::Value(m.comment);
  } else if (k == "colorConfiguration") {
    v = n::Value::MakeAssetPath(m.colorConfiguration);
  } else if (k == "colorManagementSystem") {
    v = n::Value::MakeToken(m.colorManagementSystem);
  } else {
    return Fail(LIGHTUSD_ERR_NOT_FOUND, "unknown stage metadata key: " + k);
  }
  lightusd_value* res = NewValue(std::move(v));
  if (!res) return Fail(LIGHTUSD_ERR_OUT_OF_MEMORY, "alloc failed");
  *out = res;
  return LIGHTUSD_OK;
}

lightusd_status lightusd_stage_set_metadata(lightusd_stage* stage, const char* key,
                                    lightusd_type type, const void* data,
                                    size_t count) {
  if (!stage || !key) return Fail(LIGHTUSD_ERR_INVALID_ARG, "stage/key is null");
  if (stage && stage->snapshot_stage)
    return Fail(LIGHTUSD_ERR_UNSUPPORTED, "snapshot stage is read-only");
  n::Layer* layer = RootLayerOf(stage);
  if (!layer) return Fail(LIGHTUSD_ERR_INTERNAL, "stage has no root layer");

  n::Value v;
  if (!ValueFromRaw(type, count > 1 ? 1 : 0, data, count ? count : 1, &v)) {
    return LIGHTUSD_ERR_INVALID_ARG;
  }

  n::StageMeta& sm = stage->stage.GetMeta();
  n::LayerMeta& lm = layer->meta();
  const std::string k(key);

  auto as_str = [&]() -> n::StringView {
    auto s = v.as_string();
    if (!s) s = v.as_token();
    if (!s) s = v.as_asset_path();
    return s;
  };
  auto as_dbl = [&]() -> bool {
    return v.as_double() != nullptr || v.as_float() != nullptr ||
           v.as_int() != nullptr;
  };
  auto dbl = [&]() -> double {
    if (const double* d = v.as_double()) return *d;
    if (const float* f = v.as_float()) return double(*f);
    if (const int32_t* i = v.as_int()) return double(*i);
    return 0.0;
  };

  if (k == "defaultPrim") {
    auto s = as_str();
    if (!s) return Fail(LIGHTUSD_ERR_TYPE_MISMATCH, "defaultPrim expects a token");
    sm.defaultPrim = *s;
    lm.defaultPrim = *s;
    sm.defaultPrim_set = lm.defaultPrim_set = true;
  } else if (k == "upAxis") {
    auto s = as_str();
    if (!s || (*s != "X" && *s != "Y" && *s != "Z")) {
      return Fail(LIGHTUSD_ERR_INVALID_ARG, "upAxis must be X, Y or Z");
    }
    sm.upAxis = *s;
    lm.upAxis = *s;
    sm.upAxis_set = lm.upAxis_set = true;
  } else if (k == "metersPerUnit") {
    if (!as_dbl()) return Fail(LIGHTUSD_ERR_TYPE_MISMATCH, "expects double");
    sm.metersPerUnit = dbl();
    lm.metersPerUnit = dbl();
    sm.metersPerUnit_set = lm.metersPerUnit_set = true;
  } else if (k == "timeCodesPerSecond") {
    if (!as_dbl()) return Fail(LIGHTUSD_ERR_TYPE_MISMATCH, "expects double");
    sm.timeCodesPerSecond = dbl();
    lm.timeCodesPerSecond = dbl();
    sm.timeCodesPerSecond_set = lm.timeCodesPerSecond_set = true;
  } else if (k == "startTimeCode") {
    if (!as_dbl()) return Fail(LIGHTUSD_ERR_TYPE_MISMATCH, "expects double");
    sm.startTimeCode = dbl();
    lm.startTimeCode = dbl();
    sm.startTimeCode_set = lm.startTimeCode_set = true;
  } else if (k == "endTimeCode") {
    if (!as_dbl()) return Fail(LIGHTUSD_ERR_TYPE_MISMATCH, "expects double");
    sm.endTimeCode = dbl();
    lm.endTimeCode = dbl();
    sm.endTimeCode_set = lm.endTimeCode_set = true;
  } else if (k == "framesPerSecond") {
    if (!as_dbl()) return Fail(LIGHTUSD_ERR_TYPE_MISMATCH, "expects double");
    sm.framesPerSecond = dbl();
    sm.framesPerSecond_set = true;
    lm.framesPerSecond = dbl();
    lm.framesPerSecond_set = true;
  } else if (k == "kilogramsPerUnit") {
    if (!as_dbl()) return Fail(LIGHTUSD_ERR_TYPE_MISMATCH, "expects double");
    sm.kilogramsPerUnit = dbl();
    sm.kilogramsPerUnit_set = true;
    lm.kilogramsPerUnit = dbl();
    lm.kilogramsPerUnit_set = true;
  } else if (k == "doc") {
    auto s = as_str();
    if (!s) return Fail(LIGHTUSD_ERR_TYPE_MISMATCH, "doc expects a string");
    sm.doc = *s;
    lm.doc = *s;
    sm.doc_set = lm.doc_set = true;
  } else if (k == "comment") {
    auto s = as_str();
    if (!s) return Fail(LIGHTUSD_ERR_TYPE_MISMATCH, "comment expects a string");
    sm.comment = *s;
    lm.comment = *s;
    sm.comment_set = lm.comment_set = true;
  } else if (k == "colorConfiguration") {
    auto s = as_str();
    if (!s) return Fail(LIGHTUSD_ERR_TYPE_MISMATCH, "expects an asset path");
    sm.colorConfiguration = *s;
    lm.colorConfiguration = *s;
    sm.colorConfiguration_set = lm.colorConfiguration_set = true;
  } else if (k == "colorManagementSystem") {
    auto s = as_str();
    if (!s) return Fail(LIGHTUSD_ERR_TYPE_MISMATCH, "expects a token");
    sm.colorManagementSystem = *s;
    lm.colorManagementSystem = *s;
    sm.colorManagementSystem_set = lm.colorManagementSystem_set = true;
  } else {
    return Fail(LIGHTUSD_ERR_NOT_FOUND, "unknown stage metadata key: " + k);
  }
  return LIGHTUSD_OK;
}

lightusd_sv lightusd_stage_default_prim_path(const lightusd_stage* stage) {
  if (!stage) return EmptySV();
  return SV(stage->ReadStage().GetMeta().defaultPrim);
}

lightusd_status lightusd_stage_set_default_prim(lightusd_stage* stage,
                                        const char* prim_name) {
  if (!stage || !prim_name) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "stage/name is null");
  }
  return lightusd_stage_set_metadata(stage, "defaultPrim", LIGHTUSD_TYPE_TOKEN,
                                 prim_name, 1);
}

lightusd_status lightusd_stage_sublayers(const lightusd_stage* stage, lightusd_strlist** out) {
  if (!stage || !out) return Fail(LIGHTUSD_ERR_INVALID_ARG, "stage/out is null");
  lightusd_strlist* l = new (std::nothrow) lightusd_strlist();
  if (!l) return Fail(LIGHTUSD_ERR_OUT_OF_MEMORY, "alloc failed");
  if (const n::Layer* layer = stage->ReadStage().GetRootLayer()) {
    l->items = layer->meta().subLayers;
  }
  *out = l;
  return LIGHTUSD_OK;
}

lightusd_status lightusd_stage_add_sublayer_path(lightusd_stage* stage,
                                         const char* asset_path) {
  if (!stage || !asset_path) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "stage/path is null");
  }
  if (stage && stage->snapshot_stage)
    return Fail(LIGHTUSD_ERR_UNSUPPORTED, "snapshot stage is read-only");
  n::Layer* layer = RootLayerOf(stage);
  if (!layer) return Fail(LIGHTUSD_ERR_INTERNAL, "stage has no root layer");
  layer->meta().subLayers.push_back(asset_path);
  layer->meta().subLayers_set = true;
  return LIGHTUSD_OK;
}

lightusd_status lightusd_stage_custom_layer_data(const lightusd_stage* stage,
                                         lightusd_dict_ref* out) {
  if (!stage || !out) return Fail(LIGHTUSD_ERR_INVALID_ARG, "stage/out is null");
  out->_dict = nullptr;
  const n::Layer* layer = stage->ReadStage().GetRootLayer();
  if (!layer) return LIGHTUSD_OK;
  const n::Value& cld = layer->meta().customLayerData;
  if (cld.is_dictionary()) out->_dict = cld.as_dictionary().core();
  return LIGHTUSD_OK;
}

lightusd_status lightusd_stage_get_stats(const lightusd_stage* stage,
                                 lightusd_stage_stats* out) {
  if (!stage || !out) return Fail(LIGHTUSD_ERR_INVALID_ARG, "stage/out is null");
  n::Stage::Stats s = stage->ReadStage().GetStats();
  out->prim_count = s.prim_count;
  out->layer_count = s.layer_count;
  out->total_properties = s.total_properties;
  out->memory_bytes = s.memory_bytes;
  return LIGHTUSD_OK;
}

double lightusd_stage_start_timecode(const lightusd_stage* stage) {
  return stage ? stage->ReadStage().GetStartTimeCode() : 0.0;
}

double lightusd_stage_end_timecode(const lightusd_stage* stage) {
  return stage ? stage->ReadStage().GetEndTimeCode() : 0.0;
}

// ------------------------------------------------------------
// Prim access & traversal
// ------------------------------------------------------------

int lightusd_prim_is_valid(lightusd_prim p) { return SpecFromC(p) != nullptr; }

lightusd_prim lightusd_stage_pseudo_root(const lightusd_stage* stage) {
  if (!stage) {
    lightusd_prim p;
    std::memset(&p, 0, sizeof(p));
    return p;
  }
  return ToC(stage, stage->ReadStage().GetPseudoRoot());
}

lightusd_prim lightusd_stage_prim_at_path(const lightusd_stage* stage, const char* path) {
  lightusd_prim invalid;
  std::memset(&invalid, 0, sizeof(invalid));
  if (!stage || !path) return invalid;
  return ToC(stage, stage->ReadStage().GetPrimAtPath(std::string(path)));
}

lightusd_prim lightusd_stage_default_prim(const lightusd_stage* stage) {
  lightusd_prim invalid;
  std::memset(&invalid, 0, sizeof(invalid));
  if (!stage) return invalid;
  return ToC(stage, stage->ReadStage().GetDefaultPrim());
}

size_t lightusd_stage_root_prim_count(const lightusd_stage* stage) {
  if (!stage) return 0;
  const n::Layer* layer = stage->ReadStage().GetRootLayer();
  return layer ? layer->root_indices().size() : 0;
}

lightusd_prim lightusd_stage_root_prim(const lightusd_stage* stage, size_t index) {
  lightusd_prim invalid;
  std::memset(&invalid, 0, sizeof(invalid));
  if (!stage) return invalid;
  const n::Layer* layer = stage->ReadStage().GetRootLayer();
  if (!layer || index >= layer->root_indices().size()) return invalid;
  uint32_t idx = layer->root_indices()[index];
  const n::PrimSpec* spec = layer->prim(idx);
  if (!spec) return invalid;
  return ToC(stage, n::UsdPrim(spec, layer, idx));
}

size_t lightusd_stage_prim_count(const lightusd_stage* stage) {
  return stage ? stage->ReadStage().GetPrimCount() : 0;
}

lightusd_sv lightusd_prim_name(lightusd_prim p) {
  const n::PrimSpec* spec = SpecFromC(p);
  return spec ? SV(spec->name()) : EmptySV();
}

lightusd_sv lightusd_prim_type_name(lightusd_prim p) {
  const n::PrimSpec* spec = SpecFromC(p);
  return spec ? SV(spec->type_name()) : EmptySV();
}

lightusd_sv lightusd_prim_path(lightusd_prim p) {
  const n::PrimSpec* spec = SpecFromC(p);
  if (!spec) return EmptySV();
  if (!p._pad) return SV(spec->path().str());
  std::lock_guard<std::mutex> lock(p._owner->proxy_mutex);
  if (p._owner->proxy_generation != p._generation ||
      p._pad > p._owner->proxy_ids.size()) return EmptySV();
  const auto& proxy = *p._owner->proxy_ids[p._pad - 1];
  return proxy.GetLayer() == p._layer && proxy.GetIndex() == p._index
             ? SV(proxy.GetPath().str()) : EmptySV();
}

uint64_t lightusd_prim_root_layer_resource_id(lightusd_prim p) {
  const n::PrimSpec* spec = SpecFromC(p);
  if (!spec) return 0;
  const n::Stage& stage = p._owner->ReadStage();
  const n::Layer* root = stage.GetRootLayer();
  const auto* layer = static_cast<const n::Layer*>(p._layer);
  if (!root || layer != root || layer->prim(p._index) != spec) return 0;
  // Prim indices are stable for the lifetime of this stage generation. Offset
  // by one so zero remains the invalid/non-root sentinel.
  return static_cast<uint64_t>(p._index) + 1u;
}

uint8_t lightusd_prim_specifier(lightusd_prim p) {
  const n::PrimSpec* spec = SpecFromC(p);
  return spec ? static_cast<uint8_t>(spec->specifier()) : 0;
}

int lightusd_prim_has_payload(lightusd_prim p) {
  const n::PrimSpec* spec = SpecFromC(p);
  return spec && !spec->meta().payloads.empty();
}

int lightusd_prim_is_active(lightusd_prim p) {
  return FromC(p).IsActive() ? 1 : 0;
}

int lightusd_prim_matches_default_predicate(lightusd_prim p) {
  n::UsdPrim prim = FromC(p);
  if (!prim) return 0;
  // Traverse ancestry once: four separate effective-state queries repeat
  // parent/path remapping, which is significant for large proxy hierarchies.
  while (prim) {
    const auto& meta = prim.GetMeta();
    if (!meta.active || !meta.loaded ||
        prim.GetSpecifier() != n::PrimSpecifier::Def) return 0;
    prim = prim.GetParent();
  }
  return 1;
}

int lightusd_prim_matches_local_default_predicate(lightusd_prim p) {
  const n::UsdPrim prim = FromC(p);
  if (!prim) return 0;
  const auto& meta = prim.GetMeta();
  return meta.active && meta.loaded &&
         prim.GetSpecifier() == n::PrimSpecifier::Def;
}

lightusd_prim lightusd_prim_parent(lightusd_prim p) { return ToC(p._owner, FromC(p).GetParent()); }

size_t lightusd_prim_child_count(lightusd_prim p) {
  return FromC(p).GetChildCount();
}

lightusd_prim lightusd_prim_child(lightusd_prim p, size_t index) {
  return ToC(p._owner, FromC(p).GetChildAt(index));
}

lightusd_prim lightusd_prim_child_by_name(lightusd_prim p, const char* name) {
  lightusd_prim invalid;
  std::memset(&invalid, 0, sizeof(invalid));
  if (!name) return invalid;
  return ToC(p._owner, FromC(p).GetChild(std::string(name)));
}

// ------------------------------------------------------------
// Properties / attributes (read)
// ------------------------------------------------------------

size_t lightusd_prim_property_count(lightusd_prim p) {
  const n::PrimSpec* spec = SpecFromC(p);
  return spec ? spec->properties().size() : 0;
}

lightusd_status lightusd_prim_property_names(lightusd_prim p, lightusd_strlist** out) {
  if (out) *out = nullptr;
  const auto prim = FromC(p);
  if (!prim.IsValid() || !out) return Fail(LIGHTUSD_ERR_INVALID_ARG, "invalid prim/out");
  auto* names = new (std::nothrow) lightusd_strlist();
  if (!names) return Fail(LIGHTUSD_ERR_OUT_OF_MEMORY, "property names alloc failed");
  names->items = prim.GetPropertyNames();
  *out = names;
  return LIGHTUSD_OK;
}

lightusd_status lightusd_attr_copy_default(lightusd_prim p, const char* name,
                                           lightusd_value** out) {
  if (out) *out = nullptr;
  const auto prim = FromC(p);
  if (!prim.IsValid() || !name || !out)
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "invalid prim/name/out");
  const auto* value = prim.GetPropertyValue(name);
  if (!value) return Fail(LIGHTUSD_ERR_NOT_FOUND, "default value not found");
  auto* result = new (std::nothrow) lightusd_value;
  if (!result) return Fail(LIGHTUSD_ERR_OUT_OF_MEMORY, "default allocation failed");
  result->v = value->materialized_copy();
  if (result->v.is_empty()) {
    delete result;
    return Fail(LIGHTUSD_ERR_INTERNAL, "default materialization failed");
  }
  *out = result;
  return LIGHTUSD_OK;
}

lightusd_status lightusd_attr_inspect_default(lightusd_prim p, const char* name,
    lightusd_value_view* out, lightusd_sv* text) {
  if (out) *out = {};
  if (text) *text = EmptySV();
  const auto prim = FromC(p);
  if (!prim.IsValid() || !name || !out) return Fail(LIGHTUSD_ERR_INVALID_ARG, "invalid prim/name/out");
  const auto* value = prim.GetPropertyValue(name);
  if (!value) return Fail(LIGHTUSD_ERR_NOT_FOUND, "default value not found");
  if (value->is_array()) {
    out->type = static_cast<lightusd_type>(value->type_id());
    out->is_array = 1;
    out->count = value->array_size();
    return LIGHTUSD_OK;
  }
  const auto status = MakeView(*value, out);
  if (status != LIGHTUSD_OK) return status;
  if (text) {
    if (auto string = value->as_string()) *text = SV(*string);
    else if (auto token = value->as_token()) *text = SV(*token);
    else if (auto asset = value->as_asset_path()) *text = SV(*asset);
  }
  return LIGHTUSD_OK;
}

lightusd_status lightusd_attr_would_materialize_array(
    lightusd_prim p, const char* name, int* out) {
  if (out) *out = 0;
  if (!name || !out) return Fail(LIGHTUSD_ERR_INVALID_ARG, "name/out is null");
  const auto prim = FromC(p);
  if (!prim.IsValid()) return Fail(LIGHTUSD_ERR_INVALID_ARG, "invalid prim");
  const n::Value* value = prim.GetPropertyValue(name);
  if (!value) return Fail(LIGHTUSD_ERR_NOT_FOUND, "default value not found");
  if (!value->is_array())
    return Fail(LIGHTUSD_ERR_TYPE_MISMATCH, "property is not an array");
  *out = value->is_lazy() && !lightusd::CanBorrowLazyFlat(*value);
  return LIGHTUSD_OK;
}

lightusd_sv lightusd_prim_property_name(lightusd_prim p, size_t index) {
  const n::PrimSpec* spec = SpecFromC(p);
  if (!spec || index >= spec->properties().size()) return EmptySV();
  const n::PropSlot& slot = spec->properties().slots()[index];
  return SV(n::GetPropNameTable().get(slot.name_id));
}

uint16_t lightusd_prim_property_flags_at(lightusd_prim p, size_t index) {
  const n::PrimSpec* spec = SpecFromC(p);
  if (!spec || index >= spec->properties().size()) return 0;
  return spec->properties().slots()[index].flags;
}

int lightusd_prim_has_property(lightusd_prim p, const char* name) {
  const n::PrimSpec* spec = SpecFromC(p);
  if (!spec || !name) return 0;
  return spec->property(std::string(name)) != nullptr ? 1 : 0;
}

uint16_t lightusd_prim_property_flags(lightusd_prim p, const char* name) {
  const n::PrimSpec* spec = SpecFromC(p);
  if (!spec || !name) return 0;
  const n::PropSlot* slot = spec->property(std::string(name));
  return slot ? slot->flags : 0;
}

lightusd_sv lightusd_prim_property_type_name(lightusd_prim p, const char* name) {
  const n::PrimSpec* spec = SpecFromC(p);
  if (!spec || !name) return EmptySV();
  const std::string* tn = spec->property_type_name(std::string(name));
  if (tn && !tn->empty()) return SV(*tn);
  const auto* definition = n::GetSchemaRegistry().FindProperty(*spec, name);
  return definition ? SV(definition->type_name) : EmptySV();
}

lightusd_status lightusd_attr_get(lightusd_prim p, const char* name,
                          lightusd_value_view* out) {
  lightusd_status st;
  const n::Value* v = FindDefaultValue(p, name, &st);
  if (!v) return st;
  return MakeView(*v, out);
}

lightusd_status lightusd_attr_get_string(lightusd_prim p, const char* name, lightusd_sv* out) {
  if (!out) return Fail(LIGHTUSD_ERR_INVALID_ARG, "out is null");
  lightusd_status st;
  const n::Value* v = FindDefaultValue(p, name, &st);
  if (!v) return st;
  auto s = v->as_string();
  if (!s) s = v->as_token();
  if (!s) s = v->as_asset_path();
  if (!s) return Fail(LIGHTUSD_ERR_TYPE_MISMATCH, "property is not string-family");
  *out = SV(*s);
  return LIGHTUSD_OK;
}

lightusd_status lightusd_attr_get_token_array(lightusd_prim p, const char* name,
                                      lightusd_strlist** out) {
  if (!out) return Fail(LIGHTUSD_ERR_INVALID_ARG, "out is null");
  lightusd_status st;
  const n::Value* v = FindDefaultValue(p, name, &st);
  if (!v) return st;
  auto arr = v->as_token_array();
  if (!arr) {
    return Fail(LIGHTUSD_ERR_TYPE_MISMATCH, "property is not a token array");
  }
  lightusd_strlist* l = new (std::nothrow) lightusd_strlist();
  if (!l) return Fail(LIGHTUSD_ERR_OUT_OF_MEMORY, "alloc failed");
  l->items.assign(arr->begin(), arr->end());
  *out = l;
  return LIGHTUSD_OK;
}

lightusd_status lightusd_attr_metadata(lightusd_prim p, const char* name, const char* key,
                               lightusd_value** out) {
  if (!name || !key || !out) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "name/key/out is null");
  }
  const n::PrimSpec* spec = SpecFromC(p);
  if (!spec) return Fail(LIGHTUSD_ERR_INVALID_ARG, "invalid prim");
  const n::PropMeta* meta = spec->property_meta(std::string(name));
  if (!meta) {
    return Fail(LIGHTUSD_ERR_NOT_FOUND, "no property metadata authored");
  }

  const std::string k(key);
  n::Value v;
  if (k == "interpolation" && (meta->authored & n::PropMeta::kInterpolation)) {
    v = n::Value::MakeToken(meta->interpolation);
  } else if (k == "elementSize" &&
             (meta->authored & n::PropMeta::kElementSize)) {
    v = n::Value(meta->elementSize);
  } else if (k == "colorSpace" && (meta->authored & n::PropMeta::kColorSpace)) {
    v = n::Value::MakeToken(meta->colorSpace);
  } else if (k == "displayName" &&
             (meta->authored & n::PropMeta::kDisplayName)) {
    v = n::Value(meta->displayName);
  } else if (k == "displayGroup" &&
             (meta->authored & n::PropMeta::kDisplayGroup)) {
    v = n::Value(meta->displayGroup);
  } else if (k == "doc" && (meta->authored & n::PropMeta::kDoc)) {
    v = n::Value(meta->doc);
  } else if (k == "hidden" && (meta->authored & n::PropMeta::kHidden)) {
    v = n::Value(meta->hidden);
  } else if (k == "renderType" && (meta->authored & n::PropMeta::kRenderType)) {
    v = n::Value::MakeToken(meta->renderType);
  } else if (k == "connectability" &&
             (meta->authored & n::PropMeta::kConnectability)) {
    v = n::Value::MakeToken(meta->connectability);
  } else if (k == "bindMaterialAs" &&
             (meta->authored & n::PropMeta::kBindMaterialAs)) {
    v = n::Value::MakeToken(meta->bindMaterialAs);
  } else if (k == "weight" && (meta->authored & n::PropMeta::kWeight)) {
    v = n::Value(meta->weight);
  } else {
    return Fail(LIGHTUSD_ERR_NOT_FOUND, "property metadata key not authored: " + k);
  }
  lightusd_value* res = NewValue(std::move(v));
  if (!res) return Fail(LIGHTUSD_ERR_OUT_OF_MEMORY, "alloc failed");
  *out = res;
  return LIGHTUSD_OK;
}

lightusd_status lightusd_attr_custom_data(lightusd_prim p, const char* name,
                                  lightusd_dict_ref* out) {
  if (!name || !out) return Fail(LIGHTUSD_ERR_INVALID_ARG, "name/out is null");
  out->_dict = nullptr;
  const n::PrimSpec* spec = SpecFromC(p);
  if (!spec) return Fail(LIGHTUSD_ERR_INVALID_ARG, "invalid prim");
  const n::PropMeta* meta = spec->property_meta(std::string(name));
  if (meta && meta->customData.is_dictionary()) {
    out->_dict = meta->customData.as_dictionary().core();
  }
  return LIGHTUSD_OK;
}

size_t lightusd_attr_connection_count(lightusd_prim p, const char* name) {
  const n::PrimSpec* spec = SpecFromC(p);
  if (!spec || !name) return 0;
  const std::vector<n::Path>* targets = spec->connection(std::string(name));
  return targets ? targets->size() : 0;
}

lightusd_sv lightusd_attr_connection(lightusd_prim p, const char* name, size_t index) {
  const n::PrimSpec* spec = SpecFromC(p);
  if (!spec || !name) return EmptySV();
  const std::vector<n::Path>* targets = spec->connection(std::string(name));
  if (!targets || index >= targets->size()) return EmptySV();
  return SV((*targets)[index].str());
}

lightusd_status lightusd_attr_eval(const lightusd_stage* stage, lightusd_prim p,
                           const char* name, double time, lightusd_value** out) {
  return lightusd_attr_eval_ex(stage, p, name, time, 1, 1, out);
}

// Value-clip stages are expensive to parse, and a scene can query the same
// clip set for thousands of attributes. Share one bounded cache per stage; it
// is created on first use so stages that never consult clips pay nothing.
static std::shared_ptr<n::ValueClipStageCache> ClipStageCacheFor(
    const lightusd_stage* stage) {
  std::lock_guard<std::mutex> lock(stage->clip_cache_mutex);
  if (!stage->clip_stage_cache) {
    auto cache = std::make_shared<n::ValueClipStageCache>();
    // Clip files may be rewritten while the stage is alive (the Python API
    // documents lazy re-reads), so validate each hit against the file stamp.
    cache->revalidate_file_stamps = true;
    stage->clip_stage_cache = std::move(cache);
  }
  return stage->clip_stage_cache;
}

lightusd_status lightusd_attr_eval_ex(const lightusd_stage* stage, lightusd_prim p,
                                      const char* name, double time,
                                      uint8_t interp_mode,
                                      uint8_t follow_connections,
                                      lightusd_value** out) {
  if (!stage || !name || !out) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "stage/name/out is null");
  }
  if (p._owner != stage || !SpecFromC(p))
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "invalid prim or different owner");
  n::EvalOptions options;
  options.time = std::isnan(time) ? n::TimeQuery::Default()
                                  : n::TimeQuery::Numeric(time);
  if (interp_mode > 1) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "unknown interpolation mode");
  }
  options.interp = interp_mode == 0 ? n::TimeInterpolation::Held
                                    : n::TimeInterpolation::Linear;
  options.follow_connections = follow_connections != 0;
  if (!stage->source_dir.empty()) {
    if (stage->file_eval_options)
      options.strict_aousd_conformance =
          stage->file_eval_options->input_policy == n::InputPolicy::Untrusted;
    // Most queries never consult clips. Defer resolver/options construction
    // until resolution actually requests an asset; otherwise every ordinary
    // mesh array read pays allocations and a getcwd syscall. The stage-owned
    // cache is what keeps clip-consulting queries from re-parsing the same
    // clip layers for every attribute.
    options.clip_stage_cache = ClipStageCacheFor(stage);
    options.clip_stage_loader = [stage](const std::string& asset,
                                       n::Stage* clip, std::string* warning,
                                       std::string* error) {
      n::ResolverConfig config;
      config.working_directory = stage->source_dir;
      n::AssetResolver resolver(config);
      n::LoadUSDOptions clip_options = stage->file_eval_options
          ? *stage->file_eval_options : n::LoadUSDOptions();
      clip_options.resolver = &resolver;
      const n::ResolvedAsset resolved = resolver.Resolve(asset);
      return resolved.exists &&
             n::LoadUSDComposed(resolved.resolved_path, clip, clip_options,
                                warning, error);
    };
  }
  n::EvalResult r = n::AttributeEval(&stage->ReadStage()).EvalWith(
      FromC(p), std::string(name), options);
  if (!r.success) {
    return Fail(r.error.empty() ? LIGHTUSD_ERR_NOT_FOUND
                               : LoadFailureStatus(r.error, LIGHTUSD_ERR_PARSE),
                std::string("attribute evaluation failed for: ") + name +
                    (r.error.empty() ? "" : ": " + r.error));
  }
  lightusd_value* res = NewValue(std::move(r.value));
  if (!res) return Fail(LIGHTUSD_ERR_OUT_OF_MEMORY, "alloc failed");
  *out = res;
  return LIGHTUSD_OK;
}

lightusd_status lightusd_prim_local_transform(lightusd_prim p, double time,
                                      double out16[16]) {
  if (!out16) return Fail(LIGHTUSD_ERR_INVALID_ARG, "out is null");
  n::UsdPrim prim = FromC(p);
  if (!prim.IsValid()) return Fail(LIGHTUSD_ERR_INVALID_ARG, "invalid prim");
  if (!n::ComputeLocalTransform(prim, out16, time)) {
    return Fail(LIGHTUSD_ERR_INTERNAL, "failed to compute local transform");
  }
  return LIGHTUSD_OK;
}

lightusd_status lightusd_prim_world_transform(const lightusd_stage* stage, lightusd_prim p,
                                      double time, double out16[16]) {
  if (!stage || !out16) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "stage/out is null");
  }
  if (p._owner != stage)
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "prim belongs to another stage");
  n::UsdPrim prim = FromC(p);
  if (!prim.IsValid()) return Fail(LIGHTUSD_ERR_INVALID_ARG, "invalid prim");
  if (!n::ComputeWorldTransform(stage->ReadStage(), prim, out16,
                                                    time)) {
    return Fail(LIGHTUSD_ERR_INTERNAL, "failed to compute world transform");
  }
  return LIGHTUSD_OK;
}

// ------------------------------------------------------------
// Time samples
// ------------------------------------------------------------

static const std::vector<std::pair<double, uint32_t>>* SamplesOf(
    lightusd_prim p, const char* name) {
  const n::PrimSpec* spec = SpecFromC(p);
  if (!spec || !name) return nullptr;
  n::PropNameId id = n::GetPropNameTable().find(name);
  if (!id.is_valid()) return nullptr;
  return spec->time_samples(id);
}

int lightusd_attr_has_timesamples(lightusd_prim p, const char* name) {
  const auto* samples = SamplesOf(p, name);
  return (samples && !samples->empty()) ? 1 : 0;
}

size_t lightusd_attr_timesample_count(lightusd_prim p, const char* name) {
  const auto* samples = SamplesOf(p, name);
  return samples ? samples->size() : 0;
}

size_t lightusd_attr_timesample_times(lightusd_prim p, const char* name, double* out,
                                  size_t cap) {
  const auto* samples = SamplesOf(p, name);
  if (!samples) return 0;
  if (out) {
    const size_t ncopy = std::min(cap, samples->size());
    for (size_t i = 0; i < ncopy; ++i) out[i] = (*samples)[i].first;
  }
  return samples->size();
}

lightusd_status lightusd_attr_timesample_at(lightusd_prim p, const char* name,
                                    size_t index, double* time,
                                    lightusd_value_view* out) {
  const auto* samples = SamplesOf(p, name);
  if (!samples) {
    return Fail(LIGHTUSD_ERR_NOT_FOUND,
                std::string("no time samples for: ") + (name ? name : ""));
  }
  if (index >= samples->size()) {
    return Fail(LIGHTUSD_ERR_NOT_FOUND, "time sample index out of range");
  }
  const n::PrimSpec* spec = SpecFromC(p);
  const n::Value* v = spec->time_sample_value((*samples)[index].second);
  if (!v) return Fail(LIGHTUSD_ERR_INTERNAL, "sample value missing");
  if (time) *time = (*samples)[index].first;
  return MakeView(*v, out);
}

lightusd_status lightusd_attr_interpolate(lightusd_prim p, const char* name, double time,
                                  uint8_t interp_mode, lightusd_value** out) {
  if (!name || !out) return Fail(LIGHTUSD_ERR_INVALID_ARG, "name/out is null");
  const n::PrimSpec* spec = SpecFromC(p);
  if (!spec) return Fail(LIGHTUSD_ERR_INVALID_ARG, "invalid prim");
  n::SampleResult r = spec->interpolate_time_sample(
      std::string(name), time,
      interp_mode == 0 ? n::TimeInterpolation::Held
                       : n::TimeInterpolation::Linear);
  if (!r.success) {
    return Fail(LIGHTUSD_ERR_NOT_FOUND,
                std::string("no time samples for: ") + name);
  }
  lightusd_value* res = NewValue(std::move(r.value));
  if (!res) return Fail(LIGHTUSD_ERR_OUT_OF_MEMORY, "alloc failed");
  *out = res;
  return LIGHTUSD_OK;
}

// ------------------------------------------------------------
// Relationships
// ------------------------------------------------------------

size_t lightusd_prim_relationship_count(lightusd_prim p) {
  return FromC(p).GetRelationshipNames().size();
}

lightusd_status lightusd_prim_relationship_names(lightusd_prim p, lightusd_strlist** out) {
  if (out) *out = nullptr;
  const auto prim = FromC(p);
  if (!prim.IsValid() || !out) return Fail(LIGHTUSD_ERR_INVALID_ARG, "invalid prim/out");
  auto* names = new (std::nothrow) lightusd_strlist();
  if (!names) return Fail(LIGHTUSD_ERR_OUT_OF_MEMORY, "alloc failed");
  names->items = prim.GetRelationshipNames();
  *out = names;
  return LIGHTUSD_OK;
}

int lightusd_prim_has_relationship(lightusd_prim p, const char* name) {
  return name && FromC(p).GetRelationship(name) != nullptr;
}

size_t lightusd_rel_target_count(lightusd_prim p, const char* name) {
  const auto* targets = name ? FromC(p).GetRelationship(name) : nullptr;
  return targets ? targets->size() : 0;
}

lightusd_status lightusd_prim_bound_material_path(
    const lightusd_stage* stage, lightusd_prim prim, const char* purpose,
    lightusd_string** out) {
  if (out) *out = nullptr;
  if (!stage || !out || prim._owner != stage || !SpecFromC(prim))
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "invalid material binding query");
  const auto native = FromC(prim);
  const std::string path = !purpose || !*purpose
      ? n::GetInheritedBoundMaterialPath(stage->ReadStage(),
                                          native.GetPath().str())
      : n::GetInheritedBoundMaterialPathForPurpose(stage->ReadStage(),
                                                    native.GetPath().str(),
                                                    purpose);
  auto* result = new (std::nothrow) lightusd_string();
  if (!result) return Fail(LIGHTUSD_ERR_OUT_OF_MEMORY, "string allocation failed");
  result->s = path;
  *out = result;
  return LIGHTUSD_OK;
}

lightusd_status lightusd_material_shader_path(
    const lightusd_stage* stage, lightusd_prim material, uint8_t kind,
    lightusd_string** out) {
  if (out) *out = nullptr;
  if (!stage || !out || material._owner != stage || !SpecFromC(material))
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "invalid material shader query");
  if (kind > LIGHTUSD_MATERIAL_SHADER_VOLUME)
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "invalid material shader kind");
  const auto prim = FromC(material);
  if (!n::IsMaterial(prim))
    return Fail(LIGHTUSD_ERR_TYPE_MISMATCH, "prim is not Material");
  std::string path;
  switch (kind) {
    case LIGHTUSD_MATERIAL_SHADER_SURFACE:
      path = n::GetSurfaceShader(stage->ReadStage(), prim); break;
    case LIGHTUSD_MATERIAL_SHADER_DISPLACEMENT:
      path = n::GetDisplacementShader(stage->ReadStage(), prim); break;
    case LIGHTUSD_MATERIAL_SHADER_VOLUME:
      path = n::GetVolumeShader(stage->ReadStage(), prim); break;
    default: break;
  }
  auto* result = new (std::nothrow) lightusd_string();
  if (!result) return Fail(LIGHTUSD_ERR_OUT_OF_MEMORY, "string allocation failed");
  result->s = std::move(path);
  *out = result;
  return LIGHTUSD_OK;
}

lightusd_status lightusd_shader_port_value(
    const lightusd_stage* stage, lightusd_prim shader, const char* input,
    double time, lightusd_value** out) {
  if (out) *out = nullptr;
  if (!stage || !input || !*input || !out || shader._owner != stage ||
      !SpecFromC(shader) || !std::isfinite(time))
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "invalid shader port query");
  n::Value value;
  if (!n::ResolveShaderPortValue(stage->ReadStage(), FromC(shader), input,
                                 &value, time))
    return Fail(LIGHTUSD_ERR_NOT_FOUND, "shader port value unavailable");
  lightusd_value* result = NewValue(std::move(value));
  if (!result) return Fail(LIGHTUSD_ERR_OUT_OF_MEMORY, "value allocation failed");
  *out = result;
  return LIGHTUSD_OK;
}

lightusd_sv lightusd_rel_target(lightusd_prim p, const char* name, size_t index) {
  const auto* targets = name ? FromC(p).GetRelationship(name) : nullptr;
  if (!targets || index >= targets->size()) return EmptySV();
  return SV((*targets)[index].str());
}

// ------------------------------------------------------------
// Variants (read)
// ------------------------------------------------------------

static const std::vector<std::string>* ArcPaths(lightusd_prim p, uint8_t arc_type) {
  const auto* spec = SpecFromC(p);
  if (!spec) return nullptr;
  const auto& meta = spec->meta();
  switch (arc_type) {
    case LIGHTUSD_ARC_REFERENCE: return &meta.references.get();
    case LIGHTUSD_ARC_PAYLOAD: return &meta.payloads.get();
    case LIGHTUSD_ARC_INHERIT: return &meta.inherits.get();
    case LIGHTUSD_ARC_SPECIALIZE: return &meta.specializes.get();
    default: return nullptr;
  }
}
size_t lightusd_prim_arc_count(lightusd_prim p, uint8_t arc_type) {
  const auto* arcs = ArcPaths(p, arc_type);
  return arcs ? arcs->size() : 0;
}
lightusd_sv lightusd_prim_arc_text(lightusd_prim p, uint8_t arc_type, size_t index) {
  const auto* arcs = ArcPaths(p, arc_type);
  return arcs && index < arcs->size() ? SV((*arcs)[index]) : EmptySV();
}
lightusd_status lightusd_prim_variant_selection_names(lightusd_prim p, lightusd_strlist** out) {
  if (out) *out = nullptr;
  const auto* spec = SpecFromC(p);
  if (!spec || !out) return Fail(LIGHTUSD_ERR_INVALID_ARG, "invalid prim/out");
  auto* names = new (std::nothrow) lightusd_strlist();
  if (!names) return Fail(LIGHTUSD_ERR_OUT_OF_MEMORY, "alloc failed");
  for (const auto& selection : spec->meta().variantSelections())
    names->items.push_back(selection.first);
  *out = names;
  return LIGHTUSD_OK;
}

static const n::PrimVariantSetData* FindVariantSet(lightusd_prim p,
                                               const char* set_name) {
  const n::PrimSpec* spec = SpecFromC(p);
  if (!spec || !set_name) return nullptr;
  for (const n::PrimVariantSetData& vs : spec->meta().variantSets()) {
    if (vs.name == set_name) return &vs;
  }
  return nullptr;
}

size_t lightusd_prim_variant_set_count(lightusd_prim p) {
  const n::PrimSpec* spec = SpecFromC(p);
  return spec ? spec->meta().variantSets().size() : 0;
}

lightusd_sv lightusd_prim_variant_set_name(lightusd_prim p, size_t set_index) {
  const n::PrimSpec* spec = SpecFromC(p);
  if (!spec || set_index >= spec->meta().variantSets().size()) {
    return EmptySV();
  }
  return SV(spec->meta().variantSets()[set_index].name);
}

size_t lightusd_variant_count(lightusd_prim p, const char* set_name) {
  const n::PrimVariantSetData* vs = FindVariantSet(p, set_name);
  return vs ? vs->variants.size() : 0;
}

lightusd_sv lightusd_variant_name(lightusd_prim p, const char* set_name, size_t index) {
  const n::PrimVariantSetData* vs = FindVariantSet(p, set_name);
  if (!vs || index >= vs->variants.size()) return EmptySV();
  return SV(vs->variants[index].name);
}

lightusd_sv lightusd_variant_selection(lightusd_prim p, const char* set_name) {
  const n::PrimSpec* spec = SpecFromC(p);
  if (!spec || !set_name) return EmptySV();
  // Explicit selections list wins over the set's own `selected`.
  for (const auto& sel : spec->meta().variantSelections()) {
    if (sel.first == set_name) return SV(sel.second);
  }
  const n::PrimVariantSetData* vs = FindVariantSet(p, set_name);
  if (vs) return SV(vs->selected);
  return EmptySV();
}

// ------------------------------------------------------------
// Prim metadata
// ------------------------------------------------------------

lightusd_status lightusd_prim_get_metadata(lightusd_prim p, const char* key,
                                   lightusd_value** out) {
  if (!key || !out) return Fail(LIGHTUSD_ERR_INVALID_ARG, "key/out is null");
  const n::PrimSpec* spec = SpecFromC(p);
  if (!spec) return Fail(LIGHTUSD_ERR_INVALID_ARG, "invalid prim");
  const n::PrimMetadata& m = spec->meta();
  const std::string k(key);
  n::Value v;
  if (k == "active") {
    if (!m.active_authored) return Fail(LIGHTUSD_ERR_NOT_FOUND, "active unauthored");
    v = n::Value(m.active);
  } else if (k == "hidden") {
    if (!m.hidden_authored) return Fail(LIGHTUSD_ERR_NOT_FOUND, "hidden unauthored");
    v = n::Value(m.hidden);
  } else if (k == "instanceable") {
    if (!m.instanceable_authored && !m.instanceable)
      return Fail(LIGHTUSD_ERR_NOT_FOUND, "instanceable unauthored");
    v = n::Value(m.instanceable);
  } else if (k == "kind") {
    if (!m.kindAuthored()) return Fail(LIGHTUSD_ERR_NOT_FOUND, "kind unauthored");
    v = n::Value::MakeToken(m.kind());
  } else if (k == "doc") {
    if (!m.doc_authored()) return Fail(LIGHTUSD_ERR_NOT_FOUND, "doc unauthored");
    v = n::Value(m.doc());
  } else if (k == "comment") {
    if (!m.comment_authored()) {
      return Fail(LIGHTUSD_ERR_NOT_FOUND, "comment unauthored");
    }
    v = n::Value(m.comment());
  } else if (k == "displayName") {
    if (!m.displayNameAuthored()) {
      return Fail(LIGHTUSD_ERR_NOT_FOUND, "displayName unauthored");
    }
    v = n::Value(m.displayName());
  } else if (k == "apiSchemas") {
    if (!m.apiSchemasAuthored()) {
      return Fail(LIGHTUSD_ERR_NOT_FOUND, "apiSchemas unauthored");
    }
    v = n::Value::MakeTokenArray(m.apiSchemas());
  } else {
    return Fail(LIGHTUSD_ERR_NOT_FOUND, "unknown prim metadata key: " + k);
  }
  lightusd_value* res = NewValue(std::move(v));
  if (!res) return Fail(LIGHTUSD_ERR_OUT_OF_MEMORY, "alloc failed");
  *out = res;
  return LIGHTUSD_OK;
}

lightusd_status lightusd_prim_metadata_is_authored(
    lightusd_prim p, const char* key, int* out_authored) {
  if (!key || !out_authored)
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "key/out_authored is null");
  const n::PrimSpec* spec = SpecFromC(p);
  if (!spec) return Fail(LIGHTUSD_ERR_INVALID_ARG, "invalid prim");
  const n::PrimMetadata& m = spec->meta();
  const std::string k(key);
  if (k == "active") *out_authored = m.active_authored;
  else if (k == "hidden") *out_authored = m.hidden_authored;
  else if (k == "instanceable") *out_authored = m.instanceable_authored || m.instanceable;
  else if (k == "kind") *out_authored = m.kindAuthored();
  else if (k == "doc") *out_authored = m.doc_authored();
  else if (k == "comment") *out_authored = m.comment_authored();
  else if (k == "displayName") *out_authored = m.displayNameAuthored();
  else if (k == "apiSchemas") *out_authored = m.apiSchemasAuthored();
  else return Fail(LIGHTUSD_ERR_NOT_FOUND, "unknown prim metadata key: " + k);
  return LIGHTUSD_OK;
}

lightusd_status lightusd_prim_custom_data(lightusd_prim p, lightusd_dict_ref* out) {
  if (!out) return Fail(LIGHTUSD_ERR_INVALID_ARG, "out is null");
  out->_dict = nullptr;
  const n::PrimSpec* spec = SpecFromC(p);
  if (!spec) return Fail(LIGHTUSD_ERR_INVALID_ARG, "invalid prim");
  const n::Value& cd = spec->meta().customData();
  if (cd.is_dictionary()) out->_dict = cd.as_dictionary().core();
  return LIGHTUSD_OK;
}

lightusd_status lightusd_prim_asset_info(lightusd_prim p, lightusd_dict_ref* out) {
  if (!out) return Fail(LIGHTUSD_ERR_INVALID_ARG, "out is null");
  out->_dict = nullptr;
  const n::PrimSpec* spec = SpecFromC(p);
  if (!spec) return Fail(LIGHTUSD_ERR_INVALID_ARG, "invalid prim");
  const n::Value& ai = spec->meta().assetInfo();
  if (ai.is_dictionary()) out->_dict = ai.as_dictionary().core();
  return LIGHTUSD_OK;
}

lightusd_sv lightusd_prim_kind(lightusd_prim p) {
  const n::PrimSpec* spec = SpecFromC(p);
  return spec ? SV(spec->meta().kind()) : EmptySV();
}

lightusd_sv lightusd_prim_instance_prototype_path(lightusd_prim p) {
  const n::PrimSpec* spec = SpecFromC(p);
  return spec ? SV(spec->meta().instance_prototype()) : EmptySV();
}

int lightusd_prim_has_value_clips(lightusd_prim p) {
  const n::PrimSpec* spec = SpecFromC(p);
  return spec && spec->meta().clips().is_dictionary();
}


// ------------------------------------------------------------
// Authoring
// ------------------------------------------------------------

lightusd_status lightusd_stage_define_prim(lightusd_stage* stage, const char* path,
                                   const char* type_name, uint8_t specifier,
                                   lightusd_prim* out) {
  if (out) std::memset(out, 0, sizeof(*out));
  if (!stage || !path) return Fail(LIGHTUSD_ERR_INVALID_ARG, "stage/path is null");
  if (specifier > 2) return Fail(LIGHTUSD_ERR_INVALID_ARG, "invalid specifier");
  if (stage && stage->snapshot_stage)
    return Fail(LIGHTUSD_ERR_UNSUPPORTED, "snapshot stage is read-only");
  n::Layer* layer = RootLayerOf(stage);
  if (!layer) return Fail(LIGHTUSD_ERR_INTERNAL, "stage has no root layer");

  uint32_t idx = layer->define_prim_at_path(
      path, type_name ? type_name : "",
      static_cast<n::PrimSpecifier>(specifier));
  if (idx == UINT32_MAX) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG,
                std::string("invalid prim path: ") + path);
  }
  stage->generation.fetch_add(1, std::memory_order_acq_rel);
  if (out) {
    *out = ToC(stage, n::UsdPrim(layer->prim(idx), layer, idx));
  }
  return LIGHTUSD_OK;
}

lightusd_status lightusd_stage_remove_prim(lightusd_stage* stage, const char* path) {
  if (!stage || !path) return Fail(LIGHTUSD_ERR_INVALID_ARG, "stage/path is null");
  if (stage && stage->snapshot_stage)
    return Fail(LIGHTUSD_ERR_UNSUPPORTED, "snapshot stage is read-only");
  n::Layer* layer = RootLayerOf(stage);
  if (!layer) return Fail(LIGHTUSD_ERR_INTERNAL, "stage has no root layer");
  if (!layer->remove_prim_at_path(path)) {
    return Fail(LIGHTUSD_ERR_NOT_FOUND, std::string("no prim at path: ") + path);
  }
  stage->generation.fetch_add(1, std::memory_order_acq_rel);
  return LIGHTUSD_OK;
}

lightusd_status lightusd_stage_rename_prim(lightusd_stage* stage, const char* path,
                                  const char* new_name) {
  if (!stage || !path || !new_name) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "stage/path/new_name is null");
  }
  if (stage->snapshot_stage)
    return Fail(LIGHTUSD_ERR_UNSUPPORTED, "snapshot stage is read-only");
  n::Layer* layer = RootLayerOf(stage);
  if (!layer) return Fail(LIGHTUSD_ERR_INTERNAL, "stage has no root layer");
  if (!layer->prim_at_path(std::string(path))) {
    return Fail(LIGHTUSD_ERR_NOT_FOUND, std::string("no prim at path: ") + path);
  }
  if (!layer->rename_prim_at_path(path, new_name)) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG,
                std::string("cannot rename to '") + new_name +
                    "': invalid identifier or sibling collision");
  }
  stage->generation.fetch_add(1, std::memory_order_acq_rel);
  return LIGHTUSD_OK;
}

lightusd_status lightusd_attr_set(lightusd_stage* stage, const char* prim_path,
                          const char* name, lightusd_type type, uint8_t is_array,
                          const void* data, size_t count, uint16_t flags) {
  lightusd_value value;
  if (!ValueFromRaw(type, is_array, data, count, &value.v)) return LIGHTUSD_ERR_INVALID_ARG;
  return lightusd_attr_set_value(stage, prim_path, name, &value, flags);
}

lightusd_status lightusd_attr_set_value(lightusd_stage* stage, const char* prim_path,
    const char* name, const lightusd_value* value, uint16_t flags) {
  if (!value) return Fail(LIGHTUSD_ERR_INVALID_ARG, "value is null");
  const auto type = static_cast<lightusd_type>(value->v.type_id());
  if (!name) return Fail(LIGHTUSD_ERR_INVALID_ARG, "name is null");
  if (!IsValidAttrName(name)) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "name is not a valid identifier");
  }
  lightusd_status st;
  n::PrimSpec* spec = MutablePrimAt(stage, prim_path, &st);
  if (!spec) return st;

  n::Value v = value->v;
  const bool array = v.is_array();
  spec->upsert_property(std::string(name), std::move(v),
                        flags & (LIGHTUSD_PROP_CUSTOM | LIGHTUSD_PROP_UNIFORM));
  RecordTypeName(spec, name, type, array);
  return LIGHTUSD_OK;
}

lightusd_status lightusd_attr_set_token_array(lightusd_stage* stage, const char* prim_path,
                                      const char* name, lightusd_type type,
                                      const char* const* items, size_t count,
                                      uint16_t flags) {
  if (!name || (!items && count)) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "name/items is null");
  }
  if (!IsValidAttrName(name)) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "name is not a valid identifier");
  }
  if (type != LIGHTUSD_TYPE_TOKEN && type != LIGHTUSD_TYPE_STRING &&
      type != LIGHTUSD_TYPE_ASSET_PATH) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "type must be token, string, or asset path");
  }
  lightusd_status st;
  n::PrimSpec* spec = MutablePrimAt(stage, prim_path, &st);
  if (!spec) return st;

  std::vector<std::string> tokens;
  tokens.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    tokens.emplace_back(items[i] ? items[i] : "");
  }
  spec->upsert_property(
      std::string(name),
      n::Value::MakeStringLikeArray(std::move(tokens),
                                    static_cast<n::TypeId>(type)),
      flags & (LIGHTUSD_PROP_CUSTOM | LIGHTUSD_PROP_UNIFORM));
  RecordTypeName(spec, name, type, true);
  return LIGHTUSD_OK;
}

lightusd_status lightusd_attr_set_timesample(lightusd_stage* stage, const char* prim_path,
                                     const char* name, double time,
                                     lightusd_type type, uint8_t is_array,
                                     const void* data, size_t count) {
  lightusd_value value;
  if (!ValueFromRaw(type, is_array, data, count, &value.v)) return LIGHTUSD_ERR_INVALID_ARG;
  return lightusd_attr_set_timesample_value(stage, prim_path, name, time, &value);
}

lightusd_status lightusd_attr_set_timesample_value(lightusd_stage* stage, const char* prim_path,
    const char* name, double time, const lightusd_value* value) {
  if (!value) return Fail(LIGHTUSD_ERR_INVALID_ARG, "value is null");
  const auto type = static_cast<lightusd_type>(value->v.type_id());
  if (!name) return Fail(LIGHTUSD_ERR_INVALID_ARG, "name is null");
  if (!IsValidAttrName(name)) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "name is not a valid identifier");
  }
  lightusd_status st;
  n::PrimSpec* spec = MutablePrimAt(stage, prim_path, &st);
  if (!spec) return st;

  n::Value v = value->v;
  const bool array = v.is_array();
  const n::TypeId tid = v.type_id();

  n::PropNameId name_id = n::GetPropNameTable().intern(name);
  spec->add_time_sample(name_id, time, std::move(v));

  // Ensure the slot exists and carries the time-sampled flag (mirrors
  // LayerBuilder::add_time_sample).
  const n::PropSlot* existing = spec->property(name_id);
  if (!existing) {
    uint16_t slot_flags = n::PropSlot::kFlagTimeSampled;
    if (array) slot_flags |= n::PropSlot::kFlagArray;
    spec->add_property_slot(name_id, tid, slot_flags);
  } else {
    spec->mark_property_time_sampled(name_id);
  }
  RecordTypeName(spec, name, type, array);
  return LIGHTUSD_OK;
}

lightusd_status lightusd_attr_set_metadata(lightusd_stage* stage, const char* prim_path,
                                   const char* name, const char* key,
                                   lightusd_type type, const void* data,
                                   size_t count) {
  if (!name || !key) return Fail(LIGHTUSD_ERR_INVALID_ARG, "name/key is null");
  if (!IsValidAttrName(name)) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "name is not a valid identifier");
  }
  lightusd_status st;
  n::PrimSpec* spec = MutablePrimAt(stage, prim_path, &st);
  if (!spec) return st;

  n::Value v;
  if (!ValueFromRaw(type, count > 1 ? 1 : 0, data, count ? count : 1, &v)) {
    return LIGHTUSD_ERR_INVALID_ARG;
  }
  auto as_str = [&]() -> n::StringView {
    auto s = v.as_string();
    if (!s) s = v.as_token();
    if (!s) s = v.as_asset_path();
    return s;
  };

  n::PropMeta& meta = spec->ensure_property_meta(std::string(name));
  const std::string k(key);
  if (k == "interpolation") {
    auto s = as_str();
    if (!s) return Fail(LIGHTUSD_ERR_TYPE_MISMATCH, "expects a token");
    meta.interpolation = *s;
    meta.authored |= n::PropMeta::kInterpolation;
  } else if (k == "elementSize") {
    const int32_t* i = v.as_int();
    if (!i) return Fail(LIGHTUSD_ERR_TYPE_MISMATCH, "expects an int");
    meta.elementSize = *i;
    meta.authored |= n::PropMeta::kElementSize;
  } else if (k == "colorSpace") {
    auto s = as_str();
    if (!s) return Fail(LIGHTUSD_ERR_TYPE_MISMATCH, "expects a token");
    meta.colorSpace = *s;
    meta.authored |= n::PropMeta::kColorSpace;
  } else if (k == "displayName") {
    auto s = as_str();
    if (!s) return Fail(LIGHTUSD_ERR_TYPE_MISMATCH, "expects a string");
    meta.displayName = *s;
    meta.authored |= n::PropMeta::kDisplayName;
  } else if (k == "displayGroup") {
    auto s = as_str();
    if (!s) return Fail(LIGHTUSD_ERR_TYPE_MISMATCH, "expects a string");
    meta.displayGroup = *s;
    meta.authored |= n::PropMeta::kDisplayGroup;
  } else if (k == "doc") {
    auto s = as_str();
    if (!s) return Fail(LIGHTUSD_ERR_TYPE_MISMATCH, "expects a string");
    meta.doc = *s;
    meta.authored |= n::PropMeta::kDoc;
  } else if (k == "hidden") {
    const bool* b = v.as_bool();
    if (!b) return Fail(LIGHTUSD_ERR_TYPE_MISMATCH, "expects a bool");
    meta.hidden = *b;
    meta.authored |= n::PropMeta::kHidden;
  } else if (k == "weight") {
    const double* d = v.as_double();
    if (!d) return Fail(LIGHTUSD_ERR_TYPE_MISMATCH, "expects a double");
    meta.weight = *d;
    meta.authored |= n::PropMeta::kWeight;
  } else {
    return Fail(LIGHTUSD_ERR_NOT_FOUND, "unknown property metadata key: " + k);
  }
  return LIGHTUSD_OK;
}

lightusd_status lightusd_attr_declare(lightusd_stage* stage, const char* prim_path,
                                     const char* name, const char* type_name, int uniform) {
  if (!name || !type_name) return Fail(LIGHTUSD_ERR_INVALID_ARG, "name/type is null");
  if (!IsValidAttrName(name)) return Fail(LIGHTUSD_ERR_INVALID_ARG, "name is not a valid identifier");
  std::string base = type_name;
  if (base.size() > 2 && base.compare(base.size() - 2, 2, "[]") == 0) base.resize(base.size() - 2);
  const n::TypeId type = n::GetTypeIdFromName(base.c_str());
  if (type == n::TypeId::Invalid) return Fail(LIGHTUSD_ERR_INVALID_ARG, "unknown type name");
  lightusd_status st;
  n::PrimSpec* spec = MutablePrimAt(stage, prim_path, &st);
  if (!spec) return st;
  const n::PropNameId id = n::GetPropNameTable().intern(name);
  if (!spec->property(id))
    spec->add_property_slot(id, type, uniform ? n::PropSlot::kFlagUniform : 0);
  spec->set_property_type_name(name, type_name);
  return LIGHTUSD_OK;
}

lightusd_status lightusd_attr_add_connection(lightusd_stage* stage, const char* prim_path,
                                     const char* name, const char* target) {
  if (!name || !target) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "name/target is null");
  }
  if (!IsValidAttrName(name)) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "name is not a valid identifier");
  }
  lightusd_status st;
  n::PrimSpec* spec = MutablePrimAt(stage, prim_path, &st);
  if (!spec) return st;
  spec->add_connection(name, n::Path(target));
  // Ensure a slot flagged as connection exists so the writer emits it.
  n::PropNameId name_id = n::GetPropNameTable().intern(name);
  const n::PropSlot* slot = spec->property(name_id);
  if (!slot) {
    spec->add_property_slot(name_id, n::TypeId::Invalid,
                            n::PropSlot::kFlagConnection);
  }
  return LIGHTUSD_OK;
}

lightusd_status lightusd_attr_block(lightusd_stage* stage, const char* prim_path,
                            const char* name) {
  if (!name) return Fail(LIGHTUSD_ERR_INVALID_ARG, "name is null");
  if (!IsValidAttrName(name)) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "name is not a valid identifier");
  }
  lightusd_status st;
  n::PrimSpec* spec = MutablePrimAt(stage, prim_path, &st);
  if (!spec) return st;
  spec->upsert_property(std::string(name), n::Value::MakeBlock(), 0);
  return LIGHTUSD_OK;
}

lightusd_status lightusd_attr_remove(lightusd_stage* stage, const char* prim_path,
                             const char* name) {
  if (!name) return Fail(LIGHTUSD_ERR_INVALID_ARG, "name is null");
  lightusd_status st;
  n::PrimSpec* spec = MutablePrimAt(stage, prim_path, &st);
  if (!spec) return st;
  if (!spec->remove_property(std::string(name))) {
    return Fail(LIGHTUSD_ERR_NOT_FOUND, std::string("no property: ") + name);
  }
  return LIGHTUSD_OK;
}

lightusd_status lightusd_rel_add_target(lightusd_stage* stage, const char* prim_path,
                                const char* rel_name, const char* target) {
  if (!rel_name || !target) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "rel_name/target is null");
  }
  if (!IsValidAttrName(rel_name)) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "rel_name is not a valid identifier");
  }
  lightusd_status st;
  n::PrimSpec* spec = MutablePrimAt(stage, prim_path, &st);
  if (!spec) return st;
  spec->add_relationship(rel_name, n::Path(target));
  return LIGHTUSD_OK;
}

lightusd_status lightusd_rel_set_targets(lightusd_stage* stage, const char* prim_path,
                                 const char* rel_name,
                                 const char* const* targets, size_t count) {
  if (!rel_name || (!targets && count)) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "rel_name/targets is null");
  }
  if (!IsValidAttrName(rel_name)) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "rel_name is not a valid identifier");
  }
  lightusd_status st;
  n::PrimSpec* spec = MutablePrimAt(stage, prim_path, &st);
  if (!spec) return st;
  std::vector<n::Path> paths;
  paths.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    paths.emplace_back(targets[i] ? targets[i] : "");
  }
  spec->set_relationship_targets(rel_name, std::move(paths));
  return LIGHTUSD_OK;
}

lightusd_status lightusd_rel_remove(lightusd_stage* stage, const char* prim_path,
                            const char* rel_name) {
  if (!rel_name) return Fail(LIGHTUSD_ERR_INVALID_ARG, "rel_name is null");
  lightusd_status st;
  n::PrimSpec* spec = MutablePrimAt(stage, prim_path, &st);
  if (!spec) return st;
  if (!spec->remove_relationship(rel_name)) {
    return Fail(LIGHTUSD_ERR_NOT_FOUND,
                std::string("no relationship: ") + rel_name);
  }
  return LIGHTUSD_OK;
}

lightusd_status lightusd_prim_add_arc(lightusd_stage* stage, const char* prim_path,
                              uint8_t arc_type, const char* asset_path,
                              const char* target_prim_path) {
  lightusd_status st;
  n::PrimSpec* spec = MutablePrimAt(stage, prim_path, &st);
  if (!spec) return st;

  const std::string arc = ArcString(asset_path, target_prim_path);
  if (arc.empty()) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG,
                "arc needs an asset path and/or a target prim path");
  }
  switch (arc_type) {
    case LIGHTUSD_ARC_REFERENCE:
      spec->meta().references.push_back(arc);
      break;
    case LIGHTUSD_ARC_PAYLOAD:
      spec->meta().payloads.push_back(arc);
      break;
    case LIGHTUSD_ARC_INHERIT:
      spec->meta().inherits.push_back(arc);
      break;
    case LIGHTUSD_ARC_SPECIALIZE:
      spec->meta().specializes.push_back(arc);
      break;
    default:
      return Fail(LIGHTUSD_ERR_INVALID_ARG, "unknown arc type");
  }
  return LIGHTUSD_OK;
}

lightusd_status lightusd_prim_set_metadata(lightusd_stage* stage, const char* prim_path,
                                   const char* key, lightusd_type type,
                                   const void* data, size_t count) {
  if (!key) return Fail(LIGHTUSD_ERR_INVALID_ARG, "key is null");
  lightusd_status st;
  n::PrimSpec* spec = MutablePrimAt(stage, prim_path, &st);
  if (!spec) return st;

  n::Value v;
  if (!ValueFromRaw(type, count > 1 ? 1 : 0, data, count ? count : 1, &v)) {
    return LIGHTUSD_ERR_INVALID_ARG;
  }
  auto as_str = [&]() -> n::StringView {
    auto s = v.as_string();
    if (!s) s = v.as_token();
    if (!s) s = v.as_asset_path();
    return s;
  };

  n::PrimMetadata& m = spec->meta();
  const std::string k(key);
  if (k == "active") {
    const bool* b = v.as_bool();
    if (!b) return Fail(LIGHTUSD_ERR_TYPE_MISMATCH, "expects a bool");
    m.active = *b;
    m.active_authored = true;
  } else if (k == "hidden") {
    const bool* b = v.as_bool();
    if (!b) return Fail(LIGHTUSD_ERR_TYPE_MISMATCH, "expects a bool");
    m.hidden = *b;
    m.hidden_authored = true;
  } else if (k == "instanceable") {
    const bool* b = v.as_bool();
    if (!b) return Fail(LIGHTUSD_ERR_TYPE_MISMATCH, "expects a bool");
    m.instanceable = *b;
    m.instanceable_authored = true;
  } else if (k == "kind") {
    auto s = as_str();
    if (!s) return Fail(LIGHTUSD_ERR_TYPE_MISMATCH, "expects a token");
    m.kind() = *s;
    m.setKindAuthored();
  } else if (k == "doc") {
    auto s = as_str();
    if (!s) return Fail(LIGHTUSD_ERR_TYPE_MISMATCH, "expects a string");
    m.doc() = *s;
    m.set_doc_authored();
  } else if (k == "comment") {
    auto s = as_str();
    if (!s) return Fail(LIGHTUSD_ERR_TYPE_MISMATCH, "expects a string");
    m.comment() = *s;
    m.set_comment_authored();
  } else if (k == "displayName") {
    auto s = as_str();
    if (!s) return Fail(LIGHTUSD_ERR_TYPE_MISMATCH, "expects a string");
    m.displayName() = *s;
    m.setDisplayNameAuthored();
  } else if (k == "apiSchemas") {
    auto arr = v.as_token_array();
    if (!arr) return Fail(LIGHTUSD_ERR_TYPE_MISMATCH, "expects a token array");
    m.apiSchemas().assign(arr->begin(), arr->end());
    m.setApiSchemasAuthored();
  } else {
    return Fail(LIGHTUSD_ERR_NOT_FOUND, "unknown prim metadata key: " + k);
  }
  return LIGHTUSD_OK;
}

lightusd_status lightusd_prim_set_metadata_token_array(
    lightusd_stage* stage, const char* prim_path, const char* key,
    const char* const* items, size_t count) {
  if (!key || (count && !items)) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "invalid token-array arguments");
  }
  // An optional USDA list-op qualifier precedes the key ("prepend apiSchemas").
  std::string name = key, qualifier;
  const size_t space = name.find(' ');
  if (space != std::string::npos) {
    qualifier = name.substr(0, space);
    name = name.substr(space + 1);
    if (qualifier != "prepend" && qualifier != "append" && qualifier != "delete")
      return Fail(LIGHTUSD_ERR_INVALID_ARG, "unknown list-op qualifier: " + qualifier);
  }
  if (name != "apiSchemas") {
    return Fail(LIGHTUSD_ERR_NOT_FOUND, "unknown token-array metadata key");
  }
  lightusd_status st;
  n::PrimSpec* spec = MutablePrimAt(stage, prim_path, &st);
  if (!spec) return st;
  std::vector<std::string> values;
  values.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    if (!items[i]) return Fail(LIGHTUSD_ERR_INVALID_ARG, "null token-array item");
    values.emplace_back(items[i]);
  }
  spec->meta().apiSchemas() = std::move(values);
  spec->meta().apiSchemasQualifier() = qualifier;
  spec->meta().apiSchemaEdits() = n::StringListOps();
  spec->meta().setApiSchemasAuthored();
  return LIGHTUSD_OK;
}

lightusd_status lightusd_prim_add_variant_set(lightusd_stage* stage, const char* prim_path,
                                      const char* set_name) {
  if (!set_name || !set_name[0]) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "set_name is null/empty");
  }
  lightusd_status st;
  n::PrimSpec* spec = MutablePrimAt(stage, prim_path, &st);
  if (!spec) return st;
  for (const n::PrimVariantSetData& vs : spec->meta().variantSets()) {
    if (vs.name == set_name) return LIGHTUSD_OK;  // idempotent
  }
  n::PrimVariantSetData vs;
  vs.name = set_name;
  spec->meta().variantSets().push_back(std::move(vs));
  return LIGHTUSD_OK;
}

lightusd_status lightusd_prim_add_variant(lightusd_stage* stage, const char* prim_path,
                                  const char* set_name,
                                  const char* variant_name) {
  if (!set_name || !variant_name || !variant_name[0]) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "set/variant name is null/empty");
  }
  lightusd_status st;
  n::PrimSpec* spec = MutablePrimAt(stage, prim_path, &st);
  if (!spec) return st;
  lightusd_status vst = lightusd_prim_add_variant_set(stage, prim_path, set_name);
  if (vst != LIGHTUSD_OK) return vst;
  for (n::PrimVariantSetData& vs : spec->meta().variantSets()) {
    if (vs.name != set_name) continue;
    for (const n::PrimVariantData& v : vs.variants) {
      if (v.name == variant_name) return LIGHTUSD_OK;  // idempotent
    }
    n::PrimVariantData v;
    v.name = variant_name;
    vs.variants.push_back(std::move(v));
    return LIGHTUSD_OK;
  }
  return Fail(LIGHTUSD_ERR_INTERNAL, "variant set vanished");
}

lightusd_status lightusd_prim_set_variant_selection(lightusd_stage* stage,
                                            const char* prim_path,
                                            const char* set_name,
                                            const char* variant_name) {
  if (!set_name || !variant_name) {
    return Fail(LIGHTUSD_ERR_INVALID_ARG, "set/variant name is null");
  }
  lightusd_status st;
  n::PrimSpec* spec = MutablePrimAt(stage, prim_path, &st);
  if (!spec) return st;

  for (n::PrimVariantSetData& vs : spec->meta().variantSets()) {
    if (vs.name == set_name) {
      vs.selected = variant_name;
    }
  }
  auto& sels = spec->meta().variantSelections();
  for (auto& sel : sels) {
    if (sel.first == set_name) {
      sel.second = variant_name;
      return LIGHTUSD_OK;
    }
  }
  sels.emplace_back(set_name, variant_name);
  return LIGHTUSD_OK;
}

}  // extern "C"

namespace lightusd_internal {
void RetainImportedAssets(lightusd_stage* stage, const n::ImportedAssets& assets) {
  std::map<const std::vector<uint8_t>*, std::string> packages;
  for (const auto& item : stage->import_assets)
    if (item.second) packages[item.second.get()] = item.first;
  for (const auto& item : assets.by_identifier) {
    if (!item.second) continue;
    auto previous = packages.find(item.second.get());
    if (previous == packages.end()) {
      std::string basename = item.first;
      if (!basename.empty() && basename.back() == ']') basename.pop_back();
      const size_t slash = basename.find_last_of("/\\[");
      if (slash != std::string::npos) basename = basename.substr(slash + 1);
      const std::string name = "textures/" + std::to_string(stage->import_assets.size()) + "_" + basename;
      stage->import_assets[name] = item.second;
      previous = packages.emplace(item.second.get(), name).first;
    }
    stage->import_asset_paths[item.first] = previous->second;
  }
  // Embedded files (glTF images) have no source file: write them beside a
  // saved layer, and package them, under the authored relative path.
  for (const auto& name : assets.generated) {
    auto bytes = assets.by_identifier.find(name);
    if (bytes == assets.by_identifier.end() || !bytes->second) continue;
    stage->generated_assets[name] = bytes->second;
    stage->import_asset_paths[name] = name;
  }
}

lightusd::Layer* MutableNativeRootLayer(lightusd_stage* stage) {
  if (!stage || stage->snapshot_stage) return nullptr;
  n::Layer* layer = RootLayerOf(stage);
  // The caller may edit structure: invalidate every borrowed handle.
  if (layer) stage->generation.fetch_add(1, std::memory_order_acq_rel);
  return layer;
}

bool SetNativeAttribute(lightusd_stage* stage, const char* prim_path,
                        const std::string& name, n::Value&& value,
                        const std::string& type_name, bool uniform,
                        bool custom, std::string* err) {
  if (!IsValidAttrName(name.c_str())) {
    if (err) *err = "attribute name is not a valid identifier: " + name;
    return false;
  }
  lightusd_status st;
  n::PrimSpec* spec = MutablePrimAt(stage, prim_path, &st);
  if (!spec) {
    if (err) *err = lightusd_last_error();
    return false;
  }
  const uint16_t flags =
      static_cast<uint16_t>((uniform ? LIGHTUSD_PROP_UNIFORM : 0) |
                            (custom ? LIGHTUSD_PROP_CUSTOM : 0));
  spec->upsert_property(name, std::move(value), flags);
  if (!type_name.empty()) spec->set_property_type_name(name, type_name);
  return true;
}
}  // namespace lightusd_internal
