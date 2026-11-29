// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
#include "binding-core-api.h"
#include "binding-core-slots.hh"
#include "binding-core-assets.hh"
#include "binding-core-layer.hh"
#include "binding-core-render.hh"
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <emscripten/emscripten.h>
#include <emscripten/heap.h>

namespace {
static_assert(sizeof(lightusd_wasm_flatten_step_info) == 80,
              "flatten step POD layout changed");
static_assert(sizeof(lightusd_wasm_diff_options) == 24,
              "diff options POD layout changed");
static_assert(sizeof(lightusd_wasm_rewrite_options) == 24 &&
                  sizeof(lightusd_wasm_rewrite_info) == 40,
              "converter rewrite POD layout changed");
static_assert(offsetof(lightusd_wasm_mesh_view, local_matrix) == 24,
              "mesh view matrix layout changed");
static_assert(offsetof(lightusd_wasm_mesh_view, ptr) == 408,
              "mesh view pointer layout changed");
static_assert(offsetof(lightusd_wasm_mesh_view, length) == 464,
              "mesh view length layout changed");
static_assert(sizeof(lightusd_wasm_mesh_view) <= 496,
              "mesh view exceeds the JS-owned POD block");
static_assert(offsetof(lightusd_wasm_output_material_info, value) == 16 &&
                  sizeof(lightusd_wasm_output_material_info) == 176,
              "output material info must match the JS view");
static_assert(offsetof(lightusd_wasm_output_texture_meta,
                       source_to_display_linear) == 16 &&
                  sizeof(lightusd_wasm_output_texture_meta) == 72,
              "output texture metadata must match the JS view");
static_assert(sizeof(lightusd_wasm_blend_shape_info) == 16,
              "blend-shape info must match the JS view");
}  // namespace

using namespace lightusd::web_core::wasm_slots;

namespace lightusd::web_core::wasm_slots {
Slot* slots = nullptr;
uint32_t slot_count = 0;
}

