// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
// Tydra - Preview-surface material extraction
#include "core/safe-arithmetic.hh"
#include "layer/prim-spec.hh"
#include "../core/path-expression-eval.hh"
#include "schema/usd-vol.hh"
#include "schema/usd-geom-camera.hh"
#include "render-converter-internal.hh"
#include "render-converter-mtlx-eval.hh"
#include "mem-budget.hh"
#include "schema/color-space.hh"
#include "eval/value-clip.hh"
#include "resolver/asset-resolver.hh"
#include "mdl/mdl-module.hh"
#include "materialx.hh"
#include "layer/asset-anchor.hh"
#include "schema/usdPhysics.hh"
#include "schema/usd-shade.hh"
#include "schema/usd-skel.hh"
#include "types/type-info.hh"
#include "fast-mikktspace.hh"
#include "mikktspace-tangent.hh"
#include "shape-to-mesh.hh"
#include "tangent-quantize.hh"
#include "tsd/tinysubdiv.hh"
#include "external/mapbox/earcut/earcut.hpp"
#include <cmath>
#include <algorithm>
#include <cstring>
#include <limits>
#include <map>
#include <deque>
#include <memory>
#include <unordered_map>
#include <optional>
#include <set>
#include <sstream>
#include <iomanip>
#include <atomic>
#include <unordered_set>
namespace lightusd { namespace tydra {
using ::lightusd::Stage; using ::lightusd::UsdPrim; using ::lightusd::Value;
namespace {
constexpr float kAlphaEpsilon = 1.0e-6f;















std::string JsonEscape(const std::string& value) {
  std::string out;
  out.reserve(value.size());
  for (char c : value) {
    if (c == '\\' || c == '"') out.push_back('\\');
    if (static_cast<unsigned char>(c) >= 0x20) out.push_back(c);
  }
  return out;
}

std::string ConnectionNodeName(const std::string& path) {
  const size_t slash = path.rfind('/');
  const size_t dot = path.rfind('.');
  if (slash == std::string::npos || dot == std::string::npos || dot <= slash)
    return {};
  return path.substr(slash + 1, dot - slash - 1);
}

std::string ConnectionOutputName(const std::string& path) {
  const size_t dot = path.rfind('.');
  if (dot == std::string::npos) return {};
  std::string out = path.substr(dot + 1);
  if (out.compare(0, 8, "outputs:") == 0) out.erase(0, 8);
  return out;
}

std::string ConnectionPropertyName(const std::string& path) {
  const size_t dot = path.rfind('.');
  return dot == std::string::npos ? std::string() : path.substr(dot + 1);
}

void EmitCoreGraphValue(std::ostream& os, const Value& value) {
  if (auto v = value.as_asset_path()) {
    os << '"' << JsonEscape(*v) << '"';
    return;
  }
  if (auto v = value.as_string()) {
    os << '"' << JsonEscape(*v) << '"';
    return;
  }
  if (auto v = value.as_token()) {
    os << '"' << JsonEscape(*v) << '"';
    return;
  }
  ShaderParam p;
  if (!ValueToShaderParam(value, &p)) { os << "null"; return; }
  int lanes = 1;
  if (value.as_float2() || value.as_double2()) lanes = 2;
  else if (value.as_float3() || value.as_double3()) lanes = 3;
  else if (value.as_float4() || value.as_double4()) lanes = 4;
  const float v[4] = {p.value.x, p.value.y, p.value.z, p.value.w};
  if (lanes == 1) { os << v[0]; return; }
  os << '[';
  for (int i = 0; i < lanes; ++i) { if (i) os << ','; os << v[i]; }
  os << ']';
}

// Preserve the programmable MaterialX graph in the same compact JSON schema
// consumed by the shared lusdview graph compiler. The core converter already
// resolves simple constants and images; this record retains the full utility
// node topology for descriptor-backed renderers instead of silently baking it.
std::string BuildCoreMaterialXGraphJson(const Stage& stage,
                                        const UsdPrim& shader,
                                        bool volume_graph = false) {
  const UsdPrim material = shader.GetParent();
  if (!material.IsValid()) return {};
  std::vector<UsdPrim> graphs;
  ::lightusd::AttributeEval shader_connections(&stage);
  for (const std::string& prop : shader.GetPropertyNames()) {
    if (prop.compare(0, 7, "inputs:") != 0 ||
        !shader_connections.HasConnection(shader, prop)) continue;
    const std::string connection =
        shader_connections.GetConnectionPath(shader, prop);
    UsdPrim candidate = stage.GetPrimAtPath(
        SourcePrimPathFromConnection(connection));
    if (::lightusd::IsNodeGraph(candidate) &&
        std::none_of(graphs.begin(), graphs.end(), [&](const UsdPrim& item) {
          return item.GetPath() == candidate.GetPath();
        })) {
      graphs.push_back(candidate);
    }
  }
  for (size_t i = 0; i < material.GetChildCount(); ++i) {
    if (!graphs.empty()) break;
    UsdPrim child = material.GetChildAt(i);
    if (::lightusd::IsNodeGraph(child)) { graphs.push_back(child); break; }
  }
  const bool direct_graph = graphs.empty();
  const bool graph_forest = graphs.size() > 1;
  const std::string graph_name = direct_graph
      ? material.GetName() + "_direct_graph"
      : (graph_forest ? material.GetName() + "_graphs"
                      : graphs.front().GetName());
  std::vector<UsdPrim> graph_nodes;
  // Shaders under a NodeGraph, nested NodeGraphs included, in pre-order.
  // Explicit stack: nesting depth comes from the file.
  auto collect_nodes = [&](const UsdPrim& root) {
    std::vector<std::pair<UsdPrim, size_t>> stack;
    stack.emplace_back(root, 0);
    while (!stack.empty()) {
      const UsdPrim parent = stack.back().first;
      const size_t ci = stack.back().second;
      if (ci >= parent.GetChildCount()) {
        stack.pop_back();
        continue;
      }
      stack.back().second = ci + 1;
      const UsdPrim child = parent.GetChildAt(ci);
      if (::lightusd::IsShader(child)) graph_nodes.push_back(child);
      else if (::lightusd::IsNodeGraph(child)) stack.emplace_back(child, 0);
    }
  };
  if (direct_graph) {
    std::unordered_set<std::string> visited;
    // Upstream shaders in post-order (inputs before the node that reads them).
    // Explicit stack: a connection chain can be as long as the file makes it.
    struct UpstreamFrame {
      UsdPrim node;
      std::vector<UsdPrim> inputs;  // connected upstream prims, input order
      size_t next = 0;
    };
    std::vector<UpstreamFrame> upstream_stack;
    auto enter_upstream = [&](const UsdPrim& node) {
      if (!node.IsValid() || !::lightusd::IsShader(node) ||
          node.GetPath() == shader.GetPath() ||
          !visited.insert(node.GetPath().str()).second) return;
      UpstreamFrame frame;
      frame.node = node;
      ::lightusd::AttributeEval upstream_eval(&stage);
      for (const std::string& prop : node.GetPropertyNames()) {
        if (prop.compare(0, 7, "inputs:") != 0 ||
            !upstream_eval.HasConnection(node, prop)) continue;
        frame.inputs.push_back(stage.GetPrimAtPath(SourcePrimPathFromConnection(
            upstream_eval.GetConnectionPath(node, prop))));
      }
      upstream_stack.push_back(std::move(frame));
    };
    auto collect_upstream = [&](const UsdPrim& root) {
      enter_upstream(root);
      while (!upstream_stack.empty()) {
        UpstreamFrame& top = upstream_stack.back();
        if (top.next < top.inputs.size()) {
          const UsdPrim input = top.inputs[top.next++];
          enter_upstream(input);  // may reallocate: `top` is not used after
        } else {
          graph_nodes.push_back(top.node);
          upstream_stack.pop_back();
        }
      }
    };
    for (const std::string& prop : shader.GetPropertyNames()) {
      if (prop.compare(0, 7, "inputs:") != 0 ||
          !shader_connections.HasConnection(shader, prop)) continue;
      collect_upstream(stage.GetPrimAtPath(SourcePrimPathFromConnection(
          shader_connections.GetConnectionPath(shader, prop))));
    }
  } else {
    for (const UsdPrim& graph : graphs) collect_nodes(graph);
  }
  std::unordered_map<std::string, std::string> graph_node_names;
  if (direct_graph) {
    for (const UsdPrim& node : graph_nodes) {
      std::string relative = node.GetPath().str();
      const std::string material_path = material.GetPath().str();
      if (relative.compare(0, material_path.size(), material_path) == 0)
        relative.erase(0, material_path.size());
      while (!relative.empty() && relative.front() == '/') relative.erase(0, 1);
      std::replace(relative.begin(), relative.end(), '/', '_');
      graph_node_names[node.GetPath().str()] =
          relative.empty() ? node.GetName() : relative;
    }
  } else for (const UsdPrim& graph : graphs) {
    const std::string graph_path = graph.GetPath().str();
    for (const UsdPrim& node : graph_nodes) {
      std::string relative = node.GetPath().str();
      if (relative.compare(0, graph_path.size(), graph_path) != 0) continue;
      relative.erase(0, graph_path.size());
      while (!relative.empty() && relative.front() == '/') relative.erase(0, 1);
      std::replace(relative.begin(), relative.end(), '/', '_');
      if (graph_forest) relative = graph.GetName() + '_' + relative;
      graph_node_names[node.GetPath().str()] =
          relative.empty() ? node.GetName() : relative;
    }
  }
  // A connection may target an output on a nested NodeGraph. Chase those
  // forwarding outputs until the actual Shader output is reached; the packed
  // runtime has no graph-boundary node and should see the flattened topology.
  // Interface inputs of a NodeGraph or the Material forward the same way.
  auto resolve_connection = [&](std::string connection) {
    for (int depth = 0; depth < 16; ++depth) {
      const UsdPrim source = stage.GetPrimAtPath(
          SourcePrimPathFromConnection(connection));
      if (!source.IsValid() || (!::lightusd::IsNodeGraph(source) &&
                                !::lightusd::IsMaterial(source))) break;
      const std::string property = ConnectionPropertyName(connection);
      if (property.empty()) break;
      ::lightusd::AttributeEval eval(&stage);
      if (!eval.HasConnection(source, property)) break;
      const std::string forwarded = eval.GetConnectionPath(source, property);
      if (forwarded.empty() || forwarded == connection) break;
      connection = forwarded;
    }
    return connection;
  };
  // Unconnected surface inputs are already preserved by the typed material
  // converter. Keep them out of the executable graph: synthesizing Constant
  // nodes for every direct value duplicated work at each hit and could replace
  // the authoritative typed block with graph-evaluator defaults. Only authored
  // connections belong in this runtime record.
  std::ostringstream os;
  os << "{\"version\":\"1.39\",\"nodegraph\":{\"name\":\""
     << JsonEscape(graph_name) << "\",\"inputs\":[],\"nodes\":[";
  bool first_node = true;
  for (const UsdPrim& node : graph_nodes) {
    std::string node_id;
    GetToken(node, "info:id", &node_id);
    std::string category = node_id;
    if (category.compare(0, 3, "ND_") == 0) {
      category.erase(0, 3);
      const size_t suffix = category.rfind('_');
      if (suffix != std::string::npos) category.erase(suffix);
    }
    if (!first_node) os << ',';
    first_node = false;
    os << "{\"name\":\"" << JsonEscape(graph_node_names[node.GetPath().str()])
       << "\",\"category\":\"" << JsonEscape(category)
       << "\",\"type\":\"" << JsonEscape(node_id)
       << "\",\"inputs\":[";
    bool first_input = true;
    ::lightusd::AttributeEval eval(&stage);
    auto emit_value = [&](const UsdPrim& owner, const std::string& prop) {
      const Value* value = owner.GetPropertyValueOrEarliestTimeSample(prop);
      if (!value) return;
      os << ",\"value\":"; EmitCoreGraphValue(os, *value);
      if (const ::lightusd::PrimSpec* spec = owner.GetPrimSpec()) {
        if (const std::string* type = spec->property_type_name(prop))
          os << ",\"type\":\"" << JsonEscape(*type) << '"';
      }
    };
    for (const std::string& prop : node.GetPropertyNames()) {
      if (prop.compare(0, 7, "inputs:") != 0) continue;
      UsdPrim value_owner = node;
      std::string value_prop = prop;
      if (!first_input) os << ',';
      first_input = false;
      os << "{\"name\":\"" << JsonEscape(prop.substr(7)) << '"';
      if (eval.HasConnection(node, prop)) {
        const std::string connection = resolve_connection(
            eval.GetConnectionPath(node, prop));
        const std::string source_path = SourcePrimPathFromConnection(connection);
        const std::string source_prop = ConnectionPropertyName(connection);
        const UsdPrim source = stage.GetPrimAtPath(source_path);
        if (source.IsValid() && source_prop.compare(0, 7, "inputs:") == 0 &&
            (::lightusd::IsNodeGraph(source) ||
             ::lightusd::IsMaterial(source))) {
          // The chain ends at an interface input: there is no node to name, so
          // carry the interface's value (none = the nodedef default).
          value_owner = source;
          value_prop = source_prop;
          emit_value(source, source_prop);
        } else {
          const auto source_name = graph_node_names.find(source_path);
          os << ",\"nodename\":\""
             << JsonEscape(source_name == graph_node_names.end()
                               ? ConnectionNodeName(connection)
                               : source_name->second)
             << "\",\"output\":\"" << JsonEscape(ConnectionOutputName(connection)) << '"';
        }
      } else {
        emit_value(node, prop);
      }
      std::string color_space;
      bool color_space_authored = false;
      if (::lightusd::color_management::ComputeColorSpaceName(
              value_owner, value_prop, &color_space, &color_space_authored) &&
          color_space_authored) {
        os << ",\"colorspace\":\"" << JsonEscape(color_space) << '"';
      }
      os << '}';
    }
    os << "]}";
  }
  os << "],\"outputs\":[";
  bool first_output = true;
  ::lightusd::AttributeEval shader_eval(&stage);
  auto runtime_input_name = [&](const std::string& name) {
    if (!volume_graph) return name;
    if (name == "density") return std::string("volume_density");
    if (name == "scattering_color" || name == "scatter_color")
      return std::string("volume_albedo");
    if (name == "emission_color" || name == "emissionColor")
      return std::string("volume_emission_color");
    if (name == "emission" || name == "emission_intensity" ||
        name == "emissionIntensity") return std::string("volume_emission_scale");
    if (name == "anisotropy" || name == "scatter_anisotropy" ||
        name == "scattering_anisotropy") return std::string("volume_anisotropy");
    return name;
  };
  if (direct_graph) {
    for (const std::string& prop : shader.GetPropertyNames()) {
      if (prop.compare(0, 7, "inputs:") != 0 ||
          !shader_eval.HasConnection(shader, prop)) continue;
      const std::string connection = resolve_connection(
          shader_eval.GetConnectionPath(shader, prop));
      const std::string source_path = SourcePrimPathFromConnection(connection);
      const auto source_name = graph_node_names.find(source_path);
      if (source_name == graph_node_names.end()) continue;
      if (!first_output) os << ',';
      first_output = false;
      os << "{\"name\":\"" << JsonEscape(runtime_input_name(prop.substr(7)))
         << "\",\"nodename\":\"" << JsonEscape(source_name->second)
         << "\",\"output\":\"" << JsonEscape(ConnectionOutputName(connection))
         << "\"}";
    }
  } else for (const UsdPrim& graph : graphs) {
    ::lightusd::AttributeEval graph_eval(&stage);
    for (const std::string& prop : graph.GetPropertyNames()) {
      if (prop.compare(0, 8, "outputs:") != 0 ||
          !graph_eval.HasConnection(graph, prop)) continue;
      const std::string connection = resolve_connection(
          graph_eval.GetConnectionPath(graph, prop));
      const std::string source_path = SourcePrimPathFromConnection(connection);
      const auto source_name = graph_node_names.find(source_path);
      if (!first_output) os << ',';
      first_output = false;
      os << "{\"name\":\""
         << JsonEscape((graph_forest ? graph.GetName() + '_' : std::string()) +
                       prop.substr(8))
         << "\",\"nodename\":\""
         << JsonEscape(source_name == graph_node_names.end()
                           ? ConnectionNodeName(connection)
                           : source_name->second)
         << "\",\"output\":\"" << JsonEscape(ConnectionOutputName(connection)) << "\"}";
    }
  }
  os << "]},\"connections\":[";
  bool first_connection = true;
  for (const std::string& prop : shader.GetPropertyNames()) {
    if (prop.compare(0, 7, "inputs:") != 0 ||
        !shader_eval.HasConnection(shader, prop)) continue;
    const std::string connection = shader_eval.GetConnectionPath(shader, prop);
    const UsdPrim source = stage.GetPrimAtPath(
        SourcePrimPathFromConnection(connection));
    if (direct_graph) {
      if (!::lightusd::IsShader(source) ||
          graph_node_names.find(source.GetPath().str()) == graph_node_names.end())
        continue;
      if (!first_connection) os << ',';
      first_connection = false;
      os << "{\"input\":\"" << JsonEscape(runtime_input_name(prop.substr(7)))
         << "\",\"nodegraph\":\"" << JsonEscape(graph_name)
         << "\",\"output\":\"" << JsonEscape(prop.substr(7)) << "\"}";
      continue;
    }
    if (!::lightusd::IsNodeGraph(source)) continue;
    const auto graph_it = std::find_if(
        graphs.begin(), graphs.end(), [&](const UsdPrim& graph) {
          return graph.GetPath() == source.GetPath();
        });
    if (graph_it == graphs.end()) continue;
    if (!first_connection) os << ',';
    first_connection = false;
      os << "{\"input\":\"" << JsonEscape(runtime_input_name(prop.substr(7)))
       << "\",\"nodegraph\":\"" << JsonEscape(graph_name)
       << "\",\"output\":\""
       << JsonEscape((graph_forest ? source.GetName() + '_' : std::string()) +
                     ConnectionOutputName(connection)) << "\"}";
  }
  os << "]}";
  return first_node || first_output || first_connection ? std::string() : os.str();
}



// Closed-form Euler-degrees -> quaternion (xyzw) for all six USD rotation
// orders (rotateXYZ means apply X first: Q = Qz * Qy * Qx). Ported from the
// legacy tydra converter so Rotation channels always carry quaternions.

// Extracts the axis order ("XYZ", "ZYX", ...) from an xformOp:rotate<ORDER>
// property name. Returns false for single-axis rotateX/Y/Z and non-rotate ops.
}  // namespace


bool IsStandardSurfaceShaderId(const std::string& id) { return id == "ND_standard_surface_surfaceshader" || id == "standard_surface" || id == "AutodeskStandardSurface" || id == "MtlxAutodeskStandardSurface"; }
bool IsOpenPBRShaderId(const std::string& id) { return id == "ND_open_pbr_surface_surfaceshader" || id == "open_pbr_surface" || id == "OpenPBRSurface" || id == "MtlxOpenPBRSurface"; }
bool IsSurfaceUnlitShaderId(const std::string& id) { return id == "ND_surface_unlit_surfaceshader" || id == "surface_unlit" || id == "SurfaceUnlit" || id == "MtlxSurfaceUnlit"; }
bool IsPxrDisneyShaderId(const std::string& id) { return id == "PxrDisneyBsdf" || id == "PxrDisney"; }

bool ReadStringLikeProperty(const UsdPrim& prim, const char* name,
                            std::string* out) {
  if (!out) return false;
  const Value* value = prim.GetPropertyValue(name);
  if (!value) return false;
  if (auto text = value->as_string()) { *out = *text; return true; }
  if (auto token = value->as_token()) { *out = *token; return true; }
  if (auto asset = value->as_asset_path()) { *out = *asset; return true; }
  return false;
}

void ExtractMaterialXConfig(const UsdPrim& prim,
                            RenderMaterial::MaterialXConfig* out) {
  if (!out || !prim.IsValid()) return;
  std::string v;
  if (ReadStringLikeProperty(prim, "config:mtlx:version", &v)) {
    out->version = v;
    out->authored = true;
  }
  if (ReadStringLikeProperty(prim, "config:mtlx:namespace", &v)) {
    out->name_space = v;
    out->authored = true;
  }
  if (ReadStringLikeProperty(prim, "config:mtlx:colorspace", &v)) {
    out->colorspace = v;
    out->authored = true;
  }
  if (ReadStringLikeProperty(prim, "config:mtlx:sourceUri", &v) ||
      ReadStringLikeProperty(prim, "config:mtlx:sourceAsset", &v) ||
      ReadStringLikeProperty(prim, "config:mtlx:file", &v)) {
    out->source_uri = v;
    out->authored = true;
  }
}

bool RenderSceneConverter::Impl::ConvertMaterial(const Stage& stage,
                                           const UsdPrim& prim,
                                           RenderMaterial* out) {
  return ConvertMaterial(stage, prim, out, nullptr);
}

bool RenderSceneConverter::Impl::ConvertMaterial(const Stage& stage,
                                           const UsdPrim& prim,
                                           RenderMaterial* out,
                                           RenderScene* scene) {
  if (!out || !::lightusd::IsMaterial(prim)) {
    SetLastError("Invalid material prim");
    return false;
  }

  // The rendering color config depends only on `stage` and
  // config_.material.render_settings_path -- both invariant across a
  // conversion -- yet this did a stage path lookup, token canonicalization,
  // color-space resolve and a 3x3 transform build once PER MATERIAL, writing
  // the identical result to `scene` every time.
  // In the parallel-worker local scope, this is skipped: the caller
  // pre-seeds the scratch scene's working_color_space (and the other fields
  // this block would compute) from the already-resolved result.scene value,
  // and color_config_scene_ is a shared member no worker thread may write.
  if (scene && scene != color_config_scene_ && !tl_material_local_scope_) {
    color_config_scene_ = scene;
    ::lightusd::color_management::RenderingColorConfig color_config;
    std::string color_warning;
    if (::lightusd::color_management::ResolveRenderingColorConfig(
            stage, config_.material.render_settings_path, &color_config,
            &color_warning)) {
      scene->render_settings_path = color_config.render_settings_path;
      scene->working_color_space = color_config.working_space;
      ::lightusd::color::ColorSpaceDesc display_linear;
      ::lightusd::color::ColorTransform display_transform;
      if (::lightusd::color::GetBuiltinColorSpace("lin_rec709_scene",
                                                   &display_linear) &&
          ::lightusd::color::BuildColorTransform(
              color_config.working_definition, display_linear,
              &display_transform)) {
        std::copy(display_transform.matrix, display_transform.matrix + 9,
                  scene->working_to_display_linear);
      }
      (void)color_warning;
    }
  }

  out->name = prim.GetName();
  out->prim_path = prim.GetPath().str();
  ExtractMaterialXConfig(prim, &out->mtlx_config);

  // Displacement/volume terminal metadata (legacy parity: recorded, not
  // converted into shader networks).
  {
    const std::string disp =
        ::lightusd::GetDisplacementShader(stage, prim);
    if (!disp.empty()) {
      out->has_displacement = true;
      out->displacement_shader_path = disp;
    }
    const std::string vol = ::lightusd::GetVolumeShader(stage, prim);
    if (!vol.empty()) {
      out->has_volume = true;
      out->volume_shader_path = vol;
      const UsdPrim volume_shader = stage.GetPrimAtPath(vol);
      if (volume_shader.IsValid()) {
        out->volume_nodegraph_json =
            BuildCoreMaterialXGraphJson(stage, volume_shader, true);
      }
    }
  }

  // Find shader(s) in material. The material's `outputs:surface` connection
  // names the authoritative surface shader (child iteration order previously
  // decided ties, and shaders living OUTSIDE the material prim never resolved).
  bool found_shader = false;
  std::vector<UsdPrim> degraded_candidates;

  std::vector<UsdPrim> candidates;
  if (config_.material.prefer_preview_surface) {
    const auto surface = ::lightusd::ComputeTerminalSource(stage, prim, {});
    const auto preview = stage.GetPrimAtPath(SourcePrimPathFromConnection(surface));
    // A universal preview cannot represent lens transmission independently
    // of opacity. Prefer the authored MaterialX terminal for glass.
    if (::lightusd::IsPreviewSurface(preview)) {
      const auto mtlx_surface = ::lightusd::ComputeTerminalSource(stage, prim, {"mtlx"});
      const auto mtlx = stage.GetPrimAtPath(SourcePrimPathFromConnection(mtlx_surface));
      std::string id;
      if (GetToken(mtlx, "info:id", &id)) {
        const char* input = nullptr;
        if (IsOpenPBRShaderId(id)) {
          input = "transmission_weight";
        } else if (IsStandardSurfaceShaderId(id)) {
          input = "transmission";
        }
        ShaderParam transmission;
        if (input && ExtractShaderParam(stage, mtlx, input, &transmission,
                                        nullptr) &&
            transmission.value.x > kAlphaEpsilon) {
          candidates.push_back(mtlx);
        }
      }
    }
    if (preview.IsValid()) candidates.push_back(preview);
  }
  // Materials exported by Blender commonly author both a PreviewSurface
  // fallback on outputs:surface and the authoritative MaterialX graph on
  // outputs:mtlx:surface. Prefer the explicit MaterialX render context; using
  // the fallback made every graph-driven parameter look unauthored.
  if (const ::lightusd::PrimSpec* spec = prim.GetPrimSpec()) {
    const std::vector<::lightusd::Path>* mtlx_surface =
        spec->connection("outputs:mtlx:surface");
    if (mtlx_surface && !mtlx_surface->empty()) {
      UsdPrim sp = stage.GetPrimAtPath(
          SourcePrimPathFromConnection((*mtlx_surface)[0].str()));
      if (sp.IsValid()) candidates.push_back(sp);
    }
  }
  {
    // When both MaterialX and universal PreviewSurface terminals are authored,
    // prefer the MaterialX terminal. Blender commonly emits a textured OpenPBR
    // graph plus an untextured PreviewSurface fallback; selecting the fallback
    // here silently turns the material white.
    ::lightusd::AttributeEval eval(&stage);
    if (eval.HasConnection(prim, "outputs:mtlx:surface")) {
      const std::string mtlx_surface =
          eval.GetConnectionPath(prim, "outputs:mtlx:surface");
      UsdPrim sp = stage.GetPrimAtPath(
          SourcePrimPathFromConnection(mtlx_surface));
      if (sp.IsValid()) candidates.push_back(sp);
    } else if (const std::vector<::lightusd::Path>* targets =
                   prim.GetRelationship("outputs:mtlx:surface")) {
      if (!targets->empty()) {
        UsdPrim sp = stage.GetPrimAtPath(
            SourcePrimPathFromConnection((*targets)[0].str()));
        if (sp.IsValid()) candidates.push_back(sp);
      }
    }
    // External MaterialX references are synthesized by the core layer
    // registry with this relationship instead of outputs:mtlx:surface.
    if (const std::vector<::lightusd::Path>* sources =
            prim.GetRelationship("mtlx:surface:source")) {
      if (!sources->empty()) {
        UsdPrim sp = stage.GetPrimAtPath(sources->front().str());
        if (sp.IsValid() &&
            std::none_of(candidates.begin(), candidates.end(),
                         [&sp](const UsdPrim& p) {
                           return p.GetPath().str() == sp.GetPath().str();
                         })) {
          candidates.push_back(sp);
        }
      }
    }
    const std::string surf =
        ::lightusd::GetSurfaceShaderWithRenderContextFallback(stage,
                                                                    prim);
    if (!surf.empty()) {
      UsdPrim sp = stage.GetPrimAtPath(surf);
      if (sp.IsValid() &&
          std::none_of(candidates.begin(), candidates.end(),
                       [&sp](const UsdPrim& p) {
                         return p.GetPath().str() == sp.GetPath().str();
                       })) {
        candidates.push_back(sp);
      }
    }
  }
  // Read MDL provenance even when a portable terminal takes precedence.
  const auto mdl_terminal = ::lightusd::ComputeTerminalSource(stage, prim, {"mdl"});
  const auto mdl_shader = stage.GetPrimAtPath(SourcePrimPathFromConnection(mdl_terminal));
  auto& mdl_info = out->mdl_config;
  std::string implementation;
  if (mdl_shader.IsValid() &&
      ReadStringLikeProperty(mdl_shader, "info:implementationSource", &implementation) &&
      implementation == "sourceAsset" &&
      ReadStringLikeProperty(mdl_shader, "info:mdl:sourceAsset", &mdl_info.source_asset)) {
    ReadStringLikeProperty(mdl_shader, "info:mdl:sourceAsset:subIdentifier", &mdl_info.definition);
    ReadStringLikeProperty(prim, "config:mdl:version", &mdl_info.version);
    ReadStringLikeProperty(prim, "config:mdl:moduleName", &mdl_info.module_name);
    mdl_info.resolved_asset = ResolveAssetPath(mdl_info.source_asset, AssetAnchorOf(mdl_shader));
  }

  auto convert_mdl = [&]() {
    if (mdl_info.definition.empty() || mdl_info.source_asset.empty()) return false;
    std::string package, entry;
    const auto& module_path = AssetResolver::ParsePackagePath(mdl_info.source_asset, &package, &entry)
        ? entry : mdl_info.source_asset;
    const std::string basename = module_path.substr(module_path.find_last_of("/\\") + 1);
    if (basename.size() <= 4 || basename.substr(basename.size() - 4) != ".mdl") return false;
    if (mdl_info.module_name.empty()) mdl_info.module_name = basename.substr(0, basename.size() - 4);
    const std::string definition =
        mdl_info.definition.substr(mdl_info.definition.find_last_of(':') + 1);
    const auto* forward = mdl_shader.GetPropertyValue("config:mdl:omniPbr");
    const bool synthetic = forward != nullptr;
    mdl::Module module;
    const mdl::Material* declared = nullptr;
    const bool builtin = basename == "OmniPBR.mdl" && definition == "OmniPBR";
    if (!synthetic) {
      AssetResolver local_resolver;
      const auto& resolver = config_.asset_resolver ? *config_.asset_resolver : local_resolver;
      std::string source;
      if (resolver.ReadAssetToString(mdl_info.resolved_asset, &source, nullptr, mdl::kMaxModuleBytes) &&
          mdl::Parse(source, &module)) {
        mdl_info.version = module.version;
        const auto found = module.materials.find(definition);
        if (found != module.materials.end()) declared = &found->second;
      } else if (!builtin) {
        out->diagnostics.push_back({MaterialDiagnosticKind::UnsupportedShader,
            out->prim_path, mdl_shader.GetPath().str(), mdl_info.definition,
            "MDL source could not be read or inspected"});
      }
    }
    if (!builtin && !(forward && forward->as_bool() && *forward->as_bool()) &&
        !(declared && declared->omni_pbr)) return false;

    const ::lightusd::AttributeEval eval(&stage);
    auto input = [&](const char* name, bool* module_value = nullptr) -> Value {
      std::string alias;
      bool use_alias = ReadStringLikeProperty(mdl_shader,
          (std::string("config:mdl:forward:") + name).c_str(), &alias);
      if (declared) {
        auto found = declared->aliases.find(name);
        if (found != declared->aliases.end()) {
          alias = found->second;
          use_alias = true;
        }
      }
      const auto value = eval.EvalAt(mdl_shader, "inputs:" + (use_alias ? alias : name), config_.time_code);
      if (value.success) return value.value;
      if (const auto* literal = mdl_shader.GetPropertyValue(std::string("config:mdl:literal:") + name))
        return *literal;
      if (const auto* fallback = mdl_shader.GetPropertyValue("config:mdl:default:" +
                                                           (use_alias ? alias : name)))
        return *fallback;
      if (declared) {
        const auto literal = declared->overrides.find(name);
        const auto fallback = declared->defaults.find(use_alias ? alias : name);
        if (module_value) *module_value = true;
        if (literal != declared->overrides.end()) return literal->second;
        if (fallback != declared->defaults.end()) return fallback->second;
      }
      return {};
    };
    auto preview = std::make_unique<OpenPBRSurfaceShader>();
    SetParamFloat3(&preview->base_color, 0.2f, 0.2f, 0.2f);
    SetParamFloat(&preview->specular_roughness, 0.5f);
    ValueToShaderParam(input("diffuse_color_constant"), &preview->base_color);
    ValueToShaderParam(input("reflection_roughness_constant"), &preview->specular_roughness);
    ValueToShaderParam(input("metallic_constant"), &preview->base_metalness);
    ShaderParam tint;
    if (ValueToShaderParam(input("diffuse_tint"), &tint)) {
      preview->base_color.value.x *= tint.value.x;
      preview->base_color.value.y *= tint.value.y;
      preview->base_color.value.z *= tint.value.z;
    }
    ShaderParam bump;
    if (ValueToShaderParam(input("bump_factor"), &bump)) preview->normal_map_scale = bump.as_float();

    auto texture = [&](const char* name, ShaderParam* parameter, bool color) {
      if (!scene) return;
      bool module_value = false;
      const Value value = input(name, &module_value);
      const auto asset = value.as_asset_path();
      if (!asset || std::string(asset).empty()) return;
      const std::string path(asset);
      const uint32_t anchor = module_value
          ? ::lightusd::InternAssetAnchor(AssetResolver::IsPackagePath(mdl_info.resolved_asset)
                ? mdl_info.resolved_asset
                : mdl_info.resolved_asset.substr(0, mdl_info.resolved_asset.find_last_of("/\\") + 1))
          : AssetAnchorOf(mdl_shader);
      const std::string resolved = ResolveAssetPath(path, anchor);
      const auto space = color ? ColorSpace::sRGB : ColorSpace::Raw;
      int32_t image_id = FindCachedImageId(scene, resolved, space);
      if (image_id < 0) {
        TextureImage image;
        if (config_.material.load_textures && !LoadTexture(resolved, &image) &&
            !config_.material.allow_missing_textures) return;
        image.name = name;
        image.asset_identifier = path;
        image.resolved_path = resolved;
        image.color_space = space;
        image_id = static_cast<int32_t>(scene->images.size());
        scene->images.push_back(std::move(image));
        RememberImageId(scene, resolved, space, image_id);
      }
      RenderTexture tex;
      tex.name = name;
      tex.asset_path = path;
      tex.image_id = image_id;
      tex.source_color_space = color ? "sRGB" : "raw";
      tex.wrap_s = tex.wrap_t = WrapMode::Repeat;
      tex.output_channel = RenderTexture::Channel::RGB;
      parameter->texture_id = static_cast<int32_t>(scene->textures.size());
      scene->textures.push_back(std::move(tex));
    };
    texture("diffuse_texture", &preview->base_color, true);
    texture("reflectionroughness_texture", &preview->specular_roughness, false);
    texture("metallic_texture", &preview->base_metalness, false);
    texture("normalmap_texture", &preview->normal, false);
    out->shader_type = RenderMaterial::ShaderType::OpenPBR;
    out->openpbr = std::move(preview);
    mdl_info.approximated = true;
    out->diagnostics.push_back({MaterialDiagnosticKind::DegradedMaterial,
        out->prim_path, mdl_shader.GetPath().str(), mdl_info.definition,
        "MDL surface rendered with the portable OmniPBR preview"});
    return true;
  };
  if (config_.material.prefer_mdl_preview) found_shader = convert_mdl();

  // A common UsdShade authoring pattern puts the terminal shader behind one
  // or more NodeGraph output pass-throughs.  The graph is the material's
  // surface target, but the shader is the object that carries the usable
  // `info:id` and inputs.  Resolve these hops before classifying the material
  // as degraded.  Keep this local to material discovery so parameter
  // extraction still follows the original shader connections.
  {
    std::set<std::string> visited;
    // Prims reached by following `source`'s surface output, nearest first.
    auto follow_graph = [&](UsdPrim source, std::vector<UsdPrim>* reached) {
      for (int depth = 0; depth <= 16; ++depth) {
        if (!source.IsValid() || !::lightusd::IsNodeGraph(source) ||
            !visited.insert(source.GetPath().str()).second) {
          return;
        }
        const ::lightusd::PrimSpec* spec = source.GetPrimSpec();
        if (!spec) return;
        UsdPrim target;
        for (const char* output : {"outputs:surface", "outputs:out"}) {
          const std::vector<::lightusd::Path>* connections =
              spec->connection(output);
          if (!connections || connections->empty()) continue;
          target = stage.GetPrimAtPath(
              SourcePrimPathFromConnection((*connections)[0].str()));
          if (target.IsValid()) break;
        }
        if (!target.IsValid()) return;
        reached->push_back(target);
        source = target;
      }
    };
    // The shader behind a terminal takes that terminal's priority, so an
    // outputs:mtlx:surface graph still beats the outputs:surface fallback.
    std::vector<UsdPrim> terminals;
    for (const UsdPrim& candidate : candidates) {
      terminals.push_back(candidate);
      follow_graph(candidate, &terminals);
    }
    candidates = std::move(terminals);
    // Material children are only a guess and come last.
    const size_t first_child = candidates.size();
    const size_t child_count = prim.GetChildCount();
    for (size_t i = 0; i < child_count; ++i) {
      const UsdPrim child = prim.GetChildAt(i);
      if (child.IsValid()) candidates.push_back(child);
    }
    const size_t end_child = candidates.size();
    for (size_t i = first_child; i < end_child; ++i) {
      std::vector<UsdPrim> reached;
      follow_graph(candidates[i], &reached);
      candidates.insert(candidates.end(), reached.begin(), reached.end());
    }
  }

  for (const auto& child : candidates) {
    if (found_shader) break;
    if (::lightusd::IsShader(child)) {
      std::string shader_id;
      GetToken(child, "info:id", &shader_id);

      if (shader_id == "UsdPreviewSurface" ||
          shader_id == "ND_UsdPreviewSurface_surfaceshader") {
        // MaterialX's UsdPreviewSurface node (`ND_UsdPreviewSurface_surfaceshader`)
        // has the same inputs as UsdPreviewSurface — treat it as one (matches the
        // legacy tydra path, e.g. usd-wg MaterialXTest/basic_flatten).
        out->shader_type = RenderMaterial::ShaderType::PreviewSurface;
        out->preview_surface = std::make_unique<PreviewSurfaceShader>();
        ExtractPreviewSurface(stage, child, out->preview_surface.get(), scene);
        out->preview_surface_nodegraph_json =
            BuildCoreMaterialXGraphJson(stage, child);
        if (out->preview_surface->opacity.is_texture() ||
            out->preview_surface->opacity.value.x < 1.0f - kAlphaEpsilon) {
          out->alpha_mode = RenderMaterial::AlphaMode::Blend;
        }
        if (out->preview_surface->opacity_threshold.value.x > kAlphaEpsilon) {
          out->alpha_mode = RenderMaterial::AlphaMode::Mask;
          out->alpha_cutoff = out->preview_surface->opacity_threshold.value.x;
        }
        found_shader = true;
      } else if (IsOpenPBRShaderId(shader_id)) {
        out->shader_type = RenderMaterial::ShaderType::OpenPBR;
        out->openpbr = std::make_unique<OpenPBRSurfaceShader>();
        ExtractOpenPBRSurface(stage, child, out->openpbr.get(), scene);
        out->openpbr->nodegraph_json =
            BuildCoreMaterialXGraphJson(stage, child);
        if (out->openpbr->opacity.is_texture() ||
            out->openpbr->opacity.value.x < 1.0f - kAlphaEpsilon ||
            out->openpbr->transmission_weight.is_texture() ||
            out->openpbr->transmission_weight.value.x > kAlphaEpsilon) {
          // Transmissive OpenPBR (glass) needs the blend path even at
          // opacity 1 (legacy marks these Translucent).
          out->alpha_mode = RenderMaterial::AlphaMode::Blend;
        }
        found_shader = true;
      } else if (IsSurfaceUnlitShaderId(shader_id)) {
        // surface_unlit is a first-class MaterialX surface shader. Reuse the
        // renderer's OpenPBR transport, but disable its reflective lobes and
        // retain the executable graph for emission/transmission/opacity.
        out->shader_type = RenderMaterial::ShaderType::OpenPBR;
        out->openpbr = std::make_unique<OpenPBRSurfaceShader>();
        SetParamFloat(&out->openpbr->base_weight, 0.0f);
        SetParamFloat(&out->openpbr->specular_weight, 0.0f);
        SetParamFloat(&out->openpbr->emission_luminance, 1.0f);
        ExtractShaderParam(stage, child, "emission",
                           &out->openpbr->emission_luminance, scene);
        ExtractShaderParam(stage, child, "emission_color",
                           &out->openpbr->emission_color, scene);
        ExtractShaderParam(stage, child, "transmission",
                           &out->openpbr->transmission_weight, scene);
        ExtractShaderParam(stage, child, "transmission_color",
                           &out->openpbr->transmission_color, scene);
        ExtractShaderParam(stage, child, "normal", &out->openpbr->normal,
                           scene);
        if (!ExtractShaderParam(stage, child, "opacity",
                                &out->openpbr->opacity, scene)) {
          ExtractShaderParam(stage, child, "geometry_opacity",
                             &out->openpbr->opacity, scene);
        }
        out->openpbr->nodegraph_json =
            BuildCoreMaterialXGraphJson(stage, child);
        if (out->openpbr->opacity.is_texture() ||
            out->openpbr->opacity.value.x < 1.0f - kAlphaEpsilon ||
            out->openpbr->transmission_weight.is_texture() ||
            out->openpbr->transmission_weight.value.x > kAlphaEpsilon) {
          out->alpha_mode = RenderMaterial::AlphaMode::Blend;
        }
        found_shader = true;
      } else if (IsStandardSurfaceShaderId(shader_id)) {
        // MaterialX standard_surface maps onto OpenPBR (legacy tydra's
        // ConvertMtlxStandardSurfaceToOpenPBRSurface table).
        out->shader_type = RenderMaterial::ShaderType::OpenPBR;
        out->openpbr = std::make_unique<OpenPBRSurfaceShader>();
        ExtractStandardSurfaceAsOpenPBR(stage, child, out->openpbr.get(), scene);
        out->openpbr->nodegraph_json =
            BuildCoreMaterialXGraphJson(stage, child);
        if (out->openpbr->opacity.is_texture() ||
            out->openpbr->opacity.value.x < 1.0f - kAlphaEpsilon ||
            out->openpbr->transmission_weight.is_texture() ||
            out->openpbr->transmission_weight.value.x > kAlphaEpsilon) {
          out->alpha_mode = RenderMaterial::AlphaMode::Blend;
        }
        found_shader = true;
      } else if (IsPxrDisneyShaderId(shader_id)) {
        // RenderMan layers that expose only `outputs:ri:surface` would other-
        // wise degrade to the default material. Map the Disney lobes that have
        // an OpenPBR preview counterpart; the conversion is documented as an
        // approximation, not a RenderMan-compatible evaluation.
        out->shader_type = RenderMaterial::ShaderType::OpenPBR;
        out->openpbr = std::make_unique<OpenPBRSurfaceShader>();
        ExtractPxrDisneyAsOpenPBR(stage, child, out->openpbr.get(), scene);
        // The RenderMan network (PxrPtexture/PxrColorCorrect/...) is not a
        // MaterialX graph, so it must not be handed to the MaterialX graph
        // compiler: its unknown node categories made every such material fall
        // back to flat color. The extracted OpenPBR parameters carry the
        // texture bindings through the ordinary texture-sample route.
        if (out->openpbr->opacity.is_texture() ||
            out->openpbr->opacity.value.x < 1.0f - kAlphaEpsilon) {
          out->alpha_mode = RenderMaterial::AlphaMode::Blend;
        }
        found_shader = true;
      } else {
        // Keep the authoritative unsupported shader (and then any unsupported
        // child shaders) as degraded-material sources. Engine shaders and
        // newer MaterialX nodes often retain familiar PBR input names even
        // when their full implementation cannot be evaluated.
        degraded_candidates.push_back(child);
        MaterialDiagnostic diagnostic;
        diagnostic.kind = shader_id.rfind("ND_", 0) == 0
                              ? MaterialDiagnosticKind::UnsupportedMaterialXNode
                              : MaterialDiagnosticKind::UnsupportedShader;
        diagnostic.material_path = out->prim_path;
        diagnostic.node_path = child.GetPath().str();
        diagnostic.shader_id = shader_id;
        diagnostic.message = "unsupported surface shader";
        out->diagnostics.push_back(std::move(diagnostic));
      }
    }
  }

  if (!found_shader) {
    // MaterialX surface shaders (e.g. ND_standard_surface_surfaceshader):
    // convert through the MaterialX -> PreviewSurface mapping.
    MtlxConverter mtlx;
    RenderMaterial mtlx_out;
    // We are the fallback path: we already failed to find a shader we know, so
    // the converter must not hand this same material back to us.
    if (mtlx.ConvertUsdMtlxMaterial(stage, prim, &mtlx_out,
                                    /*allow_converter_delegation=*/false)) {
      if (mtlx_out.preview_surface && !mtlx_out.default_fallback) {
        out->shader_type = RenderMaterial::ShaderType::PreviewSurface;
        out->preview_surface = std::move(mtlx_out.preview_surface);
        out->alpha_mode = mtlx_out.alpha_mode;
        out->alpha_cutoff = mtlx_out.alpha_cutoff;
        if (!out->mtlx_config.authored) {
          out->mtlx_config = std::move(mtlx_out.mtlx_config);
        }
        found_shader = true;
      } else if (!out->mtlx_config.authored && mtlx_out.mtlx_config.authored) {
        // Retain the MaterialX document metadata even when its surface node is
        // unsupported and the PBR inputs below have to be salvaged by name.
        out->mtlx_config = std::move(mtlx_out.mtlx_config);
      }
    }
  }

  if (!found_shader && !config_.material.prefer_mdl_preview) found_shader = convert_mdl();
  if (!found_shader && !mdl_info.source_asset.empty()) {
    degraded_candidates.insert(degraded_candidates.begin(), mdl_shader);
    out->diagnostics.push_back({MaterialDiagnosticKind::UnsupportedShader,
        out->prim_path, mdl_shader.GetPath().str(), mdl_info.definition,
        "MDL surface is outside the portable OmniPBR preview"});
  }

  if (!found_shader) {
    // No convertible surface shader. This happens for materials that only
    // reference an engine source asset and author no UsdPreviewSurface — e.g.
    // Unreal Engine USD exports whose surface is `outputs:unreal:surface` ->
    // an `info:implementationSource = "sourceAsset"` shader
    // (`info:unreal:sourceAsset = @...uasset@`), as in MetaHuman face/body
    // materials — or whose surface connection doesn't resolve after
    // composition. Emit a per-material degraded PreviewSurface rather than
    // dropping it. Recover conventional PBR input aliases from the unsupported
    // surface shader first, then from Material interface inputs. This preserves
    // the useful constants around an unsupported node instead of replacing the
    // entire material with shared gray.
    out->shader_type = RenderMaterial::ShaderType::PreviewSurface;
    out->preview_surface = std::make_unique<PreviewSurfaceShader>();
    out->default_fallback = true;

    PreviewSurfaceShader* degraded = out->preview_surface.get();
    // White is the neutral multiplier for a mesh-authored displayColor. If no
    // recognizable base color can be recovered, this lets displayColor remain
    // visible instead of being darkened by the PreviewSurface schema fallback.
    SetParamFloat3(&degraded->diffuse_color, 1.0f, 1.0f, 1.0f);

    size_t recovered_count = 0;
    auto recover = [&](ShaderParam* dst,
                       std::initializer_list<const char*> aliases) {
      // An unsupported terminal appears first in candidates; deduplicate child
      // traversal so texture/image nodes cannot accidentally override it.
      std::set<std::string> visited;
      auto recover_from = [&](const UsdPrim& source) {
        if (!source.IsValid() ||
            !visited.insert(source.GetPath().str()).second) {
          return false;
        }
        for (const char* alias : aliases) {
          ShaderParam value = *dst;
          if (ExtractShaderParam(stage, source, alias, &value, scene)) {
            *dst = value;
            ++recovered_count;
            return true;
          }
        }
        return false;
      };
      for (const UsdPrim& source : degraded_candidates) {
        if (recover_from(source)) return;
      }
      // Material interface inputs are common in MaterialX exports and remain
      // meaningful even when the connected surface implementation is unknown.
      recover_from(prim);
    };

    // Preserve every evaluatable authored input from the unsupported terminal
    // and the material interface, not only the conventional aliases above.
    // This keeps advanced lobes and future shader inputs available without
    // making the degraded PreviewSurface pretend to evaluate them.
    std::set<std::string> retained_names;
    auto retain_inputs = [&](const UsdPrim& source, const std::string& shader) {
      if (!source.IsValid()) return;
      for (const std::string& property : source.GetPropertyNames()) {
        constexpr const char* kPrefix = "inputs:";
        if (property.rfind(kPrefix, 0) != 0) continue;
        const std::string name = property.substr(7);
        if (name.empty() || !retained_names.insert(name).second) continue;
        ShaderParam value;
        if (!ExtractShaderParam(stage, source, name, &value, scene)) continue;
        RetainedMaterialParam param;
        param.shader = shader;
        param.name = name;
        param.value = value;
        out->retained_params.push_back(std::move(param));
      }
    };
    for (const UsdPrim& source : degraded_candidates) {
      std::string shader;
      GetToken(source, "info:id", &shader);
      retain_inputs(source, shader);
    }
    retain_inputs(prim, "MaterialInterface");

    recover(&degraded->diffuse_color,
            {"diffuseColor", "baseColor", "base_color", "color"});
    recover(&degraded->emissive_color,
            {"emissiveColor", "emissionColor", "emission_color"});
    recover(&degraded->specular_color,
            {"specularColor", "specular_color"});
    recover(&degraded->metallic,
            {"metallic", "metalness", "base_metalness"});
    recover(&degraded->roughness,
            {"roughness", "base_roughness", "specular_roughness"});
    recover(&degraded->clearcoat,
            {"clearcoat", "coat", "coat_weight"});
    recover(&degraded->clearcoat_roughness,
            {"clearcoatRoughness", "coat_roughness"});
    recover(&degraded->opacity,
            {"opacity", "geometry_opacity", "alpha"});
    recover(&degraded->opacity_threshold,
            {"opacityThreshold", "alphaCutoff", "alpha_cutoff"});
    recover(&degraded->ior, {"ior", "specular_ior", "specular_IOR"});
    recover(&degraded->normal, {"normal", "geometry_normal"});
    recover(&degraded->displacement, {"displacement"});
    recover(&degraded->occlusion, {"occlusion"});

    ShaderParam use_spec;
    recover(&use_spec, {"useSpecularWorkflow", "use_specular_workflow"});
    degraded->use_specular_workflow = use_spec.value.x >= 0.5f;

    if (degraded->opacity.is_texture() ||
        degraded->opacity.value.x < 1.0f - kAlphaEpsilon) {
      out->alpha_mode = RenderMaterial::AlphaMode::Blend;
    }
    if (degraded->opacity_threshold.value.x > kAlphaEpsilon) {
      out->alpha_mode = RenderMaterial::AlphaMode::Mask;
      out->alpha_cutoff = degraded->opacity_threshold.value.x;
    }
    AddWarning(
        "Material '" + out->prim_path +
        "' has no fully convertible surface shader; using a degraded material "
        "with " + std::to_string(recovered_count) +
        " recovered input(s).");
    MaterialDiagnostic diagnostic;
    diagnostic.kind = MaterialDiagnosticKind::DegradedMaterial;
    diagnostic.material_path = out->prim_path;
    diagnostic.node_path = degraded_candidates.empty()
                               ? std::string()
                               : degraded_candidates.front().GetPath().str();
    if (!degraded_candidates.empty()) {
      GetToken(degraded_candidates.front(), "info:id", &diagnostic.shader_id);
    }
    diagnostic.message = "using degraded material with " +
                         std::to_string(recovered_count) +
                         " recovered input(s)";
    out->diagnostics.push_back(std::move(diagnostic));
    found_shader = true;
  }

  // Translate the production RenderMan Ptex displacement pattern used by the
  // Island asset into the surface shader's displacement lane:
  //
  // PxrDisplace.dispScalar <- PxrDispTransform.dispScalar <- PxrPtexture
  // result = (texture - dispCenter) * dispAmount  (dispRemapMode == 2)
  //
  // Keep this compatibility adapter narrow and diagnosed. Unknown Pxr graphs
  // remain visible as unsupported displacement instead of being guessed.
  ShaderParam* const displacement_param =
      out->preview_surface ? &out->preview_surface->displacement
                           : (out->openpbr ? &out->openpbr->displacement
                                           : nullptr);
  if (found_shader && displacement_param && out->has_displacement && scene) {
    const UsdPrim displacement =
        stage.GetPrimAtPath(out->displacement_shader_path);
    std::string displacementId;
    GetToken(displacement, "info:id", &displacementId);
    if (displacement.IsValid() && displacementId == "PxrDisplace") {
      ::lightusd::AttributeEval eval(&stage);
      eval.SetTime(config_.time_code);
      const std::string scalarConnection =
          eval.GetConnectionPath(displacement, "inputs:dispScalar");
      const UsdPrim transform = stage.GetPrimAtPath(
          SourcePrimPathFromConnection(scalarConnection));
      std::string transformId;
      GetToken(transform, "info:id", &transformId);
      const std::optional<int32_t> remap =
          transform.IsValid()
              ? eval.EvalInt(transform, "inputs:dispRemapMode")
              : std::optional<int32_t>();
      if (transform.IsValid() && transformId == "PxrDispTransform" &&
          (!remap || *remap == 2)) {
        ShaderParam scalar;
        ShaderParam amountParam;
        ShaderParam centerParam;
        const bool haveScalar = ExtractShaderParam(
            stage, displacement, "dispScalar", &scalar, scene);
        const bool haveAmount = ExtractShaderParam(
            stage, displacement, "dispAmount", &amountParam, scene);
        const bool haveCenter = ExtractShaderParam(
            stage, transform, "dispCenter", &centerParam, scene);
        const float amount = haveAmount ? amountParam.value.x : 1.0f;
        const float center = haveCenter ? centerParam.value.x : 0.0f;
        if (haveScalar) {
          if (scalar.texture_id >= 0 &&
              static_cast<size_t>(scalar.texture_id) < scene->textures.size()) {
            RenderTexture& texture =
                scene->textures[static_cast<size_t>(scalar.texture_id)];
            texture.scale_value.x *= amount;
            texture.bias.x = texture.bias.x * amount - center * amount;
            texture.source_color_space = "raw";
            if (texture.image_id >= 0 &&
                static_cast<size_t>(texture.image_id) < scene->images.size()) {
              // The image may also be referenced by a non-displacement texture
              // (same path/colorspace dedup). Do not rewrite its colorspace in
              // place; detach a Raw-colored copy for the displacement lane.
              const TextureImage& image =
                  scene->images[static_cast<size_t>(texture.image_id)];
              if (image.color_space != ColorSpace::Raw) {
                const std::string resolved = image.resolved_path;
                int32_t raw_id =
                    FindCachedImageId(scene, resolved, ColorSpace::Raw);
                if (raw_id < 0) {
                  TextureImage copy = image;
                  copy.color_space = ColorSpace::Raw;
                  raw_id = static_cast<int32_t>(scene->images.size());
                  scene->images.push_back(std::move(copy));
                  RememberImageId(scene, resolved, ColorSpace::Raw, raw_id);
                }
                texture.image_id = raw_id;
              }
            }
          } else {
            scalar.value.x = (scalar.value.x - center) * amount;
          }
          *displacement_param = scalar;
        } else {
          AddWarning("Material '" + out->prim_path +
                              "' has an unreadable Pxr Ptex displacement graph");
        }
      } else {
        MaterialDiagnostic diagnostic;
        diagnostic.kind = MaterialDiagnosticKind::UnsupportedShader;
        diagnostic.material_path = out->prim_path;
        diagnostic.node_path = transform.IsValid()
                                   ? transform.GetPath().str()
                                   : out->displacement_shader_path;
        diagnostic.shader_id = transformId;
        diagnostic.message = "unsupported Pxr displacement transform/remap mode";
        out->diagnostics.push_back(std::move(diagnostic));
      }
    }
  }

  return found_shader;
}
}}  // namespace lightusd::tydra
