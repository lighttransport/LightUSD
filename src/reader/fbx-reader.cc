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

// Rotation part with unit rows (drops scale; cameras and lights carry none).
Mat Orthonormal(const Mat& m) {
  Mat o = m;
  for (int r = 0; r < 3; ++r) {
    const double len = std::sqrt(m[size_t(4 * r)] * m[size_t(4 * r)] + m[size_t(4 * r + 1)] * m[size_t(4 * r + 1)] +
                                 m[size_t(4 * r + 2)] * m[size_t(4 * r + 2)]);
    if (len > 0)
      for (int c = 0; c < 3; ++c) o[size_t(4 * r + c)] = m[size_t(4 * r + c)] / len;
  }
  return o;
}
// USD camera/light local axes -> FBX node axes (row vectors). FBX cameras
// look down +X with +Y up (USD: -Z, +Y up); FBX lights shine down -Y (USD:
// -Z).
Mat AxesFrom(const double x[3], const double y[3], const double z[3]) {
  Mat m = skel::Identity();
  for (int c = 0; c < 3; ++c) {
    m[size_t(c)] = x[c];
    m[size_t(4 + c)] = y[c];
    m[size_t(8 + c)] = z[c];
  }
  return m;
}
Mat CameraAxes() {
  const double x[3] = {0, 0, 1}, y[3] = {0, 1, 0}, z[3] = {-1, 0, 0};
  return AxesFrom(x, y, z);
}
Mat LightAxes() {
  const double x[3] = {1, 0, 0}, y[3] = {0, 0, -1}, z[3] = {0, 1, 0};
  return AxesFrom(x, y, z);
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
  bool all_takes = false;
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
  auto clamp01 = [](double x) { return std::min(1.0, std::max(0.0, x)); };
  if (sc.FindProp(mo, "Opacity") != UINT32_MAX) {
    out->opacity = fbx::SatFloat(clamp01(sc.PropNumber(mo, "Opacity", 1.0)));
  } else if (sc.PropVec3(mo, "TransparentColor", v)) {
    // transparency = TransparentColor * TransparencyFactor (Maya writes a
    // black color and factor 1 for opaque materials)
    const double f = sc.PropNumber(mo, "TransparencyFactor", 1.0);
    out->opacity = fbx::SatFloat(clamp01(1.0 - f * (v[0] + v[1] + v[2]) / 3.0));
  } else if (sc.FindProp(mo, "TransparencyFactor") != UINT32_MAX) {
    out->opacity = fbx::SatFloat(clamp01(1.0 - sc.PropNumber(mo, "TransparencyFactor", 0.0)));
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
  // PBR conventions: Maya Standard Surface (Maya|base * Maya|baseColor, ...),
  // Maya Stingray PBS (Maya|base_color, Maya|emissive, ...) and 3ds Max
  // Physical (3dsMax|Parameters|...).
  auto number = [&](const char* n, double fallback) { return sc.PropNumber(mo, n, fallback); };
  auto has = [&](const char* n) { return sc.FindProp(mo, n) != UINT32_MAX; };
  for (const char* n : {"Maya|baseColor", "Maya|base_color", "3dsMax|Parameters|base_color"})
    if (sc.PropVec3(mo, n, v)) {
      double w = 1;
      if (std::string(n) == "Maya|baseColor") w = number("Maya|base", 1.0);
      if (std::string(n) == "3dsMax|Parameters|base_color") w = number("3dsMax|Parameters|base_weight", 1.0);
      for (int k = 0; k < 3; ++k) out->diffuse[k] = fbx::SatFloat(v[k] * w);
      break;
    }
  if (sc.PropVec3(mo, "Maya|emissionColor", v)) {  // Standard Surface
    const double w = number("Maya|emission", 0.0);
    for (int k = 0; k < 3; ++k) out->emissive[k] = fbx::SatFloat(v[k] * w);
  } else if (sc.PropVec3(mo, "Maya|emissive", v)) {  // Stingray PBS
    const double w = number("Maya|emissive_intensity", 1.0);
    for (int k = 0; k < 3; ++k) out->emissive[k] = fbx::SatFloat(v[k] * w);
  } else if (sc.PropVec3(mo, "3dsMax|Parameters|emit_color", v)) {
    const double w = number("3dsMax|Parameters|emission", 0.0);
    for (int k = 0; k < 3; ++k) out->emissive[k] = fbx::SatFloat(v[k] * w);
  }
  if (sc.PropVec3(mo, "Maya|opacity", v)) {  // Standard Surface opacity is a color
    out->opacity = fbx::SatFloat(clamp01((v[0] + v[1] + v[2]) / 3.0));
  } else if (has("3dsMax|Parameters|transparency")) {
    out->opacity = fbx::SatFloat(clamp01(1.0 - number("3dsMax|Parameters|transparency", 0.0)));
  }
  for (const char* n : {"Maya|coat", "3dsMax|Parameters|coating"})
    if (has(n)) {
      out->has_clearcoat = true;
      out->clearcoat = fbx::SatFloat(clamp01(number(n, 0.0)));
      out->clearcoat_roughness = fbx::SatFloat(
          clamp01(number(std::string(n) == "Maya|coat" ? "Maya|coatRoughness" : "3dsMax|Parameters|coat_roughness", 0.1)));
      break;
    }
  for (const char* n : {"Maya|specularIOR", "3dsMax|Parameters|trans_ior"})
    if (has(n)) {
      const double ior = number(n, 1.5);
      if (ior >= 1.0 && ior <= 10.0) {
        out->has_ior = true;
        out->ior = fbx::SatFloat(ior);
      }
      break;
    }
  // Lobes without a UsdPreviewSurface input: reported when enabled.
  for (const char* n : {"Maya|transmission", "Maya|subsurface", "Maya|sheen", "Maya|thinFilmThickness",
                        "3dsMax|Parameters|scattering", "3dsMax|Parameters|sheen"})
    if (number(n, 0.0) > 0)
      notes->push_back({"fbx.material_property", "material '" + out->name + "': '" + std::string(n) +
                                                     "' has no UsdPreviewSurface equivalent; ignored"});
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
        {"3dsMax|Parameters|bump_map", "normal"},
        {"3dsMax|Parameters|emit_color_map", "emissiveColor"},
        {"TransparentColor", "opacity"},
        {"TransparencyFactor", "opacity"},
        {"Opacity", "opacity"},
        {"Maya|opacity", "opacity"},
        {"3dsMax|Parameters|cutout_map", "opacity"},
        {"Maya|TEX_ao_map", "occlusion"},
        {"3dsMax|Parameters|ao_map", "occlusion"},
    };
    std::string input;
    for (const auto& kv : kInputs)
      if (prop == kv.first) input = kv.second;
    if (prop == "ReflectionFactor" && !blender) input.clear();
    if (prop == "Bump" || prop == "Maya|bumpMap") {
      notes->push_back({"fbx.bump_map", "height (bump) map on '" + out->name +
                                            "' has no UsdPreviewSurface input; not connected"});
      continue;
    }
    if (input.empty()) {
      notes->push_back({"fbx.texture_property",
                        "texture on material property '" + prop + "' of '" + out->name + "' is not connected"});
      continue;
    }
    bool taken = false;
    for (const FBXTexture& prev : out->maps) taken |= prev.input == input;
    if (taken) {
      notes->push_back({"fbx.texture_property", "texture on material property '" + prop + "' of '" + out->name +
                                                    "': input '" + input + "' already has a texture; not connected"});
      continue;
    }
    FBXTexture t;
    t.input = input;
    t.property = prop;
    t.color = input == "diffuseColor" || input == "emissiveColor";
    // Phong transparency maps: their alpha is the opacity (the common
    // exporter convention); other opacity maps are grayscale.
    if (prop == "TransparentColor" || prop == "TransparencyFactor") {
      t.channel = "m";
      notes->push_back({"fbx.material_approx", "transparency map on '" + out->name +
                                                   "': its alpha channel is used as opacity"});
    }
    if (prop == "3dsMax|Parameters|bump_map")
      notes->push_back({"fbx.material_approx", "bump map on '" + out->name + "' is used as a tangent-space normal map"});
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

// Camera NodeAttribute -> UsdGeomCamera parameters.
void ReadCamera(const fbx::Scene& sc, uint32_t attr, FBXCamera* c,
                std::vector<std::pair<std::string, std::string>>* notes) {
  const double unit = sc.settings.unit_meters;
  c->ortho = sc.PropNumber(attr, "CameraProjectionType", 0) == 1;
  // Film back (inches) and the render aspect; the gate fit decides which film
  // dimension is kept when the two aspects differ.
  double film[2] = {sc.PropNumber(attr, "FilmWidth", 0.816), sc.PropNumber(attr, "FilmHeight", 0.612)};
  for (double& f : film)
    if (!(f > 0) || !std::isfinite(f) || f > 1e4) f = 1;
  const double squeeze = sc.PropNumber(attr, "FilmSqueezeRatio", 1.0);
  if (squeeze > 0 && squeeze < 100) film[1] *= squeeze;
  double aw = sc.PropNumber(attr, "AspectWidth", sc.PropNumber(attr, "AspectW", 0));
  double ah = sc.PropNumber(attr, "AspectHeight", sc.PropNumber(attr, "AspectH", 0));
  const int aspect_mode = fbx::SatInt32(sc.PropNumber(attr, "AspectRatioMode", 0));
  if (aspect_mode == 3 && aw > 0) ah = aw * ah;  // fixed width: height is a ratio
  if (aspect_mode == 4 && ah > 0) aw = ah * aw;  // fixed height: width is a ratio
  const double film_aspect = film[0] / film[1];
  double aspect = aw > 0 && ah > 0 && std::isfinite(aw / ah) ? aw / ah : film_aspect;
  if (!(aspect > 1e-6 && aspect < 1e6)) aspect = film_aspect;
  int fit = fbx::SatInt32(sc.PropNumber(attr, "GateFit", 0));
  if (fit == 3) fit = aspect > film_aspect ? 2 : 1;  // fill
  if (fit == 4) fit = aspect < film_aspect ? 2 : 1;  // overscan
  double ap[2] = {film[0], film[1]};
  if (fit == 1) ap[0] = film[1] * aspect;       // vertical
  else if (fit == 2) ap[1] = film[0] / aspect;  // horizontal
  else if (fit != 0 && fit != 5)
    notes->push_back({"fbx.camera_gate_fit", "camera '" + c->name + "': unknown gate fit; the film back is used"});
  for (int k = 0; k < 2; ++k) c->aperture[k] = fbx::SatFloat(ap[k] * 25.4);
  c->offset[0] = fbx::SatFloat(sc.PropNumber(attr, "FilmOffsetX", 0) * 25.4);
  c->offset[1] = fbx::SatFloat(sc.PropNumber(attr, "FilmOffsetY", 0) * 25.4);
  // Focal length (mm), or from the field of view when only that is given.
  if (sc.FindProp(attr, "FocalLength") != UINT32_MAX) {
    c->focal_length = fbx::SatFloat(sc.PropNumber(attr, "FocalLength", 50));
  } else {
    const int mode = fbx::SatInt32(sc.PropNumber(attr, "ApertureMode", 2));
    const bool horizontal = mode == 0 || mode == 1;
    const double fov = sc.PropNumber(attr, horizontal ? "FieldOfViewX" : "FieldOfViewY",
                                     sc.PropNumber(attr, "FieldOfView", 40));
    const double half = std::tan(std::min(179.0, std::max(1e-3, fov)) * 3.14159265358979323846 / 360.0);
    c->focal_length = fbx::SatFloat(0.5 * double(c->aperture[horizontal ? 0 : 1]) / half);
  }
  if (!(c->focal_length > 0)) c->focal_length = 50;
  double near_p = sc.PropNumber(attr, "NearPlane", 10) * unit, far_p = sc.PropNumber(attr, "FarPlane", 4000) * unit;
  if (!(near_p > 0) || !std::isfinite(near_p)) near_p = 0.1;
  if (!(far_p > near_p) || !std::isfinite(far_p)) far_p = std::max(near_p * 2, 1000.0);
  c->clipping[0] = fbx::SatFloat(near_p);
  c->clipping[1] = fbx::SatFloat(far_p);
  if (c->ortho) {
    // Orthographic extent of the fitted dimension: Blender writes its
    // ortho_scale (meters); FBX SDK files use OrthoZoom * 30 scene units.
    const bool blender = sc.settings.creator.find("Blender") != std::string::npos && sc.doc->binary;
    const double zoom = sc.PropNumber(attr, "OrthoZoom", 1);
    double extent = blender ? zoom : zoom * 30.0 * unit;
    if (!(extent > 0) || !std::isfinite(extent) || extent > 1e9) extent = 1;
    // USD orthographic apertures are in tenths of scene units (meters).
    const bool vertical = fit == 1;
    const double w = vertical ? extent * aspect : extent, h = vertical ? extent : extent / aspect;
    c->aperture[0] = fbx::SatFloat(w * 10.0);
    c->aperture[1] = fbx::SatFloat(h * 10.0);
    c->offset[0] = c->offset[1] = 0;
    if (!blender)
      notes->push_back({"fbx.camera_ortho_extent", "orthographic camera '" + c->name +
                                                       "': extent taken as OrthoZoom * 30 scene units"});
  }
}

// Light NodeAttribute -> UsdLux parameters. False: not a supported type.
bool ReadLight(const fbx::Scene& sc, uint32_t attr, FBXLight* l,
               std::vector<std::pair<std::string, std::string>>* notes) {
  const int type = fbx::SatInt32(sc.PropNumber(attr, "LightType", 0));
  double color[3] = {1, 1, 1};
  sc.PropVec3(attr, "Color", color);
  for (int k = 0; k < 3; ++k) l->color[k] = fbx::SatFloat(std::max(0.0, color[k]));
  // FBX intensities are percentages (100: the application's unit intensity).
  l->intensity = fbx::SatFloat(std::max(0.0, sc.PropNumber(attr, "Intensity", 100) / 100.0));
  if (sc.PropNumber(attr, "CastLight", 1) == 0) l->intensity = 0;
  l->shadow = sc.PropNumber(attr, "CastShadows", 1) != 0;
  const std::string what = "light '" + l->name + "'";
  switch (type) {
    case 0:
      l->type = "SphereLight";
      l->point = true;
      break;
    case 1:
      l->type = "DistantLight";
      break;
    case 2: {
      l->type = "SphereLight";
      l->point = true;
      l->shaping = true;
      // OuterAngle / InnerAngle: full cone angles (degrees)
      double outer = sc.PropNumber(attr, "OuterAngle", sc.PropNumber(attr, "ConeAngle", 45));
      double inner = sc.PropNumber(attr, "InnerAngle", sc.PropNumber(attr, "HotSpot", outer));
      if (!(outer > 0) || !std::isfinite(outer)) outer = 45;
      outer = std::min(outer, 360.0);
      if (!(inner >= 0) || inner > outer) inner = outer;
      l->cone_angle = fbx::SatFloat(outer / 2);
      l->cone_softness = fbx::SatFloat((outer - inner) / outer);
      break;
    }
    case 3:
      l->type = sc.PropNumber(attr, "AreaLightShape", 0) == 1 ? "SphereLight" : "RectLight";
      notes->push_back({"fbx.light_area_size", "area " + what + ": FBX stores no size; USD defaults are used"});
      break;
    default:
      notes->push_back({"fbx.light_volume", "volume " + what + " is not imported"});
      return false;
  }
  if (sc.FindProp(attr, "DecayType") != UINT32_MAX) {
    const int decay = fbx::SatInt32(sc.PropNumber(attr, "DecayType", 2));
    if (decay != 2 && type != 1)
      notes->push_back({"fbx.light_decay", what + ": decay type " + std::to_string(decay) +
                                               " is approximated by UsdLux's physical (quadratic) falloff"});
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

  // Animation stacks (needed early: animated node transforms). The selected
  // (or first) stack comes first; with all_takes the others follow.
  const std::vector<uint32_t> all_stacks = sc.Stacks();
  std::vector<uint32_t> stacks;
  for (uint32_t s : all_stacks)
    if (ro.take.empty() || sc.objects[s].name == ro.take) {
      stacks.push_back(s);
      break;
    }
  if (!ro.take.empty() && stacks.empty() && warn) *warn += "FBX: animation '" + ro.take + "' not found\n";
  if (ro.all_takes && !stacks.empty())
    for (uint32_t s : all_stacks)
      if (s != stacks[0]) stacks.push_back(s);
  std::vector<std::vector<fbx::AnimProp>> anims(stacks.size());
  for (size_t k = 0; k < stacks.size(); ++k)
    if (!sc.Animation(stacks[k], &anims[k], err)) return false;
  const int stack_sel = stacks.empty() ? -1 : int(stacks[0]);
  std::vector<char> animated(nm, 0);  // node transform animated (self or ancestor), any stack
  for (const auto& an : anims)
    for (const auto& a : an) {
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
  std::vector<std::string> blend_tokens;
  // Animated targets: model index per FBXScene::targets entry.
  std::vector<int> target_model;
  auto add_target = [&](int kind, size_t index, int model) {
    out->targets.push_back({kind, index});
    target_model.push_back(model);
  };
  std::map<uint32_t, int> material_index;  // material object -> FBXScene::materials
  std::map<uint32_t, std::shared_ptr<const std::vector<uint8_t>>> videos;
  // Instancing: a Mesh geometry used by several models, none of them
  // deformed, all with the same materials, becomes one prototype.
  std::map<uint32_t, std::vector<size_t>> geometry_users;
  for (size_t mi = 0; mi < nm; ++mi)
    if (sc.models[mi].geometry >= 0) geometry_users[uint32_t(sc.models[mi].geometry)].push_back(mi);
  auto instanced = [&](uint32_t geom) {
    const auto& users = geometry_users[geom];
    if (users.size() < 2) return false;
    for (uint32_t d : sc.Sources(geom, "Deformer"))
      if (sc.objects[d].sub == "Skin" || sc.objects[d].sub == "BlendShape") return false;
    for (size_t u : users)
      if (sc.models[u].materials != sc.models[users[0]].materials) return false;
    return true;
  };
  std::map<uint32_t, size_t> prototype_of;  // geometry object -> FBXMesh index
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
    const bool shared = instanced(geom);
    auto add_instance = [&](size_t proto) {
      FBXMesh inst;
      inst.name = sc.objects[model.object].name;
      inst.instance_of = int(proto);
      inst.xform_times.push_back(0);
      inst.xforms.push_back(g2w);
      if (animated[mi] && stack_sel >= 0) add_target(0, out->meshes.size(), int(mi));
      out->meshes.push_back(std::move(inst));
    };
    if (shared && prototype_of.count(geom)) {
      add_instance(prototype_of[geom]);
      continue;
    }
    if (!proceed("mesh")) return false;
    fbx::MeshGeom geo;
    if (!sc.ReadMesh(geom, &geo, err)) return false;
    FBXMesh m;
    m.name = shared ? sc.objects[geom].name : sc.objects[model.object].name;
    m.prototype = shared;
    const size_t np = geo.points.size() / 3;
    const bool xform_anim = !shared && animated[mi] && !skinned && stack_sel >= 0;
    const Mat bake = xform_anim || shared ? skel::Identity() : g2w;
    if (xform_anim) add_target(0, out->meshes.size(), int(mi));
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
    for (size_t c = 0; c < geo.colors.size(); ++c) {
      std::vector<float> values(geo.colors[c].values.begin(), geo.colors[c].values.end());
      if (c == 0) {
        m.colors = std::move(values);
        m.color_indices = std::move(geo.colors[c].indices);
        m.color_name = geo.colors[c].name;
      } else {
        m.extra_colors.push_back({geo.colors[c].name, std::move(values), std::move(geo.colors[c].indices)});
      }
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
    if (shared) {
      prototype_of[geom] = out->meshes.size() - 1;
      add_instance(out->meshes.size() - 1);
    }
  }
  // Cameras and lights (node attributes).
  const Mat camera_axes = CameraAxes(), light_axes = LightAxes();
  auto attr_xform = [&](int kind, const Mat& node) {
    return skel::Mul(kind == 1 ? camera_axes : light_axes, Orthonormal(node));
  };
  for (size_t mi = 0; mi < nm && ro.with_meshes; ++mi) {
    const fbx::Model& model = sc.models[mi];
    if (model.attribute < 0) continue;
    const uint32_t attr = uint32_t(model.attribute);
    const std::string name = sc.objects[model.object].name;
    int kind = 0;
    if (sc.objects[attr].sub == "Camera") {
      FBXCamera c;
      c.name = name;
      ReadCamera(sc, attr, &c, &out->unsupported);
      kind = 1;
      c.xform_times.push_back(0);
      c.xforms.push_back(attr_xform(kind, node_world[mi]));
      if (animated[mi] && stack_sel >= 0) add_target(kind, out->cameras.size(), int(mi));
      out->cameras.push_back(std::move(c));
    } else {
      FBXLight l;
      l.name = name;
      if (!ReadLight(sc, attr, &l, &out->unsupported)) continue;
      kind = 2;
      l.xform_times.push_back(0);
      l.xforms.push_back(attr_xform(kind, node_world[mi]));
      if (animated[mi] && stack_sel >= 0) add_target(kind, out->lights.size(), int(mi));
      out->lights.push_back(std::move(l));
    }
    for (const auto& an : anims)
      for (const char* prop : {"FocalLength", "FieldOfView", "Intensity", "Color", "OrthoZoom"})
        if (fbx::Scene::Animated(an, attr, prop)) {
          out->unsupported.push_back({"fbx.attribute_animation", "animated " + std::string(prop) + " of '" + name +
                                                                     "' is not imported (its first value is used)"});
          break;
        }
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
        blend_tokens.push_back(b.name);
      }
    }
  }

  // Animation: sample each stack at the scene frame rate. The first one is
  // the bound animation (out->animation, the targets' own samples); the others
  // become FBXScene::takes.
  auto target_xform = [&](size_t t, const std::vector<Mat>& nw, const std::vector<Mat>& gw) {
    const int kind = out->targets[t].first;
    const size_t mi = size_t(target_model[t]);
    return kind == 0 ? gw[mi] : attr_xform(kind, nw[mi]);
  };
  const size_t ntargets = out->targets.size();
  auto sample = [&](size_t k, skel::Animation* sa, std::vector<double>* times,
                    std::vector<std::vector<Mat>>* txf) {
    const std::vector<fbx::AnimProp>& an = anims[k];
    double tb = 0, te = 0;
    sc.StackRange(stacks[k], &tb, &te);
    const double fps = sc.settings.fps;
    const double f0 = std::round(tb * fps);
    const double f1 = std::round(te * fps);
    // Each frame evaluates the whole scene: bound frames by the scene size too.
    const double nodes = double(std::max<size_t>(nm, 1));
    const double limit = std::min(double(ro.max_frames), std::max(1.0, 2e8 / nodes));
    const double span = std::isfinite(f0) && std::isfinite(f1) && f1 >= f0 ? f1 - f0 + 1 : 0;
    const size_t frames = span < limit ? size_t(span) : size_t(limit);
    if (span > limit && warn)
      *warn += "FBX: animation '" + sc.objects[stacks[k]].name + "' truncated to " + std::to_string(frames) +
               " frames\n";
    if (!charge(double(frames) * (40.0 * double(nj) + 4.0 * double(blend_channels.size()) +
                                  136.0 * double(ntargets))))
      return false;
    sa->name = sc.objects[stacks[k]].name;
    sa->fps = fps;
    txf->assign(ntargets, {});
    const bool skel_anim = nj || !blend_channels.empty();
    for (size_t f = 0; f < frames; ++f) {
      if ((f & 63) == 0 && !proceed("animation")) return false;
      const double frame = f0 + double(f);
      const double t = frame / fps;
      std::vector<Mat> nw, gw;
      sc.Evaluate(&an, t, &nw, &gw);
      times->push_back(frame);
      if (skel_anim) {
        std::vector<Mat> jw(nj);
        for (size_t j = 0; j < nj; ++j) jw[j] = nw[size_t(joint_model[j])];
        const std::vector<Mat> locals = Locals(jw, out->skeleton.parent);
        if (!blend_channels.empty()) {
          std::vector<float> w;
          for (size_t c = 0; c < blend_channels.size(); ++c) {
            const double dflt = double(blend_default[c]) * blend_channels[c].scale * 100.0;
            w.push_back(fbx::SatFloat(sc.EvalProp(an, blend_channels[c].object, "DeformPercent", dflt, t) * 0.01 /
                                      blend_channels[c].scale));
          }
          sa->blend_weights.push_back(std::move(w));
        }
        std::vector<float> tt(3 * nj), r(4 * nj), sv(3 * nj);
        for (size_t j = 0; j < nj; ++j) skel::Decompose(locals[j], &tt[3 * j], &r[4 * j], &sv[3 * j]);
        sa->times.push_back(frame);
        sa->translations.push_back(std::move(tt));
        sa->rotations.push_back(std::move(r));
        sa->scales.push_back(std::move(sv));
      }
      for (size_t q = 0; q < ntargets; ++q) (*txf)[q].push_back(target_xform(q, nw, gw));
    }
    return true;
  };
  if (stack_sel >= 0 && (nj || !blend_channels.empty() || ntargets)) {
    for (size_t k = 0; k < stacks.size(); ++k) {
      skel::Animation sa;
      std::vector<double> times;
      std::vector<std::vector<Mat>> txf;
      if (!sample(k, &sa, &times, &txf)) return false;
      if (k == 0) {
        out->animation = std::move(sa);
        out->has_animation = !out->animation.times.empty();
        for (size_t q = 0; q < ntargets && !times.empty(); ++q) {
          const size_t idx = out->targets[q].second;
          const int kind = out->targets[q].first;
          auto& xt = kind == 0 ? out->meshes[idx].xform_times
                     : kind == 1 ? out->cameras[idx].xform_times : out->lights[idx].xform_times;
          auto& xf = kind == 0 ? out->meshes[idx].xforms : kind == 1 ? out->cameras[idx].xforms : out->lights[idx].xforms;
          xt = times;
          xf = std::move(txf[q]);
        }
      } else {
        FBXTake take;
        take.name = sa.name;
        take.has_skel = !sa.times.empty();
        take.animation = std::move(sa);
        take.times = std::move(times);
        take.xforms = std::move(txf);
        out->takes.push_back(std::move(take));
      }
    }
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
  out->animation.blend_shapes = blend_tokens;
  out->animation.blend_default = blend_default;
  for (FBXTake& t : out->takes) {
    t.animation.blend_shapes = blend_tokens;
    t.animation.blend_default = blend_default;
    if (!blend_channels.empty()) t.has_skel = true;
  }
  for (const std::string& n : sc.notes) {
    const size_t tab = n.find('\t');
    out->unsupported.push_back({n.substr(0, tab), tab == std::string::npos ? n : n.substr(tab + 1)});
  }
  return true;
}
}  // namespace

bool ReadFBXScene(const uint8_t* data, size_t size, const std::string& take, bool with_meshes, FBXScene* out,
                  std::string* warn, std::string* err, size_t max_frames, size_t max_memory, size_t max_depth,
                  bool all_takes) {
  ReadOptions ro;
  ro.all_takes = all_takes;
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
  ro.all_takes = true;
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
    const bool approx = u.first == "fbx.inherit_type" || u.first == "fbx.anim_layer_solo" ||
                        u.first == "fbx.layered_texture" || u.first == "fbx.left_handed_axes" ||
                        u.first == "fbx.layer_index" || u.first == "fbx.light_area_size" ||
                        u.first == "fbx.light_decay" || u.first == "fbx.camera_ortho_extent" ||
                        u.first == "fbx.camera_gate_fit" || u.first == "fbx.material_approx";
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
  // Further animation stacks: a SkelAnimation each (the first stays bound).
  std::vector<std::string> take_names, take_anim;  // variant names, SkelAnimation paths
  {
    std::set<std::string> names{Identifier(fbx.animation.name.empty() ? "take" : fbx.animation.name)};
    take_names.push_back(*names.begin());
    take_anim.push_back(skinned && fbx.has_animation ? skel_path + "/Anim" : "");
    for (const FBXTake& t : fbx.takes) {
      const std::string base = Identifier(t.name.empty() ? "take" : t.name);
      std::string name = base;
      for (int k = 2; names.count(name); ++k) name = base + "_" + std::to_string(k);
      names.insert(name);
      take_names.push_back(name);
      std::string anim_path;
      if (skinned && t.has_skel) {
        anim_path = skel_path + "/Anim_" + name;
        if (!skel::AuthorSkelAnimation(layer.get(), anim_path, fbx.skeleton, t.animation, err)) return nullptr;
      }
      take_anim.push_back(anim_path);
    }
  }
  // With several stacks and animated node transforms, each stack is a
  // variant of the "take" set on /World holding the targets' transform
  // samples and the Skeleton's animationSource (the first one selected).
  const bool take_variants = !fbx.takes.empty() && !fbx.targets.empty();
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
      if (fm.has_clearcoat) {
        j["clearcoat"] = fm.clearcoat;
        j["clearcoatRoughness"] = fm.clearcoat_roughness;
      }
      if (fm.has_ior) j["ior"] = fm.ior;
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
        if (!t.channel.empty()) map["channel"] = t.channel;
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

  double t_begin = 0, t_end = 0;
  bool xform_time = false;
  auto time_range = [&](const std::vector<double>& times) {
    if (times.empty()) return;
    if (!xform_time) t_begin = times.front(), t_end = times.back();
    t_begin = std::min(t_begin, times.front());
    t_end = std::max(t_end, times.back());
    xform_time = true;
  };
  // xformOp:transform: one value, or time samples. Animated targets in take
  // variants get only the op order here (their samples are in the variants).
  auto author_xform = [&](PrimSpec* p, const std::vector<double>& times, const std::vector<Mat>& xforms,
                          bool in_variants) {
    if (xforms.empty()) return;
    if (!in_variants) {
      if (xforms.size() == 1) {
        p->upsert_property("xformOp:transform", Value::MakeMatrix4d(xforms[0].data()), 0);
      } else {
        const PropNameId xid = GetPropNameTable().intern("xformOp:transform");
        p->add_property_slot(xid, TypeId::Matrix4d, PropSlot::kFlagTimeSampled);
        for (size_t k = 0; k < xforms.size() && k < times.size(); ++k)
          p->add_time_sample(xid, times[k], Value::MakeMatrix4d(xforms[k].data()));
        time_range(times);
      }
      p->set_property_type_name("xformOp:transform", "matrix4d");
    }
    Set(p, "xformOpOrder", Value::MakeTokenArray(std::vector<std::string>{"xformOp:transform"}), "token[]", true);
  };
  // Prim paths of the targets (for the take variants).
  std::vector<std::string> target_path(fbx.targets.size());
  std::map<std::pair<int, size_t>, size_t> target_of;
  for (size_t t = 0; t < fbx.targets.size(); ++t) target_of[fbx.targets[t]] = t;
  auto note_target = [&](int kind, size_t index, const std::string& path) {
    auto it = target_of.find({kind, index});
    if (it != target_of.end()) target_path[it->second] = path;
    return it != target_of.end() && take_variants;
  };
  auto unique = [](std::set<std::string>* used, const std::string& raw, const char* fallback) {
    const std::string base = Identifier(raw.empty() ? fallback : raw);
    std::string name = base;
    for (int k = 2; used->count(name); ++k) name = base + "_" + std::to_string(k);
    used->insert(name);
    return name;
  };

  std::set<std::string> used, used_prototypes;
  std::vector<std::string> mesh_path(fbx.meshes.size());
  for (size_t mi = 0; mi < fbx.meshes.size(); ++mi) {
    FBXMesh& m = fbx.meshes[mi];
    if (m.instance_of >= 0) {
      // An instance of a prototype (authored before its first instance).
      const std::string path = "/World/Geometry/" + unique(&used, m.name, "mesh");
      PrimSpec* p = Define(layer.get(), path, "Mesh");
      const std::string& proto = size_t(m.instance_of) < mi ? mesh_path[size_t(m.instance_of)] : std::string();
      if (!p || proto.empty()) {
        if (err) *err = "Cannot define FBX instance prim";
        return nullptr;
      }
      mesh_path[mi] = path;
      p->meta().displayName() = m.name;
      p->meta().references.push_back("<" + proto + ">");
      p->meta().instanceable = true;
      p->meta().instanceable_authored = true;
      author_xform(p, m.xform_times, m.xforms, note_target(0, mi, path));
      continue;
    }
    std::string path;
    if (m.prototype) {
      if (used_prototypes.empty()) {
        PrimSpec* scope = Define(layer.get(), "/World/Prototypes", "Scope");
        if (scope) scope->set_specifier(PrimSpecifier::Class);
      }
      path = "/World/Prototypes/" + unique(&used_prototypes, m.name, "mesh");
    } else {
      path = "/World/Geometry/" + unique(&used, m.name, "mesh");
    }
    mesh_path[mi] = path;
    PrimSpec* p = Define(layer.get(), path, "Mesh");
    if (!p) {
      if (err) *err = "Cannot define FBX mesh prim";
      return nullptr;
    }
    if (m.prototype) p->set_specifier(PrimSpecifier::Class);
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
    // Vertex colors: the first set is displayColor (+ displayOpacity), the
    // others colorN (+ colorNOpacity).
    auto author_colors = [&](const std::string& color, const std::string& opacity, const std::vector<float>& rgba,
                             const std::vector<int32_t>& indices) {
      if (indices.empty() || indices.size() != m.indices.size()) return;
      const size_t nc = rgba.size() / 4;
      std::vector<float> rgb(3 * nc), alpha(nc);
      bool opaque = true;
      for (size_t c = 0; c < nc; ++c) {
        for (size_t q = 0; q < 3; ++q) rgb[3 * c + q] = rgba[4 * c + q];
        alpha[c] = rgba[4 * c + 3];
        opaque &= alpha[c] == 1.0f;
      }
      Set(p, color, Value::MakeFloatCompArray(std::move(rgb), TypeId::Color3f, 3), "color3f[]");
      Interpolation(p, color, "faceVarying");
      Set(p, color + ":indices", Value::MakeIntArray(indices), "int[]");
      if (!opaque) {
        Set(p, opacity, Value::MakeFloatArray(std::move(alpha)), "float[]");
        Interpolation(p, opacity, "faceVarying");
        Set(p, opacity + ":indices", Value::MakeIntArray(indices), "int[]");
      }
    };
    author_colors("primvars:displayColor", "primvars:displayOpacity", m.colors, m.color_indices);
    for (size_t k = 0; k < m.extra_colors.size(); ++k) {
      const std::string pv = "primvars:color" + std::to_string(k + 1);
      author_colors(pv, pv + "Opacity", m.extra_colors[k].values, m.extra_colors[k].indices);
    }
    if (skinned && m.influences > 0 && m.joint_weights.size() == np * size_t(m.influences)) {
      skel::BindMesh(p, skel_path);
      Set(p, "primvars:skel:jointIndices", Value::MakeIntArray(m.joint_indices), "int[]");
      Set(p, "primvars:skel:jointWeights", Value::MakeFloatArray(m.joint_weights), "float[]");
      Interpolation(p, "primvars:skel:jointIndices", "vertex", m.influences);
      Interpolation(p, "primvars:skel:jointWeights", "vertex", m.influences);
    }
    if (!m.prototype) author_xform(p, m.xform_times, m.xforms, note_target(0, mi, path));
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
  // Cameras (UsdGeomCamera) and lights (UsdLux).
  if (!fbx.cameras.empty()) Define(layer.get(), "/World/Cameras", "Xform");
  std::set<std::string> used_cameras, used_lights;
  for (size_t ci = 0; ci < fbx.cameras.size(); ++ci) {
    const FBXCamera& c = fbx.cameras[ci];
    const std::string path = "/World/Cameras/" + unique(&used_cameras, c.name, "camera");
    PrimSpec* p = Define(layer.get(), path, "Camera");
    if (!p) continue;
    p->meta().displayName() = c.name;
    Set(p, "projection", Value::MakeToken(c.ortho ? "orthographic" : "perspective"), "token");
    Set(p, "focalLength", Value(c.focal_length), "float");
    Set(p, "horizontalAperture", Value(c.aperture[0]), "float");
    Set(p, "verticalAperture", Value(c.aperture[1]), "float");
    if (c.offset[0] != 0) Set(p, "horizontalApertureOffset", Value(c.offset[0]), "float");
    if (c.offset[1] != 0) Set(p, "verticalApertureOffset", Value(c.offset[1]), "float");
    Set(p, "clippingRange", Value::MakeFloat2(c.clipping[0], c.clipping[1]), "float2");
    author_xform(p, c.xform_times, c.xforms, note_target(1, ci, path));
  }
  if (!fbx.lights.empty()) Define(layer.get(), "/World/Lights", "Xform");
  for (size_t li = 0; li < fbx.lights.size(); ++li) {
    const FBXLight& l = fbx.lights[li];
    const std::string path = "/World/Lights/" + unique(&used_lights, l.name, "light");
    PrimSpec* p = Define(layer.get(), path, l.type);
    if (!p) continue;
    p->meta().displayName() = l.name;
    Set(p, "inputs:intensity", Value(l.intensity), "float");
    Set(p, "inputs:color", Value::MakeColor3f(l.color[0], l.color[1], l.color[2]), "color3f");
    if (!l.shadow) Set(p, "inputs:shadow:enable", Value(false), "bool");
    if (l.point) Set(p, "treatAsPoint", Value(true), "bool");
    if (l.shaping) {
      p->meta().apiSchemas().push_back("ShapingAPI");
      p->meta().apiSchemasQualifier() = "prepend";
      p->meta().setApiSchemasAuthored();
      Set(p, "inputs:shaping:cone:angle", Value(l.cone_angle), "float");
      Set(p, "inputs:shaping:cone:softness", Value(l.cone_softness), "float");
    }
    author_xform(p, l.xform_times, l.xforms, note_target(2, li, path));
  }
  // Take variants (see take_variants): the selected stack first.
  if (take_variants) {
    PrimVariantSetData set;
    set.name = "take";
    set.selected = take_names[0];
    for (size_t k = 0; k < take_names.size(); ++k) {
      PrimVariantData v;
      v.name = take_names[k];
      v.content = std::make_shared<Layer>();
      Layer* cl = v.content.get();
      auto over = [&](const std::string& path) -> PrimSpec* {
        // "/World/..." -> "/__self__/..."; ancestors are overs too
        const std::string rel = path.substr(std::string("/World").size());
        std::string cur = "/__self__";
        PrimSpec* q = Define(cl, cur, "");
        if (q) q->set_specifier(PrimSpecifier::Over);
        size_t at = 1;
        while (at <= rel.size()) {
          const size_t next = rel.find('/', at);
          cur += "/" + rel.substr(at, next == std::string::npos ? std::string::npos : next - at);
          q = cl->prim_at_path_mutable(cur);
          if (!q) {
            q = Define(cl, cur, "");
            if (q) q->set_specifier(PrimSpecifier::Over);
          }
          if (next == std::string::npos) break;
          at = next + 1;
        }
        return cl->prim_at_path_mutable(cur);
      };
      const std::vector<double>* times = nullptr;
      for (size_t t = 0; t < fbx.targets.size(); ++t) {
        if (target_path[t].empty()) continue;
        const int kind = fbx.targets[t].first;
        const size_t idx = fbx.targets[t].second;
        const std::vector<double>& xt =
            k == 0 ? (kind == 0 ? fbx.meshes[idx].xform_times
                      : kind == 1 ? fbx.cameras[idx].xform_times : fbx.lights[idx].xform_times)
                   : fbx.takes[k - 1].times;
        const std::vector<Mat>& xf =
            k == 0 ? (kind == 0 ? fbx.meshes[idx].xforms : kind == 1 ? fbx.cameras[idx].xforms : fbx.lights[idx].xforms)
                   : fbx.takes[k - 1].xforms[t];
        PrimSpec* q = over(target_path[t]);
        if (!q || xf.empty()) continue;
        const PropNameId xid = GetPropNameTable().intern("xformOp:transform");
        if (xf.size() == 1) {
          q->upsert_property("xformOp:transform", Value::MakeMatrix4d(xf[0].data()), 0);
        } else {
          q->add_property_slot(xid, TypeId::Matrix4d, PropSlot::kFlagTimeSampled);
          for (size_t f = 0; f < xf.size() && f < xt.size(); ++f)
            q->add_time_sample(xid, xt[f], Value::MakeMatrix4d(xf[f].data()));
          times = &xt;
        }
        q->set_property_type_name("xformOp:transform", "matrix4d");
      }
      if (times) time_range(*times);
      if (!take_anim[k].empty()) {
        PrimSpec* q = over(skel_path);
        if (q) q->set_relationship_targets("skel:animationSource", {Path(take_anim[k])});
      }
      set.variants.push_back(std::move(v));
    }
    PrimSpec* world = layer->prim_at_path_mutable("/World");
    if (world) {
      world->meta().variantSets().push_back(std::move(set));
      auto& edits = world->meta().variantSetNameEdits();
      edits.authored = true;
      edits.prepended.push_back("take");
      world->meta().variantSelections().emplace_back("take", take_names[0]);
      world->meta().setVariantSelectionsAuthored();
      world->meta().variantSelection = "take=" + take_names[0];
    }
    // The selected take's animationSource lives in the variant.
    PrimSpec* sk = layer->prim_at_path_mutable(skel_path);
    if (sk) sk->remove_relationship("skel:animationSource");
  }
  for (const FBXTake& t : fbx.takes)
    if (!take_variants && t.has_skel) time_range(t.animation.times);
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
