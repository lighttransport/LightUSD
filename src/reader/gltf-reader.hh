// SPDX-License-Identifier: Apache-2.0
#pragma once
// glTF 2.0 (.gltf / .glb) import through tinygltf v3 (src/external/tinygltf):
// node hierarchy, meshes, UsdPreviewSurface materials and textures, skins
// (UsdSkel), morph targets (BlendShape), animation, cameras and
// KHR_lights_punctual -> UsdGeom/UsdShade/UsdSkel/UsdLux layers. Layout and
// mapping: doc/usdgltf.md.
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "layer/layer.hh"
#include "tydra/asset-import/import.hh"

namespace lightusd {

// True when `data` starts with the GLB magic ("glTF").
bool IsGLBData(const uint8_t* data, size_t size);
// True for a .gltf / .glb identifier (a package entry's own name counts).
bool IsGLTFIdentifier(const std::string& identifier);

// External buffers and images are resolved relative to `source` through
// `options.open` / `options.read` (or, without hooks, the local filesystem
// below the source directory, as for OBJ). Images are never decoded: their
// bytes are retained in the layer's imported_assets. options.up_axis "Y"
// keeps glTF's native axes; "Z" (only when options.up_axis_explicit) rotates
// /World by +90 degrees about X and authors upAxis = "Z".
std::shared_ptr<Layer> LoadGLTFLayerFromMemory(const std::string& source, const uint8_t* data,
                                               size_t size,
                                               const tydra::import_asset::Options& options,
                                               std::string* warn, std::string* err);
std::shared_ptr<Layer> LoadGLTFLayerFromFile(const std::string& source,
                                             const tydra::import_asset::Options& options,
                                             std::string* warn, std::string* err);

}  // namespace lightusd
