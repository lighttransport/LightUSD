// SPDX-License-Identifier: Apache-2.0
// SimReady physics corpus check (read-only, memory only: nothing is written).
//
// For every <scene>/simready_usd/payloads/Physics/physics.usda under the
// assets dir, load the layer through the C API, run lightusd_stage_query_physics
// and cross-check the snapshot against an independent text scan of the same
// file:
//   * applied-API counts (Physics*API / Physx*API) per schema name,
//   * authored attribute / relationship counts per property name for the
//     physics: / physx*: namespaces,
//   * multiset of authored scalar `float` values per property name.
// Mismatches mean a dropped, duplicated or mangled property.
//
// Usage: test_simready_physics [ASSETS_DIR] [--verbose]
// ASSETS_DIR defaults to $SIMREADY_ASSETS_DIR. Missing dir => SKIP (exit 0).
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <istream>
#include <sstream>
#include <string>
#include <vector>

#include "c-api/lightusd-physics-c.h"

namespace fs = std::filesystem;

namespace {

std::string Str(lightusd_sv s) { return std::string(s.data ? s.data : "", s.len); }

bool IsPhysicsNs(const std::string& n) {
  return n.rfind("physics:", 0) == 0 || n.rfind("physx", 0) == 0;
}
bool IsPhysicsApi(const std::string& n) {
  return n.rfind("Physics", 0) == 0 || n.rfind("Physx", 0) == 0;
}

struct Counts {
  std::map<std::string, size_t> apis;   // schema name -> prim count
  std::map<std::string, size_t> attrs;  // attr name -> prim count
  std::map<std::string, size_t> rels;   // rel name -> prim count
  std::map<std::string, std::vector<float>> floats;  // name -> values
};

void Sort(Counts& c) {
  for (auto& kv : c.floats) std::sort(kv.second.begin(), kv.second.end());
}

// ---- independent text baseline ------------------------------------------
Counts ScanStream(std::istream& in) {
  Counts c;
  std::string line;
  static const std::regex prim_re(R"(^\s*(def|over|class)\b)");
  static const std::regex api_re(R"re(apiSchemas\s*=\s*\[([^\]]*)\])re");
  static const std::regex name_re(R"re("([A-Za-z0-9_:]+)")re");
  // [qualifiers...] type name[.suffix] [= value]
  static const std::regex prop_re(
      R"re(^\s*(?:(?:prepend|append|delete|add)\s+)?(?:(?:uniform|custom)\s+)*([A-Za-z0-9_]+(?:\[\])?)\s+((?:physics|physx[A-Za-z]*):[A-Za-z0-9_:]+?)(\.[A-Za-z]+)?\s*(=\s*(.*))?$)re");
  std::set<std::pair<size_t, std::string>> seen_attr, seen_rel;
  size_t prim = 0;
  while (std::getline(in, line)) {
    std::smatch m;
    if (std::regex_search(line, m, prim_re)) ++prim;
    if (std::regex_search(line, m, api_re)) {
      std::string list = m[1];
      for (std::sregex_iterator it(list.begin(), list.end(), name_re), e; it != e; ++it) {
        std::string n = (*it)[1];
        if (IsPhysicsApi(n)) c.apis[n]++;
      }
    }
    if (!std::regex_match(line, m, prop_re)) continue;
    std::string type = m[1], name = m[2], suffix = m[3];
    if (!suffix.empty()) continue;  // .timeSamples / .connect / .default etc.
    if (type == "rel") {
      if (seen_rel.insert({prim, name}).second) c.rels[name]++;
    } else if (seen_attr.insert({prim, name}).second) {
      c.attrs[name]++;
      if (type == "float" && m[5].matched) {
        std::string v = m[5];
        v.erase(0, v.find_first_not_of(" \t"));
        v.erase(v.find_last_not_of(" \t\r") + 1);
        char* end = nullptr;
        float f = std::strtof(v.c_str(), &end);
        if (end != v.c_str() && *end == '\0') c.floats[name].push_back(f);
      }
    }
  }
  Sort(c);
  return c;
}

Counts ScanText(const std::string& path) {
  std::ifstream in(path);
  return ScanStream(in);
}

// Flatten a composed root with `lusdcat -f` (stdout pipe only, no files) and
// scan the flattened text. Returns false when the tool fails.
bool ScanFlattened(const std::string& lusdcat, const std::string& root, Counts* out) {
  std::string cmd = "'" + lusdcat + "' -f '" + root + "' 2>/dev/null";
  FILE* pipe = popen(cmd.c_str(), "r");
  if (!pipe) return false;
  std::string text;
  char buf[65536];
  size_t n;
  while ((n = fread(buf, 1, sizeof buf, pipe)) > 0) text.append(buf, n);
  int rc = pclose(pipe);
  if (rc != 0) return false;
  std::istringstream in(text);
  *out = ScanStream(in);
  return true;
}

// ---- snapshot ------------------------------------------------------------
struct SnapInfo {
  Counts counts;
  size_t records = 0, rigid = 0, collider = 0, joint = 0, material = 0, scene = 0;
  std::vector<std::string> errors;
};

SnapInfo ScanSnapshot(const lightusd_physics_snapshot* snap) {
  SnapInfo s;
  s.records = lightusd_physics_snapshot_size(snap);
  for (size_t r = 0; r < s.records; ++r) {
    lightusd_physics_record_info info{};
    if (lightusd_physics_snapshot_record(snap, r, &info) != LIGHTUSD_OK) {
      s.errors.push_back("record " + std::to_string(r) + " unreadable");
      continue;
    }
    auto has = [&](lightusd_physics_group g) { return (info.groups >> g) & 1u; };
    s.rigid += has(LIGHTUSD_PHYSICS_RIGID_BODIES);
    s.collider += has(LIGHTUSD_PHYSICS_COLLIDERS);
    s.joint += has(LIGHTUSD_PHYSICS_JOINTS);
    s.material += has(LIGHTUSD_PHYSICS_MATERIALS);
    s.scene += has(LIGHTUSD_PHYSICS_SCENES);
    for (size_t i = 0; i < info.schema_count; ++i) {
      lightusd_sv sv{};
      if (lightusd_physics_snapshot_schema(snap, r, i, &sv) == LIGHTUSD_OK) {
        std::string n = Str(sv);
        if (IsPhysicsApi(n)) s.counts.apis[n]++;
      }
    }
    for (size_t i = 0; i < info.property_count; ++i) {
      lightusd_physics_property_info p{};
      lightusd_value* v = nullptr;
      if (lightusd_physics_snapshot_property(snap, r, i, &p, &v) != LIGHTUSD_OK) {
        s.errors.push_back(Str(info.prim_path) + ": property " + std::to_string(i) + " unreadable");
        continue;
      }
      std::string name = Str(p.name), type = Str(p.type_name);
      if (IsPhysicsNs(name)) {
        s.counts.attrs[name]++;
        if (type == "float" && !p.blocked) {
          lightusd_value_view view{};
          if (lightusd_value_get_view(v, &view) == LIGHTUSD_OK &&
              view.type == LIGHTUSD_TYPE_FLOAT && !view.is_array && view.data)
            s.counts.floats[name].push_back(*static_cast<const float*>(view.data));
          else
            s.errors.push_back(Str(info.prim_path) + ": " + name + " float has wrong view type");
        }
      }
      lightusd_value_destroy(v);
    }
    for (size_t i = 0; i < info.relationship_count; ++i) {
      lightusd_sv name{};
      lightusd_strlist* t = nullptr;
      if (lightusd_physics_snapshot_relationship(snap, r, i, &name, &t) == LIGHTUSD_OK) {
        if (IsPhysicsNs(Str(name))) s.counts.rels[Str(name)]++;
        lightusd_strlist_destroy(t);
      }
    }
  }
  Sort(s.counts);
  return s;
}

bool SameFloat(float a, float b) {
  if (std::isinf(a) || std::isinf(b)) return a == b;
  if (std::isnan(a) || std::isnan(b)) return std::isnan(a) && std::isnan(b);
  return std::fabs(a - b) <= 1e-6f * std::max(1.0f, std::fabs(a));
}

void DiffMap(const char* what, const std::map<std::string, size_t>& want,
             const std::map<std::string, size_t>& got, std::vector<std::string>& out) {
  std::set<std::string> keys;
  for (auto& kv : want) keys.insert(kv.first);
  for (auto& kv : got) keys.insert(kv.first);
  for (auto& k : keys) {
    size_t w = want.count(k) ? want.at(k) : 0, g = got.count(k) ? got.at(k) : 0;
    if (w != g) out.push_back(std::string(what) + " " + k + ": text=" + std::to_string(w) + " snapshot=" + std::to_string(g));
  }
}

std::vector<std::string> Compare(const Counts& text, const Counts& snap) {
  std::vector<std::string> d;
  DiffMap("api", text.apis, snap.apis, d);
  DiffMap("attr", text.attrs, snap.attrs, d);
  DiffMap("rel", text.rels, snap.rels, d);
  std::set<std::string> keys;
  for (auto& kv : text.floats) keys.insert(kv.first);
  for (auto& kv : snap.floats) keys.insert(kv.first);
  for (auto& k : keys) {
    static const std::vector<float> none;
    const auto& a = text.floats.count(k) ? text.floats.at(k) : none;
    const auto& b = snap.floats.count(k) ? snap.floats.at(k) : none;
    bool same = a.size() == b.size();
    for (size_t i = 0; same && i < a.size(); ++i) same = SameFloat(a[i], b[i]);
    if (!same) d.push_back("float-values " + k + ": text n=" + std::to_string(a.size()) + " snapshot n=" + std::to_string(b.size()));
  }
  return d;
}

struct Result {
  std::vector<std::string> problems;
  SnapInfo snap;
  Counts snap_counts;
};

// Load `f`, query physics, compare with `text`. `composed` loads a root stage.
Result Check(const std::string& f, const Counts& text) {
  Result r;
  lightusd_stage* stage = nullptr;
  lightusd_physics_snapshot* snapshot = nullptr;
  if (lightusd_stage_load(f.c_str(), nullptr, &stage) != LIGHTUSD_OK) {
    r.problems.push_back(std::string("load failed: ") + lightusd_last_error());
  } else if (lightusd_stage_query_physics(stage, nullptr, &snapshot) != LIGHTUSD_OK) {
    r.problems.push_back(std::string("query failed: ") + lightusd_last_error());
  } else {
    r.snap = ScanSnapshot(snapshot);
    r.problems = r.snap.errors;
    for (auto& d : Compare(text, r.snap.counts)) r.problems.push_back(d);
    if (text.apis.count("PhysicsRigidBodyAPI") && r.snap.rigid == 0)
      r.problems.push_back("RigidBodyAPI present but no rigid-body records");
    if (text.apis.count("PhysicsCollisionAPI") && r.snap.collider == 0)
      r.problems.push_back("CollisionAPI present but no collider records");
    if (text.apis.count("PhysicsMeshCollisionAPI") && r.snap.collider == 0)
      r.problems.push_back("MeshCollisionAPI present but no collider records");
  }
  if (snapshot) lightusd_physics_snapshot_destroy(snapshot);
  if (stage) lightusd_stage_destroy(stage);
  return r;
}

}  // namespace

