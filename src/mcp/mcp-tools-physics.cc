// SPDX-License-Identifier: Apache-2.0
// Copyright 2025-Present Light Transport Entertainment, Inc.
//
// Physics tools of the next MCP server: inspect the authored physics of the
// session stage, validate it, convert URDF/MJCF/OBJ robots into the session
// stage, and export the session stage back to MuJoCo MJCF.
//
// The first two use the core physics snapshot and validator only. The
// conversion and export tools need the Tydra importer and exporter and are
// compiled in when LIGHTUSD_MCP_WITH_TYDRA is defined.
#include <algorithm>
#include <cmath>
#include <map>
#include <string>
#include <vector>

#include "c-stage-bridge.hh"
#include "core/native-io.hh"
#include "mcp-tools.hh"
#include "mcp-util.hh"
#include "schema/physics-query.hh"
#include "stage/stage.hh"
#include "types/value.hh"
#include "validation/usd-validation.hh"

#if defined(LIGHTUSD_MCP_WITH_TYDRA)
#include <fstream>

#include "external/filesystem/include/ghc/filesystem.hpp"
#include "tydra/asset-import/import.hh"
#include "tydra/urdf-to-usd.hh"
#include "tydra/usd-to-mjcf.hh"
#include "writer/usdc-writer.hh"
#endif

#if defined(LIGHTUSD_MCP_WITH_TYDRA)
#include "tydra/simready-lint.hh"
#include "tydra/affordance.hh"
#endif

