// SPDX-License-Identifier: Apache-2.0
// FBX -> USD layer through LightUSD's own FBX parser (usdFBX,
// src/reader/fbx). Meshes are authored in world space at bind time under
// /World/Geometry (unskinned meshes with animated node transforms keep
// geometry-space points and an animated xformOp:transform), skeletons and
// animation through reader/skel-author.
#include "fbx-reader.hh"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <functional>
#include <map>
#include <set>

#include "reader/fbx/fbx-parse.hh"
#include "reader/fbx/fbx-scene.hh"
#include "reader/obj-reader.hh"

namespace lightusd {
namespace {
using skel::Mat;

// Parent-relative transforms: L = W_joint * inverse(W_parent) (row vectors).
std::vector<Mat> Locals(const std::vector<Mat>& worlds, const std::vector<int>& parent) {
  std::vector<Mat> out(worlds.size());
  for (size_t i = 0; i < worlds.size(); ++i) {
    if (parent[i] < 0) {
      out[i] = worlds[i];
      continue;
    }
    Mat inv;
    if (!skel::Invert(worlds[size_t(parent[i])], &inv)) inv = skel::Identity();
    out[i] = skel::Mul(worlds[i], inv);
  }
  return out;
}

void TransformPoint(const Mat& m, const double* p, float* out) {
  for (int c = 0; c < 3; ++c)
    out[c] = fbx::SatFloat(p[0] * m[size_t(c)] + p[1] * m[size_t(4 + c)] + p[2] * m[size_t(8 + c)] + m[size_t(12 + c)]);
}
void TransformDir(const Mat& m, const double* p, double* out) {
  for (int c = 0; c < 3; ++c)
    out[c] = p[0] * m[size_t(c)] + p[1] * m[size_t(4 + c)] + p[2] * m[size_t(8 + c)];
}
// Normal matrix (inverse transpose of the linear part), as a Mat.
Mat NormalMatrix(const Mat& m) {
  Mat inv;
  if (!skel::Invert(m, &inv)) return skel::Identity();
  Mat n = skel::Identity();
  for (int i = 0; i < 3; ++i)
    for (int j = 0; j < 3; ++j) n[size_t(4 * i + j)] = inv[size_t(4 * j + i)];
  return n;
}

void Set(PrimSpec* p, const std::string& name, Value value, const std::string& type,
         bool uniform = false) {
  p->upsert_property(name, std::move(value), uniform ? PropSlot::kFlagUniform : 0);
  p->set_property_type_name(name, type);
}
void Interpolation(PrimSpec* p, const std::string& name, const std::string& value,
                   int elements = 1) {
  auto& m = p->ensure_property_meta(name);
  m.interpolation = value;
  m.elementSize = elements;
  m.authored |= PropMeta::kInterpolation | PropMeta::kElementSize;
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

struct ReadOptions {
  std::string take;
  bool with_meshes = true;
  size_t max_frames = 100000, max_memory = SIZE_MAX, max_depth = 64;
  // Called between phases and per mesh/frame batch; false cancels.
  std::function<bool(const char*, size_t)> progress;
};

std::string ChildString(const fbx::Scene& sc, uint32_t obj, const char* name) {
  const uint32_t n = sc.Child(obj, name);
  const fbx::Property* p = n == UINT32_MAX ? nullptr : sc.doc->Prop(n, 0);
  return p && p->IsString() ? std::string(p->data) : std::string();
}

// Material properties and textures (FBX Phong/Lambert, Blender, Maya and
// 3ds Max PBR conventions). False only on budget/decoding errors.
bool ReadMaterial(const fbx::Scene& sc, uint32_t mo, FBXMaterial* out,
                  std::map<uint32_t, std::shared_ptr<const std::vector<uint8_t>>>* videos,
                  std::vector<std::pair<std::string, std::string>>* notes, std::string* err) {
  out->name = sc.objects[mo].name;
  const bool blender = sc.settings.creator.find("Blender") != std::string::npos;
  double v[3];
  if (sc.PropVec3(mo, "DiffuseColor", v) || sc.PropVec3(mo, "Diffuse", v)) {
    const double f = sc.PropNumber(mo, "DiffuseFactor", 1.0);
    for (int k = 0; k < 3; ++k) out->diffuse[k] = fbx::SatFloat(v[k] * f);
  }
  if (sc.FindProp(mo, "Opacity") != UINT32_MAX) {
    out->opacity = fbx::SatFloat(sc.PropNumber(mo, "Opacity", 1.0));
  } else if (sc.FindProp(mo, "TransparencyFactor") != UINT32_MAX) {
    out->opacity = fbx::SatFloat(std::min(1.0, std::max(0.0, 1.0 - sc.PropNumber(mo, "TransparencyFactor", 0.0))));
  }
  if (sc.PropVec3(mo, "EmissiveColor", v) || sc.PropVec3(mo, "Emissive", v)) {
    const double f = sc.PropNumber(mo, "EmissiveFactor", 1.0);
    for (int k = 0; k < 3; ++k) out->emissive[k] = fbx::SatFloat(v[k] * f);
  }
  if (blender) {
    // Blender's exporter: ReflectionFactor = metallic,
    // Shininess = ((1 - roughness) * 10)^2.
    out->has_metallic = sc.FindProp(mo, "ReflectionFactor") != UINT32_MAX;
    out->metallic = fbx::SatFloat(sc.PropNumber(mo, "ReflectionFactor", 0.0));
    if (sc.FindProp(mo, "Shininess") != UINT32_MAX || sc.FindProp(mo, "ShininessExponent") != UINT32_MAX) {
      const double sh = sc.PropNumber(mo, "Shininess", sc.PropNumber(mo, "ShininessExponent", 20.0));
      out->has_roughness = true;
      out->roughness = fbx::SatFloat(std::min(1.0, std::max(0.0, 1.0 - std::sqrt(std::max(0.0, sh)) / 10.0)));
    }
  } else {
    std::string model = ChildString(sc, mo, "ShadingModel");
    for (char& c : model) c = char(std::tolower(static_cast<unsigned char>(c)));
    if (model == "phong" && sc.FindProp(mo, "ShininessExponent") != UINT32_MAX) {
      // Phong exponent -> GGX-like roughness
      const double n = std::max(0.0, sc.PropNumber(mo, "ShininessExponent", 20.0));
      out->has_roughness = true;
      out->roughness = fbx::SatFloat(std::sqrt(2.0 / (n + 2.0)));
    }
  }
  // PBR conventions (Maya standardSurface, 3ds Max Physical)
  for (const char* n : {"Maya|baseColor", "Maya|base_color", "3dsMax|Parameters|base_color"})
    if (sc.PropVec3(mo, n, v)) {
      for (int k = 0; k < 3; ++k) out->diffuse[k] = fbx::SatFloat(v[k]);
      break;
    }
  auto pbr_scalar = [&](std::initializer_list<const char*> names, bool* has, float* dst) {
    for (const char* n : names)
      if (sc.FindProp(mo, n) != UINT32_MAX) {
        *has = true;
        *dst = fbx::SatFloat(sc.PropNumber(mo, n, *dst));
        return;
      }
  };
  pbr_scalar({"Maya|metalness", "Maya|metallic", "3dsMax|Parameters|metalness"}, &out->has_metallic,
             &out->metallic);
  pbr_scalar({"Maya|specularRoughness", "Maya|roughness", "3dsMax|Parameters|roughness"}, &out->has_roughness,
             &out->roughness);

  // textures connected to material properties
  for (uint32_t k : sc.children[mo]) {
    const fbx::Connection& c = sc.connections[k];
    const fbx::Object& src = sc.objects[c.child];
    if (c.prop.empty()) continue;
    uint32_t tex = c.child;
    if (src.cls == "LayeredTexture") {
      const auto layers = sc.Sources(c.child, "Texture");
      notes->push_back({"fbx.layered_texture", "layered texture on '" + out->name + "." + std::string(c.prop) +
                                                   "': only the first layer is used"});
      if (layers.empty()) continue;
      tex = layers[0];
    } else if (src.cls != "Texture") {
      continue;
    }
    const std::string prop(c.prop);
    static const std::pair<const char*, const char*> kInputs[] = {
        {"DiffuseColor", "diffuseColor"},
        {"Diffuse", "diffuseColor"},
        {"Maya|baseColor", "diffuseColor"},
        {"Maya|TEX_color_map", "diffuseColor"},
        {"3dsMax|Parameters|base_color_map", "diffuseColor"},
        {"NormalMap", "normal"},
        {"Maya|normalCamera", "normal"},
        {"Maya|TEX_normal_map", "normal"},
        {"EmissiveColor", "emissiveColor"},
        {"Maya|emissionColor", "emissiveColor"},
        {"Maya|TEX_emissive_map", "emissiveColor"},
        {"ReflectionFactor", "metallic"},
        {"Maya|metalness", "metallic"},
        {"Maya|TEX_metallic_map", "metallic"},
        {"3dsMax|Parameters|metalness_map", "metallic"},
        {"Maya|specularRoughness", "roughness"},
        {"Maya|TEX_roughness_map", "roughness"},
        {"3dsMax|Parameters|roughness_map", "roughness"},
    };
    std::string input;
    for (const auto& kv : kInputs)
      if (prop == kv.first) input = kv.second;
    if (prop == "ReflectionFactor" && !blender) input.clear();
    if (input.empty()) {
      notes->push_back({"fbx.texture_property",
                        "texture on material property '" + prop + "' of '" + out->name + "' is not connected"});
      continue;
    }
    FBXTexture t;
    t.input = input;
    t.property = prop;
    t.color = input == "diffuseColor" || input == "emissiveColor";
    t.relative = ChildString(sc, tex, "RelativeFilename");
    t.absolute = ChildString(sc, tex, "FileName");
    if (t.absolute.empty()) t.absolute = ChildString(sc, tex, "Filename");
    t.uv_set = sc.PropString(tex, "UVSet");
    double tr[3] = {0, 0, 0}, scl[3] = {1, 1, 1};
    sc.PropVec3(tex, "Translation", tr);
    sc.PropVec3(tex, "Scaling", scl);
    t.offset[0] = fbx::SatFloat(tr[0]);
    t.offset[1] = fbx::SatFloat(tr[1]);
    t.scale[0] = fbx::SatFloat(scl[0]);
    t.scale[1] = fbx::SatFloat(scl[1]);
    t.clamp = sc.PropNumber(tex, "WrapModeU", 0) == 1 || sc.PropNumber(tex, "WrapModeV", 0) == 1;
    for (uint32_t vid : sc.Sources(tex, "Video")) {
      if (t.relative.empty()) t.relative = ChildString(sc, vid, "RelativeFilename");
      if (t.absolute.empty()) t.absolute = ChildString(sc, vid, "Filename");
      auto cached = videos->find(vid);
      if (cached != videos->end()) {
        t.embedded = cached->second;
        break;
      }
      const uint32_t content = sc.Child(vid, "Content");
      if (content == UINT32_MAX) continue;
      auto bytes = std::make_shared<std::vector<uint8_t>>();
      // binary: one R property; ASCII: base64 string(s)
      for (uint32_t q = 0; q < sc.doc->nodes[content].num_props; ++q) {
        const fbx::Property* p = sc.doc->Prop(content, q);
        std::vector<uint8_t> part;
        if (!p || !sc.doc->Bytes(*p, &part, err)) return false;
        bytes->insert(bytes->end(), part.begin(), part.end());
      }
      if (!bytes->empty()) {
        t.embedded = bytes;
        (*videos)[vid] = bytes;
      }
      break;
    }
    out->maps.push_back(std::move(t));
  }
  return true;
}

bool ReadFBX(const uint8_t* data, size_t size, const ReadOptions& ro, FBXScene* out, std::string* warn,
             std::string* err) {
  *out = FBXScene{};
  fbx::Document doc;
  fbx::Limits limits;
  limits.max_memory = ro.max_memory;
  limits.max_depth = ro.max_depth;
  if (!fbx::Parse(data, size, limits, &doc, err)) return false;
  auto proceed = [&](const char* phase) {
    if (ro.progress && !ro.progress(phase, doc.used())) {
      if (err) *err = "Import cancelled";
      return false;
    }
    return true;
  };
  auto charge = [&](double bytes) {
    if (!(bytes >= 0) || bytes > double(SIZE_MAX / 2) || !doc.Charge(size_t(bytes), err)) {
      if (err) *err = "FBX: memory limit exceeded";
      return false;
    }
    return true;
  };
  if (!proceed("parse")) return false;
  fbx::Scene sc;
  if (!sc.Build(doc, err)) return false;
  const size_t nm = sc.models.size();

  // Joints: bone nodes and skin-cluster bones, parents first (DFS order).
  std::vector<char> is_joint(nm, 0);
  for (size_t i = 0; i < nm; ++i) is_joint[i] = sc.models[i].bone;
  struct SkinInfo {
    uint32_t skin = 0;
    std::vector<uint32_t> clusters;
    std::vector<int> bone;  // model index per cluster (-1)
  };
  auto skin_of = [&](uint32_t geom, SkinInfo* s) {
    for (uint32_t d : sc.Sources(geom, "Deformer"))
      if (sc.objects[d].sub == "Skin") {
        s->skin = d;
        for (uint32_t c : sc.Sources(d, "Deformer"))
          if (sc.objects[c].sub == "Cluster") {
            s->clusters.push_back(c);
            int bm = -1;
            for (uint32_t b : sc.Sources(c, "Model")) {
              bm = sc.model_of[b];
              break;
            }
            s->bone.push_back(bm);
          }
        return true;
      }
    return false;
  };
  for (size_t i = 0; i < nm; ++i) {
    if (sc.models[i].geometry < 0) continue;
    SkinInfo s;
    if (!skin_of(uint32_t(sc.models[i].geometry), &s)) continue;
    for (int b : s.bone)
      if (b >= 0) is_joint[size_t(b)] = 1;
  }
  std::vector<int> joint_model;  // model index per joint
  std::vector<int> joint_of(nm, -1);
  {
    // roots in scene-root connection order, then any other parentless model
    std::vector<int> roots;
    std::vector<char> seen(nm, 0);
    for (uint32_t k : sc.root_children) {
      const int m = sc.model_of[sc.connections[k].child];
      if (m >= 0 && sc.models[size_t(m)].parent < 0 && !seen[size_t(m)]) {
        roots.push_back(m);
        seen[size_t(m)] = 1;
      }
    }
    for (size_t i = 0; i < nm; ++i)
      if (sc.models[i].parent < 0 && !seen[i]) roots.push_back(int(i));
    std::vector<int> stack(roots.rbegin(), roots.rend());
    while (!stack.empty()) {
      const int n = stack.back();
      stack.pop_back();
      if (is_joint[size_t(n)] && joint_of[size_t(n)] < 0) {
        int parent = -1;
        for (int a = sc.models[size_t(n)].parent; a >= 0; a = sc.models[size_t(a)].parent)
          if (joint_of[size_t(a)] >= 0) {
            parent = joint_of[size_t(a)];
            break;
          }
        joint_of[size_t(n)] = int(joint_model.size());
        joint_model.push_back(n);
        out->skeleton.names.push_back(sc.objects[sc.models[size_t(n)].object].name);
        out->skeleton.parent.push_back(parent);
      }
      const auto& ch = sc.models[size_t(n)].children;
      for (size_t c = ch.size(); c-- > 0;) stack.push_back(ch[c]);
    }
  }
  const size_t nj = joint_model.size();
  std::vector<Mat> node_world, geom_world;
  sc.Evaluate(nullptr, 0, &node_world, &geom_world);
  std::vector<Mat> rest_world(nj);
  for (size_t j = 0; j < nj; ++j) rest_world[j] = node_world[size_t(joint_model[j])];
  out->skeleton.rest = Locals(rest_world, out->skeleton.parent);
  out->skeleton.bind = rest_world;
  std::vector<char> bound(nj, 0);

  // Animation stack (needed early: animated node transforms).
  const std::vector<uint32_t> stacks = sc.Stacks();
  int stack_sel = -1;
  for (uint32_t s : stacks)
    if (ro.take.empty() || sc.objects[s].name == ro.take) {
      stack_sel = int(s);
      break;
    }
  if (!ro.take.empty() && stack_sel < 0 && warn) *warn += "FBX: animation '" + ro.take + "' not found\n";
  std::vector<fbx::AnimProp> anim;
  if (stack_sel >= 0 && !sc.Animation(uint32_t(stack_sel), &anim, err)) return false;
  std::vector<char> animated(nm, 0);  // node transform animated (self or ancestor)
  for (const auto& a : anim) {
    const int m = a.object < sc.model_of.size() ? sc.model_of[a.object] : -1;
    if (m >= 0 && (a.prop == "Lcl Translation" || a.prop == "Lcl Rotation" || a.prop == "Lcl Scaling"))
      animated[size_t(m)] = 1;
  }
  for (size_t i = 0; i < nm; ++i)
    for (int a = sc.models[i].parent; a >= 0 && !animated[i]; a = sc.models[size_t(a)].parent)
      if (animated[size_t(a)]) animated[i] = 1;

  const bool blender_binary = doc.binary && sc.settings.creator.find("Blender") != std::string::npos;
  struct Channel {
    uint32_t object;
    double scale;
  };
  std::vector<Channel> blend_channels;  // parallel to animation.blend_shapes
  std::vector<float> blend_default;
  std::vector<std::pair<int, size_t>> animated_meshes;  // (model, FBXMesh) with xform samples
  std::map<uint32_t, int> material_index;               // material object -> FBXScene::materials
  std::map<uint32_t, std::shared_ptr<const std::vector<uint8_t>>> videos;
  for (size_t mi = 0; mi < nm; ++mi) {
    const fbx::Model& model = sc.models[mi];
    if (model.geometry < 0) continue;
    const uint32_t geom = uint32_t(model.geometry);
    const Mat& g2w = geom_world[mi];
    SkinInfo skin;
    const bool skinned = skin_of(geom, &skin);
    // geometry -> bone per cluster (row form): geometry_to_node * Transform
    Mat g2n = skel::Identity();
    {
      Mat n_inv;
      if (skel::Invert(node_world[mi], &n_inv)) g2n = skel::Mul(g2w, n_inv);
    }
    for (size_t c = 0; c < skin.clusters.size(); ++c) {
      const uint32_t cl = skin.clusters[c];
      std::vector<double> tm, tl;
      if (!doc.Doubles(sc.Child(cl, "Transform"), &tm, err) || !doc.Doubles(sc.Child(cl, "TransformLink"), &tl, err))
        return false;
      Mat mesh_to_bone{};
      bool zero = true;
      if (tm.size() >= 16)
        for (size_t k = 0; k < 16; ++k) {
          mesh_to_bone[k] = tm[k];
          zero &= tm[k] == 0;
        }
      if (zero) {
        // derive from the bind pose (TransformLink, in target space)
        if (tl.size() < 16) continue;
        Mat link, inv;
        for (size_t k = 0; k < 16; ++k) link[k] = tl[k];
        link = skel::Mul(link, sc.settings.axis);
        if (!skel::Invert(link, &inv)) continue;
        mesh_to_bone = skel::Mul(node_world[mi], inv);
      }
      const Mat g2b = skel::Mul(g2n, mesh_to_bone);
      const int b = skin.bone[c];
      const int j = b >= 0 ? joint_of[size_t(b)] : -1;
      if (j < 0 || bound[size_t(j)]) continue;
      Mat inv;
      if (!skel::Invert(g2b, &inv)) continue;
      // bind = geometry_to_world * inverse(geometry_to_bone) (column form)
      out->skeleton.bind[size_t(j)] = skel::Mul(inv, g2w);
      bound[size_t(j)] = 1;
    }
    if (!ro.with_meshes) continue;
    if (!proceed("mesh")) return false;
    fbx::MeshGeom geo;
    if (!sc.ReadMesh(geom, &geo, err)) return false;
    FBXMesh m;
    m.name = sc.objects[model.object].name;
    const size_t np = geo.points.size() / 3;
    const bool xform_anim = animated[mi] && !skinned && stack_sel >= 0;
    const Mat bake = xform_anim ? skel::Identity() : g2w;
    if (xform_anim) animated_meshes.push_back({int(mi), out->meshes.size()});
    if (!charge(4.0 * double(geo.points.size()))) return false;
    m.points.resize(geo.points.size());
    for (size_t v = 0; v < np; ++v) TransformPoint(bake, &geo.points[3 * v], &m.points[3 * v]);
    m.counts = std::move(geo.counts);
    m.indices = std::move(geo.indices);
    if (geo.has_normals) {
      const Mat nmat = NormalMatrix(bake);
      const size_t nn = geo.normals.values.size() / 3;
      if (!charge(4.0 * 3 * double(nn))) return false;
      m.normals.resize(3 * nn);
      for (size_t k = 0; k < nn; ++k) {
        double n[3];
        TransformDir(nmat, &geo.normals.values[3 * k], n);
        const double len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        if (len > 0) n[0] /= len, n[1] /= len, n[2] /= len;
        for (size_t c = 0; c < 3; ++c) m.normals[3 * k + c] = fbx::SatFloat(n[c]);
      }
      m.normal_indices = std::move(geo.normals.indices);
    }
    for (size_t u = 0; u < geo.uvs.size(); ++u) {
      std::vector<float> values(geo.uvs[u].values.begin(), geo.uvs[u].values.end());
      if (u == 0) {
        m.uvs = std::move(values);
        m.uv_indices = std::move(geo.uvs[u].indices);
        m.uv_name = geo.uvs[u].name;
      } else {
        m.extra_uvs.push_back({geo.uvs[u].name, std::move(values), std::move(geo.uvs[u].indices)});
      }
    }
    if (geo.has_colors) {
      m.colors.assign(geo.colors.values.begin(), geo.colors.values.end());
      m.color_indices = std::move(geo.colors.indices);
    }
    // materials (per emitted face)
    if (!model.materials.empty()) {
      m.face_materials.reserve(geo.face_materials.size());
      for (int32_t fm : geo.face_materials) {
        int32_t mat = -1;
        if (fm >= 0 && size_t(fm) < model.materials.size()) {
          const uint32_t mo = model.materials[size_t(fm)];
          auto it = material_index.find(mo);
          if (it == material_index.end()) {
            FBXMaterial fmat;
            if (!ReadMaterial(sc, mo, &fmat, &videos, &out->unsupported, err)) return false;
            it = material_index.emplace(mo, int(out->materials.size())).first;
            out->materials.push_back(std::move(fmat));
          }
          mat = it->second;
        }
        m.face_materials.push_back(mat);
      }
    }
    if (skinned && nj) {
      std::vector<std::vector<std::pair<float, int>>> per(np);
      if (!charge(24.0 * double(np))) return false;
      for (size_t c = 0; c < skin.clusters.size(); ++c) {
        const int b = skin.bone[c];
        const int j = b >= 0 ? joint_of[size_t(b)] : -1;
        if (j < 0) continue;
        std::vector<int64_t> idx;
        std::vector<double> w;
        if (!doc.Ints(sc.Child(skin.clusters[c], "Indexes"), &idx, err) ||
            !doc.Doubles(sc.Child(skin.clusters[c], "Weights"), &w, err))
          return false;
        if (idx.size() != w.size()) {
          out->unsupported.push_back(
              {"fbx.skin_cluster", "cluster '" + sc.objects[skin.clusters[c]].name +
                                       "' has mismatched Indexes/Weights; ignored"});
          continue;
        }
        if (!charge(8.0 * double(idx.size()))) return false;
        for (size_t k = 0; k < idx.size(); ++k)
          if (idx[k] >= 0 && size_t(idx[k]) < np) per[size_t(idx[k])].push_back({fbx::SatFloat(w[k]), j});
      }
      size_t inf = 0;
      for (auto& p : per) {
        std::stable_sort(p.begin(), p.end(),
                         [](const std::pair<float, int>& a, const std::pair<float, int>& b) { return a.first > b.first; });
        inf = std::max(inf, p.size());
      }
      if (!charge(2.0 * 8.0 * double(np) * double(inf))) return false;
      m.influences = int32_t(inf);
      m.joint_indices.assign(np * inf, 0);
      m.joint_weights.assign(np * inf, 0.0f);
      for (size_t v = 0; v < np; ++v) {
        float sum = 0.0f;
        for (size_t k = 0; k < per[v].size(); ++k) {
          m.joint_indices[v * inf + k] = per[v][k].second;
          m.joint_weights[v * inf + k] = per[v][k].first;
          sum += per[v][k].first;
        }
        // UsdSkel expects normalized weights (FBX files often do not store
        // them normalized; DCCs normalize when deforming).
        if (sum > 0.0f)
          for (size_t k = 0; k < inf; ++k) m.joint_weights[v * inf + k] /= sum;
      }
    }
    // Blend shapes: one per channel; its full-weight keyframe is the shape
    // and the others are in-betweens. All share the union of their points.
    for (uint32_t bd : sc.Sources(geom, "Deformer")) {
      if (sc.objects[bd].sub != "BlendShape") continue;
      for (uint32_t ch : sc.Sources(bd, "Deformer")) {
        if (sc.objects[ch].sub != "BlendShapeChannel") continue;
        struct Key {
          uint32_t shape = 0;
          double weight = 1;
          std::vector<int64_t> idx;
          std::vector<double> off, vw;  // offsets, per-offset weights
        };
        std::vector<Key> keys;
        std::vector<double> full;
        if (!doc.Doubles(sc.Child(ch, "FullWeights"), &full, err)) return false;
        for (uint32_t sh : sc.Sources(ch, "Geometry")) {
          if (sc.objects[sh].sub != "Shape") continue;
          Key k;
          k.shape = sh;
          if (!doc.Ints(sc.Child(sh, "Indexes"), &k.idx, err) || !doc.Doubles(sc.Child(sh, "Vertices"), &k.off, err))
            return false;
          if (k.off.size() != 3 * k.idx.size()) {
            out->unsupported.push_back(
                {"fbx.blend_shape", "shape '" + sc.objects[sh].name + "' has mismatched Indexes/Vertices; ignored"});
            continue;
          }
          keys.push_back(std::move(k));
        }
        if (keys.empty()) continue;
        for (size_t i = 0; i < keys.size(); ++i) {
          keys[i].weight = 1.0;
          if (i >= full.size()) continue;
          if (!blender_binary) {
            keys[i].weight = full[i] / 100.0;
          } else if (full.size() == keys[i].idx.size()) {
            // Blender writes per-vertex shape weights into FullWeights
            keys[i].vw = full;
            for (double& x : keys[i].vw) x /= 100.0;
          }
        }
        std::stable_sort(keys.begin(), keys.end(), [](const Key& a, const Key& b) { return a.weight < b.weight; });
        const size_t full_k = keys.size() - 1;
        std::set<int32_t> verts;
        for (const Key& k : keys)
          for (int64_t v : k.idx)
            if (v >= 0 && size_t(v) < np) verts.insert(int32_t(v));
        if (!charge(12.0 * double(verts.size()) * double(keys.size()))) return false;
        skel::BlendShape b;
        b.name = sc.objects[ch].name;
        b.point_indices.assign(verts.begin(), verts.end());
        auto offsets = [&](const Key& k) {
          std::map<int64_t, std::array<double, 3>> by;
          for (size_t o = 0; o < k.idx.size(); ++o) {
            std::array<double, 3> v{k.off[3 * o], k.off[3 * o + 1], k.off[3 * o + 2]};
            if (o < k.vw.size())
              for (double& x : v) x *= k.vw[o];
            by[k.idx[o]] = v;
          }
          std::vector<float> res;
          res.reserve(3 * b.point_indices.size());
          for (int32_t v : b.point_indices) {
            auto it = by.find(v);
            double o[3] = {0, 0, 0};
            if (it != by.end()) TransformDir(bake, it->second.data(), o);
            res.insert(res.end(), {fbx::SatFloat(o[0]), fbx::SatFloat(o[1]), fbx::SatFloat(o[2])});
          }
          return res;
        };
        const double wfull = keys[full_k].weight;
        b.offsets = offsets(keys[full_k]);
        for (size_t k = 0; k < keys.size(); ++k) {
          if (k == full_k || keys[k].weight <= 0 || wfull <= 0) continue;
          skel::BlendShape::Inbetween in;
          const std::string sn = sc.objects[keys[k].shape].name;
          in.name = Identifier(sn.empty() ? "inbetween" : sn);
          in.weight = keys[k].weight / wfull;
          in.offsets = offsets(keys[k]);
          for (auto& prev : b.inbetweens)
            if (prev.name == in.name) in.name += "_" + std::to_string(k);
          b.inbetweens.push_back(std::move(in));
        }
        if (wfull != 1.0 && warn)
          *warn += "FBX: blend channel '" + b.name + "' full shape at weight " + std::to_string(wfull) +
                   " (rescaled to 1)\n";
        m.blend_shapes.push_back(std::move(b));
        const double scale = wfull > 0 ? wfull : 1.0;
        blend_channels.push_back({ch, scale});
        // Blender writes DeformPercent as a plain field, not a property
        double dp;
        if (sc.FindProp(ch, "DeformPercent") != UINT32_MAX) {
          dp = sc.PropNumber(ch, "DeformPercent", 0);
        } else {
          const uint32_t f = sc.Child(ch, "DeformPercent");
          const fbx::Property* p = f == UINT32_MAX ? nullptr : doc.Prop(f, 0);
          dp = f == UINT32_MAX ? 0.0 : (p && p->IsNumber() ? p->AsDouble() : 100.0);
        }
        blend_default.push_back(fbx::SatFloat(dp * 0.01 / scale));
      }
    }
    out->meshes.push_back(std::move(m));
  }
  // Channel tokens unique in the scene; prim names unique per mesh.
  {
    std::set<std::string> tokens;
    for (FBXMesh& m : out->meshes) {
      std::set<std::string> prims;
      for (auto& b : m.blend_shapes) {
        const std::string base = Identifier(b.name.empty() ? "shape" : b.name);
        b.prim = base;
        for (int k = 2; prims.count(b.prim); ++k) b.prim = base + "_" + std::to_string(k);
        prims.insert(b.prim);
        b.name = base;
        for (int k = 2; tokens.count(b.name); ++k) b.name = base + "_" + std::to_string(k);
        tokens.insert(b.name);
        out->animation.blend_shapes.push_back(b.name);
      }
    }
    out->animation.blend_default = blend_default;
  }

  // Animation: sample the chosen stack at the scene frame rate.
  if (stack_sel >= 0 && (nj || !blend_channels.empty() || !animated_meshes.empty())) {
    double tb = 0, te = 0;
    sc.StackRange(uint32_t(stack_sel), &tb, &te);
    const double fps = sc.settings.fps;
    const double f0 = std::round(tb * fps);
    const double f1 = std::round(te * fps);
    // Each frame evaluates the whole scene: bound frames by the scene size too.
    const double nodes = double(std::max<size_t>(nm, 1));
    const double limit = std::min(double(ro.max_frames), std::max(1.0, 2e8 / nodes));
    const double span = std::isfinite(f0) && std::isfinite(f1) && f1 >= f0 ? f1 - f0 + 1 : 0;
    const size_t frames = span < limit ? size_t(span) : size_t(limit);
    if (span > limit && warn) *warn += "FBX: animation truncated to " + std::to_string(frames) + " frames\n";
    if (!charge(double(frames) * (40.0 * double(nj) + 4.0 * double(blend_channels.size()) +
                                  136.0 * double(animated_meshes.size()))))
      return false;
    out->animation.name = sc.objects[size_t(stack_sel)].name;
    out->animation.fps = fps;
    const bool skel_anim = nj || !blend_channels.empty();
    for (size_t k = 0; k < frames; ++k) {
      if ((k & 63) == 0 && !proceed("animation")) return false;
      const double frame = f0 + double(k);
      const double t = frame / fps;
      std::vector<Mat> nw, gw;
      sc.Evaluate(&anim, t, &nw, &gw);
      if (skel_anim) {
        std::vector<Mat> jw(nj);
        for (size_t j = 0; j < nj; ++j) jw[j] = nw[size_t(joint_model[j])];
        const std::vector<Mat> locals = Locals(jw, out->skeleton.parent);
        if (!blend_channels.empty()) {
          std::vector<float> w;
          for (size_t c = 0; c < blend_channels.size(); ++c) {
            const double dflt = double(blend_default[c]) * blend_channels[c].scale * 100.0;
            w.push_back(fbx::SatFloat(sc.EvalProp(anim, blend_channels[c].object, "DeformPercent", dflt, t) * 0.01 /
                              blend_channels[c].scale));
          }
          out->animation.blend_weights.push_back(std::move(w));
        }
        std::vector<float> tt(3 * nj), r(4 * nj), s(3 * nj);
        for (size_t j = 0; j < nj; ++j) skel::Decompose(locals[j], &tt[3 * j], &r[4 * j], &s[3 * j]);
        out->animation.times.push_back(frame);
        out->animation.translations.push_back(std::move(tt));
        out->animation.rotations.push_back(std::move(r));
        out->animation.scales.push_back(std::move(s));
      }
      for (const auto& am : animated_meshes) {
        FBXMesh& m = out->meshes[am.second];
        m.xform_times.push_back(frame);
        m.xforms.push_back(gw[size_t(am.first)]);
      }
    }
    if (skel_anim) out->has_animation = !out->animation.times.empty();
  }
  if (!out->has_animation) {
    out->animation.times.clear();
    out->animation.translations.clear();
    out->animation.rotations.clear();
    out->animation.scales.clear();
    out->animation.blend_weights.clear();
    // static channel weights: a SkelAnimation without samples
    if (!blend_channels.empty()) out->has_animation = true;
  }
  // Animated meshes sampled to nothing keep their rest transform.
  for (const auto& am : animated_meshes) {
    FBXMesh& m = out->meshes[am.second];
    if (!m.xforms.empty()) continue;
    m.xform_times.push_back(0);
    m.xforms.push_back(geom_world[size_t(am.first)]);
  }
  for (const std::string& n : sc.notes) {
    const size_t tab = n.find('\t');
    out->unsupported.push_back({n.substr(0, tab), tab == std::string::npos ? n : n.substr(tab + 1)});
  }
  return true;
}
}  // namespace

bool ReadFBXScene(const uint8_t* data, size_t size, const std::string& take, bool with_meshes, FBXScene* out,
                  std::string* warn, std::string* err, size_t max_frames, size_t max_memory, size_t max_depth) {
  ReadOptions ro;
  ro.take = take;
  ro.with_meshes = with_meshes;
  ro.max_frames = max_frames;
  ro.max_memory = max_memory;
  ro.max_depth = max_depth;
  return ReadFBX(data, size, ro, out, warn, err);
}

std::shared_ptr<Layer> LoadFBXLayerFromMemory(const std::string& source, const uint8_t* data, size_t size,
                                              const tydra::import_asset::Options& options, std::string* warn,
                                              std::string* err) {
  namespace ia = tydra::import_asset;
  auto effective = options;
  ia::ImportSession session(&effective, source, "fbx", err);
  if ((!data && size) || size > options.max_input || size > options.max_memory) {
    if (err) *err = !data && size ? "Null FBX data" : "FBX input limit exceeded";
    return nullptr;
  }
  ia::Reader reader(effective);
  reader.root_source = source;
  if (effective.report) effective.report->input_bytes = size;
  if (!reader.Charge(size, err)) return nullptr;
  FBXScene fbx;
  std::string w;
  ReadOptions ro;
  ro.max_memory = options.max_memory - size;  // the input is part of the budget
  ro.max_depth = options.max_depth ? options.max_depth : 64;
  size_t reported = 0;
  ro.progress = [&](const char* phase, size_t used) {
    (void)phase;
    if (used > reported) {
      std::string e;
      if (!reader.Charge(used - reported, &e)) return false;
      reported = used;
    }
    return !effective.progress || effective.progress("import", reader.bytes, effective.max_memory);
  };
  if (!ReadFBX(data, size, ro, &fbx, &w, err)) {
    if (effective.report && err) effective.report->Diagnostic("error", "fbx.parse", *err, source);
    return nullptr;
  }
  if (!ro.progress("convert", 0)) {
    if (err) *err = "Import cancelled";
    return nullptr;
  }
  // Unsupported/approximated features (unsupported_policy).
  ia::Json unsupported = ia::Json::array();
  std::set<std::string> seen;
  for (const auto& u : fbx.unsupported) {
    if (!seen.insert(u.first + "\n" + u.second).second) continue;
    const bool approx = u.first == "fbx.inherit_type" || u.first == "fbx.anim_layers" ||
                        u.first == "fbx.layered_texture" || u.first == "fbx.left_handed_axes" ||
                        u.first == "fbx.layer_index";
    std::string data_json = ia::Json{{"feature", u.first}, {"message", u.second}}.dump();
    if (!reader.Unsupported("FBX: " + u.second, u.first.c_str(), u.first.c_str(), source, 0, std::move(data_json),
                            "json", approx)) {
      if (err) *err = reader.failure;
      return nullptr;
    }
    unsupported.push_back(ia::Json{{"feature", u.first}, {"message", u.second}});
  }

  auto layer = std::make_shared<Layer>();
  layer->meta().defaultPrim = "World";
  layer->meta().defaultPrim_set = true;
  layer->meta().upAxis = "Y";
  layer->meta().upAxis_set = true;
  layer->meta().metersPerUnit = 1.0;
  layer->meta().metersPerUnit_set = true;
  if (!unsupported.empty()) {
    layer->meta().customLayerData = Value::MakeDictionary();
    layer->meta().customLayerData.as_dictionary()->set("lightusdImportUnsupported", Value(unsupported.dump()));
    layer->meta().customLayerData_set = true;
  }
  bool blended = false;
  for (const FBXMesh& m : fbx.meshes) blended |= !m.blend_shapes.empty();
  // Blend shapes need a skeleton binding (UsdSkel), even with no joints.
  const bool skinned = !fbx.skeleton.names.empty() || blended;
  if (!Define(layer.get(), "/World", skinned ? "SkelRoot" : "Xform")) {
    if (err) *err = "Cannot define /World";
    return nullptr;
  }
  const std::string skel_path = "/World/Skel";
  if (skinned &&
      !skel::AuthorSkeleton(layer.get(), skel_path, fbx.skeleton, fbx.has_animation ? &fbx.animation : nullptr, err))
    return nullptr;
  Define(layer.get(), "/World/Geometry", "Xform");

  // Materials (the OBJ importer's material contract) and their textures.
  std::vector<std::string> material_paths;
  ia::Result result;
  if (!fbx.materials.empty()) {
    // UV set names -> primvar names (the first set of a mesh is "st")
    std::map<std::string, std::string> uv_primvar;
    for (const FBXMesh& m : fbx.meshes) {
      if (!m.uv_name.empty()) uv_primvar.emplace(m.uv_name, "st");
      for (size_t k = 0; k < m.extra_uvs.size(); ++k)
        uv_primvar.emplace(m.extra_uvs[k].name, "st" + std::to_string(k + 1));
    }
    ia::Json mats = ia::Json::array();
    size_t embedded = 0;
    std::set<std::string> embedded_names;
    for (const FBXMaterial& fm : fbx.materials) {
      ia::Json j{{"name", fm.name.empty() ? std::string("material") : fm.name},
                 {"rgba", ia::Json::array({fm.diffuse[0], fm.diffuse[1], fm.diffuse[2], fm.opacity})}};
      if (fm.emissive[0] > 0 || fm.emissive[1] > 0 || fm.emissive[2] > 0)
        j["emissiveColor"] = ia::Json::array({fm.emissive[0], fm.emissive[1], fm.emissive[2]});
      if (fm.has_metallic) j["metallic"] = fm.metallic;
      if (fm.has_roughness) j["roughness"] = fm.roughness;
      ia::Json maps = ia::Json::array();
      for (const FBXTexture& t : fm.maps) {
        std::string file;
        if (t.embedded) {
          // Embedded image (Video Content): retained under its file name.
          std::string name = !t.relative.empty() ? t.relative : t.absolute;
          for (char& c : name)
            if (c == '\\') c = '/';
          if (name.empty()) name = "embedded_" + std::to_string(embedded++) + ".png";
          if (!reader.textures.count(name)) {
            if (!reader.Charge(t.embedded->size(), err)) return nullptr;
            reader.textures[name] = t.embedded;
          }
          file = name;
          embedded_names.insert(name);
        } else {
          ia::AssetBytes bytes;
          std::string resolved, why;
          std::vector<std::string> candidates;
          for (const std::string& c : {t.relative, t.absolute}) {
            if (c.empty()) continue;
            std::string s = c;
            for (char& ch : s)
              if (ch == '\\') ch = '/';
            candidates.push_back(s);
            const size_t slash = s.rfind('/');
            if (slash != std::string::npos) candidates.push_back(s.substr(slash + 1));
          }
          for (const std::string& c : candidates)
            if (reader.ReadTexture(c, source, &bytes, &resolved, &why)) {
              file = resolved;
              break;
            }
          if (!reader.failure.empty()) {
            if (err) *err = reader.failure;
            return nullptr;
          }
          if (file.empty()) {
            reader.Warn("Texture: " + (why.empty() ? std::string("no file name") : why), "import.texture_unresolved",
                        source);
            continue;
          }
        }
        ia::Json map{{"input", t.input},
                     {"file", file},
                     {"color", t.color},
                     {"scale", ia::Json::array({t.scale[0], t.scale[1]})},
                     {"offset", ia::Json::array({t.offset[0], t.offset[1]})},
                     {"clamp", t.clamp}};
        auto uv = uv_primvar.find(t.uv_set);
        if (!t.uv_set.empty() && uv != uv_primvar.end() && uv->second != "st") map["varname"] = uv->second;
        maps.push_back(std::move(map));
      }
      j["maps"] = std::move(maps);
      mats.push_back(std::move(j));
    }
    result.payload = ia::Json{{"materials", std::move(mats)}};
    if (!ia::GatherTextures(reader, &result, err)) return nullptr;
    material_paths = AuthorImportMaterials(layer.get(), result.payload["materials"]);
    RetainImportAssets(result, layer.get());
    // Embedded images have no source file: like glTF's, they are written beside
    // a saved layer under the authored relative path.
    if (layer->meta().imported_assets && !embedded_names.empty()) {
      auto assets = std::make_shared<ImportedAssets>(*layer->meta().imported_assets);
      for (const std::string& name : embedded_names)
        if (assets->by_identifier.count(name)) assets->generated.insert(name);
      layer->meta().imported_assets = std::move(assets);
    }
  }

  std::set<std::string> used;
  double t_begin = 0, t_end = 0;
  bool xform_time = false;
  for (FBXMesh& m : fbx.meshes) {
    std::string name = Identifier(m.name.empty() ? "mesh" : m.name);
    for (int k = 2; used.count(name); ++k) name = Identifier(m.name) + "_" + std::to_string(k);
    used.insert(name);
    const std::string path = "/World/Geometry/" + name;
    PrimSpec* p = Define(layer.get(), path, "Mesh");
    if (!p) {
      if (err) *err = "Cannot define FBX mesh prim";
      return nullptr;
    }
    p->meta().displayName() = m.name;
    const size_t np = m.points.size() / 3;
    Set(p, "points", Value::MakeFloatCompArray(m.points, TypeId::Point3f, 3), "point3f[]");
    Set(p, "faceVertexCounts", Value::MakeIntArray(m.counts), "int[]");
    Set(p, "faceVertexIndices", Value::MakeIntArray(m.indices), "int[]");
    Set(p, "subdivisionScheme", Value::MakeToken("none"), "token", true);
    if (!m.normal_indices.empty() && m.normal_indices.size() == m.indices.size()) {
      Set(p, "primvars:normals", Value::MakeFloatCompArray(m.normals, TypeId::Normal3f, 3), "normal3f[]");
      Interpolation(p, "primvars:normals", "faceVarying");
      Set(p, "primvars:normals:indices", Value::MakeIntArray(m.normal_indices), "int[]");
    }
    if (!m.uv_indices.empty() && m.uv_indices.size() == m.indices.size()) {
      Set(p, "primvars:st", Value::MakeFloatCompArray(m.uvs, TypeId::Texcoord2f, 2), "texCoord2f[]");
      Interpolation(p, "primvars:st", "faceVarying");
      Set(p, "primvars:st:indices", Value::MakeIntArray(m.uv_indices), "int[]");
    }
    for (size_t k = 0; k < m.extra_uvs.size(); ++k) {
      const auto& uv = m.extra_uvs[k];
      if (uv.indices.size() != m.indices.size()) continue;
      const std::string pv = "primvars:st" + std::to_string(k + 1);
      Set(p, pv, Value::MakeFloatCompArray(uv.values, TypeId::Texcoord2f, 2), "texCoord2f[]");
      Interpolation(p, pv, "faceVarying");
      Set(p, pv + ":indices", Value::MakeIntArray(uv.indices), "int[]");
    }
    if (!m.color_indices.empty() && m.color_indices.size() == m.indices.size()) {
      const size_t nc = m.colors.size() / 4;
      std::vector<float> rgb(3 * nc), alpha(nc);
      bool opaque = true;
      for (size_t c = 0; c < nc; ++c) {
        for (size_t q = 0; q < 3; ++q) rgb[3 * c + q] = m.colors[4 * c + q];
        alpha[c] = m.colors[4 * c + 3];
        opaque &= alpha[c] == 1.0f;
      }
      Set(p, "primvars:displayColor", Value::MakeFloatCompArray(std::move(rgb), TypeId::Color3f, 3), "color3f[]");
      Interpolation(p, "primvars:displayColor", "faceVarying");
      Set(p, "primvars:displayColor:indices", Value::MakeIntArray(m.color_indices), "int[]");
      if (!opaque) {
        Set(p, "primvars:displayOpacity", Value::MakeFloatArray(std::move(alpha)), "float[]");
        Interpolation(p, "primvars:displayOpacity", "faceVarying");
        Set(p, "primvars:displayOpacity:indices", Value::MakeIntArray(m.color_indices), "int[]");
      }
    }
    if (skinned && m.influences > 0 && m.joint_weights.size() == np * size_t(m.influences)) {
      skel::BindMesh(p, skel_path);
      Set(p, "primvars:skel:jointIndices", Value::MakeIntArray(m.joint_indices), "int[]");
      Set(p, "primvars:skel:jointWeights", Value::MakeFloatArray(m.joint_weights), "float[]");
      Interpolation(p, "primvars:skel:jointIndices", "vertex", m.influences);
      Interpolation(p, "primvars:skel:jointWeights", "vertex", m.influences);
    }
    if (!m.xforms.empty()) {
      if (m.xforms.size() == 1) {
        p->upsert_property("xformOp:transform", Value::MakeMatrix4d(m.xforms[0].data()), 0);
      } else {
        const PropNameId xid = GetPropNameTable().intern("xformOp:transform");
        p->add_property_slot(xid, TypeId::Matrix4d, PropSlot::kFlagTimeSampled);
        for (size_t k = 0; k < m.xforms.size(); ++k)
          p->add_time_sample(xid, m.xform_times[k], Value::MakeMatrix4d(m.xforms[k].data()));
        if (!xform_time) t_begin = m.xform_times.front(), t_end = m.xform_times.back();
        t_begin = std::min(t_begin, m.xform_times.front());
        t_end = std::max(t_end, m.xform_times.back());
        xform_time = true;
      }
      p->set_property_type_name("xformOp:transform", "matrix4d");
      Set(p, "xformOpOrder", Value::MakeTokenArray(std::vector<std::string>{"xformOp:transform"}), "token[]", true);
    }
    // material binding: the whole mesh, or GeomSubsets per material
    if (!material_paths.empty() && !m.face_materials.empty()) {
      std::map<int32_t, std::vector<int32_t>> faces;
      for (size_t f = 0; f < m.face_materials.size(); ++f) {
        const int32_t id = m.face_materials[f];
        if (id >= 0 && size_t(id) < material_paths.size()) faces[id].push_back(int32_t(f));
      }
      auto bind = [&](PrimSpec* prim, int32_t id) {
        prim->meta().apiSchemas().push_back("MaterialBindingAPI");
        prim->meta().apiSchemasQualifier() = "prepend";
        prim->meta().setApiSchemasAuthored();
        prim->set_relationship_targets("material:binding", {Path(material_paths[size_t(id)])});
      };
      if (faces.size() == 1 && faces.begin()->second.size() == m.face_materials.size()) {
        p = layer->prim_at_path_mutable(path);
        if (p) bind(p, faces.begin()->first);
      } else if (!faces.empty()) {
        for (const auto& f : faces) {
          PrimSpec* subset = Define(layer.get(), path + "/material_" + std::to_string(f.first), "GeomSubset");
          if (!subset) continue;
          Set(subset, "elementType", Value::MakeToken("face"), "token", true);
          Set(subset, "familyName", Value::MakeToken("materialBind"), "token", true);
          Set(subset, "indices", Value::MakeIntArray(f.second), "int[]");
          bind(subset, f.first);
        }
        p = layer->prim_at_path_mutable(path);
        if (p) Set(p, "subsetFamily:materialBind:familyType", Value::MakeToken("nonOverlapping"), "token", true);
      }
    }
    if (!m.blend_shapes.empty()) {
      p = layer->prim_at_path_mutable(path);
      skel::BindMesh(p, skel_path);
      if (!skel::AuthorBlendShapes(layer.get(), path, m.blend_shapes, err)) return nullptr;
    }
  }
  if (xform_time) {
    auto& meta = layer->meta();
    if (!meta.timeCodesPerSecond_set) {
      meta.timeCodesPerSecond = fbx.animation.fps;
      meta.timeCodesPerSecond_set = true;
    }
    if (!meta.startTimeCode_set || !meta.endTimeCode_set) {
      meta.startTimeCode = t_begin;
      meta.endTimeCode = t_end;
      meta.startTimeCode_set = meta.endTimeCode_set = true;
    }
  }
  if (warn) *warn += w + reader.warnings;
  session.Succeed();
  return layer;
}

std::shared_ptr<Layer> LoadFBXLayerFromFile(const std::string& source, const tydra::import_asset::Options& options,
                                            std::string* warn, std::string* err) {
  auto effective = options;
  tydra::import_asset::ImportSession session(&effective, source, "fbx", err);
  tydra::import_asset::Reader reader(effective);
  tydra::import_asset::MappedAsset asset;
  std::string resolved;
  if (!reader.Map(source, "", &asset, &resolved, err)) return nullptr;
  auto layer = LoadFBXLayerFromMemory(resolved, asset.data(), asset.size(), effective, warn, err);
  if (layer) session.Succeed();
  return layer;
}

}  // namespace lightusd
