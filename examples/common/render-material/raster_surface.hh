// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <string>
#include <string_view>
#include <vector>

#include "gpu_material_abi.h"

namespace lusdview { struct MaterialXGraphRuntimeCPU; }

namespace lightusd::render_material {

inline constexpr int kRasterGraphImages = 4;

struct RasterGraphImage {
  std::string_view asset;
  std::string_view resolved;
  int slot;
  bool srgb;
};

struct RasterSurfaceGraph {
  // Empty when the material uses the ordinary semantic inputs.
  std::vector<float> rows;
  std::array<int, kRasterGraphImages> images{{-1, -1, -1, -1}};
  std::string reason;
};

// Lower and bind the routes the raster adapter actually consumes. A graph
// whose live dependencies cannot be represented stays on the semantic path.
RasterSurfaceGraph BuildRasterSurfaceGraph(
    std::string_view json, const std::vector<RasterGraphImage>& images,
    unsigned routes, bool has_secondary_uv,
    lusdview::MaterialXGraphRuntimeCPU* scene_graph = nullptr);

const char* RasterSurfaceShader();

}  // namespace lightusd::render_material
