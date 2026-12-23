// SPDX-License-Identifier: Apache-2.0
// UsdVol prims -> LightVolume media (lusdr_volume.hh).
#include "lusdr_volume.hh"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <map>
#include <sstream>

#include "c/lightusd-mtlx.h"
#include "tydra/materialx.hh"
#include "tydra/vol/volume-field.hh"

#ifdef LUSDR_NO_VOLUME_PATH
namespace lusdr {
bool LoadTracedVolumes(const lightusd::Stage&, double, const std::string&, const Options&,
                       std::shared_ptr<const TracedVolumes>*) {
  std::cerr << "This build has no volume path tracer; use --volume-render dense.\n";
  return false;
}
const char* LightVolumeKernelSource() { return ""; }
void ExpandBoundsByTracedVolumes(const TracedVolumes&, Bounds*) {}
}  // namespace lusdr
#else
namespace lusdr {
namespace {

struct InputType { const char* name; const char* type; };
struct NodeType {
  std::string category, type;
  std::vector<InputType> inputs;  // empty: types follow the authored values
};

// MaterialX nodedef name -> element. The standard library's table, plus
// LightVolume and the closures of pbrlib by their naming rule.
bool FindNodeType(const std::string& id, NodeType* out) {
  struct Def { const char *name, *node, *type; int first, count; };
#define MTLX_STD_NODEDEF(n, node, type, first, count) {n, node, type, first, count},
#define MTLX_STD_INPUT(name, type, has, value, geom)
  static const Def defs[] = {
#include "external/lightrt/mtlxrender/mtlx_stdlib_defs.inc"
  };
#undef MTLX_STD_NODEDEF
#undef MTLX_STD_INPUT
#define MTLX_STD_NODEDEF(n, node, type, first, count)
#define MTLX_STD_INPUT(name, type, has, value, geom) {name, type},
  static const InputType inputs[] = {
#include "external/lightrt/mtlxrender/mtlx_stdlib_defs.inc"
  };
#undef MTLX_STD_NODEDEF
#undef MTLX_STD_INPUT
  for (const Def& d : defs)
    if (id == d.name) {
      out->category = d.node;
      out->type = d.type;
      out->inputs.assign(inputs + d.first, inputs + d.first + d.count);
      return true;
    }
  if (id == "ND_light_volume_volumeshader" || id == "ND_light_volume_spectral_volumeshader") {
    out->category = id == "ND_light_volume_volumeshader" ? "light_volume" : "light_volume_spectral";
    out->type = "volumeshader";
    return true;
  }
  if (id == "ND_volume_volumeshader") {
    out->category = "volume";
    out->type = "volumeshader";
    return true;
  }
  const auto ends = [&](const char* tail) {
    const size_t n = std::strlen(tail);
    return id.size() > n + 3 && id.compare(0, 3, "ND_") == 0 && id.compare(id.size() - n, n, tail) == 0;
  };
  for (const char* op : {"mix", "add", "multiply"})
    for (const char* kind : {"vdf", "edf"})
      if (id.compare(0, std::strlen(op) + 7, std::string("ND_") + op + "_" + kind) == 0) {
        out->category = op;
        out->type = kind[0] == 'v' ? "VDF" : "EDF";
        return true;
      }
  if (ends("_vdf") || ends("_edf")) {
    out->category = id.substr(3);
    out->type = ends("_vdf") ? "VDF" : "EDF";
    return true;
  }
  return false;
}

std::string XmlEscape(const std::string& s) {
  std::string r;
  for (char c : s) {
    if (c == '&') r += "&amp;";
    else if (c == '<') r += "&lt;";
    else if (c == '>') r += "&gt;";
    else if (c == '"') r += "&quot;";
    else r += c;
  }
  return r;
}

class NetworkWriter {
 public:
  NetworkWriter(const lightusd::Stage& stage, double time) : stage_(stage), eval_(&stage), time_(time) {
    eval_.SetTime(time);
  }
  std::string Node(const lightusd::UsdPrim& shader, int depth) {
    const std::string path = shader.GetPath().str();
    const auto known = names_.find(path);
    if (known != names_.end()) return known->second;
    NodeType def;
    const std::string id = lightusd::GetShaderId(shader);
    if (depth > 64) return Fail(path + ": the shader network is too deep");
    if (!FindNodeType(id, &def)) return Fail(path + ": unknown volume shader node '" + id + "'");
    std::string name = path.substr(1);
    for (char& c : name)
      if (!std::isalnum(static_cast<unsigned char>(c))) c = '_';
    names_[path] = name;
    std::string body;
    for (const std::string& prop : shader.GetPropertyNames()) {
      if (prop.compare(0, 7, "inputs:") != 0) continue;
      const std::string input = prop.substr(7);
      std::string type;
      for (const InputType& t : def.inputs)
        if (input == t.name) type = t.type;
      body += Input(shader, prop, input, type, def.category == "light_volume_spectral", depth);
      if (!error.empty()) return {};
    }
    text += "<" + def.category + " name=\"" + name + "\" type=\"" + def.type + "\">" + body + "</" +
            def.category + ">\n";
    return name;
  }
  std::string text, error;

