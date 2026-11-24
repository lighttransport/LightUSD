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

using RasterGraphValue = std::array<float, 4>;
bool EvaluateRasterGraphOperation(
    int op, const RasterGraphValue& a, const RasterGraphValue& b,
    const RasterGraphValue& c, int vector_components, bool has_third_input,
    float u, float v, float u1, float v1, RasterGraphValue& result);

struct RasterGraphOutputs {
  unsigned routes = 0;
  std::array<RasterGraphValue, 5> values{};
};
using RasterGraphTextureSampler =
    void (*)(const void* user, int slot, float u, float v, float rgba[4]);
// Rows must come from BuildRasterSurfaceGraph. This preview API uses UV set 0.
RasterGraphOutputs EvaluateRasterSurfaceGraph(
    const float* rows, float u, float v, RasterGraphTextureSampler sample,
    const void* user);

const char* RasterSurfaceShader();
RasterSurfaceGraph PackRasterSurfaceGraph(
    const lusdview::MaterialXGraphRuntimeCPU& graph,
    unsigned routes, bool has_secondary_uv);

#ifdef __APPLE__
const char* MetalRasterSurfaceShader();
#endif

}  // namespace lightusd::render_material
