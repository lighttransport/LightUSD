// SPDX-License-Identifier: Apache-2.0
// SimReady physics corpus check (read-only, memory only: nothing is written).
//
// Loads SimReady assets through the C API, runs lightusd_stage_query_physics
// and cross-checks the snapshot against an independent text scan of the same
// content:
//   * applied-API counts per schema name (Physics/Physx/Mjc/Newton*),
//   * authored attribute / relationship counts per physics-namespace property
//     (the same namespaces QueryPhysics retains: physics:, physx*, mjc:,
//     newton:, state:, urdf:, drive/limit:*:physics:*, ...),
//   * authored relationship targets (single-line lists, order kept) per rel name,
//   * authored values of every single-line property, compared by type-agnostic
//     token (number / quoted string) multiset per property name.
// Mismatches mean a dropped, duplicated or mangled property.
//
// Passes (all in memory):
//   payload  <scene>/simready_usd/payloads/Physics/physics.usda  (text file)
//   runnable <scene>/simready_usd/runnables/physics/*.usda       (override layers)
//   composed <scene>/simready_usd/sm_<scene>_01.usd[a] under each PhysX /
//            MuJoCo / Newton variant selection (variant overrides at load);
//            the text baseline is the flattened stage exported to a string.
//
// Usage: test_simready_physics [ASSETS_DIR] [--verbose] [--no-variants]
// ASSETS_DIR defaults to $SIMREADY_ASSETS_DIR. Missing dir => SKIP (exit 0).
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <istream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "c-api/lightusd-physics-c.h"
#include "simple-regex.hh"

namespace fs = std::filesystem;
using lightusd::RegexMatch;
using lightusd::RegexResult;
using lightusd::SimpleRegex;

namespace {

std::string Str(lightusd_sv s) { return std::string(s.data ? s.data : "", s.len); }

bool Starts(const std::string& s, const char* p) { return s.rfind(p, 0) == 0; }

// Mirrors the namespace rules of QueryPhysics (src/schema/physics-query.cc).
bool IsPhysicsName(const std::string& n) {
  for (const char* p : {"physics:", "mjc:", "newton:", "physx", "state:", "urdf:"})
    if (Starts(n, p)) return true;
  if ((Starts(n, "drive:") || Starts(n, "limit:")) && n.find(":physics:") != std::string::npos) return true;
  if (Starts(n, "collection:colliders:")) return true;
  if (Starts(n, "material:binding:") && n.find(":physics") != std::string::npos) return true;
  return false;
}
bool IsPhysicsApi(const std::string& n) {
  return Starts(n, "Physics") || Starts(n, "Physx") || Starts(n, "Mjc") || Starts(n, "Newton");
}

// ---- value tokens ---------------------------------------------------------
struct Tok {
  bool num = false;
  double n = 0;
  std::string s;
};
using Toks = std::vector<Tok>;

Toks Tokenize(const std::string& text) {
  Toks out;
  size_t i = 0;
  while (i < text.size()) {
    char c = text[i];
    if (c == '"') {
      size_t j = i + 1;
      std::string v;
      while (j < text.size() && text[j] != '"') {
        if (text[j] == '\\' && j + 1 < text.size()) ++j;
        v += text[j++];
      }
      out.push_back({false, 0, v});
      i = j + 1;
      continue;
    }
    if (c == '@' || c == '<') {  // asset path / prim path: keep as string
      char close = c == '@' ? '@' : '>';
      size_t j = text.find(close, i + 1);
      if (j == std::string::npos) j = text.size();
      out.push_back({false, 0, text.substr(i + 1, j - i - 1)});
      i = j + 1;
      continue;
    }
    if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
      size_t j = i;
      while (j < text.size() && (std::isalnum(static_cast<unsigned char>(text[j])) || text[j] == '_' || text[j] == ':')) ++j;
      std::string w = text.substr(i, j - i);
      if (w == "true") out.push_back({true, 1, ""});
      else if (w == "false") out.push_back({true, 0, ""});
      else if (w == "inf" || w == "nan") {
        out.push_back({true, w == "inf" ? INFINITY : NAN, ""});
      } else if (w == "None") out.push_back({false, 0, "None"});
      i = j;
      continue;
    }
    if (c == '-' || c == '+' || c == '.' || std::isdigit(static_cast<unsigned char>(c))) {
      const char* start = text.c_str() + i;
      char* end = nullptr;
      double v = std::strtod(start, &end);  // handles -inf / nan too
      if (end != start) {
        out.push_back({true, v, ""});
        i += static_cast<size_t>(end - start);
        continue;
      }
    }
    ++i;
  }
  return out;
}

