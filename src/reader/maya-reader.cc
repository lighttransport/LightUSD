// SPDX-License-Identifier: Apache-2.0
// Maya (.ma/.mb) -> USD layer through the standalone mayaio C reader
// (src/reader/maya). The DAG is authored under /World: transforms become
// Xforms (xformOp:transform from Maya's pivot chain), a transform holding a
// single shape is merged with it (Mesh/Camera/light prim at the transform
// path), shapes with several DAG parents (instances) are authored once as a
// class under /World/Prototypes and referenced as instanceable prims.
#include "maya-reader.hh"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <vector>

#include "reader/maya/maya.h"
#include "reader/obj-reader.hh"

namespace lightusd {
namespace {

namespace ia = tydra::import_asset;

// double -> float without undefined out-of-range conversion (NaN -> 0)
float F(double v) {
  if (!(v == v)) return 0.0f;
  if (v > 3.4028234663852886e38) return 3.4028234663852886e38f;
  if (v < -3.4028234663852886e38) return -3.4028234663852886e38f;
  return static_cast<float>(v);
}

void Set(PrimSpec* p, const std::string& name, Value value, const std::string& type, bool uniform = false) {
  p->upsert_property(name, std::move(value), uniform ? PropSlot::kFlagUniform : 0);
  p->set_property_type_name(name, type);
}
void Interpolation(PrimSpec* p, const std::string& name, const std::string& value) {
  auto& m = p->ensure_property_meta(name);
  m.interpolation = value;
  m.authored |= PropMeta::kInterpolation;
}
PrimSpec* Define(Layer* layer, const std::string& path, const std::string& type) {
  auto id = layer->define_prim_at_path(path, type);
  return id == UINT32_MAX ? nullptr : layer->prim_mutable(id);
}
std::string Identifier(const std::string& s) {
  std::string out;
  for (unsigned char c : s) out += (std::isalnum(c) || c == '_') ? char(c) : '_';
  if (out.empty() || std::isdigit(static_cast<unsigned char>(out[0]))) out = "_" + out;
  return out;
}
std::string Unique(std::set<std::string>* used, const std::string& raw, const char* fallback) {
  const std::string base = Identifier(raw.empty() ? fallback : raw);
  std::string name = base;
  for (int k = 2; used->count(name); ++k) name = base + "_" + std::to_string(k);
  used->insert(name);
  return name;
}

bool TypeIs(const maya_node& n, const char* t) { return n.type && std::strcmp(n.type, t) == 0; }
bool IsLight(const maya_node& n) {
  return TypeIs(n, "directionalLight") || TypeIs(n, "pointLight") || TypeIs(n, "spotLight") ||
         TypeIs(n, "areaLight") || TypeIs(n, "ambientLight");
}
bool IsShape(const maya_node& n) {
  return TypeIs(n, "mesh") || TypeIs(n, "camera") || IsLight(n) || TypeIs(n, "locator") ||
         TypeIs(n, "volumeLight") || TypeIs(n, "nurbsCurve") || TypeIs(n, "nurbsSurface");
}
bool IsTransform(const maya_node& n) { return TypeIs(n, "transform") || TypeIs(n, "joint"); }

std::string AttrBase(const char* a) {  // "iog[0].og[2]" -> normalized "iog.og[2]"
  std::string s = a ? a : "";
  auto replace = [&](const std::string& from, const std::string& to) {
    size_t p = 0;
    while ((p = s.find(from, p)) != std::string::npos) {
      s.replace(p, from.size(), to);
      p += to.size();
    }
  };
  replace("instObjGroups", "iog");
  replace("objectGroups", "og");
  replace("iog[0]", "iog");
  return s;
}

// A material extracted from a shader node.
struct Material {
  std::string name;
  float diffuse[3] = {0.5f, 0.5f, 0.5f};
  float opacity = 1;
  float emissive[3] = {0, 0, 0};
  bool has_roughness = false, has_metallic = false, has_clearcoat = false;
  float roughness = 0.5f, metallic = 0, clearcoat = 0, clearcoat_roughness = 0.01f;
  std::string texture;  // diffuse texture file name as written
};

struct Builder {
  const maya_scene* s = nullptr;
  std::vector<std::vector<int32_t>> children;  // DAG children (primary + extra parents)
  std::vector<int> parent_count;
  // shading
  std::map<int32_t, int> sg_material;  // shadingEngine node -> material index
  std::vector<Material> materials;
  // shape -> whole-object shading engine, and objectGroup index -> engine
  std::map<int32_t, int32_t> shape_sg;
  std::map<int32_t, std::map<int, int32_t>> shape_group_sg;

