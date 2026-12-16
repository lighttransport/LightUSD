// SPDX-License-Identifier: Apache-2.0
// usd-randomize: seeded domain randomization of physics parameters as override sublayers
// (see src/tydra/domain-randomize.hh).
//
//   usd-randomize INPUT.usd[a|c|z] -o PREFIX [--seed N] [--count N] [--mass LO:HI] [--friction LO:HI]
//                 [--restitution LO:HI] [--damping LO:HI] [--stiffness LO:HI] [--force LO:HI] [--gravity LO:HI] [--light LO:HI] [--color LO:HI] [--log]
//                 [--texture FILE]...
//
// Writes PREFIX_0000.usda ... one override layer per sample, and PREFIX.csv (one row per sample, one column per
// randomized scalar; the first three header rows are prim path, attribute and base value).
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

#include "load-usd.hh"
#include "stage/stage.hh"
#include "tydra/domain-randomize.hh"

namespace {
bool ParseRange(const std::string& s, lightusd::tydra::RandomizeRange* r) {
  const size_t c = s.find(':');
  if (c == std::string::npos) return false;
  r->enabled = true;
  r->lo = std::strtod(s.substr(0, c).c_str(), nullptr);
  r->hi = std::strtod(s.substr(c + 1).c_str(), nullptr);
  return true;
}
std::string Csv(const std::string& s) {
  if (s.find_first_of(",\"\n") == std::string::npos) return s;
  std::string o = "\"";
  for (char c : s) o += c == '"' ? std::string("\"\"") : std::string(1, c);
  return o + "\"";
}
}  // namespace

int main(int argc, char** argv) {
  using namespace lightusd::tydra;
  std::string input, prefix;
  RandomizeSpec spec;
  bool log = false;
  const char* usage =
      "usage: usd-randomize INPUT -o PREFIX [--seed N] [--count N] [--mass LO:HI] [--friction LO:HI] [--restitution LO:HI]\n"
      "                     [--damping LO:HI] [--stiffness LO:HI] [--force LO:HI] [--gravity LO:HI] [--light LO:HI] [--color LO:HI] [--log]\n"
      "                     [--texture FILE]... (each sample picks one for every base-color texture)";
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "-h" || a == "--help") { std::puts(usage); return 0; }
    if (a == "--log") { log = true; continue; }
    if (!a.empty() && a[0] != '-' && input.empty()) { input = a; continue; }
    if (i + 1 >= argc) { std::fprintf(stderr, "%s needs a value\n%s\n", a.c_str(), usage); return 2; }
    const std::string v = argv[++i];
    RandomizeRange* r = nullptr;
    if (a == "-o" || a == "--output") prefix = v;
    else if (a == "--seed") spec.seed = std::strtoull(v.c_str(), nullptr, 10);
    else if (a == "--count") spec.count = static_cast<size_t>(std::strtoull(v.c_str(), nullptr, 10));
    else if (a == "--mass") r = &spec.mass;
    else if (a == "--friction") r = &spec.friction;
    else if (a == "--restitution") r = &spec.restitution;
    else if (a == "--damping") r = &spec.damping;
    else if (a == "--stiffness") r = &spec.stiffness;
    else if (a == "--force") r = &spec.force;
    else if (a == "--gravity") r = &spec.gravity;
    else if (a == "--light") r = &spec.light;
    else if (a == "--color") r = &spec.color;
    else if (a == "--texture") spec.textures.push_back(v);
    else { std::fprintf(stderr, "unknown argument %s\n%s\n", a.c_str(), usage); return 2; }
    if (r && !ParseRange(v, r)) { std::fprintf(stderr, "%s expects LO:HI\n", a.c_str()); return 2; }
  }
  if (input.empty() || prefix.empty()) { std::fprintf(stderr, "%s\n", usage); return 2; }
  for (RandomizeRange* r : {&spec.mass, &spec.friction, &spec.restitution, &spec.damping, &spec.stiffness, &spec.force, &spec.gravity, &spec.light, &spec.color})
    r->log_uniform = log;
  if (!spec.textures.empty()) {
    // The layers hold the paths, so write them relative to the directory the layers go to.
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path out_dir = fs::absolute(prefix, ec).parent_path();
    for (std::string& t : spec.textures) {
      if (!fs::is_regular_file(t, ec)) { std::fprintf(stderr, "texture not found: %s\n", t.c_str()); return 2; }
      const fs::path rel = fs::relative(fs::absolute(t, ec), out_dir, ec);
      t = rel.empty() ? fs::absolute(t, ec).generic_string() : rel.generic_string();
      if (t.compare(0, 1, ".") != 0 && !fs::path(t).is_absolute()) t = "./" + t;
    }
  }
  lightusd::Stage stage;
  std::string warn, err;
  if (!lightusd::LoadUSDComposed(input, &stage, &warn, &err)) { std::fprintf(stderr, "load failed: %s\n", err.c_str()); return 1; }
  RandomizeResult res;
  if (!RandomizePhysics(stage, spec, &res, &err)) { std::fprintf(stderr, "failed: %s\n", err.c_str()); return 2; }
  for (const std::string& w : res.warnings) std::fprintf(stderr, "warning: %s\n", w.c_str());
  for (size_t i = 0; i < res.layers.size(); ++i) {
    char name[32];
    std::snprintf(name, sizeof name, "_%04zu.usda", i);
    std::ofstream(prefix + name, std::ios::binary) << res.layers[i];
  }
  std::ofstream csv(prefix + ".csv", std::ios::binary);
  auto row = [&](const char* label, auto&& cell) {
    csv << label;
    for (size_t c = 0; c < res.parameters.size(); ++c) csv << "," << cell(c);
    csv << "\n";
  };
  row("path", [&](size_t c) { return Csv(res.parameters[c].path); });
  row("attribute", [&](size_t c) { return Csv(res.parameters[c].attribute); });
  row("base", [&](size_t c) { char b[40]; std::snprintf(b, sizeof b, "%.9g", res.parameters[c].base); return std::string(b); });
  for (size_t s = 0; s < res.values.size(); ++s) {
    csv << s;
    for (double v : res.values[s]) { char b[40]; std::snprintf(b, sizeof b, "%.9g", v); csv << "," << b; }
    csv << "\n";
  }
  std::printf("%zu samples x %zu parameters -> %s_NNNN.usda, %s.csv\n", res.layers.size(), res.parameters.size(), prefix.c_str(), prefix.c_str());
  return 0;
}
