// SPDX-License-Identifier: Apache-2.0
// glTF importer follow-up features on hand-built documents: tangents, morph
// target normals, KHR_lights_punctual units, KTX2/WebP texture sources,
// '..' URIs, EXT_meshopt_compression, mesh instancing,
// KHR_materials_variants, several animations and scenes, plus truncated and
// corrupted variants of each. argv[1] is tests/gltf (for the Blender
// fixtures).
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

#include "external/meshoptimizer/meshoptimizer.h"
#include "load-usd.hh"
#include "reader/gltf-reader.hh"
#include "stage/stage.hh"
#include "writer/usda-writer.hh"

using namespace lightusd;
namespace ia = lightusd::tydra::import_asset;
namespace fs = std::filesystem;

#define REQUIRE(c)                                             \
  do {                                                         \
    if (!(c)) {                                                \
      std::cerr << __FILE__ << ":" << __LINE__ << ": " #c "\n"; \
      std::exit(1);                                            \
    }                                                          \
  } while (0)

namespace {
std::string dir;

const PrimSpec* P(const std::shared_ptr<Layer>& l, const std::string& path) {
  const PrimSpec* p = l ? l->prim_at_path(path) : nullptr;
  if (!p) std::cerr << "missing prim " << path << "\n";
  return p;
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
std::string Asset(const PrimSpec* p, const char* name) {
  const Value* v = p ? p->property_value(name) : nullptr;
  return v && v->as_asset_path().data() ? std::string(v->as_asset_path()) : std::string();
}
std::string Rel(const PrimSpec* p, const char* name) {
  const auto* c = p ? p->relationship(name) : nullptr;
  return c && !c->empty() ? (*c)[0].str() : std::string();
}
bool Near(float a, float b, float tol = 1e-4f) { return std::fabs(a - b) <= tol; }
bool HasFeature(const ia::ImportReport& r, const std::string& name, const std::string& disp) {
  for (const auto& f : r.features)
    if (f["name"].get<std::string>() == name && f["disposition"].get<std::string>() == disp)
      return true;
  return false;
}

uint64_t Count(const ia::ImportReport& r, const char* name) {
  return r.counts[name].get<uint64_t>();
}

std::string B64(const std::vector<uint8_t>& in) {
  static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  size_t i = 0;
  for (; i + 2 < in.size(); i += 3) {
    const uint32_t v = (uint32_t(in[i]) << 16) | (uint32_t(in[i + 1]) << 8) | in[i + 2];
    for (int k = 3; k >= 0; --k) out += t[(v >> (6 * k)) & 63];
  }
  const size_t rest = in.size() - i;
  if (rest) {
    uint32_t v = uint32_t(in[i]) << 16;
    if (rest == 2) v |= uint32_t(in[i + 1]) << 8;
    out += t[(v >> 18) & 63];
    out += t[(v >> 12) & 63];
    out += rest == 2 ? t[(v >> 6) & 63] : '=';
    out += '=';
  }
  return out;
}

// A glTF document built from a binary buffer, bufferViews and accessors.
struct Doc {
  std::vector<uint8_t> bin;
  std::vector<std::string> views, accessors;
  void Align() {
    while (bin.size() % 4) bin.push_back(0);
  }
  int View(const void* data, size_t n, int stride = 0, const std::string& extra = "") {
    Align();
    const size_t off = bin.size();
    const auto* p = static_cast<const uint8_t*>(data);
    bin.insert(bin.end(), p, p + n);
    views.push_back("{\"buffer\":0,\"byteOffset\":" + std::to_string(off) +
                    ",\"byteLength\":" + std::to_string(n) +
                    (stride ? ",\"byteStride\":" + std::to_string(stride) : "") + extra + "}");
    return int(views.size() - 1);
  }
  int Accessor(int view, int ct, size_t count, const char* type, const std::string& extra = "") {
    accessors.push_back("{\"bufferView\":" + std::to_string(view) +
                        ",\"componentType\":" + std::to_string(ct) +
                        ",\"count\":" + std::to_string(count) + ",\"type\":\"" + type + "\"" +
                        extra + "}");
    return int(accessors.size() - 1);
  }
  int Floats(const std::vector<float>& v, const char* type, size_t comps,
             const std::string& extra = "") {
    return Accessor(View(v.data(), v.size() * 4), 5126, v.size() / comps, type, extra);
  }
  // `body` holds the remaining top-level members (no trailing comma).
  std::string Json(const std::string& body, const std::string& extra_buffers = "") const {
    std::string out = "{\"asset\":{\"version\":\"2.0\"}," + body + ",\"bufferViews\":[";
    for (size_t i = 0; i < views.size(); ++i) out += (i ? "," : "") + views[i];
    out += "],\"accessors\":[";
    for (size_t i = 0; i < accessors.size(); ++i) out += (i ? "," : "") + accessors[i];
    out += "],\"buffers\":[{\"byteLength\":" + std::to_string(bin.size()) +
           ",\"uri\":\"data:application/octet-stream;base64," + B64(bin) + "\"}" + extra_buffers +
           "]}";
    return out;
  }
};

// LIGHTUSD_GLTF_TEST_DUMP=<dir>: write each checked layer as USDA there (for
// cross-checking the authored structure with OpenUSD).
void Dump(const std::shared_ptr<Layer>& l, const std::string& name) {
  const char* out = std::getenv("LIGHTUSD_GLTF_TEST_DUMP");
  if (!out || !l) return;
  std::ofstream f(std::string(out) + "/" + name + ".usda");
  f << WriteLayerToString(*l);
}

std::shared_ptr<Layer> LoadText(const std::string& text, ia::Options options = {},
                                std::string* warn = nullptr, std::string* err = nullptr,
                                const std::string& source = "memory:doc.gltf") {
  std::string w, e;
  options.up_axis = "Y";
  auto layer = LoadGLTFLayerFromMemory(source, reinterpret_cast<const uint8_t*>(text.data()),
                                       text.size(), options, &w, &e);
  if (!layer && !err) std::cerr << "load failed: " << e << "\n";
  if (warn) *warn = w;
  if (err) *err = e;
  return layer;
}
// Every prefix and a few corrupted copies of `text` must fail or load
// without crashing.
void Mangle(const std::string& text) {
  std::string w, e;
  for (size_t n = 0; n < text.size(); n += 1 + text.size() / 61)
    (void)LoadText(text.substr(0, n), {}, &w, &e);
  for (size_t at = 0; at < text.size(); at += 1 + text.size() / 53) {
    std::string bad = text;
    bad[at] = bad[at] == '1' ? '9' : '1';
    (void)LoadText(bad, {}, &w, &e);
  }
}

const std::vector<float> kQuad = {0, 0, 0, 1, 0, 0, 0, 1, 0, 1, 1, 0};
const std::vector<uint16_t> kQuadIdx = {0, 1, 2, 2, 1, 3};
}  // namespace

int main(int argc, char** argv) {
  REQUIRE(argc > 1);
  dir = argv[1];

  // --- TANGENT -> primvars:tangents (float4, w = handedness); morph NORMAL
  //     -> BlendShape normalOffsets; morph TANGENT is reported.
  {
    Doc d;
    const int pos = d.Floats(kQuad, "VEC3", 3, ",\"min\":[0,0,0],\"max\":[1,1,0]");
    const int nrm = d.Floats({0, 0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1}, "VEC3", 3);
    const int tan = d.Floats({1, 0, 0, 1, 1, 0, 0, -1, 1, 0, 0, 1, 1, 0, 0, -0.5f}, "VEC4", 4);
    const int idx = d.Accessor(d.View(kQuadIdx.data(), 12), 5123, 6, "SCALAR");
    const int tp = d.Floats({0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}, "VEC3", 3);
    const int tn = d.Floats({0, 0, 0, 0.5f, 0, 0, 0, 0, 0, 0, 0, 0}, "VEC3", 3);
    const int tt = d.Floats({0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, "VEC3", 3);
    const std::string body =
        "\"scene\":0,\"scenes\":[{\"nodes\":[0]}],\"nodes\":[{\"name\":\"q\",\"mesh\":0}],"
        "\"meshes\":[{\"name\":\"q\",\"extras\":{\"targetNames\":[\"bulge\"]},\"primitives\":[{"
        "\"attributes\":{\"POSITION\":" + std::to_string(pos) + ",\"NORMAL\":" +
        std::to_string(nrm) + ",\"TANGENT\":" + std::to_string(tan) + "},\"indices\":" +
        std::to_string(idx) + ",\"targets\":[{\"POSITION\":" + std::to_string(tp) +
        ",\"NORMAL\":" + std::to_string(tn) + ",\"TANGENT\":" + std::to_string(tt) + "}]}]}]";
    const std::string text = d.Json(body);
    std::string w, e;
    auto l = LoadText(text, {}, &w, &e);
    REQUIRE(l);
    const PrimSpec* q = P(l, "/World/q/q");
    const Value* tv = q->property_value("primvars:tangents");
    REQUIRE(tv && q->property_type_name("primvars:tangents") &&
            *q->property_type_name("primvars:tangents") == "float4[]");
    const auto t = Floats(q, "primvars:tangents");
    REQUIRE(t.size() == 16 && t[3] == 1 && t[7] == -1 && t[15] == -1);  // -0.5 snapped
    REQUIRE(q->property_meta("primvars:tangents")->interpolation == "vertex");
    const PrimSpec* bulge = P(l, "/World/q/q/bulge");
    // Vertex 1 has only a normal delta, vertex 3 only a position delta.
    REQUIRE((Ints(bulge, "pointIndices") == std::vector<int32_t>{1, 3}));
    REQUIRE((Floats(bulge, "offsets") == std::vector<float>{0, 0, 0, 0, 0, 1}));
    REQUIRE((Floats(bulge, "normalOffsets") == std::vector<float>{0.5f, 0, 0, 0, 0, 0}));
    REQUIRE(w.find("gltf.morph_tangents") != std::string::npos ||
            w.find("TANGENT deltas") != std::string::npos);
    // A TANGENT of the wrong type is dropped with a warning.
    std::string bad = text;
    bad.replace(bad.find("\"VEC4\""), 6, "\"VEC3\"");
    l = LoadText(bad, {}, &w, &e);
    REQUIRE(l || !e.empty());
    if (l) REQUIRE(!P(l, "/World/q/q")->property_value("primvars:tangents"));
    Mangle(text);
  }

  // --- KHR_lights_punctual: photometric units -> UsdLux intensity/exposure
  {
    Doc d;
    const std::string body =
        "\"extensionsUsed\":[\"KHR_lights_punctual\"],"
        "\"extensions\":{\"KHR_lights_punctual\":{\"lights\":["
        "{\"type\":\"directional\",\"intensity\":3,\"name\":\"sun\"},"
        "{\"type\":\"spot\",\"intensity\":10,\"range\":5,\"spot\":{\"innerConeAngle\":0.25,"
        "\"outerConeAngle\":0.5}},{\"type\":\"point\",\"intensity\":0.5}]}},"
        "\"scene\":0,\"scenes\":[{\"nodes\":[0,1,2]}],\"nodes\":["
        "{\"name\":\"a\",\"extensions\":{\"KHR_lights_punctual\":{\"light\":0}}},"
        "{\"name\":\"b\",\"extensions\":{\"KHR_lights_punctual\":{\"light\":1}}},"
        "{\"name\":\"c\",\"extensions\":{\"KHR_lights_punctual\":{\"light\":2}}}]";
    auto l = LoadText(d.Json(body));
    REQUIRE(l);
    auto nits = [](const PrimSpec* p) {
      return Float(p, "inputs:intensity") * std::exp2(Float(p, "inputs:exposure"));
    };
    const PrimSpec* sun = P(l, "/World/a/sun");
    REQUIRE(sun->type_name() == "DistantLight" && Near(nits(sun), 3) &&
            Near(Float(sun, "inputs:exposure"), 1) && Near(Float(sun, "inputs:angle"), 0));
    const PrimSpec* spot = P(l, "/World/b/light");
    const float r = 0.05f;
    REQUIRE(spot->type_name() == "SphereLight" &&
            Near(nits(spot) / (10 / (3.14159265f * r * r)), 1, 1e-5f));
    REQUIRE(Near(Float(spot, "inputs:shaping:cone:angle"), float(0.5 * 180 / 3.14159265358979)));
    REQUIRE(Near(Float(spot, "inputs:shaping:cone:softness"), 0.5f));
    REQUIRE(Near(Float(spot, "gltf:range"), 5));
    const PrimSpec* pt = P(l, "/World/c/light");
    REQUIRE(Near(nits(pt) / (0.5f / (3.14159265f * r * r)), 1, 1e-5f));
  }

  // --- KHR_texture_basisu / EXT_texture_webp: kept as files, PNG fallback
  {
    Doc d;
    const int pos = d.Floats(kQuad, "VEC3", 3, ",\"min\":[0,0,0],\"max\":[1,1,0]");
    const int uv = d.Floats({0, 0, 1, 0, 0, 1, 1, 1}, "VEC2", 2);
    const std::vector<uint8_t> ktx = {0xAB, 'K', 'T', 'X', ' ', '2', '0', 0xBB, '\r', '\n', 0x1A, '\n'};
    const std::vector<uint8_t> webp = {'R', 'I', 'F', 'F', 4, 0, 0, 0, 'W', 'E', 'B', 'P'};
    const std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    const int vk = d.View(ktx.data(), ktx.size());
    const int vw = d.View(webp.data(), webp.size());
    const int vp = d.View(png.data(), png.size());
    const std::string body =
        "\"extensionsUsed\":[\"KHR_texture_basisu\",\"EXT_texture_webp\"],"
        "\"extensionsRequired\":[\"KHR_texture_basisu\"],"
        "\"scene\":0,\"scenes\":[{\"nodes\":[0]}],\"nodes\":[{\"name\":\"n\",\"mesh\":0}],"
        "\"meshes\":[{\"name\":\"m\",\"primitives\":[{\"attributes\":{\"POSITION\":" +
        std::to_string(pos) + ",\"TEXCOORD_0\":" + std::to_string(uv) + "},\"material\":0}]}],"
        "\"materials\":[{\"name\":\"mat\",\"pbrMetallicRoughness\":{\"baseColorTexture\":{\"index\":0},"
        "\"metallicRoughnessTexture\":{\"index\":1}},\"emissiveTexture\":{\"index\":2}}],"
        "\"textures\":[{\"extensions\":{\"KHR_texture_basisu\":{\"source\":0}}},"
        "{\"source\":2,\"extensions\":{\"EXT_texture_webp\":{\"source\":1}}},"
        "{\"extensions\":{\"EXT_texture_webp\":{\"source\":1}}}],"
        "\"images\":[{\"name\":\"k\",\"mimeType\":\"image/ktx2\",\"bufferView\":" +
        std::to_string(vk) + "},{\"name\":\"w\",\"mimeType\":\"image/webp\",\"bufferView\":" +
        std::to_string(vw) + "},{\"name\":\"p\",\"mimeType\":\"image/png\",\"bufferView\":" +
        std::to_string(vp) + "}]";
    ia::Options o;
    o.report = std::make_shared<ia::ImportReport>();
    std::string w, e;
    auto l = LoadText(d.Json(body), o, &w, &e);
    REQUIRE(l);
    const std::string base = "/World/Materials/mat/";
    REQUIRE(Asset(P(l, base + "baseColorTexture"), "inputs:file") == "textures/doc_k.ktx2");
    REQUIRE(Asset(P(l, base + "metallicRoughnessTexture"), "inputs:file") == "textures/doc_p.png");
    REQUIRE(Asset(P(l, base + "emissiveTexture"), "inputs:file") == "textures/doc_w.webp");
    const auto& assets = l->meta().imported_assets;
    REQUIRE(assets && (*assets->by_identifier.at("textures/doc_k.ktx2")) == ktx);
    REQUIRE(HasFeature(*o.report, "KHR_texture_basisu", "imported"));
    REQUIRE(HasFeature(*o.report, "EXT_texture_webp", "approximated"));
    REQUIRE(HasFeature(*o.report, "EXT_texture_webp", "imported"));
    REQUIRE(w.find("fallback") != std::string::npos);
    // An extension source out of range: no texture, a warning, no crash.
    std::string bad = d.Json(body);
    bad.replace(bad.find("\"KHR_texture_basisu\":{\"source\":0}"), 33,
                "\"KHR_texture_basisu\":{\"source\":9}");
    l = LoadText(bad, {}, &w, &e);
    REQUIRE(l && !l->prim_at_path(base + "baseColorTexture"));
    Mangle(d.Json(body));
  }

  // --- '..' URIs: allowed inside the .gltf directory, escapes refused
  {
    const fs::path root = fs::temp_directory_path() / "lightusd_gltf_dotdot";
    fs::remove_all(root);
    fs::create_directories(root / "scene" / "sub");
    fs::create_directories(root / "outside");
    Doc d;
    const int pos = d.Floats(kQuad, "VEC3", 3, ",\"min\":[0,0,0],\"max\":[1,1,0]");
    const int uv = d.Floats({0, 0, 1, 0, 0, 1, 1, 1}, "VEC2", 2);
    {
      std::ofstream f(root / "scene" / "data.bin", std::ios::binary);
      f.write(reinterpret_cast<const char*>(d.bin.data()), std::streamsize(d.bin.size()));
      std::ofstream png(root / "scene" / "tex.png", std::ios::binary);
      png << "\x89PNG\r\n\x1a\n";
      std::ofstream out(root / "outside" / "data.bin", std::ios::binary);
      out.write(reinterpret_cast<const char*>(d.bin.data()), std::streamsize(d.bin.size()));
    }
    auto doc = [&](const std::string& buffer_uri, const std::string& image_uri) {
      std::string out = "{\"asset\":{\"version\":\"2.0\"},\"scene\":0,\"scenes\":[{\"nodes\":[0]}],"
                        "\"nodes\":[{\"mesh\":0}],\"meshes\":[{\"name\":\"m\",\"primitives\":[{"
                        "\"attributes\":{\"POSITION\":" + std::to_string(pos) + ",\"TEXCOORD_0\":" +
                        std::to_string(uv) + "},\"material\":0}]}],"
                        "\"materials\":[{\"name\":\"mat\",\"pbrMetallicRoughness\":{\"baseColorTexture\":{\"index\":0}}}],"
                        "\"textures\":[{\"source\":0}],\"images\":[{\"uri\":\"" + image_uri + "\"}],"
                        "\"bufferViews\":[";
      for (size_t i = 0; i < d.views.size(); ++i) out += (i ? "," : "") + d.views[i];
      out += "],\"accessors\":[";
      for (size_t i = 0; i < d.accessors.size(); ++i) out += (i ? "," : "") + d.accessors[i];
      out += "],\"buffers\":[{\"byteLength\":" + std::to_string(d.bin.size()) + ",\"uri\":\"" +
             buffer_uri + "\"}]}";
      return out;
    };
    const std::string src = (root / "scene" / "sub" / "doc.gltf").string();
    std::string w, e;
    // sub/../data.bin -> scene/sub/../data.bin escapes sub/ (the .gltf dir):
    // refused. Inside: sub/./x/../ stays in sub/.
    {
      std::ofstream f(root / "scene" / "sub" / "data.bin", std::ios::binary);
      f.write(reinterpret_cast<const char*>(d.bin.data()), std::streamsize(d.bin.size()));
      std::ofstream png(root / "scene" / "sub" / "tex.png", std::ios::binary);
      png << "\x89PNG\r\n\x1a\n";
    }
    auto l = LoadText(doc("x/../data.bin", "./y/%2E%2E/tex.png"), {}, &w, &e, src);
    if (!l) std::cerr << e << "\n";
    REQUIRE(l && P(l, "/World/node0/m"));
    REQUIRE(Asset(P(l, "/World/Materials/mat/baseColorTexture"), "inputs:file").find("/sub/tex.png") !=
            std::string::npos);
    // Escapes above the .gltf directory are refused (buffer: import fails;
    // image: warning, no texture).
    REQUIRE(!LoadText(doc("../../outside/data.bin", "tex.png"), {}, &w, &e, src));
    REQUIRE(e.find("outside") != std::string::npos);
    REQUIRE(!LoadText(doc("x/../../data.bin", "tex.png"), {}, &w, &e, src));
    l = LoadText(doc("data.bin", "../tex.png"), {}, &w, &e, src);
    REQUIRE(l && !l->prim_at_path("/World/Materials/mat/baseColorTexture"));
    REQUIRE(w.find("outside") != std::string::npos);
    // ... unless an asset search path contains the target.
    ia::Options roots;
    roots.asset_dirs = {(root / "scene").string()};
    l = LoadText(doc("../data.bin", "../tex.png"), roots, &w, &e, src);
    if (!l) std::cerr << e << "\n";
    REQUIRE(l && Asset(P(l, "/World/Materials/mat/baseColorTexture"), "inputs:file")
                         .find("scene/tex.png") != std::string::npos);
    REQUIRE(!LoadText(doc("../../outside/data.bin", "tex.png"), roots, &w, &e, src));
    // Resolver hooks never see an escaping name.
    ia::Options hooks;
    std::vector<std::string> asked;
    hooks.open = [&](const std::string& name, const std::string&, ia::AssetSource* s, std::string*) {
      asked.push_back(name);
      s->identifier = "mem:" + name;
      s->read = [&](std::vector<uint8_t>* out, std::string*) {
        *out = d.bin;
        return true;
      };
      return true;
    };
    REQUIRE(!LoadText(doc("../data.bin", "tex.png"), hooks, &w, &e, "mem:a/doc.gltf"));
    REQUIRE(asked.empty());
    REQUIRE(LoadText(doc("q/../data.bin", "tex.png"), hooks, &w, &e, "mem:a/doc.gltf"));
    REQUIRE(!asked.empty() && asked[0] == "data.bin");
    fs::remove_all(root);
  }

  // --- EXT_meshopt_compression: encoded vertex / index streams, filters, a
  //     data-less fallback buffer.
  {
    Doc d;
    // Raw source data: positions (float) + a filtered normal stream.
    const std::vector<float> pos = kQuad;
    std::vector<uint8_t> pos_enc(meshopt_encodeVertexBufferBound(4, 12));
    meshopt_encodeVertexVersion(0);
    pos_enc.resize(meshopt_encodeVertexBuffer(pos_enc.data(), pos_enc.size(), pos.data(), 4, 12));
    const float nrm[4][4] = {{0, 0, 1, 0}, {0, 0, 1, 0}, {0, 0, 1, 0}, {0, 0, 1, 0}};
    std::vector<int8_t> oct(16);
    meshopt_encodeFilterOct(oct.data(), 4, 4, 8, &nrm[0][0]);
    std::vector<uint8_t> nrm_enc(meshopt_encodeVertexBufferBound(4, 4));
    nrm_enc.resize(meshopt_encodeVertexBuffer(nrm_enc.data(), nrm_enc.size(), oct.data(), 4, 4));
    const unsigned idx32[6] = {0, 1, 2, 2, 1, 3};
    meshopt_encodeIndexVersion(1);
    std::vector<uint8_t> idx_enc(meshopt_encodeIndexBufferBound(6, 4));
    idx_enc.resize(meshopt_encodeIndexBuffer(idx_enc.data(), idx_enc.size(), idx32, 6));
    // Compressed streams in buffer 0; the views point at the data-less
    // fallback buffer 1.
    d.Align();
    auto add = [&](const std::vector<uint8_t>& enc) {
      d.Align();
      const size_t off = d.bin.size();
      d.bin.insert(d.bin.end(), enc.begin(), enc.end());
      return off;
    };
    const size_t po = add(pos_enc), no = add(nrm_enc), io = add(idx_enc);
    auto view = [&](size_t fallback_off, size_t n, int stride, size_t off, size_t len,
                    const char* mode, const char* filter, bool vertex) {
      d.views.push_back("{\"buffer\":1,\"byteOffset\":" + std::to_string(fallback_off) +
                        ",\"byteLength\":" + std::to_string(n * size_t(stride)) +
                        (vertex ? ",\"byteStride\":" + std::to_string(stride) : "") +
                        ",\"extensions\":{\"EXT_meshopt_compression\":{\"buffer\":0,\"byteOffset\":" +
                        std::to_string(off) + ",\"byteLength\":" + std::to_string(len) +
                        ",\"byteStride\":" + std::to_string(stride) + ",\"count\":" +
                        std::to_string(n) + ",\"mode\":\"" + mode + "\"" +
                        (filter ? std::string(",\"filter\":\"") + filter + "\"" : "") + "}}}");
      return int(d.views.size() - 1);
    };
    const int vp = view(0, 4, 12, po, pos_enc.size(), "ATTRIBUTES", nullptr, true);
    const int vn = view(48, 4, 4, no, nrm_enc.size(), "ATTRIBUTES", "OCTAHEDRAL", true);
    const int vi = view(64, 6, 4, io, idx_enc.size(), "TRIANGLES", nullptr, false);
    const int ap = d.Accessor(vp, 5126, 4, "VEC3", ",\"min\":[0,0,0],\"max\":[1,1,0]");
    const int an = d.Accessor(vn, 5120, 4, "VEC3", ",\"normalized\":true");
    const int ai = d.Accessor(vi, 5125, 6, "SCALAR");
    const std::string body =
        "\"extensionsUsed\":[\"EXT_meshopt_compression\",\"KHR_mesh_quantization\"],"
        "\"extensionsRequired\":[\"EXT_meshopt_compression\",\"KHR_mesh_quantization\"],"
        "\"scene\":0,\"scenes\":[{\"nodes\":[0]}],\"nodes\":[{\"name\":\"n\",\"mesh\":0}],"
        "\"meshes\":[{\"name\":\"m\",\"primitives\":[{\"attributes\":{\"POSITION\":" +
        std::to_string(ap) + ",\"NORMAL\":" + std::to_string(an) + "},\"indices\":" +
        std::to_string(ai) + "}]}]";
    const std::string fallback =
        ",{\"byteLength\":88,\"extensions\":{\"EXT_meshopt_compression\":{\"fallback\":true}}}";
    const std::string text = d.Json(body, fallback);
    ia::Options o;
    o.report = std::make_shared<ia::ImportReport>();
    std::string w, e;
    auto l = LoadText(text, o, &w, &e);
    if (!l) std::cerr << e << "\n";
    REQUIRE(l);
    const PrimSpec* m = P(l, "/World/n/m");
    REQUIRE((Floats(m, "points") == pos));
    REQUIRE((Ints(m, "faceVertexIndices") == std::vector<int32_t>{0, 1, 2, 2, 1, 3}));
    const auto n = Floats(m, "normals");
    REQUIRE(n.size() == 12 && Near(n[2], 1, 0.01f) && Near(n[11], 1, 0.01f));
    REQUIRE(HasFeature(*o.report, "EXT_meshopt_compression", "imported"));
    // Corrupted compressed bytes, a bad mode and an out-of-range source
    // range fail cleanly.
    std::string bad = text;
    bad.replace(bad.find("\"TRIANGLES\""), 11, "\"QUADS\"    ");
    REQUIRE(!LoadText(bad, {}, &w, &e) && e.find("mode") != std::string::npos);
    bad = text;
    const std::string len = "\"byteLength\":" + std::to_string(pos_enc.size()) + ",\"byteStride\":12";
    bad.replace(bad.find(len), len.size(), "\"byteLength\":100000,\"byteStride\":12");
    REQUIRE(!LoadText(bad, {}, &w, &e) && !e.empty());
    Doc broken = d;
    for (size_t k = po; k < po + pos_enc.size(); ++k) broken.bin[k] ^= 0xA5;
    (void)LoadText(broken.Json(body, fallback), {}, &w, &e);
    broken = d;
    broken.bin.resize(po + pos_enc.size() / 2);
    REQUIRE(!LoadText(broken.Json(body, fallback), {}, &w, &e));
    Mangle(text);
  }

  // --- mesh instancing: one prototype, instanceable internal references
  {
    Doc d;
    const int pos = d.Floats(kQuad, "VEC3", 3, ",\"min\":[0,0,0],\"max\":[1,1,0]");
    const std::string body =
        "\"scene\":0,\"scenes\":[{\"nodes\":[0,1,2]}],\"nodes\":["
        "{\"name\":\"a\",\"mesh\":0},{\"name\":\"b\",\"mesh\":0,\"translation\":[2,0,0]},"
        "{\"name\":\"c\",\"mesh\":1}],"
        "\"meshes\":[{\"name\":\"m\",\"primitives\":[{\"attributes\":{\"POSITION\":" +
        std::to_string(pos) + "},\"material\":0},{\"attributes\":{\"POSITION\":" +
        std::to_string(pos) + "},\"material\":1}]},{\"name\":\"solo\",\"primitives\":[{"
        "\"attributes\":{\"POSITION\":" + std::to_string(pos) + "}}]}],"
        "\"materials\":[{\"name\":\"red\"},{\"name\":\"blue\"}]";
    ia::Options o;
    o.report = std::make_shared<ia::ImportReport>();
    const std::string text = d.Json(body);
    auto l = LoadText(text, o);
    REQUIRE(l);
    Dump(l, "instances");
    const PrimSpec* proto = P(l, "/World/Prototypes");
    REQUIRE(proto && proto->specifier() == PrimSpecifier::Class);
    REQUIRE(P(l, "/World/Prototypes/m/m_0") && P(l, "/World/Prototypes/m/m_1"));
    REQUIRE(Rel(P(l, "/World/Prototypes/m/m_1"), "material:binding") == "/World/Materials/blue");
    for (const char* inst : {"/World/a/m", "/World/b/m"}) {
      const PrimSpec* i = P(l, inst);
      REQUIRE(i && i->meta().instanceable && i->meta().references.size() == 1 &&
              i->meta().references.get()[0] == "</World/Prototypes/m>");
      REQUIRE(!l->prim_at_path(std::string(inst) + "/m_0"));  // not duplicated
    }
    REQUIRE(P(l, "/World/c/solo") && P(l, "/World/c/solo")->type_name() == "Mesh");
    REQUIRE(Count(*o.report, "meshes") == 3 && Count(*o.report, "instances") == 2 &&
            Count(*o.report, "prototypes") == 1);
    // Composed: each instance shows both primitives, bound to the materials.
    const std::string path = (fs::temp_directory_path() / "lightusd_gltf_instances.gltf").string();
    {
      std::ofstream f(path, std::ios::binary);
      f << text;
    }
    const std::string root = (fs::temp_directory_path() / "lightusd_gltf_instances.usda").string();
    {
      std::ofstream f(root);
      f << "#usda 1.0\n(defaultPrim = \"W\")\n"
           "def Xform \"W\" (references = @lightusd_gltf_instances.gltf@) {}\n";
    }
    Stage stage;
    std::string w, e;
    if (!LoadUSDComposed(root, &stage, &w, &e)) std::cerr << e << "\n";
    REQUIRE(e.empty());
    std::vector<std::string> meshes;
    stage.TraverseInstanceProxies([&](const UsdPrim& p) {
      if (p.GetTypeName() == "Mesh" && !p.IsAbstract()) {
        std::vector<Path> mat;
        p.GetMappedRelationshipTargets("material:binding", &mat);
        meshes.push_back(p.GetPath().str() + "=" + (mat.empty() ? "" : mat[0].str()));
      }
      return true;
    });
    std::sort(meshes.begin(), meshes.end());
    REQUIRE((meshes == std::vector<std::string>{
                           "/W/a/m/m_0=/W/Materials/red", "/W/a/m/m_1=/W/Materials/blue",
                           "/W/b/m/m_0=/W/Materials/red", "/W/b/m/m_1=/W/Materials/blue",
                           "/W/c/solo="}));
    std::remove(path.c_str());
    std::remove(root.c_str());
    Mangle(text);
  }

  // --- KHR_materials_variants -> a materialVariant variant set per mesh
  {
    Doc d;
    const int pos = d.Floats(kQuad, "VEC3", 3, ",\"min\":[0,0,0],\"max\":[1,1,0]");
    const std::string body =
        "\"extensionsUsed\":[\"KHR_materials_variants\"],"
        "\"extensions\":{\"KHR_materials_variants\":{\"variants\":[{\"name\":\"Red Paint\"},"
        "{\"name\":\"default\"},{\"name\":\"chrome\"}]}},"
        "\"scene\":0,\"scenes\":[{\"nodes\":[0]}],\"nodes\":[{\"name\":\"n\",\"mesh\":0}],"
        "\"meshes\":[{\"name\":\"m\",\"primitives\":[{\"attributes\":{\"POSITION\":" +
        std::to_string(pos) + "},\"material\":0,\"extensions\":{\"KHR_materials_variants\":{"
        "\"mappings\":[{\"material\":1,\"variants\":[0]},{\"material\":2,\"variants\":[2,7]}]}}},"
        "{\"attributes\":{\"POSITION\":" + std::to_string(pos) + "},\"material\":0}]}],"
        "\"materials\":[{\"name\":\"base\"},{\"name\":\"red\"},{\"name\":\"chrome\"}]";
    ia::Options o;
    o.report = std::make_shared<ia::ImportReport>();
    std::string w, e;
    const std::string text = d.Json(body);
    auto l = LoadText(text, o, &w, &e);
    REQUIRE(l);
    Dump(l, "variants");
    const PrimSpec* m0 = P(l, "/World/n/m_0");
    REQUIRE(!m0->relationship("material:binding"));  // only inside the variants
    const auto& sets = m0->meta().variantSets();
    REQUIRE(sets.size() == 1 && sets[0].name == "materialVariant" && sets[0].selected == "default");
    std::vector<std::string> got;
    for (const auto& v : sets[0].variants) {
      auto it = v.relationships.find("material:binding");
      got.push_back(v.name + "=" + (it == v.relationships.end() ? "" : it->second[0].str()));
    }
    REQUIRE((got == std::vector<std::string>{"Red_Paint=/World/Materials/red",
                                              "default_1=/World/Materials/base",
                                              "chrome=/World/Materials/chrome",
                                              "default=/World/Materials/base"}));
    REQUIRE(w.find("out of range") != std::string::npos);  // variant 7
    // The unmapped primitive keeps its plain binding.
    REQUIRE(Rel(P(l, "/World/n/m_1"), "material:binding") == "/World/Materials/base");
    REQUIRE(Count(*o.report, "material_variants") == 3 &&
            Count(*o.report, "material_variant_meshes") == 1);
    // Composed: the selection picks the binding.
    const std::string path = (fs::temp_directory_path() / "lightusd_gltf_variants.gltf").string();
    const std::string root = (fs::temp_directory_path() / "lightusd_gltf_variants.usda").string();
    for (const char* sel : {"", "chrome"}) {
      {
        std::ofstream f(path, std::ios::binary);
        f << text;
        std::ofstream r(root);
        r << "#usda 1.0\n(defaultPrim = \"W\")\n"
             "def Xform \"W\" (references = @lightusd_gltf_variants.gltf@) {\n";
        if (*sel)
          r << "  over \"n\" {\n    over \"m_0\" (\n      variants = {\n        string materialVariant = \""
            << sel << "\"\n      }\n    ) {\n    }\n  }\n";
        r << "}\n";
      }
      Stage stage;
      if (!LoadUSDComposed(root, &stage, &w, &e)) std::cerr << e << "\n";
      REQUIRE(e.empty());
      auto prim = stage.GetPrimAtPath(Path("/W/n/m_0"));
      REQUIRE(prim.IsValid());
      std::vector<Path> mat;
      REQUIRE(prim.GetMappedRelationshipTargets("material:binding", &mat) && mat.size() == 1);
      REQUIRE(mat[0].str() == (*sel ? "/W/Materials/chrome" : "/W/Materials/base"));
    }
    std::remove(path.c_str());
    std::remove(root.c_str());
    Mangle(text);
  }

  // --- several animations: the first drives the scene, the others become
  //     extra SkelAnimation prims; other scenes are listed in the report.
  {
    Doc d;
    const int pos = d.Floats(kQuad, "VEC3", 3, ",\"min\":[0,0,0],\"max\":[1,1,0]");
    const std::vector<uint8_t> joints = {0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0};
    const int aj = d.Accessor(d.View(joints.data(), joints.size()), 5121, 4, "VEC4");
    const int aw = d.Floats({1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0}, "VEC4", 4);
    const int t = d.Floats({0, 1}, "SCALAR", 1, ",\"min\":[0],\"max\":[1]");
    const int rot = d.Floats({0, 0, 0, 1, 0, 0, 0.7071068f, 0.7071068f}, "VEC4", 4);
    const int tr = d.Floats({0, 0, 0, 0, 2, 0}, "VEC3", 3);
    const std::string body =
        "\"scene\":0,\"scenes\":[{\"name\":\"main\",\"nodes\":[0,2,3]},{\"name\":\"alt\",\"nodes\":[3]}],"
        "\"nodes\":[{\"name\":\"root\",\"children\":[1]},{\"name\":\"tip\",\"translation\":[0,1,0]},"
        "{\"name\":\"body\",\"mesh\":0,\"skin\":0},{\"name\":\"prop\"}],"
        "\"skins\":[{\"name\":\"rig\",\"joints\":[0,1]}],"
        "\"meshes\":[{\"name\":\"m\",\"primitives\":[{\"attributes\":{\"POSITION\":" +
        std::to_string(pos) + ",\"JOINTS_0\":" + std::to_string(aj) + ",\"WEIGHTS_0\":" +
        std::to_string(aw) + "}}]}],"
        "\"animations\":["
        "{\"name\":\"bend\",\"samplers\":[{\"input\":" + std::to_string(t) + ",\"output\":" +
        std::to_string(rot) + "}],\"channels\":[{\"sampler\":0,\"target\":{\"node\":1,\"path\":\"rotation\"}}]},"
        "{\"name\":\"lift off\",\"samplers\":[{\"input\":" + std::to_string(t) + ",\"output\":" +
        std::to_string(tr) + "}],\"channels\":[{\"sampler\":0,\"target\":{\"node\":0,\"path\":\"translation\"}},"
        "{\"sampler\":0,\"target\":{\"node\":3,\"path\":\"translation\"}}]},"
        "{\"name\":\"slide\",\"samplers\":[{\"input\":" + std::to_string(t) + ",\"output\":" +
        std::to_string(tr) + "}],\"channels\":[{\"sampler\":0,\"target\":{\"node\":3,\"path\":\"translation\"}}]}]";
    ia::Options o;
    o.report = std::make_shared<ia::ImportReport>();
    std::string w, e;
    const std::string text = d.Json(body);
    auto l = LoadText(text, o, &w, &e);
    REQUIRE(l);
    Dump(l, "animations");
    const PrimSpec* sk = P(l, "/World/Skeletons/rig");
    REQUIRE(Rel(sk, "skel:animationSource") == "/World/Skeletons/rig/Anim");
    const PrimSpec* bend = P(l, "/World/Skeletons/rig/Anim");
    const PrimSpec* lift = P(l, "/World/Skeletons/rig/lift_off");
    REQUIRE(bend && lift && lift->type_name() == "SkelAnimation");
    REQUIRE(lift->meta().displayName() == "lift off");
    REQUIRE(!l->prim_at_path("/World/Skeletons/rig/slide"));  // moves no joint
    // lift off: root joint translated from 0 to 2 in Y over 24 frames.
    const auto* ts = lift->time_samples(GetPropNameTable().find("translations"));
    REQUIRE(ts && ts->size() == 25);
    const Value* last = lift->time_sample_value(ts->back().second);
    std::vector<float> tv;
    for (float f : last->as_float_array()) tv.push_back(f);
    REQUIRE(tv.size() == 6 && Near(tv[1], 2) && Near(tv[4], 1));  // tip stays 1 above root
    // The first animation keeps driving the node xformOps (prop does not move).
    REQUIRE(!P(l, "/World/prop")->time_samples(GetPropNameTable().find("xformOp:translate")));
    REQUIRE(HasFeature(*o.report, "animations", "approximated"));  // lift off: prop dropped
    REQUIRE(HasFeature(*o.report, "animations", "skipped"));       // slide
    REQUIRE(HasFeature(*o.report, "scenes", "skipped"));
    REQUIRE(w.find("'alt'") != std::string::npos);
    REQUIRE(Count(*o.report, "animations") == 3 && Count(*o.report, "animation_clips") == 1 &&
            Count(*o.report, "scenes") == 2);
    // Strict policy refuses the partial import.
    o.unsupported_policy = ia::UnsupportedPolicy::Error;
    REQUIRE(!LoadText(text, o, &w, &e) && !e.empty());
    // A non-default scene selected by "scene".
    std::string alt = text;
    alt.replace(alt.find("\"scene\":0"), 9, "\"scene\":1");
    l = LoadText(alt, {}, &w, &e);
    REQUIRE(l && P(l, "/World/prop") && !l->prim_at_path("/World/root"));
    REQUIRE(w.find("'main'") != std::string::npos);
    Mangle(text);
  }

  std::cout << "test_gltf_extensions: ok\n";
  return 0;
}
