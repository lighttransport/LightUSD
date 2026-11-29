// SPDX-License-Identifier: Apache-2.0
#include "raster_surface.hh"

#include <algorithm>
#include <cmath>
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

template <class ResolveImage>
RasterSurfaceGraph packGraph(lusdview::DrawMaterialCPU& material,
                             unsigned routes, bool has_secondary_uv,
                             lusdview::MaterialXGraphRuntimeCPU* scene_graph,
                             ResolveImage resolveImage) {
  RasterSurfaceGraph result;
  auto& graph = material.materialXGraph;
  if (graph.nodes.size() > LIGHTUSD_GPU_GRAPH_MAX_NODES) {
    result.reason = "raster graph node limit exceeded";
    return result;
  }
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
        if (!resolveImage(node, result.reason)) return false;
        const int texture = node.textureId;
        auto slot = std::find(result.images.begin(), result.images.end(), texture);
        if (slot == result.images.end()) {
          slot = std::find(result.images.begin(), result.images.end(), -1);
          if (slot == result.images.end()) return fail("graph image limit exceeded");
          *slot = texture;
        }
        node.textureId = static_cast<int>(slot - result.images.begin());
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
    if (output < 0 || (static_cast<size_t>(output) < graph.nodes.size() &&
                       graph.nodes[static_cast<size_t>(output)].op == Op::Constant)) {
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
  return packGraph(material, routes, has_secondary_uv, scene_graph,
      [&](auto& node, std::string& reason) {
        const auto path = normalizePath(node.imagePath);
        if (path.empty() || path.find("<UDIM>") != std::string::npos) {
          reason = "graph image requires a resident 2D texture";
          return false;
        }
        auto image = std::find_if(images.begin(), images.end(), [&](const auto& candidate) {
          return path == normalizePath(candidate.asset) ||
                 path == normalizePath(candidate.resolved);
        });
        if (image == images.end() || image->slot < 0) {
          reason = "graph image is not resident: " + node.imagePath;
          return false;
        }
        if (!node.colorSpaceToken.empty() &&
            !lusdview::MaterialXGraphColorSpaceSupported(node.colorSpaceToken)) {
          reason = "unsupported graph image color space: " + node.colorSpaceToken;
          return false;
        }
        node.textureId = image->slot;
        if (!node.colorSpaceToken.empty()) {
          node.colorSpaceTransferCorrection =
              lusdview::MaterialXGraphTransferCorrection(node.colorSpaceToken, image->srgb);
        }
        return true;
      });
}

RasterSurfaceGraph PackRasterSurfaceGraph(
    const lusdview::MaterialXGraphRuntimeCPU& graph,
    unsigned routes, bool has_secondary_uv) {
  if (!graph.valid) return {};
  lusdview::DrawMaterialCPU material;
  material.materialXGraph = graph;
  return packGraph(material, routes, has_secondary_uv, nullptr,
      [](const auto& node, std::string& reason) {
        if (node.textureId >= 0 && node.imagePath.find("<UDIM>") == std::string::npos)
          return true;
        reason = "graph requires a resident 2D texture: " + node.imagePath;
        return false;
      });
}

bool EvaluateRasterGraphOperation(
    int op, const RasterGraphValue& a, const RasterGraphValue& b,
    const RasterGraphValue& c, int vectorComponents, bool hasThirdInput,
    float u, float v, float u1, float v1, RasterGraphValue& dst) {
  const auto laneIndex = [](float value, int last) {
    if (!std::isfinite(value)) return 0;
    return static_cast<int>(std::clamp(std::floor(value + 0.5f), 0.0f, float(last)));
  };
  if (op == static_cast<int>(Op::Add)) {
    for (int cidx = 0; cidx < 4; ++cidx) dst[cidx] = a[cidx] + b[cidx];
  } else if (op == static_cast<int>(Op::Subtract)) {
    for (int cidx = 0; cidx < 4; ++cidx) dst[cidx] = a[cidx] - b[cidx];
  } else if (op == static_cast<int>(Op::Multiply)) {
    for (int cidx = 0; cidx < 4; ++cidx) dst[cidx] = a[cidx] * b[cidx];
  } else if (op == static_cast<int>(Op::Divide)) {
    for (int cidx = 0; cidx < 4; ++cidx)
      dst[cidx] = a[cidx] / std::max(std::fabs(b[cidx]), 1.0e-6f);
  } else if (op == static_cast<int>(Op::Mix)) {
    for (int cidx = 0; cidx < 4; ++cidx) dst[cidx] = a[cidx] + (b[cidx] - a[cidx]) * c[cidx];
  } else if (op == static_cast<int>(Op::Clamp)) {
    for (int cidx = 0; cidx < 4; ++cidx) dst[cidx] = std::min(std::max(a[cidx], b[cidx]), c[cidx]);
  } else if (op == static_cast<int>(Op::Dot)) {
    float d = 0.0f;
    for (int lane = 0; lane < vectorComponents; ++lane)
      d += a[lane] * b[lane];
    dst = {d, d, d, d};
  } else if (op == static_cast<int>(Op::Normalized)) {
    float squaredLength = 0.0f;
    for (int lane = 0; lane < vectorComponents; ++lane)
      squaredLength += a[lane] * a[lane];
    const float length = std::sqrt(squaredLength);
    dst = a;
    if (length > 1.0e-6f)
      for (int lane = 0; lane < vectorComponents; ++lane)
        dst[lane] = a[lane] / length;
  } else if (op == static_cast<int>(Op::Power)) {
    for (int cidx = 0; cidx < 4; ++cidx)
      dst[cidx] = std::pow(std::max(a[cidx], 0.0f), b[cidx]);
  } else if (op == static_cast<int>(Op::SafePower)) {
    for (int cidx = 0; cidx < 4; ++cidx)
      dst[cidx] = a[cidx] == 0.0f ? 0.0f :
          std::copysign(std::pow(std::fabs(a[cidx]), b[cidx]), a[cidx]);
  } else if (op == static_cast<int>(Op::Minimum)) {
    for (int cidx = 0; cidx < 4; ++cidx) dst[cidx] = std::min(a[cidx], b[cidx]);
  } else if (op == static_cast<int>(Op::Maximum)) {
    for (int cidx = 0; cidx < 4; ++cidx) dst[cidx] = std::max(a[cidx], b[cidx]);
  } else if (op == static_cast<int>(Op::Absolute)) {
    for (int cidx = 0; cidx < 4; ++cidx) dst[cidx] = std::fabs(a[cidx]);
  } else if (op == static_cast<int>(Op::SquareRoot)) {
    for (int cidx = 0; cidx < 4; ++cidx) dst[cidx] = std::sqrt(std::max(a[cidx], 0.0f));
  } else if (op == static_cast<int>(Op::Sine)) {
    for (int cidx = 0; cidx < 4; ++cidx) dst[cidx] = std::sin(a[cidx]);
  } else if (op == static_cast<int>(Op::Cosine)) {
    for (int cidx = 0; cidx < 4; ++cidx) dst[cidx] = std::cos(a[cidx]);
  } else if (op == static_cast<int>(Op::Luminance)) {
    const float l = a[0] * 0.2126f + a[1] * 0.7152f + a[2] * 0.0722f;
    dst = {l, l, l, a[3]};
  } else if (op == static_cast<int>(Op::Select)) {
    dst = (a[0] >= 0.5f) ? b : c;
  } else if (op == static_cast<int>(Op::Texcoord)) {
    const bool secondSet = hasThirdInput ? c[0] == 1.0f : c[2] > 0.5f;
    dst = {secondSet ? u1 : u, secondSet ? v1 : v, 0.0f, 1.0f};
  } else if (op == static_cast<int>(Op::Floor)) {
    for (int cidx = 0; cidx < 4; ++cidx) dst[cidx] = std::floor(a[cidx]);
  } else if (op == static_cast<int>(Op::Ceil)) {
    for (int cidx = 0; cidx < 4; ++cidx) dst[cidx] = std::ceil(a[cidx]);
  } else if (op == static_cast<int>(Op::Fract)) {
    for (int cidx = 0; cidx < 4; ++cidx) dst[cidx] = a[cidx] - std::floor(a[cidx]);
  } else if (op == static_cast<int>(Op::Step)) {
    for (int cidx = 0; cidx < 4; ++cidx) dst[cidx] = a[cidx] < b[cidx] ? 0.0f : 1.0f;
  } else if (op == static_cast<int>(Op::Smoothstep)) {
    for (int cidx = 0; cidx < 4; ++cidx) {
      const float t = std::clamp((a[cidx] - b[cidx]) /
                                     std::max(c[cidx] - b[cidx], 1.0e-6f),
                                 0.0f, 1.0f);
      dst[cidx] = t * t * (3.0f - 2.0f * t);
    }
  } else if (op == static_cast<int>(Op::Cross)) {
    dst = {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2],
           a[0] * b[1] - a[1] * b[0], a[3]};
  } else if (op == static_cast<int>(Op::Length)) {
    float squaredLength = 0.0f;
    for (int lane = 0; lane < vectorComponents; ++lane)
      squaredLength += a[lane] * a[lane];
    const float l = std::sqrt(squaredLength);
    dst = {l, l, l, l};
  } else if (op == static_cast<int>(Op::Invert)) {
    for (int cidx = 0; cidx < 4; ++cidx) dst[cidx] = 1.0f - a[cidx];
  } else if (op == static_cast<int>(Op::Combine)) {
    dst = {a[0], b[0], c[0], 1.0f};
  } else if (op == static_cast<int>(Op::Extract)) {
    const int lane = laneIndex(b[0], 3);
    dst = {a[lane], a[lane], a[lane], a[lane]};
  } else if (op == static_cast<int>(Op::Convert)) {
    dst = a;
  } else if (op == static_cast<int>(Op::RampLR) ||
             op == static_cast<int>(Op::RampTB)) {
    const float coord = op == static_cast<int>(Op::RampLR)
                            ? (hasThirdInput ? c[0] : u)
                            : (hasThirdInput ? c[1] : v);
    const float t = std::clamp(coord, 0.0f, 1.0f);
    for (int cidx = 0; cidx < 4; ++cidx)
      dst[cidx] = a[cidx] + t * (b[cidx] - a[cidx]);
  } else if (op == static_cast<int>(Op::Swizzle)) {
    for (int cidx = 0; cidx < 4; ++cidx) {
      const int selector = laneIndex(b[cidx], 5);
      dst[cidx] = selector < 4 ? a[selector]
                               : (selector == 5 ? 1.0f : 0.0f);
    }
  } else {
    return false;
  }
  return true;
}

