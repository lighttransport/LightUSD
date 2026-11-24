// SPDX-License-Identifier: Apache-2.0
#include "raster_surface.hh"

#include <algorithm>
#include <functional>
#include <utility>

#include "lightrt_mtlx_bridge.hh"
#include "raster_surface_shader.inc"

namespace lightusd::render_material {
namespace {

using Op = lusdview::MaterialXGraphOpCPU;

std::string normalizePath(std::string_view path) {
  std::string result(path);
  std::replace(result.begin(), result.end(), '\\', '/');
  while (result.compare(0, 2, "./") == 0) result.erase(0, 2);
  return result;
}

}  // namespace

RasterSurfaceGraph BuildRasterSurfaceGraph(
    std::string_view json, const std::vector<RasterGraphImage>& images,
    unsigned routes, bool has_secondary_uv,
    lusdview::MaterialXGraphRuntimeCPU* scene_graph) {
  RasterSurfaceGraph result;
  if (json.empty()) return result;
  lusdview::DrawMaterialCPU material;
  material.materialXNodeGraphJson.assign(json);
  if (!lusdview::CompileMaterialXGraphRuntime(&material, &result.reason)) {
    if (result.reason.empty()) result.reason = "surface graph did not compile";
    return result;
  }
  auto& graph = material.materialXGraph;
  const auto fail = [&](const std::string& reason) {
    result.reason = reason;
    return false;
  };
  std::vector<bool> reachable(graph.nodes.size(), false);
  std::function<bool(int)> bind = [&](int index) {
    if (index < 0) return true;
    const auto offset = static_cast<size_t>(index);
    if (offset >= graph.nodes.size()) return fail("invalid graph dependency");
    if (reachable[offset]) return true;
    reachable[offset] = true;
    auto& node = graph.nodes[offset];
    for (int input : node.input) {
      if (!bind(input)) return false;
    }
    switch (node.op) {
      case Op::Image:
      case Op::TiledImage: {
        const auto path = normalizePath(node.imagePath);
        if (path.empty() || path.find("<UDIM>") != std::string::npos) {
          return fail("graph image requires a resident 2D texture");
        }
        const auto matches = [&](const RasterGraphImage& image) {
          return path == normalizePath(image.asset) ||
                 path == normalizePath(image.resolved);
        };
        auto image = std::find_if(images.begin(), images.end(), matches);
        if (image == images.end() || image->slot < 0) {
          return fail("graph image is not resident: " + node.imagePath);
        }
        auto slot = std::find(result.images.begin(), result.images.end(), image->slot);
        if (slot == result.images.end()) {
          slot = std::find(result.images.begin(), result.images.end(), -1);
          if (slot == result.images.end()) return fail("graph image limit exceeded");
          *slot = image->slot;
        }
        node.textureId = static_cast<int>(slot - result.images.begin());
        if (!node.colorSpaceToken.empty() &&
            !lusdview::MaterialXGraphColorSpaceSupported(node.colorSpaceToken)) {
          return fail("unsupported graph image color space: " + node.colorSpaceToken);
        }
        if (!node.colorSpaceToken.empty()) {
          node.colorSpaceTransferCorrection =
              lusdview::MaterialXGraphTransferCorrection(node.colorSpaceToken, image->srgb);
        }
        return true;
      }
      case Op::Texcoord:
        if (has_secondary_uv || (node.input[2] < 0 && node.value[2][2] < 0.5f)) return true;
        return fail("graph requires a second texture coordinate");
      case Op::Constant: case Op::Add: case Op::Subtract: case Op::Multiply:
      case Op::Divide: case Op::Mix: case Op::Clamp: case Op::Dot:
      case Op::Normalized: case Op::Power: case Op::Minimum: case Op::Maximum:
      case Op::Absolute: case Op::SquareRoot: case Op::Sine: case Op::Cosine:
      case Op::Luminance: case Op::Select: case Op::Floor: case Op::Ceil:
      case Op::Fract: case Op::Step: case Op::Smoothstep: case Op::Cross:
      case Op::Length: case Op::Invert: case Op::Combine: case Op::Extract:
      case Op::Convert: case Op::Swizzle: case Op::RampLR: case Op::RampTB:
        return true;
      default:
        return fail("raster graph operation is unsupported: " + node.name);
    }
  };
  bool any = false;
  for (size_t route = 0; route < graph.output.size(); ++route) {
    int& output = graph.output[route];
    // Tydra's constants already carry the authored terminal values.
    if (output < 0 || graph.nodes[static_cast<size_t>(output)].op == Op::Constant) {
      output = -1;
      continue;
    }
    if (route >= 32 || (routes & (1u << route)) == 0) {
      result.images.fill(-1);
      result.reason = "raster graph output is unsupported: " + std::to_string(route);
      return result;
    }
    if (!bind(output)) {
      result.images.fill(-1);
      return result;
    }
    any = true;
  }
  if (!any) return result;
  for (size_t i = 0; i < graph.nodes.size(); ++i) {
    if (!reachable[i]) graph.nodes[i] = lusdview::MaterialXGraphNodeCPU{Op::Constant};
  }
  result.rows.resize(LIGHTUSD_GPU_GRAPH_FLOATS);
  lusdview::PackMaterialXGraphRuntime(material, result.rows.data());
  if (scene_graph) {
    for (auto& node : graph.nodes) {
      if (node.textureId >= 0) node.textureId = result.images[size_t(node.textureId)];
    }
    *scene_graph = std::move(graph);
  }
  return result;
}

const char* RasterSurfaceShader() { return kRasterSurfaceShader; }

}  // namespace lightusd::render_material