namespace lightusd {
namespace mcp {

namespace {

constexpr size_t kDefaultRecordLimit = 100;
constexpr size_t kMaxRecordLimit = 2000;
constexpr size_t kMaxInlineXmlBytes = 4 * 1024 * 1024;

std::string LastErrorText() {
  const char* e = lightusd_last_error();
  return e ? std::string(e) : std::string("unknown error");
}

bool GetSize(const json& args, const char* key, size_t fallback, size_t max, size_t* out,
             std::string* err) {
  *out = fallback;
  if (!args.contains(key)) return true;
  if (!args[key].is_number_integer() || args[key].get<long long>() < 0) {
    *err = std::string("'") + key + "' must be a non-negative integer";
    return false;
  }
  *out = std::min<size_t>(static_cast<size_t>(args[key].get<long long>()), max);
  return true;
}

// Group index by name ("rigid_bodies" -> 1), or -1.
int GroupIndex(const std::string& name) {
  for (int g = 0; g < static_cast<int>(PhysicsGroup::Count); ++g)
    if (name == PhysicsGroupName(static_cast<PhysicsGroup>(g))) return g;
  return -1;
}

}  // namespace

// physics_inspect: counts per physics group, and the records of the groups asked for.
bool PhysicsInspect(Context& ctx, const json& args, json& result, std::string& err) {
  if (!RequireStage(ctx, &err)) return false;
  size_t limit = 0, max_elements = 0;
  if (!GetSize(args, "limit", kDefaultRecordLimit, kMaxRecordLimit, &limit, &err) ||
      !GetSize(args, "max_elements", 16, 4096, &max_elements, &err)) {
    return false;
  }
  uint64_t mask = 0;
  const bool filtered = args.contains("groups");
  if (filtered) {
    if (!args["groups"].is_array()) {
      err = "'groups' must be an array of group names";
      return false;
    }
    for (const json& g : args["groups"]) {
      const int index = g.is_string() ? GroupIndex(g.get<std::string>()) : -1;
      if (index < 0) {
        err = "Unknown physics group: " + (g.is_string() ? g.get<std::string>() : g.dump());
        return false;
      }
      mask |= uint64_t(1) << index;
    }
  }
  const std::string prefix = args.value("path_prefix", std::string());
  const std::string property_filter = args.value("property_prefix", std::string());
  const bool include_properties = args.value("include_properties", true);

  PhysicsQueryOptions options;
  if (args.contains("time")) {
    if (!args["time"].is_number() || !std::isfinite(args["time"].get<double>())) {
      err = "'time' must be a finite number";
      return false;
    }
    options.time = TimeQuery::Numeric(args["time"].get<double>());
  }
  auto snapshot = QueryPhysics(*NativeStage(ctx.stage), options);
  if (!snapshot) {
    err = "physics query failed: " + snapshot.error();
    return false;
  }

  std::map<std::string, size_t> counts;
  for (const PhysicsRecord& record : snapshot->records)
    for (int g = 0; g < static_cast<int>(PhysicsGroup::Count); ++g)
      if ((record.groups >> g) & 1u) ++counts[PhysicsGroupName(static_cast<PhysicsGroup>(g))];
  json count_json = json::object();
  for (int g = 0; g < static_cast<int>(PhysicsGroup::Count); ++g) {
    const char* name = PhysicsGroupName(static_cast<PhysicsGroup>(g));
    count_json[name] = counts.count(name) ? counts[name] : 0;
  }
  result["counts"] = std::move(count_json);
  result["record_count"] = snapshot->records.size();

  json records = json::array();
  size_t matched = 0;
  for (const PhysicsRecord& record : snapshot->records) {
    if (filtered && !(record.groups & mask)) continue;
    if (!prefix.empty() && record.prim_path.compare(0, prefix.size(), prefix) != 0) continue;
    ++matched;
    if (records.size() >= limit) continue;
    json r;
    r["path"] = record.prim_path;
    r["type"] = record.type_name;
    json groups = json::array();
    for (int g = 0; g < static_cast<int>(PhysicsGroup::Count); ++g)
      if ((record.groups >> g) & 1u) groups.push_back(PhysicsGroupName(static_cast<PhysicsGroup>(g)));
    r["groups"] = std::move(groups);
    if (!record.api_schemas.empty()) r["apis"] = record.api_schemas;
    if (include_properties) {
      json props = json::object();
      for (const PhysicsProperty& p : record.properties) {
        if (!property_filter.empty() && p.name.compare(0, property_filter.size(), property_filter) != 0) continue;
        if (p.blocked) {
          props[p.name] = "blocked";
          continue;
        }
        json v = ValueToJSON(p.value, p.type_name, max_elements);
        props[p.name] = v.contains("value") ? v["value"] : json(nullptr);
      }
      r["properties"] = std::move(props);
      json rels = json::object();
      for (const PhysicsRelationship& rel : record.relationships) rels[rel.name] = rel.targets;
      if (!rels.empty()) r["relationships"] = std::move(rels);
    }
    records.push_back(std::move(r));
  }
  result["matched"] = matched;
  result["returned"] = records.size();
  result["truncated"] = matched > records.size();
  result["records"] = std::move(records);
  return true;
}

// physics_validate: the physics rule group (plus any other requested group) on the session stage, grouped by rule.
bool PhysicsValidate(Context& ctx, const json& args, json& result, std::string& err) {
  json forwarded = args;
  if (!forwarded.contains("groups")) forwarded["groups"] = json::array({"physics"});
  if (!UsdValidate(ctx, forwarded, result, err)) return false;
  size_t limit = 0;
  if (!GetSize(args, "max_issues", 50, 1000, &limit, &err)) return false;
  std::map<std::string, std::pair<std::string, size_t>> by_rule;  // rule -> (severity, count)
  for (const json& issue : result["issues"]) {
    auto& entry = by_rule[issue.value("rule_id", std::string())];
    entry.first = issue.value("severity", std::string());
    ++entry.second;
  }
  json rules = json::array();
  for (const auto& kv : by_rule)
    rules.push_back({{"rule_id", kv.first}, {"severity", kv.second.first}, {"count", kv.second.second}});
  std::sort(rules.begin(), rules.end(), [](const json& a, const json& b) {
    return a["count"].get<size_t>() > b["count"].get<size_t>();
  });
  result["by_rule"] = std::move(rules);
  if (args.value("simready", false)) {
#if defined(LIGHTUSD_MCP_WITH_TYDRA) && !defined(__EMSCRIPTEN__)
    if (args.contains("uri") || args.contains("data")) {
      err = "'simready' lints the session stage; load the file with stage_load first instead of passing uri or data";
      return false;
    }
    if (!RequireStage(ctx, &err)) return false;
    tydra::SimReadyReport lint;
    if (!tydra::LintSimReady(*NativeStage(ctx.stage), {}, &lint, &err)) return false;
    json sim;
    sim["score"] = lint.score;
    sim["errors"] = lint.errors;
    sim["warnings"] = lint.warnings;
    sim["infos"] = lint.infos;
    sim["bodies"] = lint.bodies;
    sim["joints"] = lint.joints;
    sim["colliders"] = lint.colliders;
    sim["articulations"] = lint.articulations;
    // most severe first, then rule order; the same cap as the validation issues
    std::vector<const tydra::SimReadyIssue*> order;
    for (const auto& i : lint.issues) order.push_back(&i);
    std::stable_sort(order.begin(), order.end(), [](const tydra::SimReadyIssue* a, const tydra::SimReadyIssue* b) {
      return static_cast<int>(a->severity) < static_cast<int>(b->severity);
    });
    json issues = json::array();
    for (const tydra::SimReadyIssue* i : order) {
      if (issues.size() >= limit) break;
      issues.push_back({{"rule_id", i->rule},
                        {"severity", tydra::LintSeverityName(i->severity)},
                        {"location", i->path},
                        {"message", i->message}});
    }
    sim["issues"] = std::move(issues);
    sim["issues_truncated"] = lint.issues.size() > limit;
    result["simready"] = std::move(sim);
#else
    err = "'simready' needs a build with the Tydra importer (LIGHTUSD_MCP_WITH_TYDRA)";
    return false;
#endif
  }
  if (args.value("affordances", false)) {
#if defined(LIGHTUSD_MCP_WITH_TYDRA) && !defined(__EMSCRIPTEN__)
    if (args.contains("uri") || args.contains("data")) {
      err = "'affordances' validates the session stage; load the file with stage_load first instead of passing uri or data";
      return false;
    }
    if (!RequireStage(ctx, &err)) return false;
    tydra::AffordanceReport rep;
    if (!tydra::ValidateAffordances(*NativeStage(ctx.stage), {}, &rep, &err)) return false;
    json aff;
    aff["count"] = rep.affordances.size();
    aff["errors"] = rep.errors;
    aff["warnings"] = rep.warnings;
    json issues = json::array();
    for (const auto& i : rep.issues) {
      if (issues.size() >= limit) break;
      issues.push_back({{"rule_id", i.rule}, {"severity", i.error ? "error" : "warning"}, {"location", i.path}, {"message", i.message}});
    }
    aff["issues"] = std::move(issues);
    aff["issues_truncated"] = rep.issues.size() > limit;
    result["affordances"] = std::move(aff);
#else
    err = "'affordances' needs a build with the Tydra importer (LIGHTUSD_MCP_WITH_TYDRA)";
    return false;
#endif
  }
  if (result["issues"].size() > limit) {
    result["issues_total"] = result["issues"].size();
    result["issues"].erase(result["issues"].begin() + static_cast<std::ptrdiff_t>(limit), result["issues"].end());
    result["issues_truncated"] = true;
  }
  return true;
}

#if defined(LIGHTUSD_MCP_WITH_TYDRA) && !defined(__EMSCRIPTEN__)

namespace {
namespace ia = ::lightusd::tydra::import_asset;
namespace fs = ghc::filesystem;

std::string Join(const std::vector<std::string>& v) {
  std::string s;
  for (const std::string& x : v) s += (s.empty() ? "" : "\n") + x;
  return s;
}
}  // namespace

// robot_convert: URDF / MJCF / OBJ file or inline text -> session stage.
bool RobotConvert(Context& ctx, const json& args, json& result, std::string& err) {
  if (!NativeIOAvailable(&err)) return false;
  const bool has_uri = args.contains("uri") && args["uri"].is_string();
  const bool has_text = args.contains("text") && args["text"].is_string();
  if (has_uri == has_text) {
    err = "Pass exactly one of 'uri' (a .urdf, .xml or .obj file) or 'text' (inline URDF/MJCF/OBJ source)";
    return false;
  }
  ia::Options opts;
  opts.format = args.value("input_format", std::string("auto"));
  if (opts.format != "auto" && opts.format != "urdf" && opts.format != "mjcf" && opts.format != "obj") {
    err = "input_format must be auto, urdf, mjcf or obj";
    return false;
  }
  opts.profile = args.value("profile", std::string("newton"));
  if (opts.profile != "newton" && opts.profile != "openusd" && opts.profile != "legacy") {
    err = "profile must be newton, openusd or legacy";
    return false;
  }
  opts.up_axis = args.value("up_axis", std::string("Z"));
  if (opts.up_axis != "Z" && opts.up_axis != "Y") {
    err = "up_axis must be Z or Y";
    return false;
  }
  if (args.contains("asset_dirs")) {
    if (!args["asset_dirs"].is_array()) {
      err = "'asset_dirs' must be an array of directories";
      return false;
    }
    for (const json& d : args["asset_dirs"])
      if (d.is_string()) opts.asset_dirs.push_back(d.get<std::string>());
  }
  opts.allow_missing = args.value("allow_missing", false);
  opts.typed_meshes = true;
  // Bound the work: a robot description can reference very large meshes.
  opts.max_memory = size_t(2048) * 1024 * 1024;

  ia::Result imported;
  if (has_uri) {
    if (!ia::BuildPayloadFile(args["uri"].get<std::string>(), opts, &imported, &err)) return false;
  } else {
    if (opts.format == "auto") {
      const std::string& t = args["text"].get<std::string>();
      opts.format = t.find("<robot") != std::string::npos ? "urdf" : t.find("<mujoco") != std::string::npos ? "mjcf" : "obj";
    }
    if (!ia::BuildPayload(args["text"].get<std::string>(), args.value("name", std::string("inline")), opts,
                          &imported, &err))
      return false;
  }
  std::map<std::string, ::lightusd::tydra::URDFMeshBuffer> meshes;
  for (auto& entry : imported.meshes) {
    auto& buffer = meshes[entry.first];
    buffer.positions = std::move(entry.second.positions);
    buffer.normals = std::move(entry.second.normals);
    buffer.uvs = std::move(entry.second.uvs);
    buffer.indices = std::move(entry.second.indices);
  }
  imported.meshes.clear();
  ::lightusd::Stage core_stage;
  std::string warn;
  if (!::lightusd::tydra::ConvertURDFPayloadToUSDStageConsuming(imported.payload, &meshes, &core_stage, &warn,
                                                                &err))
    return false;

  // Hand the converted stage to the session through the C API (a USDC round trip keeps one owner).
  std::vector<uint8_t> crate;
  const auto written = ::lightusd::WriteUSDCToMemory(crate, core_stage);
  if (!written.success) {
    err = "cannot serialize the converted stage: " + written.error;
    return false;
  }
  lightusd_load_options load;
  lightusd_load_options_init(&load);
  load.composed = 1;
  lightusd_stage* stage = nullptr;
  if (lightusd_stage_load_from_memory(crate.data(), crate.size(), &load, &stage) != LIGHTUSD_OK || !stage) {
    err = "cannot load the converted stage: " + LastErrorText();
    return false;
  }
  ctx.stage.reset(stage);

  // `__world*` links and their weld joints are the importer's stand-ins for the static world.
  size_t links = 0, joints = 0, visuals = 0, collisions = 0;
  for (const auto& link : imported.payload["links"]) {
    if (link.value("name", std::string()).compare(0, 7, "__world") == 0) {
      collisions += link["collisions"].size();
      continue;
    }
    ++links;
    visuals += link["visuals"].size();
    collisions += link["collisions"].size();
  }
  for (const auto& joint : imported.payload["joints"])
    if (joint.value("name", std::string()).compare(0, 7, "__world") != 0) ++joints;
  size_t actuators = imported.payload["actuators"].size();
  if (imported.payload.contains("mjcActuators")) actuators += imported.payload["mjcActuators"].size();
  result["success"] = true;
  result["name"] = imported.payload.value("name", std::string("scene"));
  result["input_format"] = imported.payload.value("sourceFormat", opts.format);
  result["profile"] = opts.profile;
  result["links"] = links;
  result["joints"] = joints;
  result["actuators"] = actuators;
  result["visual_meshes"] = visuals;
  result["collision_shapes"] = collisions;
  std::string all_warnings = imported.warnings + warn;
  if (!all_warnings.empty()) {
    if (all_warnings.size() > 8192) all_warnings.resize(8192);
    result["warnings"] = all_warnings;
  }
  result["message"] = "Converted into the session stage; use physics_inspect, physics_validate or stage_export next";
  return true;
}

// physics_export_mjcf: session stage -> MJCF text (and optionally files).
bool PhysicsExportMjcf(Context& ctx, const json& args, json& result, std::string& err) {
  if (!RequireStage(ctx, &err)) return false;
  ::lightusd::tydra::MjcfExportOptions opts;
  opts.model_name = args.value("model_name", std::string("exported"));
  opts.write_meshes = args.value("write_meshes", true);
  opts.mesh_dir = args.value("mesh_dir", std::string("assets"));
  if (opts.mesh_dir.find("..") != std::string::npos || (!opts.mesh_dir.empty() && opts.mesh_dir[0] == '/')) {
    err = "mesh_dir must be a relative directory without '..'";
    return false;
  }
  ::lightusd::tydra::MjcfExportResult exported;
  if (!::lightusd::tydra::ExportMjcf(*NativeStage(ctx.stage), opts, &exported, &err)) return false;

  result["bodies"] = exported.bodies;
  result["joints"] = exported.joints;
  result["geoms"] = exported.geoms;
  result["actuators"] = exported.actuators;
  result["meshes"] = exported.meshes.size();
  if (!exported.warnings.empty()) result["warnings"] = exported.warnings;
  result["xml_bytes"] = exported.xml.size();

  if (args.contains("output_dir")) {
    if (!args["output_dir"].is_string()) {
      err = "'output_dir' must be a string";
      return false;
    }
    if (!NativeIOAvailable(&err)) return false;
    const fs::path dir(args["output_dir"].get<std::string>());
    std::error_code ec;
    fs::create_directories(dir, ec);
    const fs::path xml_path = dir / args.value("file_name", std::string("model.xml"));
    if (xml_path.has_parent_path() && xml_path.parent_path() != dir) {
      err = "file_name must not contain directories";
      return false;
    }
    json files = json::array();
    if (opts.write_meshes && !exported.meshes.empty()) {
      const fs::path mesh_dir = dir / opts.mesh_dir;
      fs::create_directories(mesh_dir, ec);
      for (const auto& m : exported.meshes) {
        std::ofstream f((mesh_dir / m.first).string(), std::ios::binary);
        f << m.second;
        if (!f) {
          err = "cannot write " + (mesh_dir / m.first).string();
          return false;
        }
      }
      files.push_back(mesh_dir.string() + "/*.obj");
    }
    std::ofstream f(xml_path.string(), std::ios::binary);
    f << exported.xml;
    if (!f) {
      err = "cannot write " + xml_path.string();
      return false;
    }
    files.push_back(xml_path.string());
    result["written"] = std::move(files);
  }
  if (exported.xml.size() <= kMaxInlineXmlBytes && args.value("include_xml", true)) {
    result["xml"] = exported.xml;
  } else if (exported.xml.size() > kMaxInlineXmlBytes) {
    result["xml_omitted"] = "larger than 4 MiB; pass output_dir to write it to disk";
  }
  return true;
}

#else  // no importer/exporter in this build

bool RobotConvert(Context&, const json&, json&, std::string& err) {
  err = "robot_convert is not available in this build (needs the Tydra importer and native file I/O)";
  return false;
}

bool PhysicsExportMjcf(Context&, const json&, json&, std::string& err) {
  err = "physics_export_mjcf is not available in this build (needs the Tydra exporter and native file I/O)";
  return false;
}

#endif

}  // namespace mcp
}  // namespace lightusd