bool SameNum(double a, double b) {
  if (std::isnan(a) || std::isnan(b)) return std::isnan(a) && std::isnan(b);
  if (std::isinf(a) || std::isinf(b)) return a == b;
  // Relative only: values like 0 vs 1.7e-6 are genuinely different. Text may carry more
  // digits than the float snapshot (<= ~6e-8 relative), so 1e-6 is a safe bound.
  return std::fabs(a - b) <= 1e-6 * std::max(std::fabs(a), std::fabs(b));
}
bool SameToks(const Toks& a, const Toks& b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (a[i].num != b[i].num) return false;
    if (a[i].num ? !SameNum(a[i].n, b[i].n) : a[i].s != b[i].s) return false;
  }
  return true;
}
bool TokLess(const Toks& a, const Toks& b) {
  for (size_t i = 0; i < a.size() && i < b.size(); ++i) {
    const Tok &x = a[i], &y = b[i];
    if (x.num != y.num) return x.num;  // numbers before strings
    if (x.num) {
      bool xn = std::isnan(x.n), yn = std::isnan(y.n);
      if (xn != yn) return yn;  // NaN last
      if (!xn && x.n != y.n) return x.n < y.n;
    } else if (x.s != y.s) {
      return x.s < y.s;
    }
  }
  return a.size() < b.size();
}

struct Counts {
  std::map<std::string, size_t> apis;   // schema name -> prim count
  std::map<std::string, size_t> attrs;  // attr name -> prim count
  std::map<std::string, size_t> rels;   // rel name -> prim count
  std::map<std::string, std::vector<Toks>> values;  // attr name -> authored values
  std::map<std::string, std::vector<Toks>> targets;  // rel name -> authored target lists (in order)
  std::set<std::string> target_unsafe;  // rels with a form the text scan cannot read (multi-line, edits)
  std::set<std::string> value_unsafe;   // names whose text form is not comparable
};

bool Balanced(const std::string& s) {
  int b = 0, p = 0;
  bool q = false;
  for (char c : s) {
    if (c == '"') q = !q;
    if (q) continue;
    b += (c == '[') - (c == ']');
    p += (c == '(') - (c == ')');
  }
  return !q && b == 0 && p == 0;
}

// ---- independent text baseline ------------------------------------------
Counts ScanStream(std::istream& in) {
  Counts c;
  std::string line;
  // Bounded Pike-VM regexes (src/simple-regex.hh): linear time, no recursion, so
  // huge flattened array lines are safe; over-long input is simply not matched.
  static const SimpleRegex prim_re(R"(^\s*(?:def|over|class)\b)");
  static const SimpleRegex api_re(R"re(apiSchemas\s*=\s*\[([^\]]*)\])re");
  static const SimpleRegex name_re(R"re("([A-Za-z0-9_:]+)")re");
  // [qualifiers...] type name[.suffix]   (the `= value` tail is split off by hand)
  static const SimpleRegex head_re(
      R"re(^\s*(?:(?:prepend|append|delete|add)\s+)?(?:(?:uniform|custom)\s+)*([A-Za-z0-9_]+(?:\[\])?)\s+([A-Za-z_][A-Za-z0-9_:]*?)(\.[A-Za-z]+)?\s*$)re");
  std::set<std::pair<size_t, std::string>> seen_attr, seen_rel;
  size_t prim = 0;
  while (std::getline(in, line)) {
    RegexMatch m;
    if (prim_re.Search(line) == RegexResult::kMatch) ++prim;
    if (line.find("apiSchemas") != std::string::npos && api_re.Search(line, &m) == RegexResult::kMatch) {
      const std::string list = m.str(1);
      RegexMatch n;
      for (size_t at = 0; name_re.Search(list, &n, at) == RegexResult::kMatch; at = n.end(0)) {
        std::string api = n.str(1);
        if (IsPhysicsApi(api)) c.apis[api]++;
      }
    }
    size_t eq = line.find('=');
    std::string head = eq == std::string::npos ? line : line.substr(0, eq);
    if (head.size() > 256 || head.find_first_not_of(" \t") == std::string::npos) continue;
    if (head_re.Search(head, &m) != RegexResult::kMatch) continue;
    std::string type = m.str(1), name = m.str(2), suffix = m.str(3);
    if (!IsPhysicsName(name)) continue;
    if (!suffix.empty()) {  // .timeSamples / .connect / .default: not a plain value
      c.value_unsafe.insert(name);
      continue;
    }
    if (type == "rel") {
      if (seen_rel.insert({prim, name}).second) {
        c.rels[name]++;
        if (eq == std::string::npos) continue;  // declaration without targets
        const std::string rhs = line.substr(eq + 1);
        // Single-line target lists only: a list continued on following lines is unreadable here.
        if (!Balanced(rhs)) c.target_unsafe.insert(name);
        else c.targets[name].push_back(Tokenize(rhs));
      }
    } else if (seen_attr.insert({prim, name}).second) {
      c.attrs[name]++;
      if (eq == std::string::npos) continue;  // declaration without a value
      std::string rhs = line.substr(eq + 1);
      if (!Balanced(rhs) || (!rhs.empty() && rhs.back() == '(')) c.value_unsafe.insert(name);
      else c.values[name].push_back(Tokenize(rhs));
    }
  }
  return c;
}

