// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "tydra/asset-import/import.hh"
#include "layer/layer.hh"
namespace lightusd {
// OBJ is a file-format adapter; output uses the standard Geom/Shade/Skel
// schemas.
bool ConvertOBJPayloadToLayer(const tydra::import_asset::Json& payload,
                              Layer* layer, std::string* err);
std::shared_ptr<Layer> LoadOBJLayerFromMemory(
    const std::string& source, const uint8_t* data, size_t size,
    const tydra::import_asset::Options& options, std::string* warn,
    std::string* err);
// /World/Materials/<name> UsdPreviewSurface networks from import material
// entries (the OBJ/FBX contract: name, rgba, metallic, roughness,
// emissiveColor, maps[] with input/file/color/scale/offset/clamp/varname).
// Returns the material paths, parallel to `materials`.
std::vector<std::string> AuthorImportMaterials(Layer* layer,
                                               const tydra::import_asset::Json& materials);
// Retain the texture bytes GatherTextures packaged (maps[].package) on the
// layer (Layer meta imported_assets).
void RetainImportAssets(tydra::import_asset::Result& result, Layer* layer);
std::shared_ptr<Layer> LoadOBJLayerFromFile(
    const std::string& source, const tydra::import_asset::Options& options,
    std::string* warn, std::string* err);
}  // namespace lightusd