  const maya_node& N(int32_t i) const { return s->nodes[i]; }

  double Num(const maya_node& n, const char* a, double d) const { return maya_attr_number(&n, a, d); }
  bool Color(const maya_node& n, const char* a, float out[3]) const {
    double v[3];
    if (maya_attr_numbers(&n, a, v, 3) != 3) return false;
    for (int i = 0; i < 3; ++i) out[i] = F(v[i]);
    return true;
  }

  // The file texture node feeding attribute `attr` of node `dst`, if any.
  std::string TextureInto(int32_t dst, const std::vector<std::string>& attrs) const {
    for (size_t i = 0; i < s->connection_count; ++i) {
      const maya_connection& c = s->connections[i];
      if (c.dst_node != dst || c.src_node < 0) continue;
      bool match = false;
      for (const auto& a : attrs) match |= a == c.dst_attr;
      if (!match) continue;
      const maya_node& f = N(c.src_node);
      const char* file = maya_attr_string(&f, "ftn");
      if (!file) file = maya_attr_string(&f, "fileTextureName");
      if (file && *file) return file;
    }
    return std::string();
  }

  Material ReadShader(int32_t idx) const {
    const maya_node& n = N(idx);
    Material m;
    m.name = n.name;
    std::vector<std::string> color_attrs;
    if (TypeIs(n, "lambert") || TypeIs(n, "blinn") || TypeIs(n, "phong") || TypeIs(n, "phongE") ||
        TypeIs(n, "anisotropic")) {
      float c[3] = {0.5f, 0.5f, 0.5f}, t[3] = {0, 0, 0}, ic[3] = {0, 0, 0};
      Color(n, "c", c);
      Color(n, "it", t);
      Color(n, "ic", ic);
      const float dc = F(Num(n, "dc", 0.8));
      for (int i = 0; i < 3; ++i) {
        m.diffuse[i] = c[i] * dc;
        m.emissive[i] = ic[i];
      }
      m.opacity = 1.0f - (t[0] + t[1] + t[2]) / 3.0f;
      m.has_roughness = true;
      if (TypeIs(n, "blinn"))
        m.roughness = F(Num(n, "ec", Num(n, "eccentricity", 0.3)));
      else if (TypeIs(n, "phong"))
        m.roughness = F(std::sqrt(2.0 / (std::max(Num(n, "cp", 20.0), 0.0) + 2.0)));
      else if (TypeIs(n, "phongE"))
        m.roughness = F(Num(n, "rp", 0.5));
      else if (TypeIs(n, "anisotropic"))
        m.roughness = F(Num(n, "rfi", 0.5));
      else
        m.roughness = 1.0f;  // lambert: diffuse only
      color_attrs = {"c", "color"};
    } else if (maya_node_attr(&n, "S01") || TypeIs(n, "mia_material_x") || TypeIs(n, "mia_material")) {
      // mental ray mia_material_x: S00 diffuse_weight, S01 diffuse,
      // S05 refl_gloss
      float c[3] = {0.5f, 0.5f, 0.5f};
      Color(n, "S01", c);
      const float w = F(Num(n, "S00", 1.0));
      for (int i = 0; i < 3; ++i) m.diffuse[i] = c[i] * w;
      m.has_roughness = true;
      m.roughness = F(std::min(std::max(1.0 - Num(n, "S05", 1.0), 0.0), 1.0));
      color_attrs = {"S01"};
    } else {
      // aiStandardSurface / standardSurface / anything with a base color
      const bool snake = maya_node_attr(&n, "base_color") || TypeIs(n, "aiStandardSurface");
      const bool camel = maya_node_attr(&n, "baseColor") || TypeIs(n, "standardSurface");
      float c[3] = {1, 1, 1};
      if (snake || camel) {
        Color(n, snake ? "base_color" : "baseColor", c);
        const float b = F(Num(n, "base", 0.8));
        for (int i = 0; i < 3; ++i) m.diffuse[i] = c[i] * b;
        m.has_roughness = true;
        m.roughness = F(Num(n, snake ? "specular_roughness" : "specularRoughness", 0.2));
        if (maya_node_attr(&n, "metalness")) {
          m.has_metallic = true;
          m.metallic = F(Num(n, "metalness", 0));
        }
        float o[3] = {1, 1, 1};
        if (Color(n, "opacity", o)) m.opacity = (o[0] + o[1] + o[2]) / 3.0f;
        const double em = Num(n, "emission", 0);
        float ec[3] = {1, 1, 1};
        Color(n, snake ? "emission_color" : "emissionColor", ec);
        if (em > 0)
          for (int i = 0; i < 3; ++i) m.emissive[i] = F(em) * ec[i];
        const double coat = Num(n, "coat", 0);
        if (coat > 0) {
          m.has_clearcoat = true;
          m.clearcoat = F(coat);
          m.clearcoat_roughness = F(Num(n, snake ? "coat_roughness" : "coatRoughness", 0.1));
        }
        color_attrs = {snake ? "base_color" : "baseColor"};
      } else {
        for (const char* a : {"color", "c", "diffuse", "diffuseColor", "bc"})
          if (Color(n, a, c)) {
            for (int i = 0; i < 3; ++i) m.diffuse[i] = c[i];
            color_attrs = {a};
            break;
          }
      }
    }
    if (!color_attrs.empty()) m.texture = TextureInto(idx, color_attrs);
    return m;
  }