 private:
  std::string Fail(const std::string& message) {
    if (error.empty()) error = message;
    return {};
  }
  std::string Input(lightusd::UsdPrim prim, std::string prop, const std::string& input,
                    std::string type, bool spectral, int depth) {
    const std::string head = "<input name=\"" + XmlEscape(input) + "\" type=\"";
    for (int hop = 0; hop < 32; ++hop) {
      if (!eval_.HasConnection(prim, prop)) {
        const lightusd::Value* v = prim.GetValueAtTime(prop, time_);
        std::string value, own;
        if (!v || !Format(*v, spectral, &value, &own)) return {};  // the definition's default
        return head + (type.empty() ? own : type) + "\" value=\"" + XmlEscape(value) + "\"/>";
      }
      const std::string to = eval_.GetConnectionPath(prim, prop);
      const size_t dot = to.rfind('.');
      const lightusd::UsdPrim next =
          dot == std::string::npos ? lightusd::UsdPrim() : stage_.GetPrimAtPath(to.substr(0, dot));
      if (!next) return Fail(prim.GetPath().str() + "." + prop + ": connected to nothing: " + to);
      const std::string port = to.substr(dot + 1);
      if (lightusd::IsShader(next) && port.compare(0, 8, "outputs:") == 0) {
        const std::string node = Node(next, depth + 1);
        if (!error.empty()) return {};
        NodeType def;
        FindNodeType(lightusd::GetShaderId(next), &def);
        const bool multi = def.type == "multioutput";
        if (type.empty()) type = multi ? "float" : def.type;
        return head + type + "\" nodename=\"" + node + "\"" +
               (multi ? " output=\"" + XmlEscape(port.substr(8)) + "\"" : "") + "/>";
      }
      prim = next;
      prop = port;
    }
    return Fail(prim.GetPath().str() + "." + prop + ": connections do not end");
  }
  static bool Format(const lightusd::Value& v, bool spectral, std::string* value, std::string* type) {
    std::ostringstream s;
    s.precision(9);
    const auto list = [&](const auto* x, int n, const char* name) {
      for (int k = 0; k < n; ++k) s << (k ? ", " : "") << x[k];
      *value = s.str();
      *type = name;
      return true;
    };
    if (const float* f = v.as_float()) return list(f, 1, "float");
    if (const double* d = v.as_double()) return list(d, 1, "float");
    if (const int32_t* i = v.as_int()) return list(i, 1, "integer");
    if (const bool* b = v.as_bool()) { *value = *b ? "true" : "false"; *type = "boolean"; return true; }
    if (const float* f = v.as_float2()) return list(f, 2, "vector2");
    if (const float* f = v.as_float3()) return list(f, 3, "color3");
    if (const float* f = v.as_float4()) return list(f, 4, "color4");
    if (const auto t = v.as_token()) { *value = std::string(t); *type = spectral ? "spectrum8" : "string"; return true; }
    if (const auto t = v.as_string()) { *value = std::string(t); *type = spectral ? "spectrum8" : "string"; return true; }
    if (const auto a = v.as_asset_path()) { *value = std::string(a); *type = "filename"; return true; }
    return false;
  }

