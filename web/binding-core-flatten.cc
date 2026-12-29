// SPDX-License-Identifier: Apache-2.0
// Multi-layer flatten session implementation. Only the Tydra render module
// owns flatten objects; core keeps the converter/asset/layer dispatch.
// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
//
// Lean Emscripten binding for the core + Tydra render path.
// This intentionally avoids the lightusd_legacy_static library and exposes the
// RenderStream contract consumed by web/js/src/lightusd/LightUSDLoader.js for
// first-stage `backend=core` browser coverage.

#include "binding-core-factory.hh"
#include <new>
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

EM_JS(int, FlattenEmitChunk,
      (uint32_t callback_id, const uint8_t* data, uint32_t size), {
  return Module['__lightusdFlattenEmit'](
      callback_id, Number(data), size);
});
namespace lightusd {
namespace web_core {
int FlattenBegin(void* object, const uint8_t* root, uint32_t root_size,
                     const uint8_t* name, uint32_t name_size, bool lazy_arrays) {
  return static_cast<FlattenSession*>(object)->beginBytes(
             root, root_size, name, name_size, lazy_arrays) ? 1 : 0;
}

int FlattenProvideLayer(void* object, const uint8_t* key,
                            uint32_t key_size, const uint8_t* data,
                            uint32_t data_size) {
  return static_cast<FlattenSession*>(object)->provideLayerBytes(
             key, key_size, data, data_size) ? 1 : 0;
}

int FlattenAddSublayer(void* object, const uint8_t* path,
                           uint32_t path_size) {
  return static_cast<FlattenSession*>(object)->addSublayerBytes(
      path, path_size) ? 1 : 0;
}

int FlattenAddPrimArc(void* object, uint8_t kind, uint8_t list_op,
                          const uint8_t* prim_path, uint32_t prim_size,
                          const uint8_t* asset_path, uint32_t asset_size,
                          const uint8_t* target_path, uint32_t target_size) {
  return static_cast<FlattenSession*>(object)->addPrimArcBytes(
      kind, list_op, prim_path, prim_size, asset_path, asset_size, target_path,
      target_size) ? 1 : 0;
}

int FlattenSetCompositionMask(void* object, uint32_t mask) {
  return static_cast<FlattenSession*>(object)->setCompositionMask(mask);
}

int FlattenSetRebaseAssetPaths(void* object, bool enabled) {
  return static_cast<FlattenSession*>(object)->setRebaseAssetPaths(enabled);
}

int FlattenSetCollectPrimInfo(void* object, bool enabled) {
  return static_cast<FlattenSession*>(object)->setCollectPrimInfo(enabled);
}

int FlattenSetAssetPathRemap(void* object, const uint8_t* json,
                                uint32_t json_size) {
  if (json_size && !json) return -1;
  return static_cast<FlattenSession*>(object)->setAssetPathRemapJSON(
      json, json_size);
}

int FlattenRemapLayerAssetPaths(void* object, const uint8_t* json,
                                   uint32_t json_size) {
  if (json_size && !json) return -1;
  return static_cast<FlattenSession*>(object)->remapLayerAssetPathsJSON(
      json, json_size);
}

  int FlattenSetMaxInputBytes(void* object, uint32_t limit_bytes) {
  return static_cast<FlattenSession*>(object)->setMaxInputBytes(limit_bytes);
}

int FlattenMaxInputBytes(void* object) {
  return static_cast<int>(static_cast<FlattenSession*>(object)->maxInputBytes());
}

int FlattenSetMaxOutputBytes(void* object, uint32_t limit_bytes) {
  return static_cast<FlattenSession*>(object)->setMaxOutputBytes(limit_bytes);
}

int FlattenMaxOutputBytes(void* object) {
  return static_cast<int>(static_cast<FlattenSession*>(object)->maxOutputBytes());
}

int FlattenInputBytes(void* object) {
  return static_cast<int>(static_cast<FlattenSession*>(object)->inputBytes());
}

int FlattenPreflightLayer(void* object, const uint8_t* key,
                              uint32_t key_size, uint32_t data_size) {
  return static_cast<FlattenSession*>(object)->preflightLayerBytes(
      key, key_size, data_size);
}

int FlattenSetVariant(void* object, const uint8_t* key,
                          uint32_t key_size, const uint8_t* selection,
                          uint32_t selection_size) {
  if ((key_size && !key) || (selection_size && !selection)) return -1;
  const std::string key_text = key_size
      ? std::string(reinterpret_cast<const char*>(key), key_size) : std::string();
  const std::string selection_text = selection_size
      ? std::string(reinterpret_cast<const char*>(selection), selection_size)
      : std::string();
  static_cast<FlattenSession*>(object)->setVariantOverride(
      key_text, selection_text);
  return 0;
}

void FlattenEnd(void* object) {
  static_cast<FlattenSession*>(object)->end();
}

int FlattenError(void* object, uint8_t* out, uint32_t cap) {
  const std::string& error = static_cast<FlattenSession*>(object)->error();
  if (error.size() > static_cast<size_t>((std::numeric_limits<int>::max)()))
    return -1;
  if (out && cap >= error.size() && !error.empty())
    std::memcpy(out, error.data(), error.size());
  return static_cast<int>(error.size());
}

int FlattenStep(void* object, uint32_t callback_id,
                    lightusd_wasm_flatten_step_info* out) {
  return static_cast<FlattenSession*>(object)->step(callback_id, out);
}

int FlattenStepBuffer(void* object, uint8_t kind, uint32_t index,
                          uint8_t* out, uint32_t cap) {
  return static_cast<FlattenSession*>(object)->stepBuffer(
      kind, index, out, cap);
}

int FlattenLayerDependencyCount(void* object) {
  return static_cast<FlattenSession*>(object)->layerDependencyCount();
}

void FlattenReleaseStep(void* object) {
  static_cast<FlattenSession*>(object)->releaseStep();
}
}  // namespace web_core
}  // namespace lightusd

namespace lightusd::web_core {
void* CreateFlattenSession() { return new (std::nothrow) FlattenSession; }
void DestroyFlattenSession(void* object) { delete static_cast<FlattenSession*>(object); }
}  // namespace lightusd::web_core
