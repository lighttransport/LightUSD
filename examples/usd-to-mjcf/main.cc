// SPDX-License-Identifier: Apache-2.0
// usd-to-mjcf: export a USD Physics stage to MuJoCo MJCF (see src/tydra/usd-to-mjcf.hh).
//
//   usd-to-mjcf INPUT.usd[a|c|z] -o OUTPUT.xml [--model-name NAME] [--mesh-dir DIR] [--no-meshes]
//
// Meshes are written as OBJ files into DIR (default `assets`) next to OUTPUT.xml.
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

#include "load-usd.hh"
#include "stage/stage.hh"
#include "tydra/usd-to-mjcf.hh"

int main(int argc, char** argv) {
  std::string input, output, model;
  lightusd::tydra::MjcfExportOptions opt;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    auto value = [&](std::string* dst) {
      if (i + 1 >= argc) { std::fprintf(stderr, "%s needs a value\n", a.c_str()); return false; }
      *dst = argv[++i];
      return true;
    };
    if (a == "-o" || a == "--output") { if (!value(&output)) return 2; }
    else if (a == "--model-name") { if (!value(&model)) return 2; }
    else if (a == "--mesh-dir") { if (!value(&opt.mesh_dir)) return 2; }
    else if (a == "--no-meshes") opt.write_meshes = false;
    else if (a == "-h" || a == "--help") {
      std::puts("usage: usd-to-mjcf INPUT -o OUTPUT.xml [--model-name NAME] [--mesh-dir DIR] [--no-meshes]");
      return 0;
    } else if (!a.empty() && a[0] != '-' && input.empty()) input = a;
    else { std::fprintf(stderr, "unknown argument %s\n", a.c_str()); return 2; }
  }
  if (input.empty() || output.empty()) { std::fprintf(stderr, "usage: usd-to-mjcf INPUT -o OUTPUT.xml\n"); return 2; }
  opt.model_name = model.empty() ? std::filesystem::path(input).stem().string() : model;

  lightusd::Stage stage;
  std::string warn, err;
  if (!lightusd::LoadUSDComposed(input, &stage, &warn, &err)) {
    std::fprintf(stderr, "load failed: %s\n", err.c_str());
    return 1;
  }
  lightusd::tydra::MjcfExportResult result;
  if (!lightusd::tydra::ExportMjcf(stage, opt, &result, &err)) {
    std::fprintf(stderr, "export failed: %s\n", err.c_str());
    return 1;
  }
  const std::filesystem::path out_path(output);
  std::error_code ec;
  if (out_path.has_parent_path()) std::filesystem::create_directories(out_path.parent_path(), ec);
  if (opt.write_meshes && !result.meshes.empty()) {
    const std::filesystem::path dir = out_path.parent_path() / opt.mesh_dir;
    std::filesystem::create_directories(dir, ec);
    for (const auto& m : result.meshes) {
      std::ofstream f(dir / m.first, std::ios::binary);
      f << m.second;
    }
  }
  std::ofstream f(output, std::ios::binary);
  f << result.xml;
  for (const std::string& w : result.warnings) std::fprintf(stderr, "warning: %s\n", w.c_str());
  std::printf("wrote %s: %zu bodies, %zu joints, %zu geoms, %zu actuators, %zu meshes\n", output.c_str(),
              result.bodies, result.joints, result.geoms, result.actuators, result.meshes.size());
  return 0;
}