Counts ScanText(const std::string& path) {
  std::ifstream in(path);
  return ScanStream(in);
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
      std::string name = Str(p.name);
      if (IsPhysicsName(name)) {
        s.counts.attrs[name]++;
        lightusd_string* usda = nullptr;
        if (!p.blocked && v && lightusd_value_to_usda(v, &usda) == LIGHTUSD_OK && usda) {
          s.counts.values[name].push_back(Tokenize(Str(lightusd_string_view(usda))));
          lightusd_string_destroy(usda);
        } else if (!p.blocked) {
          s.errors.push_back(Str(info.prim_path) + ": " + name + " value not formattable");
        }
      }
      if (v) lightusd_value_destroy(v);
    }
    for (size_t i = 0; i < info.relationship_count; ++i) {
      lightusd_sv name{};
      lightusd_strlist* t = nullptr;
      if (lightusd_physics_snapshot_relationship(snap, r, i, &name, &t) == LIGHTUSD_OK) {
        if (IsPhysicsName(Str(name))) {
          s.counts.rels[Str(name)]++;
          Toks list;
          for (size_t k = 0; k < lightusd_strlist_size(t); ++k) list.push_back({false, 0, Str(lightusd_strlist_get(t, k))});
          s.counts.targets[Str(name)].push_back(std::move(list));
        }
        lightusd_strlist_destroy(t);
      }
    }
  }
  return s;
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

size_t g_target_lists_compared = 0, g_target_lists_skipped = 0;  // coverage of the target check

std::vector<std::string> Compare(const Counts& text, const Counts& snap) {
  std::vector<std::string> d;
  DiffMap("api", text.apis, snap.apis, d);
  DiffMap("attr", text.attrs, snap.attrs, d);
  DiffMap("rel", text.rels, snap.rels, d);
  for (const auto& kv : text.values) {
    const std::string& k = kv.first;
    if (text.value_unsafe.count(k)) continue;
    auto it = snap.values.find(k);
    static const std::vector<Toks> none;
    const auto& a = kv.second;
    const auto& b = it == snap.values.end() ? none : it->second;
    if (a.size() != b.size()) continue;  // already reported as an attr count diff
    // Order-independent multiset match: sort both sides by value, then compare pairwise.
    // (Rounding text to float is monotonic, so equal multisets sort into the same order;
    // a greedy tolerance match would instead chain-mismatch values that sit closer
    // together than the tolerance.)
    std::vector<Toks> sa = a, sb = b;
    std::sort(sa.begin(), sa.end(), TokLess);
    std::sort(sb.begin(), sb.end(), TokLess);
    size_t bad = 0;
    for (size_t i = 0; i < sa.size(); ++i) bad += !SameToks(sa[i], sb[i]);
    if (bad) d.push_back("values " + k + ": " + std::to_string(bad) + "/" + std::to_string(a.size()) + " differ");
  }
  // Relationship targets: every authored target list must reach the snapshot, in order.
  // Rels authored with no targets (`rel x` declarations, `= None`) have an empty list on both sides.
  for (const auto& kv : text.targets) {
    const std::string& k = kv.first;
    if (text.target_unsafe.count(k) || text.value_unsafe.count(k)) {
      g_target_lists_skipped += kv.second.size();
      continue;
    }
    auto it = snap.targets.find(k);
    static const std::vector<Toks> none;
    std::vector<Toks> sa = kv.second, sb = it == snap.targets.end() ? none : it->second;
    if (sa.size() != sb.size()) continue;  // already reported as a rel count diff
    std::sort(sa.begin(), sa.end(), TokLess);
    std::sort(sb.begin(), sb.end(), TokLess);
    size_t bad = 0;
    g_target_lists_compared += sa.size();
    for (size_t i = 0; i < sa.size(); ++i) bad += !SameToks(sa[i], sb[i]);
    if (bad) d.push_back("targets " + k + ": " + std::to_string(bad) + "/" + std::to_string(sa.size()) + " differ");
  }
  return d;
}

