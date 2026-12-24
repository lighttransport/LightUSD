// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
//
// LightUSD Tydra - MaterialX Support Implementation

#include "core/native-io.hh"
#include "materialx.hh"
#include "render-converter.hh"
#include "render-converter-shader-param.hh"
#include "core/color-transform.hh"
#include "resolver/asset-resolver.hh"
#include "c/lightusd-mtlx.h"
#include "schema/usd-shade.hh"
#include <cmath>
#include <algorithm>
#include <cstring>
#include <fstream>
#include <memory>
#include <set>
#include <sstream>

namespace lightusd {
namespace tydra {

MtlxConverter::MtlxConverter() = default;
MtlxConverter::~MtlxConverter() = default;

namespace {

// Helper to set ShaderParam from float values
void SetShaderParam(ShaderParam& param, float v) {
  param.texture_id = -1;
  param.value = {v, 0, 0, 1};
}

void SetShaderParam(ShaderParam& param, float r, float g, float b) {
  param.texture_id = -1;
  param.value = {r, g, b, 1};
}

bool GetStringLikeProperty(const lightusd::UsdPrim& prim,
                           const std::string& name,
                           std::string* out) {
  if (!out) return false;

  const lightusd::Value* value = prim.GetPropertyValue(name);
  if (!value) return false;

  if (auto s = value->as_string()) {
    *out = *s;
    return true;
  }
  if (auto s = value->as_token()) {
    *out = *s;
    return true;
  }
  if (auto s = value->as_asset_path()) {
    *out = *s;
    return true;
  }

  return false;
}

bool HasPrefix(const std::string& s, const char* prefix) {
  const size_t n = std::strlen(prefix);
  return s.size() >= n && s.compare(0, n, prefix) == 0;
}

std::string GetMtlxSurfaceShaderPath(const lightusd::Stage& stage,
                                     const lightusd::UsdPrim& material) {
  std::string path = lightusd::GetSurfaceShader(stage, material);
  if (!path.empty()) return path;

  lightusd::AttributeEval eval(&stage);
  if (eval.HasConnection(material, "outputs:surface")) {
    path = eval.GetConnectionPath(material, "outputs:surface");
    if (!path.empty()) return path;
  }

  const std::vector<lightusd::Path>* targets =
      material.GetRelationship("outputs:mtlx:surface");
  if (targets && !targets->empty()) {
    return (*targets)[0].str();
  }

  if (eval.HasConnection(material, "outputs:mtlx:surface")) {
    path = eval.GetConnectionPath(material, "outputs:mtlx:surface");
    if (!path.empty()) return path;
  }

  return "";
}

std::string StripPropertyPath(const std::string& path) {
  size_t dot_pos = path.find(".outputs:");
  if (dot_pos == std::string::npos) {
    dot_pos = path.find(".inputs:");
  }
  if (dot_pos == std::string::npos) {
    dot_pos = path.rfind('.');
  }
  if (dot_pos == std::string::npos) return path;
  return path.substr(0, dot_pos);
}

struct MtlxEvalValue {
  bool valid = false;
  bool is_texture = false;
  float scalar = 0.0f;
  std::vector<float> vector;
  MtlxTextureData texture;
};

// ---- MaterialX document access (C API, c/lightusd-mtlx.h) ----

using MtlxElemPtr = const lu_mtlx_elem*;

struct MtlxDocDeleter {
  void operator()(lu_mtlx_document* d) const { lu_mtlx_document_destroy(d); }
};
using MtlxDocPtr = std::unique_ptr<lu_mtlx_document, MtlxDocDeleter>;

// Parse `content` (XIncludes resolved relative to `anchor_path` when given).
MtlxDocPtr ParseMtlxDocument(const std::string& content, const std::string& anchor_path,
                             std::string* error) {
  MtlxDocPtr doc(lu_mtlx_document_create());
  if (!doc) {
    *error = "out of memory";
    return nullptr;
  }
  const bool ok =
      anchor_path.empty()
          ? lu_mtlx_document_parse(doc.get(), content.data(), content.size())
          : lu_mtlx_document_parse_anchored(doc.get(), content.data(), content.size(),
                                            anchor_path.c_str());
  if (!ok) {
    *error = lu_mtlx_document_error(doc.get());
    return nullptr;
  }
  return doc;
}

std::string MtlxGet(MtlxElemPtr e, const char* key) {
  return e ? std::string(lu_mtlx_elem_get(e, key)) : std::string();
}

std::vector<MtlxElemPtr> MtlxChildren(MtlxElemPtr e, lu_mtlx_children which) {
  std::vector<MtlxElemPtr> out;
  if (!e) return out;
  const size_t n = lu_mtlx_elem_count(e, which);
  out.reserve(n);
  for (size_t i = 0; i < n; ++i) out.push_back(lu_mtlx_elem_at(e, which, i));
  return out;
}

std::vector<MtlxElemPtr> MtlxDocElements(const lu_mtlx_document* doc, lu_mtlx_class cls) {
  std::vector<MtlxElemPtr> out;
  const size_t n = lu_mtlx_document_count(doc, cls);
  out.reserve(n);
  for (size_t i = 0; i < n; ++i) out.push_back(lu_mtlx_document_at(doc, cls, i));
  return out;
}

MtlxElemPtr MtlxInput(MtlxElemPtr node, const char* name) {
  return node ? lu_mtlx_elem_find(node, LU_MTLX_CHILD_INPUTS, name) : nullptr;
}

// Typed value of an <input> (lu_mtlx_input_value) as C++ values.
struct MtlxInputValue {
  lu_mtlx_value_type type = LU_MTLX_VALUE_NONE;
  float f = 0.0f;
  int i = 0;  // integer or boolean
  std::vector<float> floats;
  std::string s;
};

MtlxInputValue GetMtlxInputValue(MtlxElemPtr input) {
  MtlxInputValue out;
  lu_mtlx_value v;
  if (!input || !lu_mtlx_input_value(input, &v)) return out;
  out.type = v.type;
  out.f = v.f;
  out.i = v.type == LU_MTLX_VALUE_BOOL ? v.b : v.i;
  if (v.type == LU_MTLX_VALUE_FLOATS) out.floats.assign(v.floats, v.floats + v.nfloats);
  if (v.type == LU_MTLX_VALUE_STRING) out.s = v.s;
  lu_mtlx_value_free(&v);
  return out;
}

// Record an input's value and node/graph connection into a node info.
void AddInputToNodeInfo(MtlxElemPtr input, bool graph_connections, MtlxNodeInfo* info) {
  const std::string input_name = MtlxGet(input, "name");
  const MtlxInputValue value = GetMtlxInputValue(input);
  if (value.type == LU_MTLX_VALUE_FLOAT) {
    info->input_floats[input_name] = value.f;
  } else if (value.type == LU_MTLX_VALUE_FLOATS) {
    info->input_vectors[input_name] = value.floats;
  } else if (value.type == LU_MTLX_VALUE_STRING) {
    info->input_strings[input_name] = value.s;
  }
  const std::string nodename = MtlxGet(input, "nodename");
  const std::string nodegraph = MtlxGet(input, "nodegraph");
  const std::string output = MtlxGet(input, "output");
  if (!nodename.empty()) {
    info->input_connections[input_name] = output.empty() ? nodename : nodename + "." + output;
  } else if (graph_connections && !nodegraph.empty()) {
    info->input_connections[input_name] = output.empty() ? nodegraph : nodegraph + "." + output;
  }
}

MtlxNodeInfo BuildNodeInfo(MtlxElemPtr node) {
  MtlxNodeInfo info;
  if (!node) return info;

  info.name = MtlxGet(node, "name");
  info.category = lu_mtlx_elem_category(node);
  info.type = MtlxGet(node, "type");
  info.colorspace = MtlxGet(node, "colorspace");

  for (MtlxElemPtr input : MtlxChildren(node, LU_MTLX_CHILD_INPUTS))
    AddInputToNodeInfo(input, true, &info);

  return info;
}

bool TextureDataFromNodeInfo(const MtlxNodeInfo& info, MtlxTextureData* out) {
  if (!out) return false;

  auto it = info.input_strings.find("file");
  if (it != info.input_strings.end()) out->file = it->second;

  it = info.input_strings.find("uaddressmode");
  if (it != info.input_strings.end()) out->uaddressmode = it->second;

  it = info.input_strings.find("vaddressmode");
  if (it != info.input_strings.end()) out->vaddressmode = it->second;

  it = info.input_strings.find("filtertype");
  if (it != info.input_strings.end()) out->filtertype = it->second;

  if (!info.colorspace.empty()) out->colorspace = info.colorspace;

  if (info.category == "tiledimage") {
    // stdlib nodegraph: (texcoord * uvtiling - uvoffset) / realworldimagesize
    // * realworldtilesize.
    auto pair_input = [&info](const char* name, size_t i, float fallback) {
      const auto found = info.input_vectors.find(name);
      return found != info.input_vectors.end() && i < found->second.size()
                 ? found->second[i] : fallback;
    };
    for (size_t i = 0; i < 2; ++i) {
      const float image_size = pair_input("realworldimagesize", i, 1.0f);
      const float unit = std::abs(image_size) > 1.0e-8f
          ? pair_input("realworldtilesize", i, 1.0f) / image_size : 0.0f;
      out->uv_scale[i] = pair_input("uvtiling", i, 1.0f) * unit;
      out->uv_offset[i] = 0.0f - pair_input("uvoffset", i, 0.0f) * unit;
    }
  }

  auto vit = info.input_vectors.find("default");
  if (vit == info.input_vectors.end()) vit = info.input_vectors.find("defaultvalue");
  if (vit != info.input_vectors.end()) {
    const size_t n = std::min<size_t>(vit->second.size(), 4);
    for (size_t i = 0; i < n; ++i) out->default_value[i] = vit->second[i];
  } else {
    auto fit = info.input_floats.find("default");
    if (fit == info.input_floats.end()) fit = info.input_floats.find("defaultvalue");
    if (fit != info.input_floats.end()) {
      out->default_value[0] = fit->second;
      out->default_value[1] = fit->second;
      out->default_value[2] = fit->second;
      out->default_value[3] = 1.0f;
    }
  }

  return !out->file.empty();
}

MtlxEvalValue ValueFromInput(MtlxElemPtr input) {
  MtlxEvalValue out;
  if (!input) return out;

  const MtlxInputValue value = GetMtlxInputValue(input);
  if (value.type == LU_MTLX_VALUE_FLOAT) {
    out.valid = true;
    out.scalar = value.f;
    out.vector = {value.f, value.f, value.f};
  } else if (value.type == LU_MTLX_VALUE_FLOATS) {
    out.valid = true;
    out.vector = value.floats;
    out.scalar = value.floats.empty() ? 0.0f : value.floats[0];
  } else if (value.type == LU_MTLX_VALUE_INT || value.type == LU_MTLX_VALUE_BOOL) {
    out.valid = true;
    out.scalar = static_cast<float>(value.i);
    out.vector = {out.scalar, out.scalar, out.scalar};
  }
  return out;
}

float ComponentOr(const MtlxEvalValue& v, size_t idx, float fallback) {
  if (!v.valid) return fallback;
  if (idx < v.vector.size()) return v.vector[idx];
  return v.scalar;
}

MtlxEvalValue BinaryOp(const MtlxEvalValue& a,
                       const MtlxEvalValue& b,
                       const std::string& op) {
  MtlxEvalValue out;
  if (!a.valid || !b.valid || a.is_texture || b.is_texture) return out;

  out.valid = true;
  const size_t n = std::max<size_t>(3, std::max(a.vector.size(), b.vector.size()));
  out.vector.resize(n, 0.0f);
  for (size_t i = 0; i < n; ++i) {
    const float av = ComponentOr(a, i, 0.0f);
    const float bv = ComponentOr(b, i, 0.0f);
    if (op == "add") out.vector[i] = av + bv;
    else if (op == "subtract") out.vector[i] = av - bv;
    else if (op == "divide") out.vector[i] = (std::abs(bv) > 1.0e-8f) ? av / bv : 0.0f;
    else out.vector[i] = av * bv;
  }
  out.scalar = out.vector.empty() ? 0.0f : out.vector[0];
  return out;
}

MtlxElemPtr ResolveNodeGraphOutput(const lu_mtlx_document* doc,
                                   const std::string& nodegraph_name,
                                   const std::string& output_name,
                                   std::string* source_output) {
  MtlxElemPtr graph = lu_mtlx_document_find(doc, LU_MTLX_NODEGRAPHS, nodegraph_name.c_str());
  if (!graph) return nullptr;

  for (MtlxElemPtr output : MtlxChildren(graph, LU_MTLX_CHILD_OUTPUTS)) {
    if (!output_name.empty() && MtlxGet(output, "name") != output_name) continue;
    if (source_output) *source_output = MtlxGet(output, "output");
    return lu_mtlx_elem_find(graph, LU_MTLX_CHILD_GRAPH_NODES,
                             MtlxGet(output, "nodename").c_str());
  }

  return nullptr;
}

bool SplitMtlxConnection(const std::string& conn,
                         std::string* node_or_graph,
                         std::string* output) {
  if (!node_or_graph || !output) return false;
  size_t dot = conn.find('.');
  if (dot == std::string::npos) {
    *node_or_graph = conn;
    output->clear();
  } else {
    *node_or_graph = conn.substr(0, dot);
    *output = conn.substr(dot + 1);
  }
  return !node_or_graph->empty();
}

MtlxEvalValue EvalMtlxNode(const lu_mtlx_document* doc,
                           MtlxElemPtr node,
                           const std::string& output_name,
                           std::set<std::string>* visiting,
                           int depth);

MtlxEvalValue EvalMtlxConnection(const lu_mtlx_document* doc,
                                 const std::string& conn,
                                 std::set<std::string>* visiting,
                                 int depth) {
  MtlxEvalValue out;
  if (depth > 16) return out;

  std::string node_name;
  std::string output_name;
  if (!SplitMtlxConnection(conn, &node_name, &output_name)) return out;

  MtlxElemPtr node = lu_mtlx_document_find(doc, LU_MTLX_NODES, node_name.c_str());
  if (!node) {
    std::string source_output;
    node = ResolveNodeGraphOutput(doc, node_name, output_name, &source_output);
    if (!source_output.empty()) output_name = source_output;
  }
  return EvalMtlxNode(doc, node, output_name, visiting, depth + 1);
}

MtlxEvalValue EvalInputOrConnection(const lu_mtlx_document* doc,
                                    MtlxElemPtr input,
                                    std::set<std::string>* visiting,
                                    int depth) {
  if (!input) return MtlxEvalValue{};
  const std::string nodename = MtlxGet(input, "nodename");
  const std::string nodegraph = MtlxGet(input, "nodegraph");
  const std::string output = MtlxGet(input, "output");
  if (!nodename.empty()) {
    return EvalMtlxConnection(doc, output.empty() ? nodename : nodename + "." + output,
                              visiting, depth + 1);
  }
  if (!nodegraph.empty()) {
    return EvalMtlxConnection(doc, output.empty() ? nodegraph : nodegraph + "." + output,
                              visiting, depth + 1);
  }
  return ValueFromInput(input);
}

MtlxEvalValue EvalMtlxNode(const lu_mtlx_document* doc,
                           MtlxElemPtr node,
                           const std::string& output_name,
                           std::set<std::string>* visiting,
                           int depth) {
  MtlxEvalValue out;
  if (!node || !visiting || depth > 16) return out;

  const std::string key = MtlxGet(node, "name") + "." + output_name;
  if (visiting->count(key)) return out;
  visiting->insert(key);

  const std::string category = lu_mtlx_elem_category(node);
  if (category == "image" || category == "tiledimage") {
    MtlxNodeInfo info = BuildNodeInfo(node);
    // The nearest colorspace attribute applies: on the file input, on the
    // node, then on the document. Only color3/color4 values are managed.
    const std::string file_space = MtlxGet(MtlxInput(node, "file"), "colorspace");
    if (!file_space.empty()) info.colorspace = file_space;
    if (info.colorspace.empty()) {
      const char* document_space = lu_mtlx_document_colorspace(doc);
      if (document_space) info.colorspace = document_space;
    }
    if (info.type != "color3" && info.type != "color4") info.colorspace = "raw";
    out.is_texture = true;
    out.valid = TextureDataFromNodeInfo(info, &out.texture);
  } else if (category == "constant") {
    out = EvalInputOrConnection(doc, MtlxInput(node, "value"), visiting, depth + 1);
  } else if (category == "add" || category == "subtract" ||
             category == "multiply" || category == "divide") {
    MtlxEvalValue a = EvalInputOrConnection(doc, MtlxInput(node, "in1"), visiting, depth + 1);
    MtlxEvalValue b = EvalInputOrConnection(doc, MtlxInput(node, "in2"), visiting, depth + 1);
    out = BinaryOp(a, b, category);
  } else if (category == "mix") {
    MtlxEvalValue a = EvalInputOrConnection(doc, MtlxInput(node, "fg"), visiting, depth + 1);
    MtlxEvalValue b = EvalInputOrConnection(doc, MtlxInput(node, "bg"), visiting, depth + 1);
    MtlxEvalValue mix = EvalInputOrConnection(doc, MtlxInput(node, "mix"), visiting, depth + 1);
    if (a.valid && b.valid && mix.valid && !a.is_texture && !b.is_texture) {
      out.valid = true;
      out.vector.resize(3, 0.0f);
      const float t = ComponentOr(mix, 0, 0.5f);
      for (size_t i = 0; i < 3; ++i) {
        out.vector[i] = ComponentOr(b, i, 0.0f) * (1.0f - t) +
                        ComponentOr(a, i, 0.0f) * t;
      }
      out.scalar = out.vector[0];
    }
  } else {
    MtlxElemPtr value = MtlxInput(node, "value");
    if (!value) value = MtlxInput(node, "out");
    if (!value) value = MtlxInput(node, "in");
    out = EvalInputOrConnection(doc, value, visiting, depth + 1);
  }

  visiting->erase(key);
  return out;
}

bool ApplyEvalToNodeInfoInput(const std::string& input_name,
                              const MtlxEvalValue& value,
                              MtlxNodeInfo* node_info,
                              std::map<std::string, MtlxTextureData>* textures) {
  if (!node_info || !value.valid) return false;
  if (value.is_texture) {
    node_info->input_connections[input_name] = value.texture.file;
    if (textures) (*textures)[input_name] = value.texture;
    return true;
  }

  // A constant fills both lanes; the reader picks the one its input type uses.
  node_info->input_floats[input_name] = value.scalar;
  if (!value.vector.empty()) node_info->input_vectors[input_name] = value.vector;
  return true;
}

// ---- Texture binding ----

ShaderParam* PreviewSurfaceInput(PreviewSurfaceShader* s, const std::string& name) {
  if (name == "diffuseColor") return &s->diffuse_color;
  if (name == "emissiveColor") return &s->emissive_color;
  if (name == "specularColor") return &s->specular_color;
  if (name == "metallic") return &s->metallic;
  if (name == "roughness") return &s->roughness;
  if (name == "clearcoat") return &s->clearcoat;
  if (name == "clearcoatRoughness") return &s->clearcoat_roughness;
  if (name == "opacity") return &s->opacity;
  if (name == "opacityThreshold") return &s->opacity_threshold;
  if (name == "ior") return &s->ior;
  if (name == "normal") return &s->normal;
  if (name == "displacement") return &s->displacement;
  if (name == "occlusion") return &s->occlusion;
  return nullptr;
}

// UsdPreviewSurface input driven by a standard_surface input, following
// ConvertStandardSurface. Null: the preview model has no such input.
const char* PreviewInputOfStandardSurface(const std::string& name) {
  if (name == "base_color") return "diffuseColor";
  if (name == "metalness") return "metallic";
  if (name == "specular_roughness") return "roughness";
  if (name == "specular_IOR") return "ior";
  if (name == "coat") return "clearcoat";
  if (name == "coat_roughness") return "clearcoatRoughness";
  if (name == "emission_color") return "emissiveColor";
  if (name == "opacity") return "opacity";
  if (name == "normal") return "normal";
  return nullptr;
}

// A normal map stores [0,1]; UsdPreviewSurface's normal is in [-1,1].
void SetNormalMapRange(MtlxTextureData* texture) {
  for (int i = 0; i < 3; ++i) {
    texture->scale[i] = 2.0f;
    texture->bias[i] = -1.0f;
  }
}

std::string ResolveMtlxTextureFile(const std::string& file, const std::string& anchor_path) {
  const size_t slash = anchor_path.find_last_of("/\\");
  if (slash == std::string::npos || lightusd::AssetResolver::IsAbsolutePath(file) ||
      file.find("://") != std::string::npos) {
    return file;
  }
  return lightusd::AssetResolver::NormalizePath(
      lightusd::AssetResolver::JoinPath(anchor_path.substr(0, slash + 1), file));
}

RenderTexture BuildMtlxRenderTexture(const std::string& input, const MtlxTextureData& data,
                                     const std::string& working_color_space) {
  RenderTexture texture;
  texture.name = input;
  texture.asset_path = data.file;
  texture.wrap_s = shader_param_detail::ParseWrapMode(data.uaddressmode);
  texture.wrap_t = shader_param_detail::ParseWrapMode(data.vaddressmode);
  texture.scale = Float2(data.uv_scale[0], data.uv_scale[1]);
  texture.offset = Float2(data.uv_offset[0], data.uv_offset[1]);
  texture.tx_scale = texture.scale;
  texture.tx_translation = texture.offset;
  texture.has_transform2d = data.uv_scale[0] != 1.0f || data.uv_scale[1] != 1.0f ||
                            data.uv_offset[0] != 0.0f || data.uv_offset[1] != 0.0f;
  texture.scale_value = Float4(data.scale[0], data.scale[1], data.scale[2], data.scale[3]);
  texture.bias = Float4(data.bias[0], data.bias[1], data.bias[2], data.bias[3]);
  const bool three_channels = input == "diffuseColor" || input == "emissiveColor" ||
                              input == "specularColor" || input == "normal";
  texture.output_channel = three_channels ? RenderTexture::Channel::RGB
                                          : RenderTexture::Channel::R;
  texture.source_color_space = data.colorspace;
  texture.target_color_space = working_color_space;
  lightusd::color::ColorSpaceDesc source, display;
  lightusd::color::ColorTransform transform;
  if (lightusd::color::GetBuiltinColorSpace(data.colorspace, &source) &&
      lightusd::color::GetBuiltinColorSpace("lin_rec709_scene", &display) &&
      lightusd::color::BuildColorTransform(source, display, &transform)) {
    texture.color_transform_valid = true;
    texture.color_transform_bypass = transform.bypass;
    texture.source_color_is_data =
        transform.source.kind == lightusd::color::ColorSpaceKind::Data;
    texture.source_gamma = transform.source.gamma;
    texture.source_linear_bias = transform.source.linear_bias;
    std::copy(transform.matrix, transform.matrix + 9, texture.source_to_display_linear);
  }
  return texture;
}

}  // namespace

bool MtlxConverter::ConvertToRenderMaterial(const std::string& mtlx_content,
                                             const std::string& material_name,
                                             RenderMaterial* out,
                                             const std::string& anchor_path,
                                             std::map<std::string, MtlxTextureData>* out_textures) {
  warning_.clear();
  if (out_textures) out_textures->clear();
  if (!out) {
    error_ = "Output material is null";
    return false;
  }
  const auto warn = [this](const std::string& message) {
    if (!warning_.empty()) warning_ += "\n";
    warning_ += message;
  };
  std::map<std::string, MtlxTextureData> textures;  // by UsdPreviewSurface input

  // Parse MaterialX document
  std::string parse_error;
  const MtlxDocPtr doc_owner = ParseMtlxDocument(mtlx_content, anchor_path, &parse_error);
  if (!doc_owner) {
    error_ = "Failed to parse MaterialX: " + parse_error;
    return false;
  }
  const lu_mtlx_document* doc = doc_owner.get();

  // Find the target material
  MtlxElemPtr mat = nullptr;
  if (material_name.empty()) {
    // Use first material
    if (!lu_mtlx_document_count(doc, LU_MTLX_MATERIALS)) {
      error_ = "No materials found in MaterialX document";
      return false;
    }
    mat = lu_mtlx_document_at(doc, LU_MTLX_MATERIALS, 0);
  } else {
    mat = lu_mtlx_document_find(doc, LU_MTLX_MATERIALS, material_name.c_str());
    if (!mat) {
      error_ = "Material not found: " + material_name;
      return false;
    }
  }

  out->name = MtlxGet(mat, "name");
  lu_mtlx_material_refs refs;
  lu_mtlx_material_refs_get(mat, &refs);

  // Find surface shader node
  std::string surface_shader = refs.surface;
  const std::string surface_graph = refs.surface_graph;
  if (surface_shader.empty() && !surface_graph.empty()) {
    MtlxElemPtr graph = lu_mtlx_document_find(doc, LU_MTLX_NODEGRAPHS, surface_graph.c_str());
    if (graph) {
      const std::string surface_output = refs.surface_output;
      const std::string outputName = surface_output.empty() ? "out" : surface_output;
      for (MtlxElemPtr output : MtlxChildren(graph, LU_MTLX_CHILD_OUTPUTS)) {
        if (MtlxGet(output, "name") == outputName) {
          surface_shader = MtlxGet(output, "nodename");
          break;
        }
      }
    }
  }
  if (surface_shader.empty()) {
    error_ = "Material has no surface shader";
    return false;
  }

  // Look up the shader node (top-level nodes, then nodegraph nodes)
  MtlxElemPtr shader_node = lu_mtlx_document_find(doc, LU_MTLX_NODES, surface_shader.c_str());

  if (!shader_node) {
    error_ = "Surface shader node not found: " + surface_shader;
    return false;
  }

  // Get shader category
  std::string category = lu_mtlx_elem_category(shader_node);

  // Convert based on shader category
  if (category == "standard_surface") {
    StandardSurfaceData ss_data;
    MtlxNodeInfo node_info = BuildNodeInfo(shader_node);
    std::map<std::string, MtlxTextureData> ss_textures;

    for (MtlxElemPtr input : MtlxChildren(shader_node, LU_MTLX_CHILD_INPUTS)) {
      if (!MtlxGet(input, "nodename").empty() || !MtlxGet(input, "nodegraph").empty()) {
        std::set<std::string> visiting;
        MtlxEvalValue value = EvalInputOrConnection(doc, input, &visiting, 0);
        if (!ApplyEvalToNodeInfoInput(MtlxGet(input, "name"), value, &node_info, &ss_textures))
          warn("MaterialX input not evaluated, using its default: " + MtlxGet(input, "name"));
      }
    }

    if (!ParseStandardSurface(node_info, &ss_data)) {
      return false;
    }

    // Convert to preview surface
    MtlxPreviewSurfaceData ps_data;
    if (!ConvertStandardSurface(ss_data, &ps_data)) {
      return false;
    }

    for (const auto& item : ss_textures) {
      const char* preview_input = PreviewInputOfStandardSurface(item.first);
      if (!preview_input) {
        warn("MaterialX texture has no UsdPreviewSurface counterpart: " + item.first);
        continue;
      }
      MtlxTextureData texture = item.second;
      // Weights that ConvertStandardSurface folds into the constant color.
      const float weight = item.first == "base_color" ? ss_data.base
          : (item.first == "emission_color" ? ss_data.emission : 1.0f);
      if (item.first == "emission_color" && !(weight > 0.0f)) continue;
      for (int i = 0; i < 3; ++i) texture.scale[i] = weight;
      if (item.first == "normal") SetNormalMapRange(&texture);
      textures[preview_input] = std::move(texture);
    }

    // Populate render material
    PopulateRenderMaterial(ps_data, textures, out);

  } else if (category == "UsdPreviewSurface") {
    // Already UsdPreviewSurface - direct conversion
    MtlxPreviewSurfaceData ps_data;
    // UsdPreviewSurface specularColor falls back to black.
    std::fill(ps_data.specular_color, ps_data.specular_color + 3, 0.0f);

    for (MtlxElemPtr input : MtlxChildren(shader_node, LU_MTLX_CHILD_INPUTS)) {
      std::string input_name = MtlxGet(input, "name");
      const std::string input_nodename = MtlxGet(input, "nodename");
      MtlxEvalValue eval_value;
      if (!input_nodename.empty() || !MtlxGet(input, "nodegraph").empty()) {
        std::set<std::string> visiting;
        eval_value = EvalInputOrConnection(doc, input, &visiting, 0);
        if (!eval_value.valid) {
          warn("MaterialX input not evaluated, using its default: " + input_name);
        } else if (eval_value.is_texture) {
          MtlxTextureData& texture = textures[input_name];
          texture = eval_value.texture;
          if (input_name == "normal") SetNormalMapRange(&texture);
        }
      } else {
        eval_value = ValueFromInput(input);
      }
      const bool constant = eval_value.valid && !eval_value.is_texture;
      auto read3 = [&](float* dst) {
        if (!constant) return;
        for (size_t i = 0; i < 3; ++i) dst[i] = ComponentOr(eval_value, i, dst[i]);
      };
      auto read1 = [&](float* dst) {
        if (constant) *dst = eval_value.scalar;
      };

      if (input_name == "diffuseColor") read3(ps_data.diffuse_color);
      else if (input_name == "emissiveColor") read3(ps_data.emissive_color);
      else if (input_name == "specularColor") read3(ps_data.specular_color);
      else if (input_name == "normal") read3(ps_data.normal);
      else if (input_name == "metallic") read1(&ps_data.metallic);
      else if (input_name == "roughness") read1(&ps_data.roughness);
      else if (input_name == "clearcoat") read1(&ps_data.clearcoat);
      else if (input_name == "clearcoatRoughness") read1(&ps_data.clearcoat_roughness);
      else if (input_name == "opacity") read1(&ps_data.opacity);
      else if (input_name == "opacityThreshold") read1(&ps_data.opacity_threshold);
      else if (input_name == "ior") read1(&ps_data.ior);
      else if (input_name == "displacement") read1(&ps_data.displacement);
      else if (input_name == "occlusion") read1(&ps_data.occlusion);
      else if (input_name == "useSpecularWorkflow" && constant)
        ps_data.use_specular_workflow = eval_value.scalar != 0.0f;

      // Texture connections
      if (!input_nodename.empty()) {
        if (input_name == "diffuseColor") {
          ps_data.diffuse_texture = input_nodename;
        } else if (input_name == "normal") {
          ps_data.normal_texture = input_nodename;
        } else if (input_name == "metallic") {
          ps_data.metallic_texture = input_nodename;
        } else if (input_name == "roughness") {
          ps_data.roughness_texture = input_nodename;
        }
      }
    }

    PopulateRenderMaterial(ps_data, textures, out);

  } else {
    warn("Unknown shader category: " + category + ", using defaults");
    // Set basic defaults using PreviewSurface
    out->shader_type = RenderMaterial::ShaderType::PreviewSurface;
    out->preview_surface = std::make_unique<PreviewSurfaceShader>();
    SetShaderParam(out->preview_surface->diffuse_color, 0.5f, 0.5f, 0.5f);
  }

  if (out_textures) {
    *out_textures = std::move(textures);
  } else if (!textures.empty()) {
    std::string names;
    for (const auto& item : textures) names += (names.empty() ? "" : ", ") + item.first;
    warn("Material '" + out->name + "' reads textures that are not bound: " + names);
  }
  return true;
}

bool MtlxConverter::ApplyLookToRenderScene(const std::string& mtlx_content,
                                            const std::string& look_name,
                                            RenderScene* scene,
                                            const std::string& anchor_path) {
  error_.clear();
  warning_.clear();
  if (!scene) {
    error_ = "Output scene is null";
    return false;
  }
  std::string parse_error;
  const MtlxDocPtr doc_owner = ParseMtlxDocument(mtlx_content, anchor_path, &parse_error);
  if (!doc_owner) {
    error_ = "Failed to parse MaterialX: " + parse_error;
    return false;
  }
  const lu_mtlx_document* doc = doc_owner.get();
  // Material assignments of the look for a geometry path (first = strongest).
  const auto assignments = [&](const std::string& path, std::vector<MtlxElemPtr>* materials) {
    lu_mtlx_assignment* found = nullptr;
    size_t count = 0;
    char* resolve_error = nullptr;
    const int ok = lu_mtlx_document_assignments(doc, look_name.c_str(), path.c_str(), &found,
                                                &count, &resolve_error);
    if (!ok) error_ = resolve_error ? resolve_error : "";
    std::free(resolve_error);
    for (size_t i = 0; ok && i < count; ++i) materials->push_back(found[i].material);
    std::free(found);
    return ok != 0;
  };
  if (!lu_mtlx_document_find(doc, LU_MTLX_LOOKS, look_name.c_str())) {
    error_ = "MaterialX look not found: " + look_name;
    return false;
  }

  std::vector<RenderMaterial> new_materials;
  // Appended to the scene only once the whole look has converted. Ids stored
  // in the new materials already include the current scene sizes.
  std::vector<RenderTexture> new_textures;
  std::vector<TextureImage> new_images;
  std::string warnings;
  const auto bind_textures = [&](const std::map<std::string, MtlxTextureData>& textures,
                                 RenderMaterial* material) {
    if (!material->preview_surface) return;
    for (const auto& item : textures) {
      ShaderParam* param = PreviewSurfaceInput(material->preview_surface.get(), item.first);
      if (!param) continue;
      const std::string resolved = ResolveMtlxTextureFile(item.second.file, anchor_path);
      ColorSpace color_space = ParseMtlxColorSpace(item.second.colorspace);
      if (color_space == ColorSpace::Unknown) color_space = ColorSpace::sRGB;
      size_t image_id = 0;
      const size_t image_count = scene->images.size() + new_images.size();
      for (; image_id < image_count; ++image_id) {
        const TextureImage& image = image_id < scene->images.size()
            ? scene->images[image_id] : new_images[image_id - scene->images.size()];
        if (image.resolved_path == resolved && image.color_space == color_space) break;
      }
      if (image_id == image_count) {
        TextureImage image;
        image.name = item.second.file;
        image.resolved_path = resolved;
        image.asset_identifier = item.second.file;
        image.color_space = color_space;
        new_images.push_back(std::move(image));
      }
      RenderTexture texture =
          BuildMtlxRenderTexture(item.first, item.second, scene->working_color_space);
      texture.image_id = static_cast<int32_t>(image_id);
      param->texture_id = static_cast<int32_t>(scene->textures.size() + new_textures.size());
      new_textures.push_back(std::move(texture));
    }
  };
  std::map<std::string, size_t> material_indices;
  std::vector<std::pair<int32_t*, size_t>> bindings;
  std::vector<std::pair<size_t, size_t>> mesh_bindings;
  std::map<std::string, std::shared_ptr<const RenderMaterialXVolumeBinding>> volume_materials;
  std::vector<std::pair<RenderVolume*, std::shared_ptr<const RenderMaterialXVolumeBinding>>>
      volume_bindings;
  std::shared_ptr<const std::string> resolved_volume_xml;
  const auto collect = [&](const std::string& path, int32_t* material_id,
                           size_t* selected) {
    std::vector<MtlxElemPtr> matches;
    if (!assignments(path, &matches)) return false;
    if (matches.empty()) return true;
    const std::string name = MtlxGet(matches.front(), "name");
    auto found = material_indices.find(name);
    if (found == material_indices.end()) {
      RenderMaterial material;
      std::map<std::string, MtlxTextureData> textures;
      if (!ConvertToRenderMaterial(mtlx_content, name, &material, anchor_path, &textures))
        return false;
      if (!warning_.empty()) warnings += (warnings.empty() ? "" : "\n") + warning_;
      bind_textures(textures, &material);
      const size_t index = new_materials.size();
      new_materials.push_back(std::move(material));
      found = material_indices.emplace(name, index).first;
    }
    bindings.emplace_back(material_id, found->second);
    if (selected) *selected = found->second;
    return true;
  };
  for (size_t i = 0; i < scene->meshes.size(); ++i) {
    RenderMesh& mesh = scene->meshes[i];
    size_t selected = static_cast<size_t>(-1);
    if (!collect(mesh.prim_path, &mesh.material_id, &selected)) return false;
    if (selected != static_cast<size_t>(-1)) mesh_bindings.emplace_back(i, selected);
    for (auto& subset : mesh.material_subsets) {
      const std::string path = subset.name.empty() ? mesh.prim_path :
          mesh.prim_path + "/" + subset.name;
      if (!collect(path, &subset.material_id, nullptr)) return false;
    }
  }
  for (RenderPoints& points : scene->points)
    if (!collect(points.prim_path, &points.material_id, nullptr)) return false;
  for (RenderCurves& curves : scene->curves)
    if (!collect(curves.prim_path, &curves.material_id, nullptr)) return false;
  for (RenderVolume& volume : scene->volumes) {
    std::vector<MtlxElemPtr> matches;
    if (!assignments(volume.prim_path, &matches)) return false;
    if (matches.empty()) continue;
    MtlxElemPtr material = matches.front();
    const std::string name = MtlxGet(material, "name");
    auto found = volume_materials.find(name);
    if (found == volume_materials.end()) {
      lu_mtlx_material_refs volume_refs;
      lu_mtlx_material_refs_get(material, &volume_refs);
      if (!volume_refs.volume[0] && !volume_refs.volume_graph[0]) {
        error_ = "MaterialX volume assignment has no volume shader: " + volume.prim_path;
        return false;
      }
      if (!resolved_volume_xml)
      {
        char* xml = lu_mtlx_document_resolved_xml(doc);
        resolved_volume_xml = std::make_shared<const std::string>(xml ? xml : "");
        std::free(xml);
      }
      if (!CreateVolumeEvaluator(*resolved_volume_xml, name, anchor_path)) {
        error_ = "Invalid MaterialX volume assignment for " + volume.prim_path + ": " + error_;
        return false;
      }
      auto binding = std::make_shared<RenderMaterialXVolumeBinding>();
      binding->resolved_xml = resolved_volume_xml;
      binding->material_name = name;
      binding->anchor_path = anchor_path;
      found = volume_materials.emplace(name, std::move(binding)).first;
    }
    volume_bindings.emplace_back(&volume, found->second);
  }
  const size_t base = scene->materials.size();
  if (base + new_materials.size() > static_cast<size_t>(INT32_MAX) ||
      scene->textures.size() + new_textures.size() > static_cast<size_t>(INT32_MAX) ||
      scene->images.size() + new_images.size() > static_cast<size_t>(INT32_MAX)) {
    error_ = "Too many render materials";
    return false;
  }
  for (RenderMaterial& material : new_materials)
    scene->materials.push_back(std::move(material));
  for (RenderTexture& texture : new_textures)
    scene->textures.push_back(std::move(texture));
  for (TextureImage& image : new_images)
    scene->images.push_back(std::move(image));
  warning_ = std::move(warnings);
  for (const auto& binding : bindings)
    *binding.first = static_cast<int32_t>(base + binding.second);
  for (const auto& binding : volume_bindings) {
    RenderVolume& volume = *binding.first;
    volume.materialx_binding = binding.second;
    volume.material_path.clear();
    volume.material_id = -1;
    const std::string warning =
        "MaterialX volume graph requires renderer evaluation; legacy constants are unchanged";
    if (std::find(volume.warnings.begin(), volume.warnings.end(), warning) == volume.warnings.end())
      volume.warnings.push_back(warning);
  }
  for (auto& draw : scene->point_instance_draws) {
    if (draw.mesh_id < 0) continue;
    for (const auto& binding : mesh_bindings) {
      if (static_cast<size_t>(draw.mesh_id) == binding.first) {
        draw.material_id = static_cast<int32_t>(base + binding.second);
        break;
      }
    }
  }
  return true;
}

bool MtlxConverter::ConvertFileToRenderMaterial(const std::string& filename,
                                                 const std::string& material_name,
                                                 RenderMaterial* out) {
  if (!::lightusd::NativeIOAvailable(&error_)) return false;

  std::ifstream ifs(filename.c_str(), std::ios::in | std::ios::binary);
  if (!ifs) {
    error_ = "Failed to open MaterialX file: " + filename;
    return false;
  }

  std::ostringstream ss;
  ss << ifs.rdbuf();
  if (!ifs.good() && !ifs.eof()) {
    error_ = "Failed to read MaterialX file: " + filename;
    return false;
  }

  return ConvertToRenderMaterial(ss.str(), material_name, out, filename);
}

bool MtlxConverter::ConvertUsdMtlxMaterial(const lightusd::Stage& stage,
                                            const lightusd::UsdPrim& material_prim,
                                            RenderMaterial* out,
                                            bool allow_converter_delegation) {
  if (!out) {
    error_ = "Output material is null";
    return false;
  }

  // Check if this is a material
  if (!lightusd::IsMaterial(material_prim)) {
    error_ = "Prim is not a Material";
    return false;
  }

  // Get material name
  out->name = material_prim.GetName();

  // Get surface shader path
  std::string surface_shader_path = GetMtlxSurfaceShaderPath(stage, material_prim);
  if (surface_shader_path.empty()) {
    error_ = "Material has no surface shader";
    return false;
  }

  // Get the shader prim
  lightusd::UsdPrim shader_prim =
      stage.GetPrimAtPath(StripPropertyPath(surface_shader_path));
  if (!shader_prim.IsValid()) {
    error_ = "Surface shader not found: " + surface_shader_path;
    return false;
  }

  // Check shader ID for MaterialX
  std::string shader_id = lightusd::GetShaderId(shader_prim);

  // Prefer the shared next render converter when the shader is material-local.
  // It already handles UsdPreviewSurface, MaterialX UsdPreviewSurface, and
  // OpenPBR inputs consistently with lusdview/lusdrender extraction.
  // Guarded: ConvertMaterial itself falls back to ConvertUsdMtlxMaterial when
  // it cannot convert the shader, so delegating back from that path would
  // recurse until stack overflow.
  if (allow_converter_delegation && shader_prim.GetParent().IsValid() &&
      shader_prim.GetParent().GetPath().str() == material_prim.GetPath().str()) {
    RenderSceneConverter converter;
    if (converter.ConvertMaterial(stage, material_prim, out)) {
      return true;
    }
  }

  if (lightusd::IsPreviewSurface(shader_prim)) {
    lightusd::PreviewSurfaceData ps_data;
    if (!lightusd::GetPreviewSurfaceData(stage, shader_prim, &ps_data)) {
      error_ = "Failed to get PreviewSurface data";
      return false;
    }

    // Convert PreviewSurfaceData to RenderMaterial
    out->shader_type = RenderMaterial::ShaderType::PreviewSurface;
    out->preview_surface = std::make_unique<PreviewSurfaceShader>();

    SetShaderParam(out->preview_surface->diffuse_color,
                   ps_data.diffuse_color[0], ps_data.diffuse_color[1], ps_data.diffuse_color[2]);
    SetShaderParam(out->preview_surface->metallic, ps_data.metallic);
    SetShaderParam(out->preview_surface->roughness, ps_data.roughness);
    SetShaderParam(out->preview_surface->clearcoat, ps_data.clearcoat);
    SetShaderParam(out->preview_surface->clearcoat_roughness, ps_data.clearcoat_roughness);
    SetShaderParam(out->preview_surface->opacity, ps_data.opacity);
    SetShaderParam(out->preview_surface->ior, ps_data.ior);

    return true;
  }

  // Check for MaterialX shader binding (implementationSource = "mtlx")
  std::string impl_source = lightusd::GetShaderImplementationSource(shader_prim);
  if (impl_source != "mtlx" && shader_id.find("ND_") != 0) {
    // Not MaterialX, and not a shader anyone else claimed either: hand back a
    // neutral stand-in rather than failing, but mark it, or the mesh silently
    // shades gray and no consumer can tell.
    warning_ = "Shader is not MaterialX: " + shader_id;
    out->shader_type = RenderMaterial::ShaderType::PreviewSurface;
    out->preview_surface = std::make_unique<PreviewSurfaceShader>();
    out->default_fallback = true;
    SetShaderParam(out->preview_surface->diffuse_color, 0.5f, 0.5f, 0.5f);
    return true;
  }

  // Non-local MaterialX shader graphs cannot be evaluated here without the
  // material-local graph context. Return a deterministic PreviewSurface fallback
  // instead of a half-populated material.
  warning_ = "MaterialX shader graph is external to the material; using fallback PreviewSurface";
  out->shader_type = RenderMaterial::ShaderType::PreviewSurface;
  out->preview_surface = std::make_unique<PreviewSurfaceShader>();
  out->default_fallback = true;
  SetShaderParam(out->preview_surface->diffuse_color, 0.5f, 0.5f, 0.5f);

  return true;
}

bool MtlxConverter::ParseMtlx(const std::string& mtlx_content,
                               std::vector<MtlxMaterialInfo>* materials) {
  if (!materials) {
    error_ = "Output materials is null";
    return false;
  }

  std::string parse_error;
  const MtlxDocPtr doc_owner = ParseMtlxDocument(mtlx_content, std::string(), &parse_error);
  if (!doc_owner) {
    error_ = "Failed to parse MaterialX: " + parse_error;
    return false;
  }
  const lu_mtlx_document* doc = doc_owner.get();

  // Build the document's node list ONCE and share it with every material; it
  // does not vary per material (see MtlxMaterialInfo::shared_nodes).
  auto shared_nodes = std::make_shared<std::vector<MtlxNodeInfo>>();
  {
    const std::vector<MtlxElemPtr> nodes = MtlxDocElements(doc, LU_MTLX_NODES);
    shared_nodes->reserve(nodes.size());
    for (MtlxElemPtr node : nodes) {
      MtlxNodeInfo node_info;
      node_info.name = MtlxGet(node, "name");
      node_info.category = lu_mtlx_elem_category(node);
      node_info.type = MtlxGet(node, "type");
      for (MtlxElemPtr input : MtlxChildren(node, LU_MTLX_CHILD_INPUTS))
        AddInputToNodeInfo(input, false, &node_info);
      shared_nodes->push_back(std::move(node_info));
    }
  }

  const std::vector<MtlxElemPtr> mats = MtlxDocElements(doc, LU_MTLX_MATERIALS);
  materials->reserve(mats.size());
  for (MtlxElemPtr mat : mats) {
    lu_mtlx_material_refs refs;
    lu_mtlx_material_refs_get(mat, &refs);
    MtlxMaterialInfo info;
    info.name = MtlxGet(mat, "name");
    info.surface_shader = refs.surface;
    info.displacement_shader = refs.displacement;
    info.volume_shader = refs.volume;
    info.shared_nodes = shared_nodes;
    materials->push_back(std::move(info));
  }

  return true;
}

bool MtlxConverter::ConvertStandardSurface(const StandardSurfaceData& ss,
                                            MtlxPreviewSurfaceData* out) {
  if (!out) return false;

  // Base color -> diffuse (weighted by base)
  out->diffuse_color[0] = ss.base * ss.base_color[0];
  out->diffuse_color[1] = ss.base * ss.base_color[1];
  out->diffuse_color[2] = ss.base * ss.base_color[2];

  // Metalness direct mapping
  out->metallic = ss.metalness;

  // Specular roughness
  out->roughness = ss.specular_roughness;

  // IOR
  out->ior = ss.specular_IOR;

  // Coat -> clearcoat
  out->clearcoat = ss.coat;
  out->clearcoat_roughness = ss.coat_roughness;

  // Opacity (use average of RGB opacity)
  out->opacity = (ss.opacity[0] + ss.opacity[1] + ss.opacity[2]) / 3.0f;

  // Emission
  if (ss.emission > 0.0f) {
    out->emissive_color[0] = ss.emission * ss.emission_color[0];
    out->emissive_color[1] = ss.emission * ss.emission_color[1];
    out->emissive_color[2] = ss.emission * ss.emission_color[2];
  }

  // Texture connections
  out->diffuse_texture = ss.base_color_texture;
  out->normal_texture = ss.normal_texture;
  out->metallic_texture = ss.metalness_texture;
  out->roughness_texture = ss.specular_roughness_texture;
  out->emissive_texture = ss.emission_texture;
  out->opacity_texture = ss.opacity_texture;

  return true;
}

bool MtlxConverter::ParseStandardSurface(const MtlxNodeInfo& node,
                                          StandardSurfaceData* out) {
  if (!out) return false;

  // Parse float inputs
  auto get_float = [&node](const std::string& name, float default_val) -> float {
    auto it = node.input_floats.find(name);
    return (it != node.input_floats.end()) ? it->second : default_val;
  };

  auto get_color3 = [&node](const std::string& name, float* out3,
                            float r, float g, float b) {
    auto it = node.input_vectors.find(name);
    if (it != node.input_vectors.end() && it->second.size() >= 3) {
      out3[0] = it->second[0];
      out3[1] = it->second[1];
      out3[2] = it->second[2];
    } else {
      out3[0] = r;
      out3[1] = g;
      out3[2] = b;
    }
  };

  auto get_connection = [&node](const std::string& name) -> std::string {
    auto it = node.input_connections.find(name);
    return (it != node.input_connections.end()) ? it->second : "";
  };

  // Base
  out->base = get_float("base", 1.0f);
  get_color3("base_color", out->base_color, 0.8f, 0.8f, 0.8f);
  out->base_color_texture = get_connection("base_color");

  // Specular
  out->specular = get_float("specular", 1.0f);
  get_color3("specular_color", out->specular_color, 1.0f, 1.0f, 1.0f);
  out->specular_roughness = get_float("specular_roughness", 0.2f);
  out->specular_IOR = get_float("specular_IOR", 1.5f);
  out->specular_anisotropy = get_float("specular_anisotropy", 0.0f);
  out->specular_rotation = get_float("specular_rotation", 0.0f);
  out->specular_roughness_texture = get_connection("specular_roughness");

  // Metalness
  out->metalness = get_float("metalness", 0.0f);
  out->metalness_texture = get_connection("metalness");

  // Transmission
  out->transmission = get_float("transmission", 0.0f);
  get_color3("transmission_color", out->transmission_color, 1.0f, 1.0f, 1.0f);
  out->transmission_depth = get_float("transmission_depth", 0.0f);
  out->transmission_dispersion = get_float("transmission_dispersion", 0.0f);

  // Subsurface
  out->subsurface = get_float("subsurface", 0.0f);
  get_color3("subsurface_color", out->subsurface_color, 1.0f, 1.0f, 1.0f);
  out->subsurface_scale = get_float("subsurface_scale", 1.0f);

  // Sheen
  out->sheen = get_float("sheen", 0.0f);
  get_color3("sheen_color", out->sheen_color, 1.0f, 1.0f, 1.0f);
  out->sheen_roughness = get_float("sheen_roughness", 0.3f);

  // Coat
  out->coat = get_float("coat", 0.0f);
  get_color3("coat_color", out->coat_color, 1.0f, 1.0f, 1.0f);
  out->coat_roughness = get_float("coat_roughness", 0.1f);
  out->coat_IOR = get_float("coat_IOR", 1.5f);
  out->coat_normal_texture = get_connection("coat_normal");

  // Thin Film
  out->thin_film_thickness = get_float("thin_film_thickness", 0.0f);
  out->thin_film_IOR = get_float("thin_film_IOR", 1.5f);

  // Emission
  out->emission = get_float("emission", 0.0f);
  get_color3("emission_color", out->emission_color, 1.0f, 1.0f, 1.0f);
  out->emission_texture = get_connection("emission_color");

  // Geometry
  get_color3("opacity", out->opacity, 1.0f, 1.0f, 1.0f);
  out->opacity_texture = get_connection("opacity");
  out->normal_texture = get_connection("normal");
  out->tangent_texture = get_connection("tangent");

  return true;
}

bool MtlxConverter::ParseTextureNode(const MtlxNodeInfo& node,
                                      MtlxTextureData* out) {
  if (!out) return false;

  auto it = node.input_strings.find("file");
  if (it != node.input_strings.end()) {
    out->file = it->second;
  }

  it = node.input_strings.find("uaddressmode");
  if (it != node.input_strings.end()) {
    out->uaddressmode = it->second;
  }

  it = node.input_strings.find("vaddressmode");
  if (it != node.input_strings.end()) {
    out->vaddressmode = it->second;
  }

  it = node.input_strings.find("filtertype");
  if (it != node.input_strings.end()) {
    out->filtertype = it->second;
  }

  if (!node.colorspace.empty()) {
    out->colorspace = node.colorspace;
  }

  auto vit = node.input_vectors.find("default");
  if (vit == node.input_vectors.end()) vit = node.input_vectors.find("defaultvalue");
  if (vit != node.input_vectors.end()) {
    const size_t n = std::min<size_t>(vit->second.size(), 4);
    for (size_t i = 0; i < n; ++i) out->default_value[i] = vit->second[i];
  } else {
    auto fit = node.input_floats.find("default");
    if (fit == node.input_floats.end()) fit = node.input_floats.find("defaultvalue");
    if (fit != node.input_floats.end()) {
      out->default_value[0] = fit->second;
      out->default_value[1] = fit->second;
      out->default_value[2] = fit->second;
      out->default_value[3] = 1.0f;
    }
  }

  return true;
}

void MtlxConverter::PopulateRenderMaterial(
    const MtlxPreviewSurfaceData& data,
    const std::map<std::string, MtlxTextureData>& textures,
    RenderMaterial* out) {

  out->shader_type = RenderMaterial::ShaderType::PreviewSurface;
  out->preview_surface = std::make_unique<PreviewSurfaceShader>();

  SetShaderParam(out->preview_surface->diffuse_color,
                 data.diffuse_color[0], data.diffuse_color[1], data.diffuse_color[2]);

  SetShaderParam(out->preview_surface->emissive_color,
                 data.emissive_color[0], data.emissive_color[1], data.emissive_color[2]);

  SetShaderParam(out->preview_surface->specular_color,
                 data.specular_color[0], data.specular_color[1], data.specular_color[2]);

  SetShaderParam(out->preview_surface->metallic, data.metallic);
  SetShaderParam(out->preview_surface->roughness, data.roughness);
  SetShaderParam(out->preview_surface->clearcoat, data.clearcoat);
  SetShaderParam(out->preview_surface->clearcoat_roughness, data.clearcoat_roughness);
  SetShaderParam(out->preview_surface->opacity, data.opacity);
  SetShaderParam(out->preview_surface->opacity_threshold, data.opacity_threshold);
  SetShaderParam(out->preview_surface->ior, data.ior);
  SetShaderParam(out->preview_surface->displacement, data.displacement);
  SetShaderParam(out->preview_surface->occlusion, data.occlusion);

  SetShaderParam(out->preview_surface->normal,
                 data.normal[0], data.normal[1], data.normal[2]);

  out->preview_surface->use_specular_workflow = data.use_specular_workflow;

  // Same rule as RenderSceneConverter::ConvertMaterial.
  constexpr float kAlphaEpsilon = 1.0e-6f;
  out->alpha_mode = RenderMaterial::AlphaMode::Opaque;
  if (textures.count("opacity") || data.opacity < 1.0f - kAlphaEpsilon)
    out->alpha_mode = RenderMaterial::AlphaMode::Blend;
  if (data.opacity_threshold > kAlphaEpsilon) {
    out->alpha_mode = RenderMaterial::AlphaMode::Mask;
    out->alpha_cutoff = data.opacity_threshold;
  }

  // Texture ids are the caller's job: only it has a scene to add them to.
}

// ============================================================
// Utility functions
// ============================================================

namespace {
// HasMtlxBinding for one prim, ignoring its children.
bool PrimHasOwnMtlxBinding(const lightusd::UsdPrim& prim) {
  if (lightusd::IsShader(prim)) {
    const std::string impl = lightusd::GetShaderImplementationSource(prim);
    if (impl == "mtlx") return true;

    const std::string id = lightusd::GetShaderId(prim);
    if (HasPrefix(id, "ND_") || id == "open_pbr_surface" ||
        id == "UsdPreviewSurface") {
      return true;
    }
  }

  if (!GetMtlxFilePath(prim).empty()) return true;

  const std::vector<std::string> props = prim.GetPropertyNames();
  for (const std::string& name : props) {
    if (HasPrefix(name, "config:mtlx:") || HasPrefix(name, "mtlx:") ||
        HasPrefix(name, "info:mtlx:")) {
      return true;
    }
  }

  if (prim.GetRelationship("outputs:mtlx:surface")) return true;
  return false;
}
}  // namespace

bool HasMtlxBinding(const lightusd::UsdPrim& root) {
  if (!root.IsValid()) return false;
  // Pre-order over the subtree with an explicit stack (nesting comes from
  // the file).
  std::vector<lightusd::UsdPrim> stack{root};
  while (!stack.empty()) {
    const lightusd::UsdPrim prim = std::move(stack.back());
    stack.pop_back();
    if (PrimHasOwnMtlxBinding(prim)) return true;
    for (size_t i = prim.GetChildCount(); i-- > 0;) {
      lightusd::UsdPrim child = prim.GetChildAt(i);
      if (child.IsValid()) stack.push_back(std::move(child));
    }
  }
  return false;
}

std::string GetMtlxFilePath(const lightusd::UsdPrim& material_prim) {
  if (!material_prim.IsValid()) return "";

  static const char* kFileProps[] = {
      "config:mtlx:sourceUri",
      "config:mtlx:sourceAsset",
      "config:mtlx:file",
      "mtlx:sourceUri",
      "mtlx:sourceAsset",
      "mtlx:file",
      "info:mtlx:sourceAsset",
      "info:mtlx:file",
  };

  std::string value;
  for (const char* prop : kFileProps) {
    if (GetStringLikeProperty(material_prim, prop, &value) && !value.empty()) {
      return value;
    }
  }

  return "";
}

ColorSpace ParseMtlxColorSpace(const std::string& cs) {
  if (cs == "srgb_texture" || cs == "sRGB" || cs == "srgb" ||
      cs == "srgb_rec709_scene") {
    return ColorSpace::sRGB;
  } else if (cs == "lin_rec709" || cs == "lin_rec709_scene" ||
             cs == "lin_srgb" || cs == "linear" || cs == "Linear") {
    return ColorSpace::Linear;
  } else if (cs == "raw" || cs == "Raw" || cs == "none" || cs == "data") {
    return ColorSpace::Raw;
  } else if (cs == "acescg" || cs == "ACEScg" || cs == "lin_ap1" ||
             cs == "lin_ap1_scene") {
    return ColorSpace::ACEScg;
  } else if (cs == "rec709" || cs == "Rec709") {
    return ColorSpace::Rec709;
  } else if (cs == "rec2020" || cs == "Rec2020" ||
             cs == "lin_rec2020" || cs == "lin_rec2020_scene") {
    return ColorSpace::Rec2020;
  } else if (cs == "displayP3" || cs == "DisplayP3" ||
             cs == "lin_displayp3" || cs == "lin_p3d65_scene" ||
             cs == "srgb_displayp3" || cs == "srgb_p3d65_scene") {
    return ColorSpace::DisplayP3;
  }
  return ColorSpace::Unknown;
}

}  // namespace tydra
}  // namespace lightusd