  void CollectShading() {
    // shadingEngine -> surface shader (ss, else mental ray mims/miss)
    std::map<int32_t, std::map<int, int32_t>> sg_inputs;  // priority -> shader
    for (size_t i = 0; i < s->connection_count; ++i) {
      const maya_connection& c = s->connections[i];
      if (c.dst_node < 0 || c.src_node < 0 || !TypeIs(N(c.dst_node), "shadingEngine")) continue;
      const std::string a = c.dst_attr;
      int prio = a == "ss" || a == "surfaceShader" ? 0 : a == "mims" || a == "miMaterialShader" ? 1
                                                         : a == "miss" || a == "miShadowShader" ? 2 : -1;
      if (prio >= 0) sg_inputs[c.dst_node].emplace(prio, c.src_node);
      if (a.rfind("dsm", 0) == 0 || a.rfind("dagSetMembers", 0) == 0) {
        const std::string src = AttrBase(c.src_attr);
        const size_t og = src.find("og[");
        if (og != std::string::npos) {
          const long kl = std::strtol(src.c_str() + og + 3, nullptr, 10);
          const int k = kl >= 0 && kl < 1000000 ? int(kl) : -1;
          if (k >= 0) shape_group_sg[c.src_node][k] = c.dst_node;
        } else if (src.rfind("iog", 0) == 0) {
          shape_sg[c.src_node] = c.dst_node;
        }
      }
    }
    for (const auto& sg : sg_inputs) {
      if (std::strcmp(N(sg.first).name, "initialShadingGroup") == 0 && sg.second.empty()) continue;
      Material m = ReadShader(sg.second.begin()->second);
      sg_material[sg.first] = int(materials.size());
      materials.push_back(std::move(m));
    }
  }
};

void BindMaterial(PrimSpec* prim, const std::string& material) {
  prim->meta().apiSchemas().push_back("MaterialBindingAPI");
  prim->meta().apiSchemasQualifier() = "prepend";
  prim->meta().setApiSchemasAuthored();
  prim->set_relationship_targets("material:binding", {Path(material)});
}

}  // namespace

bool IsMayaExtension(const std::string& path) {
  if (path.size() < 3) return false;
  std::string ext = path.substr(path.size() - 3);
  for (char& c : ext) c = char(std::tolower(static_cast<unsigned char>(c)));
  return ext == ".ma" || ext == ".mb";
}

bool IsMayaData(const uint8_t* data, size_t size) {
  return data && maya_detect(data, size) != MAYA_FORMAT_UNKNOWN;
}

std::shared_ptr<Layer> LoadMayaLayerFromMemory(const std::string& source, const uint8_t* data, size_t size,
                                               const ia::Options& options, std::string* warn, std::string* err) {
  auto effective = options;
  ia::ImportSession session(&effective, source, "maya", err);
  if ((!data && size) || size > options.max_input || size > options.max_memory) {
    if (err) *err = !data && size ? "Null Maya data" : "Maya input limit exceeded";
    return nullptr;
  }
  ia::Reader reader(effective);
  reader.root_source = source;
  if (effective.report) effective.report->input_bytes = size;
  if (!reader.Charge(size, err)) return nullptr;

  maya_options mo{};
  mo.max_memory = options.max_memory == SIZE_MAX ? 0 : options.max_memory - size;
  char perr[256] = {0};
  struct SceneFree {
    void operator()(maya_scene* p) const { maya_scene_free(p); }
  };
  std::unique_ptr<maya_scene, SceneFree> scene(maya_load_memory(data, size, &mo, perr, sizeof(perr)));
  if (!scene) {
    if (err) *err = perr[0] ? perr : "Maya: parse failed";
    if (effective.report && err) effective.report->Diagnostic("error", "maya.parse", *err, source);
    return nullptr;
  }
  const maya_scene* s = scene.get();
  if (!reader.Charge(maya_scene_memory(s), err)) return nullptr;
  if (s->warnings) {
    std::string w = s->warnings;
    size_t p = 0;
    while (p < w.size()) {
      size_t e = w.find('\n', p);
      if (e == std::string::npos) e = w.size();
      if (e > p) reader.Warn(w.substr(p, e - p), "maya.parse", source);
      p = e + 1;
    }
  }

  Builder b;
  b.s = s;
  const size_t nn = s->node_count;
  b.children.resize(nn);
  b.parent_count.assign(nn, 0);
  for (size_t i = 0; i < nn; ++i) {
    const int32_t p = s->nodes[i].parent;
    if (p >= 0 && size_t(p) < nn) {
      b.children[size_t(p)].push_back(int32_t(i));
      b.parent_count[i]++;
    }
  }
  for (size_t i = 0; i < s->extra_parent_count; ++i) {
    const maya_parent_link& l = s->extra_parents[i];
    if (l.child < 0 || l.parent < 0 || size_t(l.child) >= nn || size_t(l.parent) >= nn) continue;
    if (!IsShape(s->nodes[l.child])) {
      reader.Warn(std::string("Maya: instanced transform '") + s->nodes[l.child].name + "' not supported",
                  "maya.instanced_transform", source);
      continue;
    }
    b.children[size_t(l.parent)].push_back(l.child);
    b.parent_count[size_t(l.child)]++;
  }
  b.CollectShading();

  auto layer = std::make_shared<Layer>();
  layer->meta().defaultPrim = "World";
  layer->meta().defaultPrim_set = true;
  layer->meta().upAxis = std::strcmp(s->up_axis, "z") == 0 ? "Z" : "Y";
  layer->meta().upAxis_set = true;
  layer->meta().metersPerUnit = maya_meters_per_unit(s);
  layer->meta().metersPerUnit_set = true;
  if (!Define(layer.get(), "/World", "Xform")) {
    if (err) *err = "Cannot define /World";
    return nullptr;
  }

  // Materials (the OBJ/FBX import material contract).
  std::vector<std::string> material_paths;
  if (!b.materials.empty()) {
    ia::Result result;
    ia::Json mats = ia::Json::array();
    for (const Material& m : b.materials) {
      ia::Json j{{"name", m.name.empty() ? std::string("material") : m.name},
                 {"rgba", ia::Json::array({m.diffuse[0], m.diffuse[1], m.diffuse[2], m.opacity})}};
      if (m.emissive[0] > 0 || m.emissive[1] > 0 || m.emissive[2] > 0)
        j["emissiveColor"] = ia::Json::array({m.emissive[0], m.emissive[1], m.emissive[2]});
      if (m.has_roughness) j["roughness"] = m.roughness;
      if (m.has_metallic) j["metallic"] = m.metallic;
      if (m.has_clearcoat) {
        j["clearcoat"] = m.clearcoat;
        j["clearcoatRoughness"] = m.clearcoat_roughness;
      }
      ia::Json maps = ia::Json::array();
      if (!m.texture.empty()) {
        std::string t = m.texture;
        for (char& c : t)
          if (c == '\\') c = '/';
        std::vector<std::string> candidates{t};
        const size_t slash = t.rfind('/');
        if (slash != std::string::npos) {
          candidates.push_back(t.substr(slash + 1));
          // Maya projects keep textures in sourceimages/
          const size_t si = t.find("sourceimages/");
          if (si != std::string::npos) candidates.push_back(t.substr(si));
        }
        ia::AssetBytes bytes;
        std::string resolved, why, file;
        for (const std::string& c : candidates)
          if (reader.ReadTexture(c, source, &bytes, &resolved, &why)) {
            file = resolved;
            break;
          }
        if (!reader.failure.empty()) {
          if (err) *err = reader.failure;
          return nullptr;
        }
        if (file.empty())
          reader.Warn("Texture: " + (why.empty() ? t : why), "import.texture_unresolved", source);
        else
          maps.push_back(ia::Json{{"input", "diffuseColor"},
                                  {"file", file},
                                  {"color", true},
                                  {"scale", ia::Json::array({1.0, 1.0})},
                                  {"offset", ia::Json::array({0.0, 0.0})},
                                  {"clamp", false}});
      }
      j["maps"] = std::move(maps);
      mats.push_back(std::move(j));
    }
    result.payload = ia::Json{{"materials", std::move(mats)}};
    if (!ia::GatherTextures(reader, &result, err)) return nullptr;
    material_paths = AuthorImportMaterials(layer.get(), result.payload["materials"]);
    RetainImportAssets(result, layer.get());
  }
  auto material_of_sg = [&](int32_t sg) -> std::string {
    auto it = b.sg_material.find(sg);
    if (it == b.sg_material.end() || size_t(it->second) >= material_paths.size()) return std::string();
    return material_paths[size_t(it->second)];
  };

  const double deg = maya_degrees_per_angle_unit(s);
  size_t mesh_count = 0, skipped_meshes = 0, holes = 0;
  char merr[256];

  // Author shape `si` onto prim p (already defined with the right type).
  auto author_shape = [&](PrimSpec* p, const std::string& path, int32_t si) -> bool {
    const maya_node& n = s->nodes[si];
    if (TypeIs(n, "mesh")) {
      maya_mesh m;
      if (maya_mesh_decode(s, &n, &m, merr, sizeof(merr)) != 0) {
        reader.Warn(std::string("Maya: mesh '") + n.name + "': " + merr, "maya.mesh", source);
        ++skipped_meshes;
        return false;
      }
      ++mesh_count;
      holes += size_t(m.holes_dropped);
      std::vector<float> pts(m.points, m.points + 3 * m.point_count);
      Set(p, "points", Value::MakeFloatCompArray(std::move(pts), TypeId::Point3f, 3), "point3f[]");
      Set(p, "faceVertexCounts",
          Value::MakeIntArray(std::vector<int32_t>(m.face_counts, m.face_counts + m.face_count)), "int[]");
      Set(p, "faceVertexIndices",
          Value::MakeIntArray(std::vector<int32_t>(m.face_indices, m.face_indices + m.face_vertex_count)), "int[]");
      Set(p, "subdivisionScheme", Value::MakeToken(m.smooth_preview ? "catmullClark" : "none"), "token", true);
      if (maya_attr_number(&n, "ds", 1) != 0) Set(p, "doubleSided", Value(true), "bool", true);
      if (m.crease_count) {
        std::vector<int32_t> idx(m.crease_edges, m.crease_edges + 2 * m.crease_count);
        Set(p, "creaseIndices", Value::MakeIntArray(std::move(idx)), "int[]");
        Set(p, "creaseLengths", Value::MakeIntArray(std::vector<int32_t>(m.crease_count, 2)), "int[]");
        Set(p, "creaseSharpnesses",
            Value::MakeFloatArray(std::vector<float>(m.crease_values, m.crease_values + m.crease_count)), "float[]");
      }
      if (m.corner_count) {
        Set(p, "cornerIndices",
            Value::MakeIntArray(std::vector<int32_t>(m.corner_vertices, m.corner_vertices + m.corner_count)), "int[]");
        Set(p, "cornerSharpnesses",
            Value::MakeFloatArray(std::vector<float>(m.corner_values, m.corner_values + m.corner_count)), "float[]");
      }
      std::set<std::string> uv_names{"st"};
      bool first = true;
      for (size_t k = 0; k < m.uv_set_count; ++k) {
        const maya_uv_set& u = m.uv_sets[k];
        if (!u.indices || !u.uv_count) continue;
        std::vector<float> uv(u.uvs, u.uvs + 2 * u.uv_count);
        std::vector<int32_t> ix(u.indices, u.indices + m.face_vertex_count);
        bool missing = false;
        for (int32_t& i : ix)
          if (i < 0) i = int32_t(u.uv_count), missing = true;
        if (missing) uv.insert(uv.end(), {0.0f, 0.0f});
        const std::string pv = "primvars:" + (first ? std::string("st") : Unique(&uv_names, u.name, "uv"));
        first = false;
        Set(p, pv, Value::MakeFloatCompArray(std::move(uv), TypeId::Texcoord2f, 2), "texCoord2f[]");
        Interpolation(p, pv, "faceVarying");
        Set(p, pv + ":indices", Value::MakeIntArray(std::move(ix)), "int[]");
      }
      // material binding: whole object, or per-face object groups
      auto whole = b.shape_sg.find(si);
      auto groups = b.shape_group_sg.find(si);
      std::map<std::string, std::vector<int32_t>> faces;  // material -> faces
      if (groups != b.shape_group_sg.end()) {
        for (const auto& g : groups->second) {
          const std::string mat = material_of_sg(g.second);
          if (mat.empty()) continue;
          const std::string gcl = "iog[0].og[" + std::to_string(g.first) + "].gcl";
          const maya_attr* a = maya_node_attr(&n, gcl.c_str());
          int32_t* ranges = nullptr;
          const long nr = maya_component_ranges(a, 'f', &ranges);
          for (long r = 0; r < nr; ++r) {
            int32_t x = ranges[2 * r], y = ranges[2 * r + 1];
            if (y < 0) y = int32_t(m.face_count) - 1;
            for (int32_t f = x; f <= y && size_t(f) < m.face_count; ++f) faces[mat].push_back(f);
          }
          std::free(ranges);
        }
      }
      const std::string whole_mat = whole != b.shape_sg.end() ? material_of_sg(whole->second) : std::string();
      maya_mesh_free(&m);
      if (!faces.empty()) {
        std::set<std::string> used;
        for (auto& f : faces) {
          std::sort(f.second.begin(), f.second.end());
          f.second.erase(std::unique(f.second.begin(), f.second.end()), f.second.end());
          const std::string mname = f.first.substr(f.first.rfind('/') + 1);
          PrimSpec* subset = Define(layer.get(), path + "/" + Unique(&used, mname, "subset"), "GeomSubset");
          if (!subset) continue;
          Set(subset, "elementType", Value::MakeToken("face"), "token", true);
          Set(subset, "familyName", Value::MakeToken("materialBind"), "token", true);
          Set(subset, "indices", Value::MakeIntArray(f.second), "int[]");
          BindMaterial(subset, f.first);
        }
        p = layer->prim_at_path_mutable(path);
        if (p) {
          Set(p, "subsetFamily:materialBind:familyType", Value::MakeToken("nonOverlapping"), "token", true);
          if (!whole_mat.empty()) BindMaterial(p, whole_mat);
        }
      } else if (!whole_mat.empty()) {
        BindMaterial(p, whole_mat);
      }
      return true;
    }
    if (TypeIs(n, "camera")) {
      const bool ortho = maya_attr_number(&n, "o", 0) != 0;
      double cap[2] = {1.41732, 0.94488};
      if (maya_attr_numbers(&n, "cap", cap, 2) < 2) {
        cap[0] = maya_attr_number(&n, "hfa", cap[0]);
        cap[1] = maya_attr_number(&n, "vfa", cap[1]);
      }
      double fio[2] = {0, 0};
      if (maya_attr_numbers(&n, "fio", fio, 2) < 2) {
        fio[0] = maya_attr_number(&n, "hfo", 0);
        fio[1] = maya_attr_number(&n, "vfo", 0);
      }
      Set(p, "projection", Value::MakeToken(ortho ? "orthographic" : "perspective"), "token");
      Set(p, "focalLength", Value(F(maya_attr_number(&n, "fl", 35.0))), "float");
      if (ortho) {
        const double ow = maya_attr_number(&n, "ow", 30.0);  // scene units
        Set(p, "horizontalAperture", Value(F(ow * 10.0)), "float");
        Set(p, "verticalAperture", Value(F(ow * 10.0 * cap[1] / (cap[0] > 0 ? cap[0] : 1))), "float");
      } else {
        Set(p, "horizontalAperture", Value(F(cap[0] * 25.4)), "float");
        Set(p, "verticalAperture", Value(F(cap[1] * 25.4)), "float");
      }
      if (fio[0] != 0) Set(p, "horizontalApertureOffset", Value(F(fio[0] * 25.4)), "float");
      if (fio[1] != 0) Set(p, "verticalApertureOffset", Value(F(fio[1] * 25.4)), "float");
      Set(p, "clippingRange",
          Value::MakeFloat2(F(maya_attr_number(&n, "ncp", 0.1)), F(maya_attr_number(&n, "fcp", 10000.0))),
          "float2");
      return true;
    }
    if (IsLight(n)) {
      double cl[3] = {1, 1, 1};
      maya_attr_numbers(&n, "cl", cl, 3);
      Set(p, "inputs:intensity", Value(F(maya_attr_number(&n, "in", 1.0))), "float");
      Set(p, "inputs:color", Value::MakeColor3f(F(cl[0]), F(cl[1]), F(cl[2])), "color3f");
      if (TypeIs(n, "pointLight") || TypeIs(n, "spotLight")) {
        Set(p, "treatAsPoint", Value(true), "bool");
        Set(p, "inputs:radius", Value(0.0f), "float");
      }
      if (TypeIs(n, "spotLight")) {
        const double cone = maya_attr_number(&n, "ca", 40.0 / deg) * deg;  // full angle
        const double pen = maya_attr_number(&n, "pa", 0.0) * deg;
        p->meta().apiSchemas().push_back("ShapingAPI");
        p->meta().apiSchemasQualifier() = "prepend";
        p->meta().setApiSchemasAuthored();
        const double half = cone * 0.5 + std::max(pen, 0.0);
        Set(p, "inputs:shaping:cone:angle", Value(F(half)), "float");
        Set(p, "inputs:shaping:cone:softness",
            Value(F(half > 0 ? std::min(std::fabs(pen) / half, 1.0) : 0.0)), "float");
      }
      if (TypeIs(n, "areaLight")) {  // a 2x2 unit square in local XY
        Set(p, "inputs:width", Value(2.0f), "float");
        Set(p, "inputs:height", Value(2.0f), "float");
      }
      return true;
    }
    return true;  // locator etc.: the Xform alone
  };
  auto shape_type = [&](const maya_node& n) -> const char* {
    if (TypeIs(n, "mesh")) return "Mesh";
    if (TypeIs(n, "camera")) return "Camera";
    if (TypeIs(n, "directionalLight")) return "DistantLight";
    if (TypeIs(n, "pointLight") || TypeIs(n, "spotLight")) return "SphereLight";
    if (TypeIs(n, "areaLight")) return "RectLight";
    if (TypeIs(n, "ambientLight")) return "DomeLight";
    return nullptr;
  };
  auto usable_shape = [&](int32_t c) {
    const maya_node& n = s->nodes[c];
    if (!shape_type(n)) return false;
    if (maya_attr_number(&n, "io", 0) != 0) return false;  // intermediate object
    return true;
  };
  auto is_startup_camera = [&](int32_t t) {
    const char* nm = s->nodes[t].name;
    const bool std_name =
        !std::strcmp(nm, "persp") || !std::strcmp(nm, "top") || !std::strcmp(nm, "front") || !std::strcmp(nm, "side");
    if (!std_name && !s->nodes[t].shared) return false;
    for (int32_t c : b.children[size_t(t)])
      if (TypeIs(s->nodes[c], "camera")) return true;
    return false;
  };
  auto author_visibility = [&](PrimSpec* p, const maya_node& n) {
    if (maya_attr_number(&n, "v", 1) == 0) Set(p, "visibility", Value::MakeToken("invisible"), "token");
  };
  auto author_xform = [&](PrimSpec* p, const maya_node& n) {
    double m[16];
    maya_transform_matrix(s, &n, m);
    const bool identity = m[0] == 1 && m[5] == 1 && m[10] == 1 && m[15] == 1 && m[1] == 0 && m[2] == 0 &&
                          m[3] == 0 && m[4] == 0 && m[6] == 0 && m[7] == 0 && m[8] == 0 && m[9] == 0 &&
                          m[11] == 0 && m[12] == 0 && m[13] == 0 && m[14] == 0;
    if (identity) return;
    p->upsert_property("xformOp:transform", Value::MakeMatrix4d(m), 0);
    p->set_property_type_name("xformOp:transform", "matrix4d");
    Set(p, "xformOpOrder", Value::MakeTokenArray(std::vector<std::string>{"xformOp:transform"}), "token[]", true);
  };

  // Instanced shapes: authored once as a class under /World/Prototypes.
  std::map<int32_t, std::string> prototype_path;
  std::set<std::string> used_prototypes;
  auto prototype_of = [&](int32_t si) -> std::string {
    auto it = prototype_path.find(si);
    if (it != prototype_path.end()) return it->second;
    if (used_prototypes.empty()) {
      PrimSpec* scope = Define(layer.get(), "/World/Prototypes", "Scope");
      if (scope) scope->set_specifier(PrimSpecifier::Class);
    }
    const std::string path = "/World/Prototypes/" + Unique(&used_prototypes, s->nodes[si].name, "shape");
    PrimSpec* p = Define(layer.get(), path, shape_type(s->nodes[si]));
    std::string out;
    if (p) {
      p->set_specifier(PrimSpecifier::Class);
      if (author_shape(p, path, si)) out = path;
    }
    prototype_path[si] = out;
    return out;
  };

  // DAG walk (explicit stack): (node, parent prim path, sibling name set).
  struct Item {
    int32_t node;
    std::string parent_path;
    size_t depth;
  };
  std::map<std::string, std::set<std::string>> used_names;  // per parent path
  std::vector<Item> stack;
  // DAG grouping nodes: transforms/joints, and any other node with DAG
  // children (e.g. an unmapped binary node type)
  auto transform_like = [&](int32_t i) {
    const maya_node& n = s->nodes[i];
    return IsTransform(n) || (!IsShape(n) && !b.children[size_t(i)].empty());
  };
  for (size_t i = nn; i-- > 0;) {
    const maya_node& n = s->nodes[i];
    if (n.parent >= 0 || b.parent_count[i] > 0) continue;
    if (transform_like(int32_t(i))) stack.push_back({int32_t(i), "/World", 0});
  }
  size_t camera_count = 0, light_count = 0, prim_count = 0;
  while (!stack.empty()) {
    Item it = stack.back();
    stack.pop_back();
    if (it.depth > 512) {
      reader.Warn("Maya: DAG deeper than 512 levels truncated", "maya.depth", source);
      continue;
    }
    const maya_node& n = s->nodes[it.node];
    std::set<std::string>& used = used_names[it.parent_path];
    if (transform_like(it.node)) {
      if (is_startup_camera(it.node)) continue;
      // merge a single (non-instanced) shape child into the transform prim
      std::vector<int32_t> shapes, others;
      for (int32_t c : b.children[size_t(it.node)]) {
        if (IsShape(s->nodes[c]))
          shapes.push_back(c);
        else
          others.push_back(c);
      }
      std::vector<int32_t> usable;
      for (int32_t c : shapes)
        if (usable_shape(c)) usable.push_back(c);
      int32_t merged = -1;
      if (usable.size() == 1 && b.parent_count[size_t(usable[0])] == 1) merged = usable[0];
      const std::string path = it.parent_path + "/" + Unique(&used, n.name, "xform");
      PrimSpec* p = Define(layer.get(), path, merged >= 0 ? shape_type(s->nodes[merged]) : "Xform");
      if (!p) continue;
      ++prim_count;
      if (Identifier(n.name) != n.name) p->meta().displayName() = n.name;
      author_xform(p, n);
      author_visibility(p, n);
      if (merged >= 0) {
        const maya_node& sn = s->nodes[merged];
        camera_count += TypeIs(sn, "camera");
        light_count += IsLight(sn);
        if (!author_shape(p, path, merged)) {
          // undecodable mesh: keep the transform as an Xform
          layer->prim_at_path_mutable(path)->set_type_name("Xform");
        }
        p = layer->prim_at_path_mutable(path);
        if (p) author_visibility(p, sn);
      } else {
        std::set<std::string>& child_used = used_names[path];
        for (int32_t c : usable) {
          const maya_node& sn = s->nodes[c];
          const std::string cpath = path + "/" + Unique(&child_used, sn.name, "shape");
          if (b.parent_count[size_t(c)] > 1) {
            const std::string proto = prototype_of(c);
            if (proto.empty()) continue;
            PrimSpec* q = Define(layer.get(), cpath, shape_type(sn));
            if (!q) continue;
            q->meta().references.push_back("<" + proto + ">");
            q->meta().instanceable = true;
            q->meta().instanceable_authored = true;
          } else {
            PrimSpec* q = Define(layer.get(), cpath, shape_type(sn));
            if (!q) continue;
            if (!author_shape(q, cpath, c)) {
              q = layer->prim_at_path_mutable(cpath);
              if (q) q->set_type_name("Xform");
            }
            q = layer->prim_at_path_mutable(cpath);
            if (q) author_visibility(q, sn);
          }
          camera_count += TypeIs(sn, "camera");
          light_count += IsLight(sn);
        }
      }
      for (size_t k = others.size(); k-- > 0;) stack.push_back({others[k], path, it.depth + 1});
    }
  }
  if (holes)
    reader.Warn("Maya: " + std::to_string(holes) + " face hole(s) dropped (holes are not supported)", "maya.holes",
                source);
  if (skipped_meshes)
    reader.Warn("Maya: " + std::to_string(skipped_meshes) + " mesh(es) without stored geometry skipped",
                "maya.mesh_history", source);
  (void)camera_count;
  (void)light_count;
  (void)prim_count;
  if (warn) *warn += reader.warnings;
  session.Succeed();
  return layer;
}

std::shared_ptr<Layer> LoadMayaLayerFromFile(const std::string& source, const ia::Options& options,
                                             std::string* warn, std::string* err) {
  auto effective = options;
  ia::ImportSession session(&effective, source, "maya", err);
  ia::Reader reader(effective);
  ia::MappedAsset asset;
  std::string resolved;
  if (!reader.Map(source, "", &asset, &resolved, err)) return nullptr;
  auto layer = LoadMayaLayerFromMemory(resolved, asset.data(), asset.size(), effective, warn, err);
  if (layer) session.Succeed();
  return layer;
}

}  // namespace lightusd