RasterGraphOutputs EvaluateRasterSurfaceGraph(
    const float* rows, float u, float v, RasterGraphTextureSampler sample,
    const void* user) {
  RasterGraphOutputs result;
  std::array<RasterGraphValue, LIGHTUSD_GPU_GRAPH_MAX_NODES> values{};
  const auto integer = [](float value) { return static_cast<int>(std::floor(value + 0.5f)); };
  const int count = std::clamp(integer(rows[0]), 0, LIGHTUSD_GPU_GRAPH_MAX_NODES);
  for (int i = 0; i < count; ++i) {
    const float* node = rows + LIGHTUSD_GPU_GRAPH_HEADER_FLOATS + i * LIGHTUSD_GPU_GRAPH_NODE_FLOATS;
    const auto input = [&](int lane) {
      const int wired = integer(node[1 + lane]);
      if (wired >= 0 && wired < i) return values[size_t(wired)];
      RasterGraphValue value;
      std::copy_n(node + 4 + 4 * lane, 4, value.begin());
      return value;
    };
    const auto a = input(0);
    const auto b = input(1);
    const auto c = input(2);
    const int op = integer(node[0]);
    auto& value = values[size_t(i)];
    if (op == static_cast<int>(Op::Image) || op == static_cast<int>(Op::TiledImage)) {
      const int uvInput = integer(node[15]);
      const RasterGraphValue uv = uvInput == 0 ? a : uvInput == 1 ? b :
          uvInput == 2 ? c : RasterGraphValue{u, v, 0.0f, 1.0f};
      const int slot = integer(node[16]);
      if (slot >= 0 && slot < kRasterGraphImages)
        sample(user, slot, uv[0] * node[17] + node[19],
               uv[1] * node[18] + node[20], value.data());
      lusdview::MaterialXGraphCorrectSampleTransfer(value.data(), integer(node[13]));
      lusdview::MaterialXGraphToLinearRec709(value.data(), integer(node[12]));
    } else {
      value = a;
      const int width = std::clamp(integer(node[3]), 1, 4);
      EvaluateRasterGraphOperation(op, a, b, c, width, integer(node[3]) >= 0,
                                   u, v, u, v, value);
    }
  }
  for (size_t route = 0; route < result.values.size(); ++route) {
    const int output = integer(rows[1 + route]);
    if (output < 0 || output >= count) continue;
    result.routes |= 1u << route;
    result.values[route] = values[size_t(output)];
  }
  return result;
}

