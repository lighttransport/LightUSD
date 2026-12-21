// SPDX-License-Identifier: Apache-2.0
// glTF through the import C API (lightusd_import_file / _memory): format
// selection, import report, generated (embedded) textures, policies, limits
// and malformed input. argv[1] is tests/gltf.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "c-api/lightusd-import-c.h"
#include "core/minijson.hh"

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
lightusd::minijson::Value LastReport() {
  lightusd_string* text = nullptr;
  REQUIRE(lightusd_import_last_report(&text) == LIGHTUSD_OK);
  auto view = lightusd_string_view(text);
  lightusd::minijson::Value report;
  REQUIRE(lightusd::minijson::Parse(std::string(view.data, view.len), &report));
  lightusd_string_destroy(text);
  return report;
}
lightusd_status Memory(const std::string& bytes, const char* source, lightusd_import_options* o,
                       lightusd_stage** out) {
  return lightusd_import_memory(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(),
                                source, o, out);
}
bool Valid(lightusd_stage* s, const char* path) {
  return lightusd_prim_is_valid(lightusd_stage_prim_at_path(s, path));
}
}  // namespace

int main(int argc, char** argv) {
  REQUIRE(argc > 1);
  dir = argv[1];
  lightusd_import_options o;
  lightusd_import_options_init(&o);
  lightusd_stage* stage = nullptr;

  // AUTO by extension: skinned rig from a file.
  const std::string rig = dir + "/rig.glb";
  if (lightusd_import_file(rig.c_str(), &o, &stage) != LIGHTUSD_OK)
    std::cerr << lightusd_last_error() << "\n";
  REQUIRE(stage && Valid(stage, "/World/Skinned/body") && Valid(stage, "/World/Skeletons/rig"));
  auto report = LastReport();
  REQUIRE(report["format"].get<std::string>() == "gltf");
  REQUIRE(report["status"].get<std::string>() == "success");
  REQUIRE(report["counts"]["skeletons"].get<int>() == 1);
  REQUIRE(report["counts"]["animation_samples"].get<int>() == 24);
  lightusd_stage_destroy(stage);

  // AUTO by GLB magic (no source name); the embedded image is a generated
  // asset that a USDA save writes beside the layer.
  const auto glb = ReadFile("tex_cube.glb");
  const std::string glb_bytes(glb.begin(), glb.end());
  stage = nullptr;
  REQUIRE(Memory(glb_bytes, "", &o, &stage) == LIGHTUSD_OK && stage);
  REQUIRE(Valid(stage, "/World/cube/cube"));
  REQUIRE(lightusd_stage_generated_asset_count(stage) == 1);
  lightusd_sv path{};
  const uint8_t* data = nullptr;
  size_t size = 0;
  REQUIRE(lightusd_stage_generated_asset(stage, 0, &path, &data, &size) == LIGHTUSD_OK);
  REQUIRE(std::string(path.data, path.len) == "textures/gltf_checker.png" && size > 8 &&
          data[1] == 'P');
  {
    const std::string out = "test_gltf_import_c_out.usda";
    REQUIRE(lightusd_stage_save(stage, out.c_str(), nullptr) == LIGHTUSD_OK);
    std::ifstream tex("textures/gltf_checker.png", std::ios::binary);
    REQUIRE(tex);
    std::ifstream usda(out);
    const std::string text((std::istreambuf_iterator<char>(usda)), {});
    REQUIRE(text.find("@textures/gltf_checker.png@") != std::string::npos);
    std::remove(out.c_str());
    std::remove("textures/gltf_checker.png");
  }
  lightusd_stage_destroy(stage);

  // Explicit format, Y-up by default and Z-up only on request.
  o.format = LIGHTUSD_IMPORT_GLTF;
  stage = nullptr;
  REQUIRE(Memory(glb_bytes, "memory:blob", &o, &stage) == LIGHTUSD_OK);
  lightusd_value_view v{};
  REQUIRE(lightusd_attr_get(lightusd_stage_prim_at_path(stage, "/World"), "xformOp:rotateX", &v) !=
          LIGHTUSD_OK);
  lightusd_stage_destroy(stage);
  o.settings_json = "{\"up_axis\":\"Z\"}";
  stage = nullptr;
  REQUIRE(Memory(glb_bytes, "memory:blob", &o, &stage) == LIGHTUSD_OK);
  REQUIRE(lightusd_attr_get(lightusd_stage_prim_at_path(stage, "/World"), "xformOp:rotateX", &v) ==
          LIGHTUSD_OK);
  lightusd_stage_destroy(stage);
  o.settings_json = nullptr;

  // Format 4 is glTF, 5 is FBX, 6 is Maya; 7 is not (yet) a format.
  o.format = 7;
  stage = nullptr;
  REQUIRE(Memory(glb_bytes, "", &o, &stage) == LIGHTUSD_ERR_INVALID_ARG && !stage);
  o.format = LIGHTUSD_IMPORT_AUTO;

  // External buffers need an anchor (or resolver).
  const auto gltf = ReadFile("tex_cube.gltf");
  const std::string gltf_text(gltf.begin(), gltf.end());
  REQUIRE(Memory(gltf_text, "doc.gltf", &o, &stage) != LIGHTUSD_OK);
  const std::string anchored = dir + "/tex_cube.gltf";
  REQUIRE(Memory(gltf_text, anchored.c_str(), &o, &stage) == LIGHTUSD_OK);
  report = LastReport();
  REQUIRE(report["dependencies"].size() == 2);  // tex_cube.bin, checker.png
  lightusd_stage_destroy(stage);

  // Unsupported extensions: reported (warn) or rejected (error policy).
  const std::string ext_doc =
      "{\"asset\":{\"version\":\"2.0\"},\"extensionsUsed\":[\"EXT_unknown_thing\"],"
      "\"nodes\":[{\"name\":\"n\"}],\"scenes\":[{\"nodes\":[0]}]}";
  stage = nullptr;
  REQUIRE(Memory(ext_doc, "memory:e.gltf", &o, &stage) == LIGHTUSD_OK && Valid(stage, "/World/n"));
  report = LastReport();
  bool reported = false;
  for (const auto& f : report["features"])
    reported |= f["name"].get<std::string>() == "EXT_unknown_thing" &&
                f["disposition"].get<std::string>() == "skipped";
  REQUIRE(reported);
  lightusd_stage_destroy(stage);
  o.settings_json = "{\"unsupported_policy\":\"error\"}";
  stage = nullptr;
  REQUIRE(Memory(ext_doc, "memory:e.gltf", &o, &stage) == LIGHTUSD_ERR_PARSE && !stage);
  REQUIRE(LastReport()["status"].get<std::string>() == "failed");
  o.settings_json = nullptr;

  // Limits, cancellation and malformed containers.
  o.max_memory_bytes = 64 * 1024;
  REQUIRE(Memory(glb_bytes, "", &o, &stage) == LIGHTUSD_ERR_RESOURCE_LIMIT && !stage);
  lightusd_import_options_init(&o);
  o.progress = [](void*, const char*, uint64_t, uint64_t) { return 1; };
  REQUIRE(Memory(glb_bytes, "", &o, &stage) == LIGHTUSD_ERR_CANCELLED && !stage);
  lightusd_import_options_init(&o);
  REQUIRE(Memory(glb_bytes.substr(0, glb_bytes.size() / 2), "", &o, &stage) == LIGHTUSD_ERR_PARSE);
  REQUIRE(Memory(glb_bytes.substr(0, 12), "", &o, &stage) == LIGHTUSD_ERR_PARSE);
  REQUIRE(Memory("{\"asset\":{\"version\":\"2.0\"},\"accessors\":[{\"bufferView\":3,"
                 "\"componentType\":5126,\"count\":1,\"type\":\"VEC3\"}]}",
                 "memory:a.gltf", &o, &stage) == LIGHTUSD_ERR_PARSE);
  REQUIRE(!stage);
  std::cout << "test_gltf_import_c: ok\n";
  return 0;
}