extern "C" {
EMSCRIPTEN_KEEPALIVE uint32_t lightusd_wasm_create(uint32_t kind) {
  using namespace lightusd::web_core;
  if (kind < 1 || kind > 6) return 0;
  uint32_t index = 0;
  while (index < slot_count && (slots[index].object || !slots[index].generation)) ++index;
  if (index == slot_count) {
    if (slot_count == index_mask) return 0;
    void* allocation = std::realloc(slots, (size_t(slot_count) + 1) * sizeof(Slot));
    if (!allocation) return 0;
    slots = static_cast<Slot*>(allocation);
    slots[slot_count++] = Slot{nullptr, 1, 0};
  }
  void* object = CreateObject(kind);
  if (!object) return 0;
  slots[index].object = object;
  slots[index].kind = kind;
  return (slots[index].generation << index_bits) | (index + 1);
}

EMSCRIPTEN_KEEPALIVE uint8_t* lightusd_wasm_alloc(uint32_t size) {
  return size ? static_cast<uint8_t*>(std::malloc(size)) : nullptr;
}

EMSCRIPTEN_KEEPALIVE void lightusd_wasm_free(uint8_t* ptr) { std::free(ptr); }

EMSCRIPTEN_KEEPALIVE void lightusd_wasm_destroy(uint32_t handle) {
  Slot* slot = Lookup(handle);
  if (!slot) return;
  void* object = slot->object;
  const uint32_t kind = slot->kind;
  slot->object = nullptr;
  // Never wrap: a retired slot cannot make an old handle valid again.
  slot->generation = slot->generation == max_generation ? 0 : slot->generation + 1;
  lightusd::web_core::DestroyObject(kind, object);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_converter_udim(
    uint32_t handle, uint32_t apply, const uint8_t* data, uint32_t size) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 1 || apply > 1 || size > 4*1024*1024 ||
      (size && (!data || reinterpret_cast<uintptr_t>(data) > emscripten_get_heap_size() || size > emscripten_get_heap_size() - reinterpret_cast<uintptr_t>(data)))) return -1;
  return lightusd::web_core::ConverterUDIM(slot->object, apply != 0, data, size);
}
EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_converter_udim_copy(uint32_t handle, uint8_t* out, uint32_t cap) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 1 || (cap && (!out || reinterpret_cast<uintptr_t>(out) > emscripten_get_heap_size() || cap > emscripten_get_heap_size()-reinterpret_cast<uintptr_t>(out)))) return -1;
  return lightusd::web_core::ConverterUDIMCopy(slot->object, out, cap);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_converter_rewrite(
    uint32_t handle, const uint8_t* data, uint32_t size,
    const lightusd_wasm_rewrite_options* options,
    lightusd_wasm_rewrite_info* out) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 1 || !options || !out ||
      options->struct_size < sizeof(lightusd_wasm_rewrite_options) ||
      out->struct_size < sizeof(lightusd_wasm_rewrite_info) ||
      size > (uint32_t{1} << 30) || (size && !data) || options->format > 1 ||
      !std::isfinite(options->max_memory) || options->max_memory < 0 ||
      options->max_memory >= std::ldexp(1.0, sizeof(size_t) * 8)) return -1;
  return lightusd::web_core::ConverterRewrite(
      slot->object, data, size, options, out);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_converter_rewrite_buffer(
    uint32_t handle, uint8_t* out, uint32_t cap) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 1) return -1;
  return lightusd::web_core::ConverterRewriteBuffer(slot->object, out, cap);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_converter_string(
    uint32_t handle, uint8_t kind, uint8_t* out, uint32_t cap) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 1 || kind > 1) return -1;
  return lightusd::web_core::ConverterString(slot->object, kind, out, cap);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_converter_set_bytes(
    uint32_t handle, uint8_t kind, const uint8_t* name, uint32_t name_size,
    const uint8_t* data, uint32_t size) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 1 || kind > 2 || name_size > (1u << 20) ||
      size > (1u << 30) || (name_size && !name) || (size && !data)) return -1;
  return lightusd::web_core::ConverterSetBytes(
      slot->object, kind, name, name_size, data, size);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_converter_asset_preflight(
    uint32_t handle, const uint8_t* name, uint32_t name_size,
    uint32_t byte_size) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 1 || name_size > (1u << 20) ||
      (name_size && !name) || byte_size > (1u << 30)) return -1;
  return lightusd::web_core::ConverterPreflightAsset(
      slot->object, name, name_size, byte_size);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_converter_mesh_preflight(
    uint32_t handle, const uint8_t* name, uint32_t name_size,
    uint32_t position_count, uint32_t normal_count, uint32_t uv_count,
    uint32_t index_count) {
  const Slot* slot = Lookup(handle);
  constexpr uint32_t max_values = 1u << 28;
  if (!slot || slot->kind != 1 || name_size > (1u << 20) ||
      (name_size && !name) || position_count > max_values ||
      normal_count > max_values || uv_count > max_values ||
      index_count > max_values) return -1;
  return lightusd::web_core::ConverterPreflightMesh(
      slot->object, name, name_size, position_count, normal_count, uv_count,
      index_count);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_converter_set_mesh(
    uint32_t handle, uint8_t kind, const uint8_t* name, uint32_t name_size,
    const float* positions, uint32_t position_count,
    const float* normals, uint32_t normal_count,
    const float* uvs, uint32_t uv_count,
    const uint32_t* indices, uint32_t index_count) {
  const Slot* slot = Lookup(handle);
  constexpr uint32_t max_values = 1u << 28;
  if (!slot || slot->kind != 1 || kind > 1 || name_size > (1u << 20) ||
      (name_size && !name) || position_count > max_values ||
      normal_count > max_values || uv_count > max_values ||
      index_count > max_values || (position_count && !positions) ||
      (normal_count && !normals) || (uv_count && !uvs) ||
      (index_count && !indices)) return -1;
  return lightusd::web_core::ConverterSetMesh(
      slot->object, name, name_size, positions, position_count,
      normals, normal_count, uvs, uv_count, indices, index_count);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_converter_control(
    uint32_t handle, uint8_t kind, int32_t first, int32_t second) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 1 || kind > 7) return -1;
  return lightusd::web_core::ConverterControl(
      slot->object, kind, first, second);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_converter_root_preflight(
    uint32_t handle, uint32_t size) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 1) return -1;
  return lightusd::web_core::ConverterRootPreflight(slot->object, size);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_converter_export(
    uint32_t handle, uint8_t kind) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 1 || kind > 3) return -1;
  return lightusd::web_core::ConverterExport(slot->object, kind);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_converter_export_configured(
    uint32_t handle, const uint8_t* data, uint32_t size) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 1 || (!data && size)) return -1;
  return lightusd::web_core::ConverterExportConfigured(slot->object, data, size);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_converter_export_with_options(
    uint32_t handle, uint8_t kind, uint8_t root_format) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 1) return -1;
  return lightusd::web_core::ConverterExportWithOptions(
      slot->object, kind, root_format);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_converter_export_with_remap(
    uint32_t handle, const uint8_t* remap_json, uint32_t remap_json_size,
    uint8_t root_format) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 1 || (!remap_json && remap_json_size)) return -1;
  return lightusd::web_core::ConverterExportWithRemap(
      slot->object, remap_json, remap_json_size, root_format);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_converter_export_buffer(
    uint32_t handle, uint8_t* out, uint32_t cap) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 1) return -1;
  return lightusd::web_core::ConverterExportBuffer(slot->object, out, cap);
}