struct Result {
  std::vector<std::string> problems;
  SnapInfo snap;
};

void Verify(const Counts& text, Result& r) {
  for (auto& d : Compare(text, r.snap.counts)) r.problems.push_back(d);
  if (text.apis.count("PhysicsRigidBodyAPI") && r.snap.rigid == 0)
    r.problems.push_back("RigidBodyAPI present but no rigid-body records");
  if ((text.apis.count("PhysicsCollisionAPI") || text.apis.count("PhysicsMeshCollisionAPI")) && r.snap.collider == 0)
    r.problems.push_back("collision API present but no collider records");
}

Result Query(lightusd_stage* stage) {
  Result r;
  lightusd_physics_snapshot* snapshot = nullptr;
  if (lightusd_stage_query_physics(stage, nullptr, &snapshot) != LIGHTUSD_OK) {
    r.problems.push_back(std::string("query failed: ") + lightusd_last_error());
    return r;
  }
  r.snap = ScanSnapshot(snapshot);
  r.problems = r.snap.errors;
  lightusd_physics_snapshot_destroy(snapshot);
  return r;
}

// File pass: load a layer file, compare against its own text.
Result CheckFile(const std::string& f) {
  Result r;
  lightusd_stage* stage = nullptr;
  if (lightusd_stage_load(f.c_str(), nullptr, &stage) != LIGHTUSD_OK) {
    r.problems.push_back(std::string("load failed: ") + lightusd_last_error());
    return r;
  }
  r = Query(stage);
  if (r.problems.empty() || r.snap.records) Verify(ScanText(f), r);
  lightusd_stage_destroy(stage);
  return r;
}

// Composed pass: load the root with variant overrides, flatten + export USDA to
// a string (baseline), query the composed stage.
Result CheckComposed(const std::string& f, const char* physx, const char* mujoco, const char* newton) {
  Result r;
  lightusd_load_options opts;
  lightusd_load_options_init(&opts);
  const char* sets[] = {"PhysX", "MuJoCo", "Newton"};
  const char* names[] = {physx, mujoco, newton};
  opts.variant_sets = sets;
  opts.variant_names = names;
  opts.variant_override_count = 3;
  lightusd_stage* stage = nullptr;
  lightusd_stage* flat = nullptr;
  lightusd_string* usda = nullptr;
  if (lightusd_stage_load(f.c_str(), &opts, &stage) != LIGHTUSD_OK) {
    r.problems.push_back(std::string("load failed: ") + lightusd_last_error());
    return r;
  }
  if (lightusd_stage_flatten(stage, &flat) != LIGHTUSD_OK || lightusd_stage_export_usda(flat, &usda) != LIGHTUSD_OK) {
    r.problems.push_back(std::string("flatten/export failed: ") + lightusd_last_error());
  } else {
    r = Query(stage);
    std::istringstream in(Str(lightusd_string_view(usda)));
    Verify(ScanStream(in), r);
  }
  if (usda) lightusd_string_destroy(usda);
  if (flat) lightusd_stage_destroy(flat);
  lightusd_stage_destroy(stage);
  return r;
}

}  // namespace

