// SPDX-License-Identifier: Apache-2.0
// usdFBX reader tests: fixture imports (materials, textures, UV sets,
// colors, node animation, unsupported features, budgets, cancellation) and
// deterministic robustness checks (truncation at many offsets, byte and
// length corruption, deep nesting, huge declared arrays). Every malformed
// input must fail (or load) cleanly; run it under ASan/UBSan to catch
// memory errors.
//
//   test_fbx_reader TESTS_DIR [mutations]
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "reader/fbx-reader.hh"
#include "reader/fbx/fbx-inflate.hh"
#include "reader/fbx/fbx-parse.hh"
#include "stage/stage.hh"

using namespace lightusd;

#define REQUIRE(c)                                              \
  do {                                                          \
    if (!(c)) {                                                 \
      std::cerr << __FILE__ << ":" << __LINE__ << ": " #c "\n"; \
      std::exit(1);                                             \
    }                                                           \
  } while (0)

namespace {
std::string dir;

std::vector<uint8_t> Read(const std::string& name) {
  std::ifstream f(dir + "/" + name, std::ios::binary);
  std::stringstream ss;
  ss << f.rdbuf();
  const std::string s = ss.str();
  REQUIRE(!s.empty());
  return std::vector<uint8_t>(s.begin(), s.end());
}

std::shared_ptr<Layer> Load(const std::string& name, const std::vector<uint8_t>& bytes,
                            tydra::import_asset::Options opts, std::string* err) {
  std::string warn;
  return LoadFBXLayerFromMemory(dir + "/" + name, bytes.data(), bytes.size(), opts, &warn, err);
}

const PrimSpec* Prim(const Layer& l, const std::string& path) { return l.prim_at_path(path); }

bool HasProp(const Layer& l, const std::string& prim, const std::string& prop) {
  const PrimSpec* p = Prim(l, prim);
  return p && p->property(prop) != nullptr;
}

// Composed (flattened) copy of an imported layer: instances and take
// variants resolve only through composition.
// (`edit` runs on the imported layer first.)
Layer Flat(const std::string& name, void (*edit)(Layer*) = nullptr) {
  std::string err;
  auto l = Load(name, Read(name), tydra::import_asset::Options(), &err);
  REQUIRE(l);
  if (edit) edit(l.get());
  Stage st;
  st.SetRootLayer(std::move(*l));
  return st.Flatten();
}

const Value* Attr(const Layer& l, const std::string& prim, const std::string& prop) {
  const PrimSpec* p = Prim(l, prim);
  return p ? p->property_value(prop) : nullptr;
}
float Float(const Layer& l, const std::string& prim, const std::string& prop) {
  const Value* v = Attr(l, prim, prop);
  REQUIRE(v && v->as_float());
  return *v->as_float();
}
// Samples of a time-sampled matrix4d property (time -> 16 doubles).
std::vector<std::pair<double, std::vector<double>>> Samples(const Layer& l, const std::string& prim,
                                                            const std::string& prop) {
  std::vector<std::pair<double, std::vector<double>>> out;
  const PrimSpec* p = Prim(l, prim);
  if (!p) return out;
  const auto* ts = p->time_samples(GetPropNameTable().intern(prop));
  if (!ts) return out;
  for (const auto& s : *ts) {
    const Value* v = p->time_sample_value(s.second);
    if (v && v->as_matrix4d()) out.push_back({s.first, std::vector<double>(v->as_matrix4d(), v->as_matrix4d() + 16)});
  }
  return out;
}
const double* Matrix(const Layer& l, const std::string& prim) {
  const Value* v = Attr(l, prim, "xformOp:transform");
  return v ? v->as_matrix4d() : nullptr;
}
bool Near(double a, double b, double eps = 1e-4) { return std::fabs(a - b) <= eps; }
std::string ReportJSON(const std::string& name, const std::vector<uint8_t>& bytes) {
  tydra::import_asset::Options keep;
  auto report = std::make_shared<tydra::import_asset::ImportReport>();
  keep.report = report;
  keep.unsupported_policy = tydra::import_asset::UnsupportedPolicy::Preserve;
  std::string err;
  REQUIRE(Load(name, bytes, keep, &err));
  return report->ToJSON().dump();
}

// Parse + full scene read: must never crash; result may be success or a
// clean failure. Returns success.
bool Survives(const std::vector<uint8_t>& bytes, size_t max_memory = 64u << 20) {
  FBXScene scene;
  std::string warn, err;
  const bool ok = ReadFBXScene(bytes.data(), bytes.size(), "", true, &scene, &warn, &err, 1000, max_memory, 64);
  if (!ok) REQUIRE(!err.empty());
  return ok;
}

// Parse and decode the first node's array (arrays are decoded lazily).
bool ArrayDecodes(const std::vector<uint8_t>& bytes) {
  fbx::Document doc;
  fbx::Limits limits;
  limits.max_memory = 64u << 20;
  std::string err;
  if (!fbx::Parse(bytes.data(), bytes.size(), limits, &doc, &err)) return false;
  std::vector<double> out;
  const bool ok = doc.Doubles(doc.root().first_child, &out, &err);
  if (!ok) REQUIRE(!err.empty());
  return ok;
}

uint32_t rng = 12345;
uint32_t Next() {
  rng = rng * 1664525u + 1013904223u;
  return rng >> 8;
}

void Put32(std::vector<uint8_t>* v, uint32_t x) {
  for (int i = 0; i < 4; ++i) v->push_back(uint8_t(x >> (8 * i)));
}

// Binary FBX 7400 with `depth` nested empty nodes (no sentinels needed for
// the parser to reject it at max_depth).
std::vector<uint8_t> DeepBinary(size_t depth) {
  std::vector<uint8_t> v(reinterpret_cast<const uint8_t*>("Kaydara FBX Binary  \0\x1a\0"),
                         reinterpret_cast<const uint8_t*>("Kaydara FBX Binary  \0\x1a\0") + 23);
  Put32(&v, 7400);
  const size_t rec = 13 + 1;  // header + 1-char name
  const size_t total = 27 + depth * (rec + 13) + 13;
  for (size_t d = 0; d < depth; ++d) {
    // end offset: everything nested inside plus its closing sentinel
    const size_t end = total - 13 - d * 13;
    Put32(&v, uint32_t(end));
    Put32(&v, 0);
    Put32(&v, 0);
    v.push_back(1);
    v.push_back('N');
  }
  for (size_t d = 0; d <= depth; ++d) v.insert(v.end(), 13, 0);
  return v;
}

// One top-level node with a single array property: count, encoding and data.
std::vector<uint8_t> ArrayBinary(char type, uint32_t count, uint32_t encoding, const std::vector<uint8_t>& data) {
  std::vector<uint8_t> v(reinterpret_cast<const uint8_t*>("Kaydara FBX Binary  \0\x1a\0"),
                         reinterpret_cast<const uint8_t*>("Kaydara FBX Binary  \0\x1a\0") + 23);
  Put32(&v, 7400);
  const uint32_t plen = uint32_t(1 + 12 + data.size());
  const uint32_t end = uint32_t(27 + 13 + 1 + plen);
  Put32(&v, end);
  Put32(&v, 1);
  Put32(&v, plen);
  v.push_back(1);
  v.push_back('A');
  v.push_back(uint8_t(type));
  Put32(&v, count);
  Put32(&v, encoding);
  Put32(&v, uint32_t(data.size()));
  v.insert(v.end(), data.begin(), data.end());
  v.insert(v.end(), 13, 0);
  return v;
}

void Fixtures() {
  tydra::import_asset::Options opts;
  std::string err;
  // Embedded texture, vertex colors, Blender PBR properties
  {
    auto l = Load("textured.fbx", Read("textured.fbx"), opts, &err);
    REQUIRE(l);
    REQUIRE(Prim(*l, "/World/Geometry/cube"));
    REQUIRE(HasProp(*l, "/World/Geometry/cube", "primvars:displayColor"));
    REQUIRE(HasProp(*l, "/World/Materials/checker_mat/Map_0", "inputs:file"));
    REQUIRE(l->meta().imported_assets && !l->meta().imported_assets->by_identifier.empty());
  }
  // Texture next to the file (resolved through the importer's reader)
  {
    auto l = Load("textured_ref.fbx", Read("textured_ref.fbx"), opts, &err);
    REQUIRE(l);
    REQUIRE(HasProp(*l, "/World/Materials/checker_mat/Map_0", "inputs:file"));
  }
  // Three materials -> GeomSubsets
  {
    auto l = Load("multimat.fbx", Read("multimat.fbx"), opts, &err);
    REQUIRE(l);
    int subsets = 0;
    for (const char* m : {"material_0", "material_1", "material_2"})
      subsets += Prim(*l, std::string("/World/Geometry/box/") + m) != nullptr;
    REQUIRE(subsets == 3);
    REQUIRE(HasProp(*l, "/World/Materials/red/PreviewSurface", "inputs:metallic"));
  }
  // Node animation of an unskinned mesh
  {
    auto l = Load("hierarchy.fbx", Read("hierarchy.fbx"), opts, &err);
    REQUIRE(l);
    REQUIRE(HasProp(*l, "/World/Geometry/spinner", "xformOp:transform"));
    REQUIRE(!HasProp(*l, "/World/Geometry/part0", "xformOp:transform"));
    // Sampled through the parent's ZXY rotation and non-uniform scale (values
    // from Blender's own evaluation, Z-up -> Y-up).
    const auto spin = Samples(*l, "/World/Geometry/spinner", "xformOp:transform");
    REQUIRE(spin.size() == 12 && spin[0].first == 1 && spin[5].first == 6);
    REQUIRE(Near(spin[0].second[12], 1) && Near(spin[0].second[13], 3) && Near(spin[0].second[14], -2));
    REQUIRE(Near(spin[5].second[12], 1.543541) && Near(spin[5].second[13], 3.574076) &&
            Near(spin[5].second[14], -2.612372));
    REQUIRE(Near(spin[5].second[0], spin[0].second[4]) && Near(spin[5].second[4], -spin[0].second[0]));  // Z 90
  }
  // ASCII: second UV set, colors with alpha, a camera
  {
    auto bytes = Read("ascii_pivots.fbx");
    auto l = Load("ascii_pivots.fbx", bytes, opts, &err);
    REQUIRE(l);
    REQUIRE(HasProp(*l, "/World/Geometry/quadtri", "primvars:st1"));
    REQUIRE(HasProp(*l, "/World/Geometry/quadtri", "primvars:displayOpacity"));
    REQUIRE(Prim(*l, "/World/Geometry/quadtri/material_0") && Prim(*l, "/World/Geometry/quadtri/material_1"));
    REQUIRE(Prim(*l, "/World/Cameras/cam") && Prim(*l, "/World/Cameras/cam")->type_name() == "Camera");
  }
  // Cameras and lights (Blender): axis conventions, film back, clipping,
  // orthographic extent, light types, cone, intensity, animated transform.
  {
    auto l = Load("camlights.fbx", Read("camlights.fbx"), opts, &err);
    REQUIRE(l);
    const double* m = Matrix(*l, "/World/Cameras/persp");
    REQUIRE(m);
    // at (4, 2, 3) (Y-up), looking at the origin down its -Z axis
    REQUIRE(Near(m[12], 4) && Near(m[13], 2) && Near(m[14], 3));
    const double d = std::sqrt(29.0);
    REQUIRE(Near(-m[8], -4 / d) && Near(-m[9], -2 / d) && Near(-m[10], -3 / d));
    REQUIRE(Near(m[5], 0.928477, 1e-3));  // up stays up
    REQUIRE(Near(Float(*l, "/World/Cameras/persp", "focalLength"), 35));
    REQUIRE(Near(Float(*l, "/World/Cameras/persp", "horizontalAperture"), 36, 1e-2));
    REQUIRE(Near(Float(*l, "/World/Cameras/persp", "verticalAperture"), 20.25, 1e-2));  // 16:9, horizontal fit
    const float* clip = Attr(*l, "/World/Cameras/persp", "clippingRange")->as_float2();
    REQUIRE(clip && Near(clip[0], 0.5) && Near(clip[1], 250, 1e-2));
    // orthographic, ortho_scale 8 m (tenths of scene units)
    REQUIRE(Near(Float(*l, "/World/Cameras/top", "horizontalAperture"), 80, 1e-3));
    const double* top = Matrix(*l, "/World/Cameras/top");
    REQUIRE(top && Near(top[9], 1));  // looking down -Y
    REQUIRE(Prim(*l, "/World/Lights/bulb")->type_name() == "SphereLight");
    REQUIRE(Near(Float(*l, "/World/Lights/bulb", "inputs:intensity"), 1000));
    const double* bulb = Matrix(*l, "/World/Lights/bulb");
    const double b = std::sqrt(17.0);
    REQUIRE(bulb && Near(-bulb[8], -2 / b) && Near(-bulb[9], -3 / b) && Near(-bulb[10], 2 / b));
    REQUIRE(Prim(*l, "/World/Lights/sun")->type_name() == "DistantLight");
    const double* sun = Matrix(*l, "/World/Lights/sun");
    REQUIRE(sun && Near(sun[9], 1));  // shining down -Y
    REQUIRE(Prim(*l, "/World/Lights/panel")->type_name() == "RectLight");
    REQUIRE(Near(Float(*l, "/World/Lights/spot", "inputs:shaping:cone:angle"), 30));
    REQUIRE(Near(Float(*l, "/World/Lights/spot", "inputs:shaping:cone:softness"), 0.25));
    const auto spot = Samples(*l, "/World/Lights/spot", "xformOp:transform");
    REQUIRE(spot.size() == 12 && Near(spot.front().second[12], -3) && Near(spot.back().second[12], 3));
  }
  // Hand-written: animation layers, takes, FBX SDK camera/light conventions,
  // vertex color sets, unsupported-feature policies.
  {
    auto bytes = Read("layers.fbx");
    auto l = Load("layers.fbx", bytes, opts, &err);
    REQUIRE(l);
    const PrimSpec* world = Prim(*l, "/World");
    REQUIRE(world && world->meta().variantSets().size() == 1 && world->meta().variantSets()[0].variants.size() == 2);
    Layer flat = Flat("layers.fbx");
    auto box = Samples(flat, "/World/Geometry/box", "xformOp:transform");
    REQUIRE(box.size() == 31);
    // base X 0 -> 2, additive +1 Y, additive Z 90 rotation; the muted and
    // 50% layers are skipped
    REQUIRE(Near(box[0].second[12], 0) && Near(box[0].second[13], 1) && Near(box[0].second[14], 0));
    REQUIRE(Near(box[30].second[12], 2) && Near(box[30].second[13], 1));
    REQUIRE(Near(box[0].second[1], 1) && Near(box[0].second[4], -1));  // x axis -> +Y
    // the second take, selected
    flat = Flat("layers.fbx", [](Layer* layer) {
      PrimSpec* w = layer->prim_at_path_mutable("/World");
      for (auto& set : w->meta().variantSets()) set.selected = "idle";
      for (auto& sel : w->meta().variantSelections()) sel.second = "idle";
      w->meta().variantSelection = "take=idle";
    });
    box = Samples(flat, "/World/Geometry/box", "xformOp:transform");
    REQUIRE(box.size() == 16 && Near(box[0].second[14], 5));
    // OrthoZoom * 30 scene units (meters), 2:1 horizontal fit
    REQUIRE(Near(Float(*l, "/World/Cameras/ortho", "horizontalAperture"), 600, 1e-2));
    REQUIRE(Near(Float(*l, "/World/Cameras/ortho", "verticalAperture"), 300, 1e-2));
    REQUIRE(Near(Float(*l, "/World/Lights/spot", "inputs:shaping:cone:angle"), 20));
    REQUIRE(Near(Float(*l, "/World/Lights/spot", "inputs:shaping:cone:softness"), 0.5));
    REQUIRE(Near(Float(*l, "/World/Lights/spot", "inputs:intensity"), 2.5));
    REQUIRE(HasProp(*l, "/World/Lights/spot", "inputs:shadow:enable"));
    REQUIRE(Prim(*l, "/World/Lights/orb")->type_name() == "SphereLight" && !Prim(*l, "/World/Lights/fog"));
    REQUIRE(HasProp(*l, "/World/Geometry/box", "primvars:displayColor"));
    REQUIRE(HasProp(*l, "/World/Geometry/box", "primvars:color1"));
    REQUIRE(HasProp(*l, "/World/Geometry/box", "primvars:color1Opacity"));
    REQUIRE(l->meta().customLayerData_set);
    auto strict = opts;
    strict.unsupported_policy = tydra::import_asset::UnsupportedPolicy::Error;
    err.clear();
    REQUIRE(!Load("layers.fbx", bytes, strict, &err));
    const std::string report = ReportJSON("layers.fbx", bytes);
    for (const char* f : {"fbx.anim_layer_muted", "fbx.anim_layer_weight", "fbx.light_volume", "fbx.light_decay",
                          "fbx.camera_ortho_extent", "fbx.light_area_size"})
      REQUIRE(report.find(f) != std::string::npos);
  }
  // Several stacks (Blender actions): one SkelAnimation each, take variants
  // for the node animation.
  {
    auto l = Load("takes.fbx", Read("takes.fbx"), opts, &err);
    REQUIRE(l);
    const PrimSpec* world = Prim(*l, "/World");
    REQUIRE(world && world->meta().variantSets().size() == 1);
    const size_t takes = world->meta().variantSets()[0].variants.size();
    REQUIRE(takes >= 2);
    size_t anims = 0;
    for (const auto& p : l->prims()) anims += p.type_name() == "SkelAnimation";
    REQUIRE(anims == takes);
    Layer flat = Flat("takes.fbx");
    REQUIRE(Samples(flat, "/World/Geometry/mover", "xformOp:transform").size() > 1);
    const PrimSpec* sk = Prim(flat, "/World/Skel");
    REQUIRE(sk && sk->relationship("skel:animationSource") && !sk->relationship("skel:animationSource")->empty());
  }
  // Shared geometry: one prototype, three instances; two UV and color sets.
  {
    auto l = Load("instances.fbx", Read("instances.fbx"), opts, &err);
    REQUIRE(l);
    REQUIRE(Prim(*l, "/World/Prototypes/tile") && HasProp(*l, "/World/Prototypes/tile", "points"));
    REQUIRE(Prim(*l, "/World/Prototypes/tile")->specifier() == PrimSpecifier::Class);
    REQUIRE(HasProp(*l, "/World/Prototypes/tile", "primvars:st1"));
    REQUIRE(HasProp(*l, "/World/Prototypes/tile", "primvars:color1"));
    int instances = 0;
    for (const char* n : {"tile", "tile_copy0", "tile_copy1"}) {
      const PrimSpec* p = Prim(*l, std::string("/World/Geometry/") + n);
      REQUIRE(p && p->meta().instanceable && p->meta().references.size() == 1);
      REQUIRE(!HasProp(*l, std::string("/World/Geometry/") + n, "points") && Matrix(*l, p->path().str()));
      ++instances;
    }
    REQUIRE(instances == 3);
    Layer flat = Flat("instances.fbx");
    REQUIRE(HasProp(flat, "/World/Geometry/tile_copy1", "points"));
  }
  // Material conventions: Standard Surface, Stingray PBS, Phong transparency
  {
    auto bytes = Read("materials.fbx");
    auto l = Load("materials.fbx", bytes, opts, &err);
    REQUIRE(l);
    const std::string s = "/World/Materials/surface/PreviewSurface", g = "/World/Materials/stingray/PreviewSurface",
                      ph = "/World/Materials/phong/PreviewSurface";
    const float* base = Attr(*l, s, "inputs:diffuseColor")->as_float3();
    REQUIRE(base && Near(base[0], 0.5) && Near(base[1], 0));  // Maya|base * Maya|baseColor
    const float* em = Attr(*l, s, "inputs:emissiveColor")->as_float3();
    REQUIRE(em && Near(em[1], 2));  // emission * emissionColor
    REQUIRE(Near(Float(*l, s, "inputs:opacity"), 0.5) && Near(Float(*l, s, "inputs:metallic"), 0.7));
    REQUIRE(Near(Float(*l, s, "inputs:roughness"), 0.3) && Near(Float(*l, s, "inputs:clearcoat"), 0.4));
    REQUIRE(Near(Float(*l, s, "inputs:clearcoatRoughness"), 0.2) && Near(Float(*l, s, "inputs:ior"), 1.33));
    const PrimSpec* sp = Prim(*l, s);
    for (const char* in : {"inputs:normal", "inputs:metallic", "inputs:opacity"}) REQUIRE(sp->connection(in));
    const float* sem = Attr(*l, g, "inputs:emissiveColor")->as_float3();
    REQUIRE(sem && Near(sem[0], 0.5) && Near(sem[2], 0));  // emissive * emissive_intensity
    REQUIRE(Prim(*l, g)->connection("inputs:occlusion") && Prim(*l, g)->connection("inputs:emissiveColor"));
    REQUIRE(Near(Float(*l, ph, "inputs:opacity"), 0.75));  // 1 - TransparentColor * TransparencyFactor
    const auto* op = Prim(*l, ph)->connection("inputs:opacity");
    REQUIRE(op && op->size() == 1 && (*op)[0].str().find("outputs:a") != std::string::npos);
    REQUIRE(!Prim(*l, ph)->connection("inputs:normal"));  // bump maps are not normal maps
    const std::string report = ReportJSON("materials.fbx", bytes);
    for (const char* f : {"fbx.material_property", "fbx.bump_map", "fbx.texture_property", "fbx.material_approx"})
      REQUIRE(report.find(f) != std::string::npos);
  }
  // FBX 6.1 (ASCII and binary): static scene, Properties60, names as ids
  for (const char* name : {"legacy61.fbx", "legacy61_bin.fbx"}) {
    auto bytes = Read(name);
    auto l = Load(name, bytes, opts, &err);
    REQUIRE(l);
    const Value* pts = Attr(*l, "/World/Geometry/tri", "points");
    REQUIRE(pts);
    const auto p0 = pts->as_float_array();
    REQUIRE(p0.size() >= 3);
    // group (Z 90) * tri at (1, 2, 3), Z-up -> Y-up
    REQUIRE(Near(p0[0], -2) && Near(p0[1], 3) && Near(p0[2], -1));
    REQUIRE(Prim(*l, "/World/Geometry/tri/material_1"));
    REQUIRE(Near(Float(*l, "/World/Cameras/cam", "focalLength"), 35));
    REQUIRE(Near(Float(*l, "/World/Lights/lamp", "inputs:intensity"), 2));
    REQUIRE(Prim(*l, "/World/Skel") && HasProp(*l, "/World/Geometry/strip", "primvars:skel:jointWeights"));
    REQUIRE(ReportJSON(name, bytes).find("fbx.legacy_takes") != std::string::npos);
  }
  // Budget and cancellation
  {
    auto bytes = Read("hierarchy.fbx");
    auto small = opts;
    small.max_memory = bytes.size() + 4096;
    err.clear();
    REQUIRE(!Load("hierarchy.fbx", bytes, small, &err));
    REQUIRE(err.find("limit") != std::string::npos || err.find("budget") != std::string::npos);
    auto cancel = opts;
    cancel.progress = [](const char*, uint64_t, uint64_t) { return false; };
    err.clear();
    REQUIRE(!Load("hierarchy.fbx", bytes, cancel, &err));
    REQUIRE(err.find("cancel") != std::string::npos);
  }
  // Sidecar path (skeleton + animation only)
  {
    auto bytes = Read("../obj-skel/rig.fbx");
    FBXScene s;
    std::string warn;
    REQUIRE(ReadFBXScene(bytes.data(), bytes.size(), "", false, &s, &warn, &err));
    REQUIRE(s.skeleton.names.size() == 3 && s.has_animation && s.meshes.empty());
  }
}

void Inflate() {
  // stored block "abc" with a valid header and Adler-32
  const uint8_t z[] = {0x78, 0x01, 0x01, 0x03, 0x00, 0xfc, 0xff, 'a', 'b', 'c', 0x02, 0x4d, 0x01, 0x27};
  uint8_t out[3];
  const char* why = nullptr;
  REQUIRE(fbx::ZlibDecode(z, sizeof(z), out, 3, &why) && std::memcmp(out, "abc", 3) == 0);
  uint8_t small[2];
  REQUIRE(!fbx::ZlibDecode(z, sizeof(z), small, 2, &why));  // larger than declared
  uint8_t big[4];
  REQUIRE(!fbx::ZlibDecode(z, sizeof(z), big, 4, &why));  // smaller than declared
  uint8_t bad[sizeof(z)];
  std::memcpy(bad, z, sizeof(z));
  bad[sizeof(z) - 1] ^= 1;
  REQUIRE(!fbx::ZlibDecode(bad, sizeof(bad), out, 3, &why));  // checksum
  for (size_t n = 0; n < sizeof(z); ++n) REQUIRE(!fbx::ZlibDecode(z, n, out, 3, &why));
}

void Robustness(int mutations) {
  // Synthetic hostile structures
  REQUIRE(!Survives(DeepBinary(100000)));
  REQUIRE(Survives(DeepBinary(16)));
  REQUIRE(!ArrayDecodes(ArrayBinary('d', 0x7fffffffu, 1, std::vector<uint8_t>(16, 0x78))));
  REQUIRE(!ArrayDecodes(ArrayBinary('d', 1000, 0, std::vector<uint8_t>(16, 0))));  // length mismatch
  REQUIRE(!ArrayDecodes(ArrayBinary('d', 4, 7, std::vector<uint8_t>(32, 0))));     // unknown encoding
  REQUIRE(!ArrayDecodes(ArrayBinary('d', 2, 1, std::vector<uint8_t>(16, 0x78))));  // corrupt zlib
  REQUIRE(ArrayDecodes(ArrayBinary('i', 4, 0, std::vector<uint8_t>(16, 0))));
  {
    std::string deep = "FBXHeaderExtension: {\nFBXVersion: 7400\n}\n";
    for (int i = 0; i < 100000; ++i) deep += "N: {";
    std::vector<uint8_t> v(deep.begin(), deep.end());
    REQUIRE(!Survives(v));
    const std::string huge =
        "FBXHeaderExtension: {\nFBXVersion: 7400\n}\nObjects: {\nGeometry: 1, \"Geometry::g\", \"Mesh\" {\n"
        "Vertices: *4000000000 { a: 0,0,0 }\nPolygonVertexIndex: *3 { a: 0,0,-1 }\n}\nModel: 2, \"Model::m\", \"Mesh\" {\n}\n}\n"
        "Connections: {\nC: \"OO\",1,2\nC: \"OO\",2,0\n}\n";
    std::vector<uint8_t> h(huge.begin(), huge.end());
    REQUIRE(!Survives(h));
    const std::string unterminated = "FBXHeaderExtension: {\nFBXVersion: 7400\n}\nA: \"abc";
    REQUIRE(!Survives(std::vector<uint8_t>(unterminated.begin(), unterminated.end())));
    const std::string old = "FBXHeaderExtension: {\nFBXVersion: 5800\n}\n";
    REQUIRE(!Survives(std::vector<uint8_t>(old.begin(), old.end())));
  }
  // Hostile values on the new paths: cameras/lights with absurd or
  // non-finite properties, layers with odd weights/modes, 6.x self- and
  // dangling connections, a shared geometry on a parenting cycle.
  {
    const char* head = "FBXHeaderExtension: {\nFBXVersion: 7400\n}\n";
    const std::string tri =
        "Geometry: 1, \"Geometry::g\", \"Mesh\" {\nVertices: *9 { a: 0,0,0,1,0,0,0,1,0 }\n"
        "PolygonVertexIndex: *3 { a: 0,1,-3 }\n}\n";
    const std::vector<std::string> hostile = {
        std::string(head) + "Objects: {\nModel: 2, \"Model::c\", \"Camera\" {\n}\n"
            "NodeAttribute: 3, \"NodeAttribute::c\", \"Camera\" {\nProperties70: {\n"
            "P: \"FilmWidth\", \"double\", \"Number\", \"\",1e308\nP: \"FilmHeight\", \"double\", \"Number\", \"\",-1\n"
            "P: \"AspectRatioMode\", \"enum\", \"\", \"\",4\nP: \"AspectWidth\", \"double\", \"Number\", \"\",1e308\n"
            "P: \"AspectHeight\", \"double\", \"Number\", \"\",1e308\nP: \"GateFit\", \"enum\", \"\", \"\",99\n"
            "P: \"CameraProjectionType\", \"enum\", \"\", \"\",1\nP: \"OrthoZoom\", \"double\", \"Number\", \"\",-5\n"
            "P: \"NearPlane\", \"double\", \"Number\", \"\",1e308\nP: \"FarPlane\", \"double\", \"Number\", \"\",-1\n"
            "}\n}\n}\nConnections: {\nC: \"OO\",2,0\nC: \"OO\",3,2\n}\n",
        std::string(head) + "Objects: {\nModel: 2, \"Model::l\", \"Light\" {\n}\n"
            "NodeAttribute: 3, \"NodeAttribute::l\", \"Light\" {\nProperties70: {\n"
            "P: \"LightType\", \"enum\", \"\", \"\",2\nP: \"OuterAngle\", \"Number\", \"\", \"A\",1e308\n"
            "P: \"InnerAngle\", \"Number\", \"\", \"A\",-7\nP: \"Intensity\", \"Number\", \"\", \"A\",-1e308\n"
            "P: \"Color\", \"Color\", \"\", \"A\",1e308,-1,0\n}\n}\n}\nConnections: {\nC: \"OO\",2,0\nC: \"OO\",3,2\n}\n",
        std::string(head) + "Objects: {\n" + tri + "Model: 2, \"Model::a\", \"Mesh\" {\n}\nModel: 4, \"Model::b\", \"Mesh\" {\n}\n"
            "AnimationStack: 5, \"AnimStack::s\", \"\" {\nProperties70: {\nP: \"LocalStart\", \"KTime\", \"Time\", \"\",0\n"
            "P: \"LocalStop\", \"KTime\", \"Time\", \"\",46186158000\n}\n}\n"
            "AnimationLayer: 6, \"AnimLayer::x\", \"\" {\n}\nAnimationLayer: 7, \"AnimLayer::y\", \"\" {\nProperties70: {\n"
            "P: \"BlendMode\", \"enum\", \"\", \"\",77\nP: \"Weight\", \"Number\", \"\", \"A\",100\n}\n}\n"
            "AnimationCurveNode: 8, \"AnimCurveNode::R\", \"\" {\n}\nAnimationStack: 9, \"AnimStack::t\", \"\" {\n}\n}\n"
            "Connections: {\nC: \"OO\",1,2\nC: \"OO\",1,4\nC: \"OO\",2,4\nC: \"OO\",4,2\nC: \"OO\",6,5\nC: \"OO\",7,5\n"
            "C: \"OO\",8,7\nC: \"OP\",8,2, \"Lcl Rotation\"\nC: \"OP\",8,4, \"Lcl Scaling\"\n}\n",
        "FBXHeaderExtension: {\nFBXVersion: 6100\n}\nObjects: {\nModel: \"Model::m\", \"Mesh\" {\n"
            "Vertices: 0,0,0,1,0,0,0,1,0\nPolygonVertexIndex: 0,1,-3\n}\nModel: \"Model::m\", \"Camera\" {\n}\n"
            "Deformer: \"Deformer::s\", \"Skin\" {\n}\nModel: \"Model::Scene\", \"Null\" {\n}\n}\n"
            "Connections: {\nConnect: \"OO\", \"Model::m\", \"Model::m\"\nConnect: \"OO\", \"Model::x\", \"Model::Scene\"\n"
            "Connect: \"OO\", \"Deformer::s\", \"Model::m\"\nConnect: \"OP\", \"Model::m\"\nConnect: \"QQ\", 1, 2\n}\n",
    };
    for (const std::string& h : hostile) {
      std::vector<uint8_t> v(h.begin(), h.end());
      REQUIRE(Survives(v));
      std::string err;
      auto l = Load("hostile.fbx", v, tydra::import_asset::Options(), &err);
      REQUIRE(l);
      for (const auto& p : l->prims())
        for (const char* a : {"horizontalAperture", "verticalAperture", "focalLength", "inputs:intensity",
                              "inputs:shaping:cone:angle", "inputs:shaping:cone:softness"})
          if (const Value* x = p.property_value(a))
            REQUIRE(x->as_float() && std::isfinite(*x->as_float()) && *x->as_float() >= 0);
      for (size_t n = 0; n < v.size(); n += 7) {
        std::vector<uint8_t> t(v.begin(), v.begin() + long(n));
        Survives(t);
      }
    }
  }
  // Truncation at many offsets and random corruption of every fixture.
  size_t loaded = 0, failed = 0;
  for (const char* name : {"../obj-skel/rig.fbx", "../obj-skel/rig_blend.fbx", "textured.fbx", "multimat.fbx",
                           "hierarchy.fbx", "ascii_pivots.fbx", "camlights.fbx", "takes.fbx", "instances.fbx",
                           "layers.fbx", "materials.fbx", "legacy61.fbx", "legacy61_bin.fbx"}) {
    const auto bytes = Read(name);
    REQUIRE(Survives(bytes));
    const size_t step = bytes.size() > 4096 ? bytes.size() / 1500 : 1;
    for (size_t n = 0; n < bytes.size(); n += (n < 512 ? 1 : step)) {
      std::vector<uint8_t> t(bytes.begin(), bytes.begin() + long(n));
      (Survives(t) ? loaded : failed)++;
    }
    for (int m = 0; m < mutations; ++m) {
      std::vector<uint8_t> c = bytes;
      const int edits = 1 + int(Next() % 8);
      for (int e = 0; e < edits; ++e) {
        const size_t at = Next() % c.size();
        switch (Next() % 4) {
          case 0: c[at] ^= uint8_t(1u << (Next() % 8)); break;
          case 1: c[at] = uint8_t(Next()); break;
          case 2:  // a plausible length/count field set huge
            for (size_t k = 0; k < 4 && at + k < c.size(); ++k) c[at + k] = k == 3 ? 0x7f : 0xff;
            break;
          default:  // small count/length shift
            if (at + 1 < c.size()) c[at] = uint8_t(c[at] + 1 + Next() % 3);
        }
      }
      (Survives(c) ? loaded : failed)++;
    }
  }
  std::printf("robustness: %zu inputs loaded, %zu rejected cleanly\n", loaded, failed);
}
}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: test_fbx_reader TESTS_FBX_DIR [mutations]\n");
    return 2;
  }
  dir = argv[1];
  const int mutations = argc > 2 ? std::atoi(argv[2]) : 400;
  Inflate();
  Fixtures();
  Robustness(mutations);
  std::printf("ok\n");
  return 0;
}