EMSCRIPTEN_KEEPALIVE uintptr_t lightusd_wasm_converter_export_data(
    uint32_t handle) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 1) return 0;
  return reinterpret_cast<uintptr_t>(
      lightusd::web_core::ConverterExportData(slot->object));
}

EMSCRIPTEN_KEEPALIVE uint8_t* lightusd_wasm_asset_store_snapshot(uint32_t handle) {
  const Slot* store = Lookup(handle);
  if (!store || store->kind != 5) return nullptr;
  const auto text = static_cast<const lightusd::web_core::AssetStore*>(store->object)->snapshotMetadata();
  if (text.size() > (size_t(64) << 20)) return nullptr;
  auto* output = static_cast<uint8_t*>(std::malloc(text.size() + 1));
  if (output) std::memcpy(output, text.c_str(), text.size() + 1);
  return output;
}

EMSCRIPTEN_KEEPALIVE uint8_t* lightusd_wasm_diff_json(
    const lightusd_wasm_diff_options* options,
    const uint8_t* left, uint32_t left_size,
    const uint8_t* left_name, uint32_t left_name_size,
    const uint8_t* right, uint32_t right_size,
    const uint8_t* right_name, uint32_t right_name_size) {
  return lightusd::web_core::DiffJSON(
      options, left, left_size, left_name, left_name_size,
      right, right_size, right_name, right_name_size);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_asset_store_register(
    uint32_t handle, const uint8_t* identifier, uint32_t identifier_size,
    const uint8_t* bytes, uint32_t byte_size, uint8_t* out_identifier,
    uint32_t out_capacity) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 5) return -1;
  std::string registered;
  const int status = static_cast<lightusd::web_core::AssetStore*>(slot->object)
      ->registerMemoryAsset(identifier, identifier_size, bytes, byte_size,
                            &registered);
  if (status != 0) return status;
  if (registered.size() > static_cast<size_t>((std::numeric_limits<int32_t>::max)()))
    return -1;
  if (out_identifier && out_capacity >= registered.size() && !registered.empty())
    std::memcpy(out_identifier, registered.data(), registered.size());
  return static_cast<int32_t>(registered.size());
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_asset_store_set_raw(
    uint32_t handle, const uint8_t* identifier, uint32_t identifier_size,
    uintptr_t bytes, uint32_t byte_size) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 5 || (!identifier && identifier_size) ||
      bytes == 0 || byte_size == 0 || byte_size > (uint32_t{1} << 30)) return -1;
  const size_t heap_size = emscripten_get_heap_size();
  if (bytes > heap_size || byte_size > heap_size - bytes) return -1;
  const uintptr_t identifier_address = reinterpret_cast<uintptr_t>(identifier);
  if (identifier_size && (identifier_address > heap_size ||
      identifier_size > heap_size - identifier_address)) return -1;
  return static_cast<lightusd::web_core::AssetStore*>(slot->object)
      ->setAssetFromRawPointer(identifier, identifier_size,
                               reinterpret_cast<const uint8_t*>(bytes),
                               byte_size);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_asset_store_unregister(
    uint32_t handle, const uint8_t* identifier, uint32_t identifier_size) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 5) return -1;
  return static_cast<lightusd::web_core::AssetStore*>(slot->object)
      ->unregisterMemoryAsset(identifier, identifier_size);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_asset_store_read(
    uint32_t handle, const uint8_t* identifier, uint32_t identifier_size,
    uint8_t* out, uint32_t out_capacity) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 5) return -1;
  std::vector<uint8_t> bytes;
  const int status = static_cast<lightusd::web_core::AssetStore*>(slot->object)
      ->readMemoryAsset(identifier, identifier_size, &bytes);
  if (status <= 0) return status == 0 ? -2 : -1;
  if (bytes.size() > static_cast<size_t>((std::numeric_limits<int32_t>::max)()))
    return -1;
  if (out && out_capacity >= bytes.size() && !bytes.empty())
    std::memcpy(out, bytes.data(), bytes.size());
  return static_cast<int32_t>(bytes.size());
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_asset_store_view(
    uint32_t handle, const uint8_t* identifier, uint32_t identifier_size,
    uintptr_t* out_data, uint32_t* out_size) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 5 || !out_data || !out_size) return -1;
  const uint8_t* data = nullptr;
  uint32_t byte_size = 0;
  const int status = static_cast<lightusd::web_core::AssetStore*>(slot->object)
      ->borrowedAssetView(identifier, identifier_size, &data, &byte_size);
  if (status != 1) return status;
  *out_data = reinterpret_cast<uintptr_t>(data);
  *out_size = byte_size;
  return 1;
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_asset_store_set_alias(
    uint32_t handle, const uint8_t* authored, uint32_t authored_size,
    const uint8_t* resolved, uint32_t resolved_size) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 5) return -1;
  return static_cast<lightusd::web_core::AssetStore*>(slot->object)
      ->setAlias(authored, authored_size, resolved, resolved_size);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_asset_store_identifier_count(
    uint32_t handle) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 5) return -1;
  return static_cast<const lightusd::web_core::AssetStore*>(slot->object)
      ->identifierCount();
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_asset_store_identifier_copy(
    uint32_t handle, int32_t index, uint8_t* out, uint32_t cap) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 5) return -1;
  return static_cast<const lightusd::web_core::AssetStore*>(slot->object)
      ->identifierCopy(index, out, cap);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_asset_store_set_base_path(
    uint32_t handle, const uint8_t* path, uint32_t size) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 5) return -1;
  return static_cast<lightusd::web_core::AssetStore*>(slot->object)
      ->setBaseWorkingPath(path, size);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_asset_store_base_path(
    uint32_t handle, uint8_t* out, uint32_t cap) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 5) return -1;
  return static_cast<const lightusd::web_core::AssetStore*>(slot->object)
      ->baseWorkingPathCopy(out, cap);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_asset_store_add_search_path(
    uint32_t handle, const uint8_t* path, uint32_t size) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 5) return -1;
  return static_cast<lightusd::web_core::AssetStore*>(slot->object)
      ->addSearchPath(path, size);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_asset_store_clear_search_paths(
    uint32_t handle) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 5) return -1;
  return static_cast<lightusd::web_core::AssetStore*>(slot->object)
      ->clearSearchPaths();
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_asset_store_search_path_count(
    uint32_t handle) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 5) return -1;
  return static_cast<const lightusd::web_core::AssetStore*>(slot->object)
      ->searchPathCount();
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_asset_store_search_path_copy(
    uint32_t handle, int32_t index, uint8_t* out, uint32_t cap) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 5) return -1;
  return static_cast<const lightusd::web_core::AssetStore*>(slot->object)
      ->searchPathCopy(index, out, cap);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_asset_store_set_allow_parent_paths(
    uint32_t handle, int32_t allow) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 5 || (allow != 0 && allow != 1)) return -1;
  static_cast<lightusd::web_core::AssetStore*>(slot->object)
      ->setAllowParentRelativeAssetPaths(allow != 0);
  return 0;
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_asset_store_get_allow_parent_paths(
    uint32_t handle) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 5) return -1;
  return static_cast<const lightusd::web_core::AssetStore*>(slot->object)
      ->allowParentRelativeAssetPaths() ? 1 : 0;
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_asset_store_streaming_uuid(
    uint32_t handle, const uint8_t* identifier, uint32_t size,
    uint8_t* out, uint32_t cap) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 5) return -1;
  return static_cast<const lightusd::web_core::AssetStore*>(slot->object)
      ->streamingAssetUuid(identifier, size, out, cap);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_asset_store_uuid(
    uint32_t handle, const uint8_t* identifier, uint32_t size,
    uint8_t* out, uint32_t cap) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 5) return -1;
  return static_cast<const lightusd::web_core::AssetStore*>(slot->object)
      ->assetUuid(identifier, size, out, cap);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_asset_store_find_uuid(
    uint32_t handle, const uint8_t* uuid, uint32_t size,
    uint8_t* out, uint32_t cap) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 5) return -1;
  return static_cast<const lightusd::web_core::AssetStore*>(slot->object)
      ->findAssetByUuid(uuid, size, out, cap);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_asset_store_hash(
    uint32_t handle, const uint8_t* identifier, uint32_t size,
    uint8_t* out, uint32_t cap) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 5) return -1;
  return static_cast<const lightusd::web_core::AssetStore*>(slot->object)
      ->assetHash(identifier, size, out, cap);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_asset_store_verify_hash(
    uint32_t handle, const uint8_t* identifier, uint32_t identifier_size,
    const uint8_t* hash, uint32_t hash_size) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 5) return -1;
  return static_cast<const lightusd::web_core::AssetStore*>(slot->object)
      ->verifyAssetHash(identifier, identifier_size, hash, hash_size);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_asset_store_delete_uuid(
    uint32_t handle, const uint8_t* uuid, uint32_t size) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 5) return -1;
  return static_cast<lightusd::web_core::AssetStore*>(slot->object)
      ->deleteAssetByUuid(uuid, size);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_asset_store_set_memory_limit(
    uint32_t handle, uint32_t limit_bytes) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 5) return -1;
  return static_cast<lightusd::web_core::AssetStore*>(slot->object)
      ->setMemoryLimit(limit_bytes);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_asset_store_memory_limit(
    uint32_t handle) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 5) return -1;
  return static_cast<const lightusd::web_core::AssetStore*>(slot->object)
      ->memoryLimit();
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_asset_store_memory_bytes(
    uint32_t handle) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 5) return -1;
  return static_cast<const lightusd::web_core::AssetStore*>(slot->object)
      ->memoryBytes();
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_asset_store_set_metadata_limit(
    uint32_t handle, uint64_t limit_bytes) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 5) return -1;
  return static_cast<lightusd::web_core::AssetStore*>(slot->object)
      ->setMetadataLimit(limit_bytes);
}