  const lightusd::Stage& stage_;
  lightusd::AttributeEval eval_;
  double time_;
  std::map<std::string, std::string> names_;
};

std::string MaterialDocument(const std::string& nodes, const std::string& shader) {
  return "<?xml version=\"1.0\"?>\n<materialx version=\"1.39\">\n" + nodes +
         "<volumematerial name=\"lusdr_volume_material\" type=\"material\">"
         "<input name=\"volumeshader\" type=\"volumeshader\" nodename=\"" + shader +
         "\"/></volumematerial>\n</materialx>\n";
}

// A volume without a MaterialX shader: the constants of the dense preview.
std::string ConstantDocument(const VolumeData& c, const std::string& density) {
  std::ostringstream s;
  s.precision(9);
  const auto color = [&](const char* name, const Vec3& v) {
    s << "<input name=\"" << name << "\" type=\"color3\" value=\"" << v.x << ", " << v.y << ", " << v.z << "\"/>";
  };
  s << "<geompropvalue name=\"d\" type=\"float\"><input name=\"geomprop\" type=\"string\" value=\""
    << XmlEscape(density) << "\"/></geompropvalue><light_volume name=\"v\" type=\"volumeshader\">"
    << "<input name=\"density\" type=\"float\" nodename=\"d\"/><input name=\"extinction\" type=\"float\" value=\""
    << c.density_scale << "\"/>";
  color("scattering_albedo", c.albedo);
  color("emission_color", c.emission);
  // The dense preview scales emission by the scaled density.
  s << "<input name=\"emission\" type=\"float\" value=\"" << c.emission_scale * c.density_scale
    << "\"/></light_volume>";
  return MaterialDocument(s.str(), "v");
}

struct Found {
  lightusd::tydra::RenderVolume volume;
  std::string document, material;
};

bool Visible(const lightusd::UsdPrim& prim, double time) {
  const lightusd::Value* v = prim.GetValueAtTime("visibility", time);
  const auto t = v ? v->as_token() : lightusd::StringView();
  return !(t && std::string(t) == "invisible");
}

}  // namespace

std::string VolumeNetworkToMaterialX(const lightusd::Stage& stage, const lightusd::UsdPrim& shader,
                                     double time, std::string* err) {
  NetworkWriter w(stage, time);
  const std::string name = w.Node(shader, 0);
  if (!w.error.empty()) {
    if (err) *err = w.error;
    return {};
  }
  return MaterialDocument(w.text, name);
}

bool LoadTracedVolumes(const lightusd::Stage& stage, double time, const std::string& base_dir,
                       const Options& opt, std::shared_ptr<const TracedVolumes>* out) {
  out->reset();
  // Headers only: the voxels are decoded by the brick tree loader.
  lightusd::tydra::vol::FieldCache cache;
  std::vector<Found> found;
  std::vector<lightusd::UsdPrim> stack = stage.GetRootPrims();
  std::reverse(stack.begin(), stack.end());
  bool ok = true;
  while (!stack.empty()) {
    const lightusd::UsdPrim prim = stack.back();
    stack.pop_back();
    if (!prim.IsActive() || !Visible(prim, time)) continue;
    const auto children = prim.GetChildren();
    stack.insert(stack.end(), children.rbegin(), children.rend());
    if (prim.GetTypeName() != "Volume") continue;
    Found f;
    f.volume.prim_path = prim.GetPath().str();
    RetainMaterialXFields(stage, prim, time, base_dir, cache, &f.volume);
    bool level_set = false;
    for (const auto& field : f.volume.fields) level_set |= field.field.level_set;
    if (level_set || f.volume.fields.empty()) continue;
    for (const auto& field : f.volume.fields) {
      if (!field.resolution_error.empty()) {
        std::cerr << f.volume.prim_path << ".field:" << field.binding << ": " << field.resolution_error << "\n";
        ok = false;
      }
    }
    if (!ok) return false;
    const auto& first = f.volume.fields.front().field.request;
    for (const auto& field : f.volume.fields)
      if (field.field.request.file_path != first.file_path ||
          std::memcmp(field.field.request.field_to_world, first.field_to_world, sizeof(first.field_to_world))) {
        std::cerr << f.volume.prim_path << ": the volume path tracer needs all fields of a volume in one "
                  << "file and under one transform; use --volume-render dense\n";
        return false;
      }
    if (f.volume.fields.size() > sizeof(VdbSpec::field) / sizeof(VdbSpec::field[0])) {
      std::cerr << f.volume.prim_path << ": more than " << sizeof(VdbSpec::field) / sizeof(VdbSpec::field[0]) << " fields\n";
      return false;
    }
    // The bound shader: a MaterialX network, or the constants the preview reads.
    const std::string material = lightusd::GetInheritedBoundMaterialPath(stage, f.volume.prim_path);
    const lightusd::UsdPrim mat = material.empty() ? lightusd::UsdPrim() : stage.GetPrimAtPath(material);
    const std::string path = mat ? lightusd::GetVolumeShader(stage, mat) : std::string();
    const lightusd::UsdPrim shader = path.empty() ? lightusd::UsdPrim() : stage.GetPrimAtPath(path);
    NodeType type;
    if (shader && FindNodeType(lightusd::GetShaderId(shader), &type) && type.type == "volumeshader") {
      std::string err;
      f.document = VolumeNetworkToMaterialX(stage, shader, time, &err);
      if (f.document.empty()) {
        std::cerr << f.volume.prim_path << ": " << err << "\n";
        return false;
      }
    } else {
      VolumeData constants;
      ResolveVolumeMaterialCore(stage, prim, &constants);
      f.document = ConstantDocument(
          constants, f.volume.Field("density") ? "density" : f.volume.fields.front().binding);
    }
    f.material = "lusdr_volume_material";
    found.push_back(std::move(f));
  }
  if (found.empty()) return true;

  if (!opt.volume_mtlx_file.empty()) {
    std::unique_ptr<lu_mtlx_document, decltype(&lu_mtlx_document_destroy)> document(
        lu_mtlx_document_create(), &lu_mtlx_document_destroy);
    std::string xml;
    if (document && lu_mtlx_document_parse_file(document.get(), opt.volume_mtlx_file.c_str())) {
      if (char* text = lu_mtlx_document_resolved_xml(document.get())) {
        xml = text;
        std::free(text);
      }
    }
    if (xml.empty()) {
      std::cerr << "MaterialX volume document failed: "
                << (document ? lu_mtlx_document_error(document.get()) : "out of memory") << "\n";
      return false;
    }
    lightusd::tydra::RenderScene scene;
    for (const Found& f : found) scene.volumes.push_back(f.volume);
    lightusd::tydra::MtlxConverter converter;
    if (!converter.ApplyLookToRenderScene(xml, opt.volume_mtlx_look, &scene, opt.volume_mtlx_file)) {
      std::cerr << "MaterialX volume look failed: " << converter.GetError() << "\n";
      return false;
    }
    for (size_t i = 0; i < found.size(); ++i)
      if (const auto& b = scene.volumes[i].materialx_binding) {
        found[i].document = *b->resolved_xml;
        found[i].material = b->material_name;
      }
  }

  auto traced = std::make_shared<TracedVolumes>();
  std::vector<VdbSpec> specs(found.size());
  const auto copy = [](char* to, size_t size, const std::string& s) {
    if (s.size() >= size) return false;
    std::memcpy(to, s.c_str(), s.size() + 1);
    return true;
  };
  for (size_t i = 0; i < found.size(); ++i) {
    VdbSpec& s = specs[i];
    vdb_spec_defaults(&s);
    s.lamp = opt.volume_lamp;
    const Found& f = found[i];
    bool fits = copy(s.path, sizeof(s.path), f.volume.fields.front().field.request.file_path) &&
                copy(s.material, sizeof(s.material), f.material);
    copy(s.mtlx, sizeof(s.mtlx), f.volume.prim_path);
    s.mtlx_xml = f.document.c_str();
    for (const auto& field : f.volume.fields) {
      auto& e = s.field[s.nfield++];
      fits = fits && copy(e.name, sizeof(e.name), field.binding) &&
             copy(e.grid, sizeof(e.grid), field.field.grid.name);
      e.index = field.field.grid.name_index;
    }
    if (!fits) {
      std::cerr << f.volume.prim_path << ": a file, material or field name is too long\n";
      return false;
    }
    // USD matrices act on row vectors.
    s.placed = 1;
    const auto& m = f.volume.fields.front().field.request.field_to_world;
    for (int r = 0; r < 3; ++r)
      for (int c = 0; c < 4; ++c) s.xform[4 * r + c] = m[c][r];
    traced->prims.insert(f.volume.prim_path);
  }
  if (vdb_volumes_load(&traced->volumes, specs.data(), int(specs.size()),
                       size_t(std::max(1, opt.volume_budget_mb)) << 20))
    return false;
  vdb_lanes(&traced->volumes, nullptr, traced->lanes);
  traced->max_events = opt.volume_max_events;
  std::cerr << "path-traced volumes: " << found.size() << " prim(s), "
            << double(traced->volumes.bytes) / 1048576.0 << " MB of brick trees\n";
  *out = std::move(traced);
  return true;
}

const char* LightVolumeKernelSource() {
  return
#include "lusdr_volume_kernel.inc"
      ;
}

void ExpandBoundsByTracedVolumes(const TracedVolumes& volumes, Bounds* b) {
  const VdbVolumes& v = volumes.volumes;
  if (!b->valid) {
    b->lo = Vec3{v.bmin[0], v.bmin[1], v.bmin[2]};
    b->hi = Vec3{v.bmax[0], v.bmax[1], v.bmax[2]};
    b->valid = true;
    return;
  }
  b->lo = Vec3{std::min(b->lo.x, v.bmin[0]), std::min(b->lo.y, v.bmin[1]), std::min(b->lo.z, v.bmin[2])};
  b->hi = Vec3{std::max(b->hi.x, v.bmax[0]), std::max(b->hi.y, v.bmax[1]), std::max(b->hi.z, v.bmax[2])};
}

}  // namespace lusdr
#endif  // LUSDR_NO_VOLUME_PATH
