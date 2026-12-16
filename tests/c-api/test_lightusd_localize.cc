// lightusd_stage_localize_assets: imported glTF/FBX (embedded and external
// textures) become self-contained, content-addressed or by base name.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>

#include "c-api/lightusd-c.h"
#include "c-api/lightusd-import-c.h"
#include "external/filesystem/include/ghc/filesystem.hpp"

#define REQUIRE(c)                                                    \
  do {                                                                \
    if (!(c)) {                                                       \
      std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c);    \
      std::exit(1);                                                   \
    }                                                                 \
  } while (0)

namespace {
std::string Str(lightusd_string* s) {
  lightusd_sv v = lightusd_string_view(s);
  std::string out(v.data ? v.data : "", v.data ? v.len : 0);
  lightusd_string_destroy(s);
  return out;
}
lightusd_stage* Import(const std::string& path) {
  lightusd_import_options o;
  lightusd_import_options_init(&o);
  lightusd_stage* s = nullptr;
  REQUIRE(lightusd_import_file(path.c_str(), &o, &s) == LIGHTUSD_OK && s);
  return s;
}
std::string Usda(const lightusd_stage* s) {
  lightusd_string* t = nullptr;
  REQUIRE(lightusd_stage_export_usda(s, &t) == LIGHTUSD_OK);
  return Str(t);
}
std::string Dir(const std::string& d) {
  std::error_code ec;
  ghc::filesystem::create_directories(d, ec);
  return d;
}
bool Exists(const std::string& p) { return std::ifstream(p, std::ios::binary).good(); }
// checker.png in both fixture folders: same bytes, so the same content address
const char* kChecker = "tex/52f0e38678c18d62108ef710e17787c3.png";
}  // namespace

int main(int argc, char** argv) {
  REQUIRE(argc > 2);
  const std::string root = argv[1], out = argv[2];
  const char* cases[] = {"gltf/tex_cube.glb", "gltf/tex_cube.gltf", "fbx/textured.fbx",
                         "fbx/textured_ref.fbx"};
  int k = 0;
  for (const char* c : cases) {
    lightusd_stage* s = Import(root + "/" + c);
    lightusd_string* report = nullptr;
    REQUIRE(lightusd_stage_localize_assets(s, "tex/", 1, 0, &report) == LIGHTUSD_OK && report);
    const std::string r = Str(report);
    REQUIRE(r.find(std::string("\"to\":\"") + kChecker + "\"") != std::string::npos);
    REQUIRE(r.find("\"missing\":[]") != std::string::npos);
    const std::string text = Usda(s);
    REQUIRE(text.find(std::string("@") + kChecker + "@") != std::string::npos);
    // saved elsewhere, the layer and its texture travel together
    const std::string dir = Dir(out + "/case" + std::to_string(k++));
    REQUIRE(lightusd_stage_save(s, (dir + "/geo.usda").c_str(), nullptr) == LIGHTUSD_OK);
    REQUIRE(Exists(dir + "/" + kChecker));
    lightusd_stage_destroy(s);
  }

  // base names; a second call is a no-op on already-localized paths
  lightusd_stage* s = Import(root + "/fbx/textured.fbx");
  lightusd_string* report = nullptr;
  REQUIRE(lightusd_stage_localize_assets(s, "textures", 0, 0, &report) == LIGHTUSD_OK);
  REQUIRE(Str(report).find("\"to\":\"textures/checker.png\"") != std::string::npos);
  REQUIRE(Usda(s).find("@textures/checker.png@") != std::string::npos);
  REQUIRE(lightusd_stage_localize_assets(s, "textures", 0, 0, &report) == LIGHTUSD_OK);
  REQUIRE(Str(report).find("\"to\":\"textures/checker.png\"") != std::string::npos);
  // embedded FBX images are written beside a plain save too
  REQUIRE(lightusd_stage_save(s, (Dir(out + "/fbx-plain") + "/geo.usda").c_str(), nullptr) == LIGHTUSD_OK);
  REQUIRE(Exists(out + "/fbx-plain/textures/checker.png"));
  // the importer's default prim is reported
  const lightusd_sv dp = lightusd_stage_default_prim_path(s);
  const std::string dps(dp.data ? dp.data : "", dp.data ? dp.len : 0);
  REQUIRE(dps == "World");
  // bad prefix
  REQUIRE(lightusd_stage_localize_assets(s, "../x", 0, 0, nullptr) == LIGHTUSD_ERR_INVALID_ARG);
  REQUIRE(lightusd_stage_localize_assets(s, "/abs", 0, 0, nullptr) == LIGHTUSD_ERR_INVALID_ARG);
  lightusd_stage_destroy(s);

  // a path with no bytes is reported missing and left as authored
  lightusd_stage* m = nullptr;
  const char* usda =
      "#usda 1.0\n"
      "def Shader \"T\"\n"
      "{\n"
      "    asset inputs:file = @nowhere/x.png@\n"
      "    asset inputs:url = @https://example.com/y.png@\n"
      "}\n";
  REQUIRE(lightusd_stage_load_from_memory(reinterpret_cast<const uint8_t*>(usda), std::strlen(usda),
                                          nullptr, &m) == LIGHTUSD_OK);
  REQUIRE(lightusd_stage_localize_assets(m, "tex", 1, 0, &report) == LIGHTUSD_OK);
  REQUIRE(Str(report) == "{\"assets\":[],\"missing\":[\"nowhere/x.png\"]}");
  REQUIRE(Usda(m).find("@nowhere/x.png@") != std::string::npos);
  lightusd_stage_destroy(m);
  std::puts("localize ok");
  return 0;
}