EMSCRIPTEN_KEEPALIVE uint64_t lightusd_wasm_asset_store_metadata_limit(
    uint32_t handle) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 5) return 0;
  return static_cast<const lightusd::web_core::AssetStore*>(slot->object)
      ->metadataLimit();
}

EMSCRIPTEN_KEEPALIVE uint64_t lightusd_wasm_asset_store_metadata_bytes(
    uint32_t handle) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 5) return 0;
  return static_cast<const lightusd::web_core::AssetStore*>(slot->object)
      ->metadataBytes();
}

EMSCRIPTEN_KEEPALIVE uint64_t lightusd_wasm_asset_store_cache_bytes(
    uint32_t handle) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 5) return 0;
  return static_cast<const lightusd::web_core::AssetStore*>(slot->object)
      ->cacheSizeBytes();
}

EMSCRIPTEN_KEEPALIVE uint64_t lightusd_wasm_asset_store_cache_max_bytes(
    uint32_t handle) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 5) return 0;
  return static_cast<const lightusd::web_core::AssetStore*>(slot->object)
      ->cacheMaxSizeBytes();
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_asset_store_set_cache_max_bytes(
    uint32_t handle, uint64_t limit_bytes) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 5) return -1;
  static_cast<lightusd::web_core::AssetStore*>(slot->object)
      ->setCacheMaxSizeBytes(limit_bytes);
  return 0;
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_asset_store_clear(uint32_t handle) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 5) return -1;
  return static_cast<lightusd::web_core::AssetStore*>(slot->object)->clear();
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_layer_load(
    uint32_t handle, const uint8_t* bytes, uint32_t size) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6) return -1;
  return static_cast<lightusd::web_core::LayerDocument*>(slot->object)
      ->load(bytes, size);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_layer_load_json(
    uint32_t handle, const uint8_t* bytes, uint32_t size) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6) return -1;
  return static_cast<lightusd::web_core::LayerDocument*>(slot->object)
      ->loadJSON(bytes, size);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_layer_load_with_progress(
    uint32_t handle, const uint8_t* bytes, uint32_t size) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6) return -1;
  return static_cast<lightusd::web_core::LayerDocument*>(slot->object)->load(
      bytes, size, [](const char* phase, size_t current, size_t total) {
        return lightusd::web_core::reportLayerLoadProgress(
            phase, static_cast<double>(current), static_cast<double>(total));
      });
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_layer_mh_profile_json_size(
    uint32_t handle) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6) return -1;
  return static_cast<lightusd::web_core::LayerDocument*>(slot->object)
      ->mhProfileJSONSize();
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_layer_mh_profile_json_copy(
    uint32_t handle, uint8_t* out, uint32_t cap) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6) return -1;
  return static_cast<lightusd::web_core::LayerDocument*>(slot->object)
      ->mhProfileJSONCopy(out, cap);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_layer_shading_graph_json_size(
    uint32_t handle) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6) return -1;
  return static_cast<lightusd::web_core::LayerDocument*>(slot->object)
      ->shadingGraphJSONSize();
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_layer_shading_graph_json_copy(
    uint32_t handle, uint8_t* out, uint32_t cap) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6) return -1;
  return static_cast<lightusd::web_core::LayerDocument*>(slot->object)
      ->shadingGraphJSONCopy(out, cap);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_layer_export_usdz(
    uint32_t handle, uint32_t asset_store_handle, uint8_t root_format) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6 || root_format > 1) return -1;
  lightusd::web_core::AssetStore* assets = nullptr;
  if (asset_store_handle) {
    Slot* asset_slot = Lookup(asset_store_handle);
    if (!asset_slot || asset_slot->kind != 5) return -1;
    assets = static_cast<lightusd::web_core::AssetStore*>(asset_slot->object);
  }
  return static_cast<lightusd::web_core::LayerDocument*>(slot->object)
      ->exportUsdz(assets, root_format);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_layer_export_usdz_copy(
    uint32_t handle, uint8_t* out, uint32_t cap) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6) return -1;
  const auto* document =
      static_cast<const lightusd::web_core::LayerDocument*>(slot->object);
  const int32_t size = document->exportUsdzSize();
  if (size < 0 || (!out && cap)) return -1;
  if (!out || cap < static_cast<uint32_t>(size)) return size;
  const uintptr_t data = document->exportUsdzData();
  if (size && !data) return -1;
  std::memcpy(out, reinterpret_cast<const void*>(data), static_cast<size_t>(size));
  return size;
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_layer_define_prim(
    uint32_t handle, const uint8_t* path, uint32_t path_size,
    const uint8_t* type, uint32_t type_size) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6) return -1;
  return static_cast<lightusd::web_core::LayerDocument*>(slot->object)
      ->definePrim(path, path_size, type, type_size);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_layer_remove_prim(
    uint32_t handle, const uint8_t* path, uint32_t path_size) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6) return -1;
  return static_cast<lightusd::web_core::LayerDocument*>(slot->object)
      ->removePrim(path, path_size);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_layer_remove_attribute(
    uint32_t handle, const uint8_t* path, uint32_t path_size,
    const uint8_t* name, uint32_t name_size) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6) return -1;
  return static_cast<lightusd::web_core::LayerDocument*>(slot->object)
      ->removeAttribute(path, path_size, name, name_size);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_layer_set_string(
    uint32_t handle, const uint8_t* path, uint32_t path_size,
    const uint8_t* name, uint32_t name_size, const uint8_t* value,
    uint32_t value_size) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6) return -1;
  return static_cast<lightusd::web_core::LayerDocument*>(slot->object)
      ->setStringAttribute(path, path_size, name, name_size, value, value_size);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_layer_set_number(
    uint32_t handle, const uint8_t* path, uint32_t path_size,
    const uint8_t* name, uint32_t name_size, double value) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6) return -1;
  return static_cast<lightusd::web_core::LayerDocument*>(slot->object)
      ->setNumberAttribute(path, path_size, name, name_size, value);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_layer_set_attribute_metadata(
    uint32_t handle, const uint8_t* path, uint32_t path_size,
    const uint8_t* name, uint32_t name_size, const uint8_t* key,
    uint32_t key_size, uint8_t kind, const uint8_t* payload,
    uint32_t payload_size, double number, int32_t integer) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6) return -1;
  return static_cast<lightusd::web_core::LayerDocument*>(slot->object)
      ->setAttributeMetadata(path, path_size, name, name_size, key, key_size,
                             kind, payload, payload_size, number, integer);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_layer_get_attribute_metadata(
    uint32_t handle, const uint8_t* path, uint32_t path_size,
    const uint8_t* name, uint32_t name_size, const uint8_t* key,
    uint32_t key_size, uint8_t* kind, uint8_t* out, uint32_t cap) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6) return -1;
  return static_cast<lightusd::web_core::LayerDocument*>(slot->object)
      ->getAttributeMetadata(path, path_size, name, name_size, key, key_size,
                            kind, out, cap);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_layer_set_stage_metadata(
    uint32_t handle, const uint8_t* key, uint32_t key_size, uint8_t kind,
    const uint8_t* text, uint32_t text_size, double number) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6) return -1;
  return static_cast<lightusd::web_core::LayerDocument*>(slot->object)
      ->setStageMetadata(key, key_size, kind, text, text_size, number);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_layer_set_prim_metadata(
    uint32_t handle, const uint8_t* path, uint32_t path_size,
    const uint8_t* key, uint32_t key_size, uint8_t kind,
    const uint8_t* payload, uint32_t payload_size, uint32_t count) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6) return -1;
  return static_cast<lightusd::web_core::LayerDocument*>(slot->object)
      ->setPrimMetadata(path, path_size, key, key_size, kind, payload,
                        payload_size, count);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_layer_get_prim_metadata(
    uint32_t handle, const uint8_t* path, uint32_t path_size,
    const uint8_t* key, uint32_t key_size, uint8_t* kind, uint32_t* count,
    uint8_t* out, uint32_t cap) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6) return -1;
  return static_cast<lightusd::web_core::LayerDocument*>(slot->object)
      ->getPrimMetadata(path, path_size, key, key_size, kind, count, out, cap);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_layer_prim_metadata_is_authored(
    uint32_t handle, const uint8_t* path, uint32_t path_size,
    const uint8_t* key, uint32_t key_size) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6) return -1;
  return static_cast<lightusd::web_core::LayerDocument*>(slot->object)
      ->primMetadataIsAuthored(path, path_size, key, key_size);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_layer_get_stage_metadata_number(
    uint32_t handle, const uint8_t* key, uint32_t key_size, double* out) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6) return -1;
  return static_cast<lightusd::web_core::LayerDocument*>(slot->object)
      ->getStageMetadataNumber(key, key_size, out);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_layer_get_stage_metadata_string(
    uint32_t handle, const uint8_t* key, uint32_t key_size, uint8_t* out,
    uint32_t cap) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6) return -1;
  return static_cast<lightusd::web_core::LayerDocument*>(slot->object)
      ->getStageMetadataString(key, key_size, out, cap);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_layer_stage_metadata_is_authored(
    uint32_t handle, const uint8_t* key, uint32_t key_size) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6) return -1;
  return static_cast<lightusd::web_core::LayerDocument*>(slot->object)
      ->stageMetadataIsAuthored(key, key_size);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_layer_set_relationship_targets(
    uint32_t handle, const uint8_t* path, uint32_t path_size,
    const uint8_t* name, uint32_t name_size, const uint8_t* packed_targets,
    uint32_t packed_size, uint32_t count) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6) return -1;
  return static_cast<lightusd::web_core::LayerDocument*>(slot->object)
      ->setRelationshipTargets(path, path_size, name, name_size,
                               packed_targets, packed_size, count);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_layer_relationship_target_count(
    uint32_t handle, const uint8_t* path, uint32_t path_size,
    const uint8_t* name, uint32_t name_size) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6) return -1;
  return static_cast<lightusd::web_core::LayerDocument*>(slot->object)
      ->relationshipTargetCount(path, path_size, name, name_size);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_layer_relationship_target_copy(
    uint32_t handle, const uint8_t* path, uint32_t path_size,
    const uint8_t* name, uint32_t name_size, uint32_t index, uint8_t* out,
    uint32_t cap) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6) return -1;
  return static_cast<lightusd::web_core::LayerDocument*>(slot->object)
      ->relationshipTargetCopy(path, path_size, name, name_size, index, out, cap);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_layer_remove_relationship(
    uint32_t handle, const uint8_t* path, uint32_t path_size,
    const uint8_t* name, uint32_t name_size) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6) return -1;
  return static_cast<lightusd::web_core::LayerDocument*>(slot->object)
      ->removeRelationship(path, path_size, name, name_size);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_layer_set_typed(
    uint32_t handle, const uint8_t* path, uint32_t path_size,
    const uint8_t* name, uint32_t name_size, const uint8_t* type,
    uint32_t type_size, uint8_t is_array, const uint8_t* data,
    uint32_t data_size, uint32_t count) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6) return -1;
  return static_cast<lightusd::web_core::LayerDocument*>(slot->object)
      ->setAttribute(path, path_size, name, name_size, type, type_size,
                     is_array, data, data_size, count);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_layer_prim_count(uint32_t handle) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6) return -1;
  return static_cast<const lightusd::web_core::LayerDocument*>(slot->object)
      ->primCount();
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_layer_loaded(uint32_t handle) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6) return -1;
  return static_cast<const lightusd::web_core::LayerDocument*>(slot->object)
      ->loaded();
}

