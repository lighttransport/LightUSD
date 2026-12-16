// SPDX-License-Identifier: Apache-2.0
// usdFBX reader tests: fixture imports (materials, textures, UV sets,
// colors, node animation, unsupported features, budgets, cancellation) and
// deterministic robustness checks (truncation at many offsets, byte and
// length corruption, deep nesting, huge declared arrays). Every malformed
// input must fail (or load) cleanly; run it under ASan/UBSan to catch
// memory errors.
//
//   test_fbx_reader TESTS_DIR [mutations]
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
  }
  // ASCII: second UV set, colors with alpha, camera reported as unsupported
  {
    auto bytes = Read("ascii_pivots.fbx");
    auto l = Load("ascii_pivots.fbx", bytes, opts, &err);
    REQUIRE(l);
    REQUIRE(HasProp(*l, "/World/Geometry/quadtri", "primvars:st1"));
    REQUIRE(HasProp(*l, "/World/Geometry/quadtri", "primvars:displayOpacity"));
    REQUIRE(Prim(*l, "/World/Geometry/quadtri/material_0") && Prim(*l, "/World/Geometry/quadtri/material_1"));
    REQUIRE(l->meta().customLayerData_set);
    auto strict = opts;
    strict.unsupported_policy = tydra::import_asset::UnsupportedPolicy::Error;
    err.clear();
    REQUIRE(!Load("ascii_pivots.fbx", bytes, strict, &err));
    REQUIRE(err.find("Camera") != std::string::npos);
    auto report = std::make_shared<tydra::import_asset::ImportReport>();
    auto keep = opts;
    keep.report = report;
    keep.unsupported_policy = tydra::import_asset::UnsupportedPolicy::Preserve;
    REQUIRE(Load("ascii_pivots.fbx", bytes, keep, &err));
    REQUIRE(report->ToJSON().dump().find("fbx.camera") != std::string::npos);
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
    const std::string old = "FBXHeaderExtension: {\nFBXVersion: 6100\n}\n";
    REQUIRE(!Survives(std::vector<uint8_t>(old.begin(), old.end())));
  }
  // Truncation at many offsets and random corruption of every fixture.
  size_t loaded = 0, failed = 0;
  for (const char* name : {"../obj-skel/rig.fbx", "../obj-skel/rig_blend.fbx", "textured.fbx", "multimat.fbx",
                           "hierarchy.fbx", "ascii_pivots.fbx"}) {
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
