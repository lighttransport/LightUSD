// SPDX-License-Identifier: Apache-2.0
#pragma once
// Maya import (usdMaya, src/reader/maya): Maya ASCII (.ma) and Maya Binary
// (.mb) scenes -> UsdGeom/UsdShade/UsdLux layers. The DAG becomes an Xform
// hierarchy (a transform with one shape is merged into one prim), polygon
// meshes keep their subdivision intent (smooth mesh preview ->
// catmullClark, edge/vertex creases), plus cameras, lights and basic
// materials (lambert/blinn/phong, aiStandardSurface/standardSurface,
// mia_material_x) as UsdPreviewSurface. See doc/usdmaya.md.
#include <cstdint>
#include <memory>
#include <string>

#include "layer/layer.hh"
#include "tydra/asset-import/import.hh"

namespace lightusd {

// True for ".ma"/".mb" identifiers (package entries included by callers).
bool IsMayaExtension(const std::string& path);
// "//Maya ASCII" header or a FOR4/FOR8 "Maya" IFF header.
bool IsMayaData(const uint8_t* data, size_t size);

std::shared_ptr<Layer> LoadMayaLayerFromMemory(const std::string& source, const uint8_t* data, size_t size,
                                               const tydra::import_asset::Options& options, std::string* warn,
                                               std::string* err);
std::shared_ptr<Layer> LoadMayaLayerFromFile(const std::string& source,
                                             const tydra::import_asset::Options& options, std::string* warn,
                                             std::string* err);

}  // namespace lightusd