int main(int argc, char** argv) {
  std::string assets;
  bool verbose = false, variants = true;
  for (int i = 1; i < argc; ++i) {
    if (!std::strcmp(argv[i], "--verbose")) verbose = true;
    else if (!std::strcmp(argv[i], "--no-variants")) variants = false;
    else if (!std::strcmp(argv[i], "--lusdcat") && i + 1 < argc) ++i;  // accepted, unused
    else assets = argv[i];
  }
  if (assets.empty() && std::getenv("SIMREADY_ASSETS_DIR")) assets = std::getenv("SIMREADY_ASSETS_DIR");
  std::error_code ec;
  if (assets.empty() || !fs::is_directory(assets, ec)) {
    std::puts("SKIPPED: simready assets dir not set/found (arg or SIMREADY_ASSETS_DIR)");
    return 0;
  }

  std::vector<std::string> payloads, runnables, roots;
  for (auto& scene : fs::directory_iterator(assets, ec)) {
    fs::path d = scene.path() / "simready_usd";
    fs::path p = d / "payloads" / "Physics" / "physics.usda";
    if (fs::is_regular_file(p, ec)) payloads.push_back(p.string());
    for (const char* sim : {"physx", "mujoco", "newton"}) {
      fs::path rp = d / "runnables" / "physics" / (std::string(sim) + ".usda");
      if (fs::is_regular_file(rp, ec)) runnables.push_back(rp.string());
    }
    for (const char* ext : {".usda", ".usd"}) {
      fs::path r = d / ("sm_" + scene.path().filename().string() + "_01" + ext);
      if (fs::is_regular_file(r, ec)) { roots.push_back(r.string()); break; }
    }
  }
  for (auto* v : {&payloads, &runnables, &roots}) std::sort(v->begin(), v->end());
  if (payloads.empty() && roots.empty()) { std::puts("SKIPPED: no simready files found"); return 0; }

  size_t pass = 0, fail = 0;
  std::map<std::string, size_t> total_api, total_attr, total_rel;
  std::puts("kind\tstatus\trecords\trigid\tcollider\tjoint\tmaterial\tscene\tfile\tdetail");
  auto report = [&](const std::string& kind, const std::string& f, const Result& r) {
    bool ok = r.problems.empty();
    (ok ? pass : fail)++;
    for (auto& kv : r.snap.counts.apis) total_api[kind + " " + kv.first] += kv.second;
    for (auto& kv : r.snap.counts.attrs) total_attr[kind + " " + kv.first] += kv.second;
    for (auto& kv : r.snap.counts.rels) total_rel[kind + " " + kv.first] += kv.second;
    if (ok && !verbose) return;
    std::string detail;
    for (size_t i = 0; i < r.problems.size() && i < 6; ++i) detail += (i ? "; " : "") + r.problems[i];
    if (r.problems.size() > 6) detail += "; +" + std::to_string(r.problems.size() - 6) + " more";
    std::printf("%s\t%s\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%s\t%s\n", kind.c_str(), ok ? "PASS" : "FAIL",
                r.snap.records, r.snap.rigid, r.snap.collider, r.snap.joint, r.snap.material,
                r.snap.scene, f.c_str(), detail.c_str());
    std::fflush(stdout);
  };
  for (const auto& f : payloads) report("payload", f, CheckFile(f));
  for (const auto& f : runnables) report("runnable", f, CheckFile(f));
  struct Sel { const char* label; const char *physx, *mujoco, *newton; };
  const Sel sels[] = {{"composed-physx", "Enabled", "Disabled", "Disabled"},
                      {"composed-mujoco", "Disabled", "Enabled", "Disabled"},
                      {"composed-newton", "Disabled", "Disabled", "Enabled"}};
  for (const auto& f : roots)
    for (size_t i = 0; i < (variants ? 3u : 1u); ++i)
      report(sels[i].label, f, CheckComposed(f, sels[i].physx, sels[i].mujoco, sels[i].newton));

  std::printf("# payloads=%zu runnables=%zu roots=%zu pass=%zu fail=%zu\n", payloads.size(),
              runnables.size(), roots.size(), pass, fail);
  for (auto& kv : total_api) std::printf("# api %s %zu\n", kv.first.c_str(), kv.second);
  for (auto& kv : total_attr) std::printf("# attr %s %zu\n", kv.first.c_str(), kv.second);
  for (auto& kv : total_rel) std::printf("# rel %s %zu\n", kv.first.c_str(), kv.second);
  std::printf("# rel target lists compared %zu, skipped (multi-line) %zu\n", g_target_lists_compared,
              g_target_lists_skipped);
  return fail ? 1 : 0;
}
