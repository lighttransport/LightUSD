// SPDX-License-Identifier: Apache-2.0
// usd-affordance: list, validate and author affordance annotations (see src/tydra/affordance.hh).
//
//   usd-affordance list STAGE [--json]
//   usd-affordance validate STAGE [--json] [--no-geometry] [--time T]     exit 1 when an error was found
//   usd-affordance add STAGE SPEC.json -o OVERRIDE.usda
//   usd-affordance from-sites STAGE -o OVERRIDE.usda      recover annotations from exported-then-imported MJCF sites
//
// SPEC.json: {"affordances":[{"prim":"/World/mug","name":"handle","type":"grasp","translate":[0,0,0],"rotate":[1,0,0,0],
//             "width":0.03,"quality":0.9,"approachDistance":0.1,"joint":"/World/hinge","label":"mug handle"}]}
// rotate is a quaternion (w, x, y, z).
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>

#include "external/jsonhpp/nlohmann/json.hpp"
#include "load-usd.hh"
#include "stage/stage.hh"
#include "tydra/stage-physics-util.hh"
#include "tydra/affordance.hh"

namespace {
const char* kUsage =
    "usage: usd-affordance list STAGE [--json]\n"
    "       usd-affordance validate STAGE [--json] [--no-geometry] [--time T]\n"
    "       usd-affordance add STAGE SPEC.json -o OVERRIDE.usda\n"
    "       usd-affordance from-sites STAGE -o OVERRIDE.usda";

std::string Esc(const std::string& s) {
  std::string o;
  for (char c : s) o += (c == '"' || c == '\\') ? std::string("\\") + c : std::string(1, c);
  return o;
}

void QuatToRows(double w, double x, double y, double z, double* m) {
  const double n = std::sqrt(w * w + x * x + y * y + z * z);
  if (n > 0) w /= n, x /= n, y /= n, z /= n;
  // row-vector convention: rows are the images of the local axes
  m[0] = 1 - 2 * (y * y + z * z), m[1] = 2 * (x * y + w * z), m[2] = 2 * (x * z - w * y);
  m[4] = 2 * (x * y - w * z), m[5] = 1 - 2 * (x * x + z * z), m[6] = 2 * (y * z + w * x);
  m[8] = 2 * (x * z + w * y), m[9] = 2 * (y * z - w * x), m[10] = 1 - 2 * (x * x + y * y);
}
}  // namespace