const char* RasterSurfaceShader() { return kRasterSurfaceShader; }

#ifdef __APPLE__
const char* MetalRasterSurfaceShader() {
  static const std::string source =
      "#define GRAPH_NODES " + std::to_string(LIGHTUSD_GPU_GRAPH_MAX_NODES) +
      "\n#define GRAPH_HEADER " + std::to_string(LIGHTUSD_GPU_GRAPH_HEADER_FLOATS) +
      "\n#define GRAPH_NODE_STRIDE " + std::to_string(LIGHTUSD_GPU_GRAPH_NODE_FLOATS) +
      R"msl(
#define V2 float2
#define V3 float3
#define V4 float4
#define GRAPH_MIX mix
#define GRAPH_FRACT fract
#define GRAPH_ROW_PARAM , const device float* graphRows
#define GRAPH_ROW_ARG , graphRows
#define GRAPH_TEXTURE_PARAMS , texture2d<float> graph0, texture2d<float> graph1, \
                               texture2d<float> graph2, texture2d<float> graph3
#define GRAPH_TEXTURE_ARGS , graph0, graph1, graph2, graph3
#define GRAPH_OUT thread
#define GRAPH_VALUES const thread float4* values
#define GraphRow(row) graphRows[row]
float4 SampleMetalRasterGraph(int slot, float2 uv GRAPH_TEXTURE_PARAMS) {
  constexpr sampler graphSampler(filter::linear, address::repeat);
  uv.y = 1.0f - uv.y;
  if (slot == 0) return graph0.sample(graphSampler, uv);
  if (slot == 1) return graph1.sample(graphSampler, uv);
  if (slot == 2) return graph2.sample(graphSampler, uv);
  return graph3.sample(graphSampler, uv);
}
#define GraphSample(slot, uv) SampleMetalRasterGraph(slot, uv GRAPH_TEXTURE_ARGS)
)msl" + kRasterSurfaceShader + R"msl(
void ApplyMetalRasterGraph(float2 uv0, float2 uv1, thread float3& base,
                           thread float& metalness, thread float& roughness,
                           thread float& opacity, thread float3& emission
                           GRAPH_ROW_PARAM GRAPH_TEXTURE_PARAMS) {
  if (graphRows[0] <= 0.0f) return;
  float4 values[GRAPH_NODES];
  EvaluateRasterGraph(uv0, uv1, values GRAPH_ROW_ARG GRAPH_TEXTURE_ARGS);
  base = RasterGraphOutput(0, float4(base, 1.0f), values GRAPH_ROW_ARG).rgb;
  metalness = RasterGraphOutput(1, float4(metalness), values GRAPH_ROW_ARG).x;
  roughness = RasterGraphOutput(2, float4(roughness), values GRAPH_ROW_ARG).x;
  opacity = RasterGraphOutput(3, float4(opacity), values GRAPH_ROW_ARG).x;
  emission = RasterGraphOutput(4, float4(emission, 1.0f), values GRAPH_ROW_ARG).rgb;
}
)msl";
  return source.c_str();
}
#endif

}  // namespace lightusd::render_material