EMSCRIPTEN_KEEPALIVE void lightusd_wasm_layer_end(uint32_t handle) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6) return;
  static_cast<lightusd::web_core::LayerDocument*>(slot->object)->end();
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_layer_error_size(uint32_t handle) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6) return -1;
  return static_cast<const lightusd::web_core::LayerDocument*>(slot->object)
      ->errorSize();
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_layer_error_copy(
    uint32_t handle, uint8_t* out, uint32_t cap) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6) return -1;
  return static_cast<const lightusd::web_core::LayerDocument*>(slot->object)
      ->errorCopy(out, cap);
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_layer_export_usda_size(
    uint32_t handle) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6) return -1;
  return static_cast<lightusd::web_core::LayerDocument*>(slot->object)
      ->exportUsdaSize();
}

EMSCRIPTEN_KEEPALIVE uintptr_t lightusd_wasm_layer_export_usda_data(
    uint32_t handle) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6) return 0;
  return static_cast<const lightusd::web_core::LayerDocument*>(slot->object)
      ->exportUsdaData();
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_layer_export_json_size(
    uint32_t handle) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6) return -1;
  return static_cast<lightusd::web_core::LayerDocument*>(slot->object)
      ->exportJSONSize();
}

EMSCRIPTEN_KEEPALIVE uintptr_t lightusd_wasm_layer_export_json_data(
    uint32_t handle) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6) return 0;
  return static_cast<const lightusd::web_core::LayerDocument*>(slot->object)
      ->exportJSONData();
}

EMSCRIPTEN_KEEPALIVE int32_t lightusd_wasm_layer_export_usdc_size(
    uint32_t handle) {
  Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6) return -1;
  return static_cast<lightusd::web_core::LayerDocument*>(slot->object)
      ->exportUsdcSize();
}

EMSCRIPTEN_KEEPALIVE uintptr_t lightusd_wasm_layer_export_usdc_data(
    uint32_t handle) {
  const Slot* slot = Lookup(handle);
  if (!slot || slot->kind != 6) return 0;
  return static_cast<const lightusd::web_core::LayerDocument*>(slot->object)
      ->exportUsdcData();
}
}
