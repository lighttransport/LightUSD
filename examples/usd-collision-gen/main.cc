// SPDX-License-Identifier: Apache-2.0
// usd-collision-gen: convex decomposition of mesh colliders (see src/tydra/collision-decompose.hh).
//
//   usd-collision-gen INPUT.usd[a|c|z] -o OVERRIDE.usda [--concavity C] [--max-parts N] [--include-hull] [--json]
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>

#include "load-usd.hh"
#include "stage/stage.hh"
#include "tydra/collision-decompose.hh"

int main(int argc, char** argv) {
  using namespace lightusd::tydra;
  std::string input, output;
  DecomposeOptions opt;
  bool json = false;
  const char* usage = "usage: usd-collision-gen INPUT -o OVERRIDE.usda [--concavity C] [--max-parts N] [--include-hull] [--json]";
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "-h" || a == "--help") { std::puts(usage); return 0; }
    if (a == "--include-hull") { opt.include_hull = true; continue; }
    if (a == "--json") { json = true; continue; }
    if (!a.empty() && a[0] != '-' && input.empty()) { input = a; continue; }
    if (i + 1 >= argc) { std::fprintf(stderr, "%s needs a value\n%s\n", a.c_str(), usage); return 2; }
    const std::string v = argv[++i];
    if (a == "-o" || a == "--output") output = v;
    else if (a == "--concavity") opt.concavity = std::strtod(v.c_str(), nullptr);
    else if (a == "--max-parts") opt.max_parts = static_cast<size_t>(std::strtoull(v.c_str(), nullptr, 10));
    else { std::fprintf(stderr, "unknown argument %s\n%s\n", a.c_str(), usage); return 2; }
  }
  if (input.empty() || opt.max_parts == 0 || !(opt.concavity > 0)) { std::fprintf(stderr, "%s\n", usage); return 2; }
  lightusd::Stage stage;
  std::string warn, err;
  if (!lightusd::LoadUSDComposed(input, &stage, &warn, &err)) { std::fprintf(stderr, "load failed: %s\n", err.c_str()); return 1; }
  DecomposeResult res;
  if (!DecomposeColliders(stage, opt, &res, &err)) { std::fprintf(stderr, "failed: %s\n", err.c_str()); return 1; }
  for (const std::string& w : res.warnings) std::fprintf(stderr, "warning: %s\n", w.c_str());
  if (!output.empty()) std::ofstream(output, std::ios::binary) << DecompositionToUsda(res);
  size_t split = 0, parts = 0;
  for (const MeshDecomposition& m : res.meshes) split += m.parts.size() > 1, parts += m.parts.size();
  if (json) {
    std::printf("{\"meshes\":[");
    for (size_t i = 0; i < res.meshes.size(); ++i) {
      const MeshDecomposition& m = res.meshes[i];
      std::printf("%s{\"path\":\"%s\",\"triangles\":%zu,\"parts\":%zu,\"hullConcavity\":%.6g,\"finalConcavity\":%.6g}", i ? "," : "",
                  m.path.c_str(), m.input_triangles, m.parts.size(), m.hull_concavity, m.final_concavity);
    }
    std::puts("]}");
  } else {
    std::printf("%zu meshes, %zu decomposed into %zu parts%s%s\n", res.meshes.size(), split, parts, output.empty() ? "" : " -> ", output.c_str());
  }
  return 0;
}