int main(int argc, char** argv) {
  std::string assets, lusdcat;
  bool verbose = false;
  for (int i = 1; i < argc; ++i) {
    if (!std::strcmp(argv[i], "--verbose")) verbose = true;
    else if (!std::strcmp(argv[i], "--lusdcat") && i + 1 < argc) lusdcat = argv[++i];
    else assets = argv[i];
  }
  if (assets.empty() && std::getenv("SIMREADY_ASSETS_DIR")) assets = std::getenv("SIMREADY_ASSETS_DIR");
  if (lusdcat.empty() && std::getenv("LUSDCAT_PATH")) lusdcat = std::getenv("LUSDCAT_PATH");
  std::error_code ec;
  if (assets.empty() || !fs::is_directory(assets, ec)) {
    std::puts("SKIPPED: simready assets dir not set/found (arg or SIMREADY_ASSETS_DIR)");
    return 0;
  }

  std::vector<std::string> payloads, roots;
  for (auto& scene : fs::directory_iterator(assets, ec)) {
    fs::path d = scene.path() / "simready_usd";
    fs::path p = d / "payloads" / "Physics" / "physics.usda";
    if (fs::is_regular_file(p, ec)) payloads.push_back(p.string());
    for (const char* ext : {".usda", ".usd"}) {
      fs::path r = d / ("sm_" + scene.path().filename().string() + "_01" + ext);
      if (fs::is_regular_file(r, ec)) { roots.push_back(r.string()); break; }
    }
  }
  std::sort(payloads.begin(), payloads.end());
  std::sort(roots.begin(), roots.end());
  if (payloads.empty() && roots.empty()) { std::puts("SKIPPED: no simready files found"); return 0; }

  size_t pass = 0, fail = 0;
  std::map<std::string, size_t> total_api, total_attr, total_rel;
  std::puts("kind\tstatus\trecords\trigid\tcollider\tjoint\tmaterial\tscene\tfile\tdetail");
  auto report = [&](const char* kind, const std::string& f, const Result& r) {
    bool ok = r.problems.empty();
    (ok ? pass : fail)++;
    for (auto& kv : r.snap.counts.apis) total_api[std::string(kind) + " " + kv.first] += kv.second;
    for (auto& kv : r.snap.counts.attrs) total_attr[std::string(kind) + " " + kv.first] += kv.second;
    for (auto& kv : r.snap.counts.rels) total_rel[std::string(kind) + " " + kv.first] += kv.second;
    if (ok && !verbose) return;
    std::string detail;
    for (size_t i = 0; i < r.problems.size() && i < 6; ++i) detail += (i ? "; " : "") + r.problems[i];
    if (r.problems.size() > 6) detail += "; +" + std::to_string(r.problems.size() - 6) + " more";
    std::printf("%s\t%s\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%s\t%s\n", kind, ok ? "PASS" : "FAIL",
                r.snap.records, r.snap.rigid, r.snap.collider, r.snap.joint, r.snap.material,
                r.snap.scene, f.c_str(), detail.c_str());
  };
  for (const auto& f : payloads) report("payload", f, Check(f, ScanText(f)));

  if (lusdcat.empty()) {
    std::puts("# composed roots skipped (no --lusdcat / LUSDCAT_PATH)");
  } else {
    for (const auto& f : roots) {
      Counts text;
      if (!ScanFlattened(lusdcat, f, &text)) {
        Result r;
        r.problems.push_back("lusdcat -f failed");
        report("composed", f, r);
        continue;
      }
      report("composed", f, Check(f, text));
    }
  }
  std::printf("# payloads=%zu roots=%zu pass=%zu fail=%zu\n", payloads.size(), roots.size(), pass, fail);
  for (auto& kv : total_api) std::printf("# api %s %zu\n", kv.first.c_str(), kv.second);
  for (auto& kv : total_attr) std::printf("# attr %s %zu\n", kv.first.c_str(), kv.second);
  for (auto& kv : total_rel) std::printf("# rel %s %zu\n", kv.first.c_str(), kv.second);
  return fail ? 1 : 0;
}