int main(int argc, char** argv) {
  using namespace lightusd::tydra;
  if (argc < 3) { std::fprintf(stderr, "%s\n", kUsage); return 2; }
  const std::string mode = argv[1], stage_path = argv[2];
  bool json = false;
  AffordanceOptions opt;
  std::string spec_path, output;
  for (int i = 3; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--json") json = true;
    else if (a == "--no-geometry") opt.geometry = false;
    else if (a == "--time" && i + 1 < argc) opt.time = std::strtod(argv[++i], nullptr);
    else if ((a == "-o" || a == "--output") && i + 1 < argc) output = argv[++i];
    else if (!a.empty() && a[0] != '-' && spec_path.empty() && mode == "add") spec_path = a;
    else { std::fprintf(stderr, "unknown argument %s\n%s\n", a.c_str(), kUsage); return 2; }
  }
  lightusd::Stage stage;
  std::string warn, err;
  if (!lightusd::LoadUSDComposed(stage_path, &stage, &warn, &err)) { std::fprintf(stderr, "load failed: %s\n", err.c_str()); return 1; }

  if (mode == "add") {
    if (spec_path.empty() || output.empty()) { std::fprintf(stderr, "%s\n", kUsage); return 2; }
    std::ifstream f(spec_path, std::ios::binary);
    if (!f) { std::fprintf(stderr, "cannot read %s\n", spec_path.c_str()); return 1; }
    std::vector<Affordance> set;
    try {
      const nlohmann::json j = nlohmann::json::parse(f);
      for (const auto& e : j.at("affordances")) {
        Affordance a;
        a.prim = e.at("prim").get<std::string>();
        a.name = e.at("name").get<std::string>();
        a.type = e.at("type").get<std::string>();
        a.has_pose = true;
        double q[4] = {1, 0, 0, 0}, t[3] = {0, 0, 0};
        if (e.contains("rotate")) for (int k = 0; k < 4; ++k) q[k] = e["rotate"].at(static_cast<size_t>(k)).get<double>();
        if (e.contains("translate")) for (int k = 0; k < 3; ++k) t[k] = e["translate"].at(static_cast<size_t>(k)).get<double>();
        QuatToRows(q[0], q[1], q[2], q[3], a.pose);
        for (int k = 0; k < 3; ++k) a.pose[12 + k] = t[k];
        if (e.contains("width")) a.width = e["width"].get<double>(), a.has_width = true;
        if (e.contains("quality")) a.quality = e["quality"].get<double>();
        if (e.contains("approachDistance")) a.approach_distance = e["approachDistance"].get<double>();
        if (e.contains("joint")) a.joint = e["joint"].get<std::string>();
        if (e.contains("label")) a.label = e["label"].get<std::string>();
        if (!stage.GetPrimAtPath(lightusd::Path(a.prim))) { std::fprintf(stderr, "prim not found: %s\n", a.prim.c_str()); return 1; }
        if (lightusd::tydra::phys::BelowInstance(stage, a.prim)) {
          std::fprintf(stderr, "%s is inside an instance, where an override is ignored\n", a.prim.c_str());
          return 1;
        }
        set.push_back(std::move(a));
      }
    } catch (const std::exception& ex) {
      std::fprintf(stderr, "bad spec: %s\n", ex.what());
      return 1;
    }
    std::ofstream(output, std::ios::binary) << AffordancesToUsda(set);
    std::printf("%zu affordances -> %s\n", set.size(), output.c_str());
    return 0;
  }

  if (mode == "from-sites") {
    if (output.empty()) { std::fprintf(stderr, "%s\n", kUsage); return 2; }
    std::vector<Affordance> set;
    AffordancesFromSites(stage, &set);
    std::ofstream(output, std::ios::binary) << AffordancesToUsda(set);
    std::printf("%zu affordances from sites -> %s\n", set.size(), output.c_str());
    return 0;
  }

  AffordanceReport rep;
  if (mode == "list") ListAffordances(stage, &rep.affordances);
  else if (mode == "validate") { if (!ValidateAffordances(stage, opt, &rep, &err)) { std::fprintf(stderr, "failed: %s\n", err.c_str()); return 1; } }
  else { std::fprintf(stderr, "%s\n", kUsage); return 2; }
  if (json) {
    std::printf("{\"affordances\":[");
    for (size_t i = 0; i < rep.affordances.size(); ++i) {
      const Affordance& a = rep.affordances[i];
      std::printf("%s{\"prim\":\"%s\",\"name\":\"%s\",\"type\":\"%s\",\"width\":%.9g,\"joint\":\"%s\",\"label\":\"%s\"}", i ? "," : "", Esc(a.prim).c_str(),
                  Esc(a.name).c_str(), Esc(a.type).c_str(), a.width, Esc(a.joint).c_str(), Esc(a.label).c_str());
    }
    std::printf("],\"issues\":[");
    for (size_t i = 0; i < rep.issues.size(); ++i)
      std::printf("%s{\"rule\":\"%s\",\"severity\":\"%s\",\"path\":\"%s\",\"message\":\"%s\"}", i ? "," : "", rep.issues[i].rule.c_str(),
                  rep.issues[i].error ? "error" : "warning", Esc(rep.issues[i].path).c_str(), Esc(rep.issues[i].message).c_str());
    std::printf("],\"errors\":%zu,\"warnings\":%zu}\n", rep.errors, rep.warnings);
  } else {
    for (const Affordance& a : rep.affordances)
      std::printf("%s  %s  %s%s%s\n", a.prim.c_str(), a.name.c_str(), a.type.c_str(), a.has_width ? ("  width " + std::to_string(a.width)).c_str() : "",
                  a.joint.empty() ? "" : ("  joint " + a.joint).c_str());
    for (const AffordanceIssue& i : rep.issues) std::printf("%s %s %s: %s\n", i.error ? "error  " : "warning", i.rule.c_str(), i.path.c_str(), i.message.c_str());
    std::printf("%zu affordances, %zu errors, %zu warnings\n", rep.affordances.size(), rep.errors, rep.warnings);
  }
  return rep.errors ? 1 : 0;
}
