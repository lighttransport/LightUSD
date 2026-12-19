// SPDX-License-Identifier: Apache-2.0
// glTF importer (src/reader/gltf-reader.cc): the Blender fixtures in
// tests/gltf (argv[1]) and hand-written glTF documents for the accessor,
// extension, failure and budget paths.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "../../src/pcp/layer-registry.hh"
#include "load-usd.hh"
#include "reader/gltf-reader.hh"
#include "stage/stage.hh"
#include "writer/usdz-writer.hh"

using namespace lightusd;
namespace ia = lightusd::tydra::import_asset;

#define REQUIRE(c)                                             \
  do {                                                         \
    if (!(c)) {                                                \
      std::cerr << __FILE__ << ":" << __LINE__ << ": " #c "\n"; \
      std::exit(1);                                            \
    }                                                          \
  } while (0)

namespace {
std::string dir;

std::vector<uint8_t> ReadFile(const std::string& name) {
  std::ifstream f(dir + "/" + name, std::ios::binary);
  REQUIRE(f);
  return std::vector<uint8_t>(std::istreambuf_iterator<char>(f), {});
}
const PrimSpec* P(const std::shared_ptr<Layer>& l, const std::string& path) {
  const PrimSpec* p = l->prim_at_path(path);
  if (!p) std::cerr << "missing prim " << path << "\n";
  return p;
}
std::string Token(const PrimSpec* p, const char* name) {
  const Value* v = p ? p->property_value(name) : nullptr;
  return v && v->as_token().data() ? std::string(v->as_token()) : std::string();
}
std::string Asset(const PrimSpec* p, const char* name) {
  const Value* v = p ? p->property_value(name) : nullptr;
  return v && v->as_asset_path().data() ? std::string(v->as_asset_path()) : std::string();
}
std::vector<float> Floats(const PrimSpec* p, const char* name) {
  const Value* v = p ? p->property_value(name) : nullptr;
  if (!v) return {};
  auto a = v->as_float_array();
  return std::vector<float>(a.begin(), a.end());
}
std::vector<int32_t> Ints(const PrimSpec* p, const char* name) {
  const Value* v = p ? p->property_value(name) : nullptr;
  if (!v) return {};
  auto a = v->as_int_array();
  return std::vector<int32_t>(a.begin(), a.end());
}
float Float(const PrimSpec* p, const char* name) {
  const Value* v = p ? p->property_value(name) : nullptr;
  float f = NAN;
  if (v) v->to_float(&f);
  return f;
}
std::vector<float> Vec(const PrimSpec* p, const char* name, int n) {
  const Value* v = p ? p->property_value(name) : nullptr;
  std::vector<float> out(size_t(n), NAN);
  if (v && n == 2) v->to_float2(out.data());
  if (v && n == 3) v->to_float3(out.data());
  if (v && n == 4) v->to_float4(out.data());
  return out;
}
std::string Conn(const PrimSpec* p, const char* name) {
  const auto* c = p ? p->connection(name) : nullptr;
  return c && !c->empty() ? (*c)[0].str() : std::string();
}
std::string Rel(const PrimSpec* p, const char* name) {
  const auto* c = p ? p->relationship(name) : nullptr;
  return c && !c->empty() ? (*c)[0].str() : std::string();
}
bool Near(float a, float b, float tol = 1e-4f) { return std::fabs(a - b) <= tol; }

std::shared_ptr<Layer> Load(const std::string& name, ia::Options options = {},
                            std::string* warn = nullptr, std::string* err = nullptr) {
  std::string w, e;
  options.up_axis = "Y";
  auto layer = LoadGLTFLayerFromFile(dir + "/" + name, options, &w, &e);
  if (!layer) std::cerr << name << ": " << e << "\n";
  if (warn) *warn = w;
  if (err) *err = e;
  return layer;
}
std::shared_ptr<Layer> LoadText(const std::string& text, ia::Options options = {},
                                std::string* warn = nullptr, std::string* err = nullptr,
                                const std::string& source = "memory:doc.gltf") {
  std::string w, e;
  options.up_axis = options.up_axis_explicit ? options.up_axis : "Y";
  auto layer = LoadGLTFLayerFromMemory(source, reinterpret_cast<const uint8_t*>(text.data()),
                                       text.size(), options, &w, &e);
  if (warn) *warn = w;
  if (err) *err = e;
  return layer;
}

std::string B64(const std::vector<uint8_t>& in) {
  static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  size_t i = 0;
  for (; i + 2 < in.size(); i += 3) {
    const uint32_t v = (uint32_t(in[i]) << 16) | (uint32_t(in[i + 1]) << 8) | in[i + 2];
    for (int k = 3; k >= 0; --k) out += t[(v >> (6 * k)) & 63];
  }
  if (i + 1 == in.size()) {
    const uint32_t v = uint32_t(in[i]) << 16;
    out += t[(v >> 18) & 63];
    out += t[(v >> 12) & 63];
    out += "==";
  } else if (i + 2 == in.size()) {
    const uint32_t v = (uint32_t(in[i]) << 16) | (uint32_t(in[i + 1]) << 8);
    out += t[(v >> 18) & 63];
    out += t[(v >> 12) & 63];
    out += t[(v >> 6) & 63];
    out += '=';
  }
  return out;
}
template <class T>
void Put(std::vector<uint8_t>* b, std::initializer_list<T> values) {
  for (T v : values) {
    const auto* p = reinterpret_cast<const uint8_t*>(&v);
    b->insert(b->end(), p, p + sizeof(T));
  }
}

// A quad as an interleaved float POSITION + normalized ushort TEXCOORD_0
// (KHR_mesh_quantization, byteStride 16), a TRIANGLE_STRIP of ubyte indices
// and a sparse morph target; textured with KHR_texture_transform.
std::string QuadDoc(const std::string& extensions_used, const std::string& extensions_required,
                    int mode = 5) {
  std::vector<uint8_t> b;
  const float pos[4][3] = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {1, 1, 0}};
  const uint16_t uv[4][2] = {{0, 0}, {65535, 0}, {0, 65535}, {65535, 32767}};
  for (int i = 0; i < 4; ++i) {
    Put<float>(&b, {pos[i][0], pos[i][1], pos[i][2]});
    Put<uint16_t>(&b, {uv[i][0], uv[i][1]});
  }
  Put<uint8_t>(&b, {0, 1, 2, 3});  // 64: strip indices
  Put<uint8_t>(&b, {3, 0, 0, 0});  // 68: sparse index (+ padding)
  Put<float>(&b, {0, 0, 1});       // 72: sparse value
  const std::string png = B64({0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'});
  return R"({"asset":{"version":"2.0"},)" + extensions_used + extensions_required +
         R"("scene":0,"scenes":[{"nodes":[0]}],
"nodes":[{"name":"quad","mesh":0,"weights":[0.5]}],
"meshes":[{"name":"quad","extras":{"targetNames":["lift"]},"primitives":[{"attributes":{"POSITION":0,"TEXCOORD_0":1},"indices":2,"mode":)" +
         std::to_string(mode) + R"(,"material":0,"targets":[{"POSITION":3}]}]}],
"materials":[{"name":"mat","pbrMetallicRoughness":{"baseColorTexture":{"index":0,
  "extensions":{"KHR_texture_transform":{"offset":[0.5,0],"scale":[2,2]}}}},"alphaMode":"MASK","alphaCutoff":0.25}],
"textures":[{"source":0,"sampler":0}],"samplers":[{"wrapS":33071,"wrapT":33648}],
"images":[{"uri":"data:image/png;base64,)" + png + R"("}],
"accessors":[
 {"bufferView":0,"componentType":5126,"count":4,"type":"VEC3","min":[0,0,0],"max":[1,1,0]},
 {"bufferView":0,"byteOffset":12,"componentType":5123,"normalized":true,"count":4,"type":"VEC2"},
 {"bufferView":1,"componentType":5121,"count":4,"type":"SCALAR"},
 {"componentType":5126,"count":4,"type":"VEC3","sparse":{"count":1,
   "indices":{"bufferView":2,"componentType":5121},"values":{"bufferView":3}}}],
"bufferViews":[{"buffer":0,"byteOffset":0,"byteLength":64,"byteStride":16},
 {"buffer":0,"byteOffset":64,"byteLength":4},{"buffer":0,"byteOffset":68,"byteLength":1},
 {"buffer":0,"byteOffset":72,"byteLength":12}],
"buffers":[{"byteLength":84,"uri":"data:application/octet-stream;base64,)" +
         B64(b) + R"("}]})";
}
const char* kUsed =
    R"("extensionsUsed":["KHR_texture_transform","KHR_mesh_quantization","EXT_fancy_thing"],)";
const char* kRequired = R"("extensionsRequired":["KHR_mesh_quantization"],)";

bool HasFeature(const ia::ImportReport& r, const std::string& name, const std::string& disp) {
  for (const auto& f : r.features)
    if (f["name"].get<std::string>() == name && f["disposition"].get<std::string>() == disp)
      return true;
  return false;
}
}  // namespace

int main(int argc, char** argv) {
  REQUIRE(argc > 1);
  dir = argv[1];

  // --- textured cube, image in the GLB BIN chunk
  {
    auto l = Load("tex_cube.glb");
    REQUIRE(l);
    REQUIRE(l->meta().upAxis == "Y" && l->meta().metersPerUnit == 1.0);
    REQUIRE(l->meta().defaultPrim == "World");
    REQUIRE(P(l, "/World")->type_name() == "Xform");
    const PrimSpec* mesh = P(l, "/World/cube/cube");
    REQUIRE(mesh && mesh->type_name() == "Mesh");
    REQUIRE(Floats(mesh, "points").size() == 24 * 3);  // UV seams split the corners
    REQUIRE(Ints(mesh, "faceVertexCounts").size() == 12);
    REQUIRE(Ints(mesh, "faceVertexIndices").size() == 36);
    REQUIRE(Floats(mesh, "normals").size() == 24 * 3);
    REQUIRE(Floats(mesh, "primvars:st").size() == 24 * 2);
    const auto ext = Floats(mesh, "extent");
    REQUIRE(ext.size() == 6 && Near(ext[0], -0.5f) && Near(ext[4], 0.5f));
    REQUIRE(Rel(mesh, "material:binding") == "/World/Materials/checker_mat");
    const PrimSpec* ps = P(l, "/World/Materials/checker_mat/PreviewSurface");
    REQUIRE(Token(ps, "info:id") == "UsdPreviewSurface");
    REQUIRE(Conn(ps, "inputs:diffuseColor") ==
            "/World/Materials/checker_mat/baseColorTexture.outputs:rgb");
    REQUIRE(Near(Float(ps, "inputs:roughness"), 0.6f) && Near(Float(ps, "inputs:metallic"), 0));
    const PrimSpec* tex = P(l, "/World/Materials/checker_mat/baseColorTexture");
    const std::string file = Asset(tex, "inputs:file");
    REQUIRE(file == "textures/tex_cube_checker.png");
    REQUIRE(Token(tex, "inputs:sourceColorSpace") == "sRGB");
    REQUIRE(Conn(tex, "inputs:st") == "/World/Materials/checker_mat/baseColorTexture_uv.outputs:result");
    const auto& assets = l->meta().imported_assets;
    REQUIRE(assets && assets->generated.count(file));
    const auto& png = *assets->by_identifier.at(file);
    REQUIRE(png.size() > 8 && png[1] == 'P' && png[2] == 'N' && png[3] == 'G');
  }
  // --- the same cube with an external .bin and .png (filesystem below the source)
  {
    auto l = Load("tex_cube.gltf");
    REQUIRE(l && Floats(P(l, "/World/cube/cube"), "points").size() == 24 * 3);
    const std::string file =
        Asset(P(l, "/World/Materials/checker_mat/baseColorTexture"), "inputs:file");
    REQUIRE(file.size() > 12 && file.substr(file.size() - 12) == "/checker.png");
    REQUIRE(l->meta().imported_assets->by_identifier.count(file));
    REQUIRE(!l->meta().imported_assets->generated.count(file));
  }
  // --- resolver hooks: every dependency goes through options.open
  {
    std::vector<std::string> asked;
    ia::Options o;
    o.open = [&](const std::string& name, const std::string& anchor, ia::AssetSource* src,
                 std::string* why) {
      asked.push_back(name + "@" + anchor);
      if (name != "tex_cube.bin" && name != "checker.png") {
        if (why) *why = "no " + name;
        return false;
      }
      src->identifier = "mem:" + name;
      src->read = [name](std::vector<uint8_t>* out, std::string*) {
        *out = ReadFile(name);
        return true;
      };
      return true;
    };
    const auto bytes = ReadFile("tex_cube.gltf");
    std::string w, e;
    o.up_axis = "Y";
    auto l = LoadGLTFLayerFromMemory("mem:tex_cube.gltf", bytes.data(), bytes.size(), o, &w, &e);
    REQUIRE(l);
    REQUIRE(asked.size() == 2 && asked[0] == "tex_cube.bin@mem:tex_cube.gltf" &&
            asked[1] == "checker.png@mem:tex_cube.gltf");
    REQUIRE(Asset(P(l, "/World/Materials/checker_mat/baseColorTexture"), "inputs:file") ==
            "mem:checker.png");
    // A buffer the resolver cannot provide fails the import; nothing falls
    // back to the filesystem.
    ia::Options deny;
    deny.open = [](const std::string&, const std::string&, ia::AssetSource*, std::string* why) {
      *why = "denied";
      return false;
    };
    REQUIRE(!LoadGLTFLayerFromMemory(dir + "/tex_cube.gltf", bytes.data(), bytes.size(), deny,
                                     &w, &e));
    REQUIRE(e.find("denied") != std::string::npos);
    // No anchor and no hooks: external buffers are refused.
    REQUIRE(!LoadGLTFLayerFromMemory("", bytes.data(), bytes.size(), ia::Options{}, &w, &e));
  }
  // --- two materials: one mesh prim per primitive
  {
    auto l = Load("multi_mat.glb");
    REQUIRE(l);
    const PrimSpec* a = P(l, "/World/strip/strip_0");
    const PrimSpec* b = P(l, "/World/strip/strip_1");
    REQUIRE(a && b && Ints(a, "faceVertexCounts").size() == 2 && Ints(b, "faceVertexCounts").size() == 2);
    REQUIRE(Rel(a, "material:binding") == "/World/Materials/red");
    REQUIRE(Rel(b, "material:binding") == "/World/Materials/glass");
    const PrimSpec* red = P(l, "/World/Materials/red/PreviewSurface");
    const auto e = Vec(red, "inputs:emissiveColor", 3);
    REQUIRE(Near(e[0], 4) && Near(e[1], 2) && Near(e[2], 0));  // KHR_materials_emissive_strength
    REQUIRE(Near(Float(red, "inputs:metallic"), 0.25f) && Near(Float(red, "inputs:roughness"), 0.75f));
    REQUIRE(!red->property_value("inputs:opacity"));  // OPAQUE
    const PrimSpec* glass = P(l, "/World/Materials/glass/PreviewSurface");
    REQUIRE(Near(Float(glass, "inputs:opacity"), 0.35f));
    REQUIRE(!glass->property_value("inputs:opacityThreshold"));  // BLEND
    const Value* ds = b->property_value("doubleSided");
    REQUIRE(ds && ds->as_bool() && *ds->as_bool());
  }
  // --- hierarchy, node animation, camera and light
  {
    auto l = Load("hierarchy.glb");
    REQUIRE(l);
    const PrimSpec* base = P(l, "/World/base");
    const PrimSpec* arm = P(l, "/World/base/arm");
    REQUIRE(base && arm && P(l, "/World/base/arm/tip/tip") && P(l, "/World/base/arm/arm"));
    REQUIRE(Ints(P(l, "/World/base/arm/arm"), "faceVertexCounts").size() == 12);
    const auto s = Vec(arm, "xformOp:scale", 3);
    REQUIRE(Near(s[0], 1) && Near(s[1], 1) && Near(s[2], 2));
    const auto q = base->property_value("xformOp:orient");
    REQUIRE(q);
    // base.location.z is animated (frames 1..24): time-sampled translate.
    const auto tid = GetPropNameTable().find("xformOp:translate");
    const auto* ts = base->time_samples(tid);
    REQUIRE(ts && ts->size() == 24 && Near(float(ts->front().first), 1) &&
            Near(float(ts->back().first), 24));
    const double* t0 = base->time_sample_value(ts->front().second)->as_double3();
    const double* t1 = base->time_sample_value(ts->back().second)->as_double3();
    REQUIRE(t0 && t1 && Near(float(t0[1]), 3) && Near(float(t1[1]), 5) && Near(float(t1[2]), -2));
    REQUIRE(l->meta().timeCodesPerSecond == 24 && l->meta().startTimeCode == 1 &&
            l->meta().endTimeCode == 24);
    const PrimSpec* cam = P(l, "/World/cam/cam");
    REQUIRE(cam && cam->type_name() == "Camera" && Token(cam, "projection") == "perspective");
    const float fl = Float(cam, "focalLength"), va = Float(cam, "verticalAperture");
    REQUIRE(Near(float(2 * std::atan(va / 2 / fl)), 0.39959652f));
    const PrimSpec* lamp = P(l, "/World/lamp/lamp");
    REQUIRE(lamp && lamp->type_name() == "SphereLight");
    // Blender's 100 W point lamp exports as 100 * 683 / (4 pi) cd; the USD
    // luminance of the r = 0.05 sphere is I / (pi r^2) = intensity * 2^exposure.
    const float cd = Float(lamp, "gltf:intensity");
    REQUIRE(Near(cd, 100 * 683 / (4 * 3.14159265f), 0.5f));
    const float nits = Float(lamp, "inputs:intensity") * std::exp2(Float(lamp, "inputs:exposure"));
    REQUIRE(Near(nits / (cd / (3.14159265f * 0.05f * 0.05f)), 1, 1e-5f));
    REQUIRE(Float(lamp, "inputs:intensity") >= 1 && Float(lamp, "inputs:intensity") < 2);
    REQUIRE(Near(Float(lamp, "inputs:radius"), 0.05f));
    // up_axis "Z" on request: /World rotates Y-up into Z-up.
    ia::Options z;
    z.up_axis = "Z";
    z.up_axis_explicit = true;
    std::string w, e;
    auto lz = LoadGLTFLayerFromFile(dir + "/hierarchy.glb", z, &w, &e);
    REQUIRE(lz && lz->meta().upAxis == "Z" && Near(Float(P(lz, "/World"), "xformOp:rotateX"), 90));
  }
  // --- skin + animation
  {
    auto l = Load("rig.glb");
    REQUIRE(l);
    REQUIRE(P(l, "/World")->type_name() == "SkelRoot");
    const PrimSpec* sk = P(l, "/World/Skeletons/rig");
    REQUIRE(sk && sk->type_name() == "Skeleton");
    const Value* joints = sk->property_value("joints");
    REQUIRE(joints);
    const auto names = joints->as_token_array();
    REQUIRE(names && names->size() == 3 && (*names)[0] == "root" && (*names)[1] == "root/spine" &&
            (*names)[2] == "root/spine/head");
    const PrimSpec* body = P(l, "/World/Skinned/body");
    REQUIRE(body && Rel(body, "skel:skeleton") == "/World/Skeletons/rig");
    REQUIRE(body->property_meta("primvars:skel:jointWeights")->elementSize == 4);
    const auto w = Floats(body, "primvars:skel:jointWeights");
    const auto ji = Ints(body, "primvars:skel:jointIndices");
    REQUIRE(!w.empty() && w.size() == ji.size() && w.size() == Floats(body, "points").size() / 3 * 4);
    for (size_t v = 0; v < w.size(); v += 4) REQUIRE(Near(w[v] + w[v + 1] + w[v + 2] + w[v + 3], 1));
    for (int j : ji) REQUIRE(j >= 0 && j < 3);
    const PrimSpec* anim = P(l, "/World/Skeletons/rig/Anim");
    REQUIRE(anim && anim->type_name() == "SkelAnimation");
    const auto* rs = anim->time_samples(GetPropNameTable().find("rotations"));
    REQUIRE(rs && rs->size() == 24);
    REQUIRE(Rel(sk, "skel:animationSource") == "/World/Skeletons/rig/Anim");
  }
  // --- morph targets (unskinned): blend shapes bound to a joint-less skeleton
  {
    auto l = Load("morph.glb");
    REQUIRE(l && P(l, "/World")->type_name() == "SkelRoot");
    const PrimSpec* box = P(l, "/World/box/box");
    REQUIRE(box && Rel(box, "skel:skeleton") == "/World/Skeletons/Morph");
    const Value* shapes = box->property_value("skel:blendShapes");
    REQUIRE(shapes && shapes->as_token_array()->size() == 2 &&
            (*shapes->as_token_array())[0] == "puff");
    const PrimSpec* puff = P(l, "/World/box/box/puff");
    REQUIRE(puff && puff->type_name() == "BlendShape" && !Ints(puff, "pointIndices").empty());
    const PrimSpec* anim = P(l, "/World/Skeletons/Morph/Anim");
    REQUIRE(anim && anim->time_samples(GetPropNameTable().find("blendShapeWeights")));
  }
  // --- morph target normals (Blender exports them): BlendShape normalOffsets
  {
    auto l = Load("morph.glb");
    const PrimSpec* puff = P(l, "/World/box/box/puff");
    const auto no = Floats(puff, "normalOffsets");
    REQUIRE(!no.empty() && no.size() == Floats(puff, "offsets").size());
  }
  // --- follow-up features (make_assets.py "features"): shared mesh,
  //     tangents, material variants, light units, two animations
  {
    ia::Options o;
    o.report = std::make_shared<ia::ImportReport>();
    std::string w, e;
    auto l = Load("features.glb", o, &w, &e);
    REQUIRE(l);
    // crate and crate2 share one glTF mesh: one prototype, two instances.
    const PrimSpec* proto = P(l, "/World/Prototypes/crate/crate");
    REQUIRE(proto && proto->type_name() == "Mesh");
    for (const char* inst : {"/World/crate/crate", "/World/crate2/crate"}) {
      const PrimSpec* i = P(l, inst);
      REQUIRE(i && i->meta().instanceable && i->meta().references.size() == 1);
    }
    // Blender's exported tangents: float4, w = +-1.
    const auto tan = Floats(proto, "primvars:tangents");
    REQUIRE(tan.size() == Floats(proto, "points").size() / 3 * 4);
    for (size_t k = 3; k < tan.size(); k += 4) REQUIRE(tan[k] == 1 || tan[k] == -1);
    // Variants Rusty / Clean, and "default" (crate_mat) selected.
    const auto& sets = proto->meta().variantSets();
    REQUIRE(sets.size() == 1 && sets[0].selected == "default" && sets[0].variants.size() == 3);
    REQUIRE(sets[0].variants[0].name == "Rusty" &&
            sets[0].variants[0].relationships.at("material:binding")[0].str() ==
                "/World/Materials/rusty");
    REQUIRE(sets[0].variants[2].relationships.at("material:binding")[0].str() ==
            "/World/Materials/crate_mat");
    // Blender's 3 W/m2 sun = 2049 lux; its 500 W spot = 500 * 683 / (4 pi) cd.
    const PrimSpec* sun = P(l, "/World/sun/sun");
    REQUIRE(sun && sun->type_name() == "DistantLight");
    REQUIRE(Near(Float(sun, "inputs:intensity") * std::exp2(Float(sun, "inputs:exposure")), 2049, 0.01f));
    const PrimSpec* spot = P(l, "/World/spot/spot");
    REQUIRE(spot && Near(Float(spot, "gltf:intensity"), 500 * 683 / (4 * 3.14159265f), 0.5f));
    REQUIRE(Near(Float(spot, "inputs:shaping:cone:angle"), 30, 1e-3f));
    // Two actions: "wave" is bound, "nod" an extra SkelAnimation.
    const PrimSpec* sk = P(l, "/World/Skeletons/arm");
    REQUIRE(Rel(sk, "skel:animationSource") == "/World/Skeletons/arm/Anim");
    const PrimSpec* nod = P(l, "/World/Skeletons/arm/nod");
    REQUIRE(nod && nod->type_name() == "SkelAnimation" &&
            nod->time_samples(GetPropNameTable().find("rotations")));
    REQUIRE(o.report->status == "success");
  }
  // --- EXT_texture_webp from Blender: PNG fallback preferred, WebP-only bound as is
  {
    auto l = Load("webp_fallback.glb");
    REQUIRE(l && Asset(P(l, "/World/Materials/checker_mat/baseColorTexture"), "inputs:file") ==
                     "textures/webp_fallback_checker.png");
    l = Load("webp_only.glb");
    const std::string file =
        Asset(P(l, "/World/Materials/checker_mat/baseColorTexture"), "inputs:file");
    REQUIRE(file == "textures/webp_only_checker.webp");
    const auto& webp = *l->meta().imported_assets->by_identifier.at(file);
    REQUIRE(webp.size() > 12 && std::memcmp(webp.data() + 8, "WEBP", 4) == 0);
  }
  // --- hand-written document: quantized/interleaved/strip/sparse/texture transform
  {
    ia::Options o;
    o.report = std::make_shared<ia::ImportReport>();
    std::string w, e;
    auto l = LoadText(QuadDoc(kUsed, kRequired), o, &w, &e);
    if (!l) std::cerr << e << "\n";
    REQUIRE(l);
    const PrimSpec* q = P(l, "/World/quad/quad");
    REQUIRE((Ints(q, "faceVertexIndices") == std::vector<int32_t>{0, 1, 2, 2, 1, 3}));
    const auto st = Floats(q, "primvars:st");
    REQUIRE(st.size() == 8 && Near(st[0], 0) && Near(st[1], 1) && Near(st[2], 1) &&
            Near(st[3], 1) && Near(st[5], 0) && Near(st[7], 1 - 32767.f / 65535.f));
    const PrimSpec* lift = P(l, "/World/quad/quad/lift");
    REQUIRE((Ints(lift, "pointIndices") == std::vector<int32_t>{3}));
    REQUIRE((Floats(lift, "offsets") == std::vector<float>{0, 0, 1}));
    const PrimSpec* xf = P(l, "/World/Materials/mat/baseColorTexture_transform");
    const auto tr = Vec(xf, "inputs:translation", 2), sc = Vec(xf, "inputs:scale", 2);
    REQUIRE(Near(tr[0], 0.5f) && Near(tr[1], -1) && Near(sc[0], 2) && Near(sc[1], 2));
    const PrimSpec* tex = P(l, "/World/Materials/mat/baseColorTexture");
    REQUIRE(Token(tex, "inputs:wrapS") == "clamp" && Token(tex, "inputs:wrapT") == "mirror");
    REQUIRE(Asset(tex, "inputs:file") == "textures/doc_image0.png");
    const PrimSpec* ps = P(l, "/World/Materials/mat/PreviewSurface");
    REQUIRE(Conn(ps, "inputs:opacity") == "/World/Materials/mat/baseColorTexture.outputs:a");
    REQUIRE(Near(Float(ps, "inputs:opacityThreshold"), 0.25f));
    // EXT_fancy_thing is reported (warn policy) and the import goes on.
    REQUIRE(w.find("EXT_fancy_thing") != std::string::npos);
    REQUIRE(HasFeature(*o.report, "EXT_fancy_thing", "skipped"));
    REQUIRE(o.report->status == "success" && o.report->format == "gltf");
    // Strict policy rejects it; preserve keeps a record in customLayerData.
    o.unsupported_policy = ia::UnsupportedPolicy::Error;
    REQUIRE(!LoadText(QuadDoc(kUsed, kRequired), o, &w, &e));
    REQUIRE(e.find("EXT_fancy_thing") != std::string::npos);
    REQUIRE(HasFeature(*o.report, "EXT_fancy_thing", "rejected"));
    o.unsupported_policy = ia::UnsupportedPolicy::Preserve;
    l = LoadText(QuadDoc(kUsed, kRequired), o, &w, &e);
    REQUIRE(l && l->meta().customLayerData_set);
    // Triangle fan of the same indices: (1,2,0), (2,3,0).
    l = LoadText(QuadDoc(kUsed, kRequired, 6));
    REQUIRE(l && (Ints(P(l, "/World/quad/quad"), "faceVertexIndices") ==
                  std::vector<int32_t>{1, 2, 0, 2, 3, 0}));
    // Lines are reported and skipped.
    o.unsupported_policy = ia::UnsupportedPolicy::Warn;
    l = LoadText(QuadDoc(kUsed, kRequired, 1), o, &w, &e);
    REQUIRE(l && !l->prim_at_path("/World/quad/quad") && HasFeature(*o.report, "primitive_mode", "skipped"));
  }
  // --- failures are clean
  {
    std::string w, e;
    // A required extension that cannot be mapped.
    REQUIRE(!LoadText(QuadDoc("\"extensionsUsed\":[\"KHR_draco_mesh_compression\"],",
                              "\"extensionsRequired\":[\"KHR_draco_mesh_compression\"],"),
                      {}, &w, &e));
    REQUIRE(e.find("KHR_draco_mesh_compression") != std::string::npos);
    // Accessor beyond its bufferView / out-of-range index / bad JSON.
    std::string doc = QuadDoc(kUsed, kRequired);
    std::string bad = doc;
    bad.replace(bad.find("\"count\":4,\"type\":\"VEC3\",\"min\""), 9, "\"count\":9");
    REQUIRE(!LoadText(bad, {}, &w, &e) && !e.empty());
    bad = doc;
    bad.replace(bad.find("\"indices\":2"), 11, "\"indices\":7");
    REQUIRE(!LoadText(bad, {}, &w, &e) && !e.empty());
    REQUIRE(!LoadText(doc.substr(0, doc.size() / 2), {}, &w, &e) && !e.empty());
    REQUIRE(!LoadText("", {}, &w, &e));
    // Truncated GLB at every length: must fail (or succeed) without crashing.
    const auto glb = ReadFile("tex_cube.glb");
    for (size_t n = 0; n < glb.size(); n += 13) {
      auto l = LoadGLTFLayerFromMemory("memory:t.glb", glb.data(), n, ia::Options{}, &w, &e);
      REQUIRE(!l);
    }
    // Corrupted bytes in the BIN chunk / JSON.
    for (size_t at = 20; at < glb.size(); at += 97) {
      auto bytes = glb;
      bytes[at] ^= 0x5a;
      (void)LoadGLTFLayerFromMemory("memory:t.glb", bytes.data(), bytes.size(), ia::Options{}, &w, &e);
    }
    // Memory budget.
    ia::Options small;
    small.max_memory = 64 * 1024;
    REQUIRE(!LoadGLTFLayerFromMemory("memory:t.glb", glb.data(), glb.size(), small, &w, &e));
    if (e.find("budget") == std::string::npos) std::cerr << "budget error: " << e << "\n";
    REQUIRE(e.find("budget") != std::string::npos || e.find("limit") != std::string::npos);
    small.max_memory = size_t(1) << 30;
    small.max_input = 100;
    REQUIRE(!LoadGLTFLayerFromMemory("memory:t.glb", glb.data(), glb.size(), small, &w, &e));
    // Cancellation through the progress callback.
    ia::Options cancel;
    cancel.progress = [](const char*, uint64_t, uint64_t) { return false; };
    REQUIRE(!LoadGLTFLayerFromMemory("memory:t.glb", glb.data(), glb.size(), cancel, &w, &e));
    REQUIRE(e.find("cancel") != std::string::npos);
  }
  // --- layer registry: in-memory key by extension and by GLB magic
  {
    const auto glb = ReadFile("tex_cube.glb");
    std::string w, e;
    pcp::LayerLoadOptions load;
    auto l = pcp::LoadLayerFromMemory("memory:model.glb", glb.data(), glb.size(), &w, &e, load);
    REQUIRE(l && l->prim_at_path("/World/cube/cube"));
    l = pcp::LoadLayerFromMemory("memory:model", glb.data(), glb.size(), &w, &e, load);
    REQUIRE(l && l->prim_at_path("/World/cube/cube"));
  }
  // --- composition: a USD layer referencing a .glb / a .gltf in a USDZ
  {
    Stage stage;
    std::string w, e;
    REQUIRE(LoadUSDComposed(dir + "/rig_scene.usda", &stage, &w, &e));
    REQUIRE(stage.GetPrimAtPath(Path("/W/Skinned/body")).IsValid());
    REQUIRE(stage.GetPrimAtPath(Path("/W/Skeletons/rig")).IsValid());
    const std::string root =
        "#usda 1.0\n(defaultPrim = \"W\")\ndef Xform \"W\" (references = @tex_cube.gltf@) {}\n";
    std::map<std::string, std::vector<uint8_t>> entries{
        {"tex_cube.gltf", ReadFile("tex_cube.gltf")},
        {"tex_cube.bin", ReadFile("tex_cube.bin")},
        {"checker.png", ReadFile("checker.png")}};
    std::vector<uint8_t> usdz;
    REQUIRE(WriteUSDZFromUSDAAndAssetsToMemory(usdz, reinterpret_cast<const uint8_t*>(root.data()),
                                               root.size(), entries)
                .success);
    const std::string path = "test_gltf_reader_pkg.usdz";
    {
      std::ofstream f(path, std::ios::binary);
      f.write(reinterpret_cast<const char*>(usdz.data()), std::streamsize(usdz.size()));
    }
    Stage pkg;
    if (!LoadUSDComposed(path, &pkg, &w, &e)) std::cerr << e << "\n";
    auto cube = pkg.GetPrimAtPath(Path("/W/cube/cube"));
    REQUIRE(cube.IsValid());
    auto tex = pkg.GetPrimAtPath(Path("/W/Materials/checker_mat/baseColorTexture"));
    REQUIRE(tex.IsValid());
    const Value* file = tex.GetPropertyValue("inputs:file");
    REQUIRE(file && std::string(file->as_asset_path()).find("[checker.png]") != std::string::npos);
    std::remove(path.c_str());
  }
  std::cout << "test_gltf_reader: ok\n";
  return 0;
}
