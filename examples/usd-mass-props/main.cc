// SPDX-License-Identifier: Apache-2.0
// usd-mass-props: mass, center of mass and inertia of rigid bodies from their collider shapes
// (see src/tydra/mass-properties.hh).
//
//   usd-mass-props INPUT.usd[a|c|z] [-o OVERRIDE.usda] [--json] [--density KG_M3] [--overwrite] [--all-shapes]
//
// -o writes an override layer to sublayer over the asset; --json prints every body with its computed values.
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>

#include "load-usd.hh"
#include "stage/stage.hh"
#include "tydra/mass-properties.hh"

namespace {
std::string Esc(const std::string& s) {
  std::string o;
  for (char c : s) {
    if (c == '"' || c == '\\') o += '\\', o += c;
    else if (static_cast<unsigned char>(c) < 0x20) o += ' ';
    else o += c;
  }
  return o;
}
}  // namespace

int main(int argc, char** argv) {
  using namespace lightusd::tydra;
  std::string input, output;
  bool json = false;
  MassPropertiesOptions opt;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    auto value = [&](std::string* dst) {
      if (i + 1 >= argc) { std::fprintf(stderr, "%s needs a value\n", a.c_str()); return false; }
      *dst = argv[++i];
      return true;
    };
    std::string v;
    if (a == "-o" || a == "--output") { if (!value(&output)) return 2; }
    else if (a == "--json") json = true;
    else if (a == "--overwrite") opt.overwrite = true;
    else if (a == "--all-shapes") opt.all_shapes = true;
    else if (a == "--density") { if (!value(&v)) return 2; opt.default_density = std::strtod(v.c_str(), nullptr); }
    else if (a == "-h" || a == "--help") {
      std::puts("usage: usd-mass-props INPUT [-o OVERRIDE.usda] [--json] [--density KG_M3] [--overwrite] [--all-shapes]");
      return 0;
    } else if (!a.empty() && a[0] != '-' && input.empty()) input = a;
    else { std::fprintf(stderr, "unknown argument %s\n", a.c_str()); return 2; }
  }
  if (input.empty() || !(opt.default_density > 0)) { std::fprintf(stderr, "usage: usd-mass-props INPUT [-o OVERRIDE.usda]\n"); return 2; }
  lightusd::Stage stage;
  std::string warn, err;
  if (!lightusd::LoadUSDComposed(input, &stage, &warn, &err)) {
    std::fprintf(stderr, "load failed: %s\n", err.c_str());
    return 1;
  }
  MassPropertiesResult result;
  if (!ComputeMassProperties(stage, opt, &result, &err)) {
    std::fprintf(stderr, "failed: %s\n", err.c_str());
    return 1;
  }
  for (const std::string& w : result.warnings) std::fprintf(stderr, "warning: %s\n", w.c_str());
  if (!output.empty()) {
    std::ofstream f(output, std::ios::binary);
    f << MassPropertiesToUsda(result);
  }
  if (json) {
    std::printf("{\"bodies\":[");
    for (size_t i = 0; i < result.bodies.size(); ++i) {
      const BodyMassProperties& b = result.bodies[i];
      std::printf("%s{\"path\":\"%s\",\"name\":\"%s\",\"mass\":%.9g,\"volume\":%.9g,\"shapes\":%zu,"
                  "\"com\":[%.9g,%.9g,%.9g],\"diag\":[%.9g,%.9g,%.9g],\"axes\":[%.9g,%.9g,%.9g,%.9g],"
                  "\"approximate\":%s,\"write\":{\"mass\":%s,\"com\":%s,\"inertia\":%s}}",
                  i ? "," : "", Esc(b.path).c_str(), Esc(b.name).c_str(), b.mass, b.volume, b.shapes, b.com[0], b.com[1],
                  b.com[2], b.diagonal_inertia[0], b.diagonal_inertia[1], b.diagonal_inertia[2], b.principal_axes[0],
                  b.principal_axes[1], b.principal_axes[2], b.principal_axes[3], b.approximate ? "true" : "false", b.write_mass ? "true" : "false",
                  b.write_com ? "true" : "false", b.write_inertia ? "true" : "false");
    }
    std::puts("]}");
  } else {
    size_t masses = 0, inertias = 0;
    for (const BodyMassProperties& b : result.bodies) masses += b.write_mass, inertias += b.write_inertia;
    std::printf("%zu bodies computed (%zu masses, %zu inertias)%s%s\n", result.bodies.size(), masses, inertias,
                output.empty() ? "" : " -> ", output.c_str());
  }
  return 0;
}
