// SPDX-License-Identifier: Apache-2.0
//
// MCP tools for simulation data generation on the session stage: domain randomization layers, sensor casts, episode
// layers, convex decomposition and affordance listing. All read the stage and return text / numbers; none writes files
// or modifies the session.
#include "mcp-tools.hh"
#include "mcp-util.hh"

#include <algorithm>
#include <cmath>
#include <map>

#if defined(LIGHTUSD_MCP_WITH_TYDRA) && !defined(__EMSCRIPTEN__)
#include "tydra/affordance.hh"
#include "tydra/collision-decompose.hh"
#include "tydra/domain-randomize.hh"
#include "tydra/episode.hh"
#include "tydra/sensor-cast.hh"
#endif

namespace lightusd {
namespace mcp {

#if defined(LIGHTUSD_MCP_WITH_TYDRA) && !defined(__EMSCRIPTEN__)

namespace {

constexpr size_t kMaxInlineBytes = 4 * 1024 * 1024;
constexpr size_t kMaxSamples = 256;
constexpr size_t kMaxRays = 200000;
constexpr int kMaxImageSide = 512;

bool Number(const json& args, const char* key, double fallback, double* out, std::string* err) {
  *out = fallback;
  if (!args.contains(key)) return true;
  if (!args[key].is_number() || !std::isfinite(args[key].get<double>())) {
    *err = std::string("'") + key + "' must be a finite number";
    return false;
  }
  *out = args[key].get<double>();
  return true;
}

bool Integer(const json& args, const char* key, long long fallback, long long lo, long long hi, long long* out, std::string* err) {
  *out = fallback;
  if (!args.contains(key)) return true;
  if (!args[key].is_number_integer() || args[key].get<long long>() < lo || args[key].get<long long>() > hi) {
    *err = std::string("'") + key + "' must be an integer in [" + std::to_string(lo) + ", " + std::to_string(hi) + "]";
    return false;
  }
  *out = args[key].get<long long>();
  return true;
}

bool StringArg(const json& args, const char* key, std::string* out, std::string* err) {
  if (!args.contains(key) || !args[key].is_string() || args[key].get<std::string>().empty()) {
    *err = std::string("'") + key + "' (string) is required";
    return false;
  }
  *out = args[key].get<std::string>();
  return true;
}

}  // namespace

bool PhysicsRandomize(Context& ctx, const json& args, json& result, std::string& err) {
  if (!RequireStage(ctx, &err)) return false;
  tydra::RandomizeSpec spec;
  long long count = 1, seed = 0;
  if (!Integer(args, "count", 1, 1, static_cast<long long>(kMaxSamples), &count, &err)) return false;
  if (!Integer(args, "seed", 0, 0, (1LL << 53), &seed, &err)) return false;
  spec.count = static_cast<size_t>(count);
  spec.seed = static_cast<uint64_t>(seed);
  if (args.contains("textures")) {
    const json& list = args["textures"];
    if (!list.is_array() || list.size() > 1024) { err = "'textures' must be an array of at most 1024 asset paths"; return false; }
    for (const json& t : list) {
      if (!t.is_string()) { err = "'textures' must contain strings"; return false; }
      spec.textures.push_back(t.get<std::string>());
    }
  }
  const bool has_ranges = args.contains("ranges") && args["ranges"].is_object() && !args["ranges"].empty();
  if ((args.contains("ranges") && !args["ranges"].is_object()) || (!has_ranges && spec.textures.empty())) {
    err = "give 'ranges' like {\"mass\": [0.8, 1.2]} and/or 'textures'";
    return false;
  }
  const std::map<std::string, tydra::RandomizeRange*> slots = {
      {"mass", &spec.mass},           {"friction", &spec.friction}, {"restitution", &spec.restitution},
      {"damping", &spec.damping},     {"stiffness", &spec.stiffness}, {"force", &spec.force},
      {"gravity", &spec.gravity},     {"light", &spec.light},       {"color", &spec.color}};
  const bool log = args.value("log_uniform", false);
  const json ranges = has_ranges ? args["ranges"] : json::object();  // items() must not outlive it
  for (const auto& kv : ranges.items()) {
    auto it = slots.find(kv.key());
    if (it == slots.end()) { err = "unknown randomization parameter '" + kv.key() + "'"; return false; }
    const json& r = kv.value();
    if (!r.is_array() || r.size() != 2 || !r[0].is_number() || !r[1].is_number()) { err = "range for '" + kv.key() + "' must be [lo, hi]"; return false; }
    *it->second = {true, r[0].get<double>(), r[1].get<double>(), log};
  }
  tydra::RandomizeResult res;
  if (!tydra::RandomizePhysics(*NativeStage(ctx.stage), spec, &res, &err)) return false;
  json params = json::array();
  for (const auto& p : res.parameters) params.push_back({{"path", p.path}, {"attribute", p.attribute}, {"group", p.group}, {"base", p.base}});
  result["parameters"] = std::move(params);
  result["values"] = res.values;
  result["warnings"] = res.warnings;
  size_t bytes = 0;
  for (const std::string& l : res.layers) bytes += l.size();
  result["layer_bytes"] = bytes;
  if (args.value("include_layers", true)) {
    if (bytes <= kMaxInlineBytes) result["layers"] = res.layers;
    else result["layers_omitted"] = "larger than 4 MiB; lower 'count'";
  }
  return true;
}

bool SensorCast(Context& ctx, const json& args, json& result, std::string& err) {
  if (!RequireStage(ctx, &err)) return false;
  const Stage& stage = *NativeStage(ctx.stage);
  std::string mode;
  if (!StringArg(args, "mode", &mode, &err)) return false;
  double time = 0;
  if (!Number(args, "time", 0, &time, &err)) return false;
  if (mode == "rangefinder") {
    if (!args.contains("sites") || !args["sites"].is_array() || args["sites"].empty() || args["sites"].size() > 1024) {
      err = "'sites' must be a non-empty array of prim paths";
      return false;
    }
    double cutoff = 0;
    if (!Number(args, "cutoff", 0, &cutoff, &err)) return false;
    tydra::SensorScene scene;
    if (!tydra::SensorScene::Build(stage, time, &scene, &err)) return false;
    json ranges = json::object();
    for (const json& s : args["sites"]) {
      if (!s.is_string()) { err = "'sites' must hold strings"; return false; }
      double frame[16];
      if (!tydra::SensorFrame(stage, s.get<std::string>(), time, frame, &err)) return false;
      ranges[s.get<std::string>()] = tydra::RangefinderCast(scene, frame, cutoff);
    }
    result["ranges"] = std::move(ranges);
    return true;
  }
  if (mode == "lidar") {
    std::string sensor;
    if (!StringArg(args, "sensor", &sensor, &err)) return false;
    tydra::LidarSpec spec;
    long long azimuth = 360, max_points = 1000, seed = 0;
    if (!Integer(args, "azimuth_count", 360, 1, 100000, &azimuth, &err)) return false;
    if (!Integer(args, "max_points", 1000, 0, 20000, &max_points, &err)) return false;
    if (!Integer(args, "seed", 0, 0, (1LL << 53), &seed, &err)) return false;
    spec.azimuth_count = static_cast<int>(azimuth);
    spec.noise.seed = static_cast<uint64_t>(seed);
    if (!Number(args, "range_min", 0.05, &spec.range_min, &err) || !Number(args, "range_max", 100, &spec.range_max, &err) ||
        !Number(args, "noise", 0, &spec.noise.sigma, &err) || !Number(args, "dropout", 0, &spec.noise.dropout, &err))
      return false;
    if (args.contains("elevations")) {
      if (!args["elevations"].is_array() || args["elevations"].empty()) { err = "'elevations' must be a non-empty array of degrees"; return false; }
      for (const json& e : args["elevations"]) {
        if (!e.is_number()) { err = "'elevations' must hold numbers"; return false; }
        spec.elevations_deg.push_back(e.get<double>());
      }
    } else {
      spec.elevations_deg = {0};
    }
    if (spec.elevations_deg.size() * static_cast<size_t>(spec.azimuth_count) > kMaxRays) { err = "too many rays (limit 200000)"; return false; }
    std::vector<tydra::LidarPoint> pts;
    std::vector<std::string> paths;
    if (!tydra::LidarScan(stage, sensor, spec, time, &pts, &paths, &err)) return false;
    double lo = 0, hi = 0, sum = 0;
    for (size_t i = 0; i < pts.size(); ++i) {
      lo = i ? std::min(lo, static_cast<double>(pts[i].range)) : pts[i].range;
      hi = std::max(hi, static_cast<double>(pts[i].range));
      sum += pts[i].range;
    }
    result["rays"] = spec.elevations_deg.size() * static_cast<size_t>(spec.azimuth_count);
    result["returns"] = pts.size();
    if (!pts.empty()) result["range"] = {{"min", lo}, {"max", hi}, {"mean", sum / static_cast<double>(pts.size())}};
    json out = json::array();
    for (size_t i = 0; i < pts.size() && i < static_cast<size_t>(max_points); ++i) {
      const tydra::LidarPoint& p = pts[i];
      out.push_back({{"xyz", {p.xyz[0], p.xyz[1], p.xyz[2]}}, {"range", p.range}, {"ring", p.ring}, {"object", paths[static_cast<size_t>(p.object)]}});
    }
    result["points"] = std::move(out);
    result["points_truncated"] = pts.size() > static_cast<size_t>(max_points);
    return true;
  }
  if (mode == "camera") {
    std::string camera;
    if (!StringArg(args, "camera", &camera, &err)) return false;
    long long w = 160, h = 120;
    if (!Integer(args, "width", 160, 1, kMaxImageSide, &w, &err) || !Integer(args, "height", 120, 1, kMaxImageSide, &h, &err)) return false;
    tydra::CameraOptions opt;
    opt.width = static_cast<int>(w), opt.height = static_cast<int>(h), opt.time = time;
    tydra::CameraImages im;
    std::vector<std::string> instances, labels;
    if (!tydra::RenderCameraImages(stage, camera, opt, &im, &instances, &labels, &err)) return false;
    // the images themselves are too large for a tool result: summarize what the camera sees
    struct Seen { size_t pixels = 0; double near = 0, far = 0; };
    std::map<uint32_t, Seen> seen;
    for (size_t k = 0; k < im.instance.size(); ++k) {
      if (!im.instance[k]) continue;
      Seen& s = seen[im.instance[k]];
      const double d = im.depth[k];
      s.near = s.pixels ? std::min(s.near, d) : d;
      s.far = std::max(s.far, d);
      ++s.pixels;
    }
    json objects = json::array();
    for (const auto& kv : seen)
      objects.push_back({{"path", instances[kv.first - 1]}, {"pixels", kv.second.pixels}, {"depth_min", kv.second.near}, {"depth_max", kv.second.far}});
    result["width"] = im.width;
    result["height"] = im.height;
    result["objects"] = std::move(objects);
    result["semantic_labels"] = labels;
    return true;
  }
  err = "'mode' must be \"rangefinder\", \"lidar\" or \"camera\"";
  return false;
}

bool EpisodeLayer(Context& ctx, const json& args, json& result, std::string& err) {
  if (!RequireStage(ctx, &err)) return false;
  std::string csv;
  if (!StringArg(args, "csv", &csv, &err)) return false;
  if (csv.size() > kMaxInlineBytes) { err = "'csv' is larger than 4 MiB; use the usd-episode tool"; return false; }
  tydra::EpisodeOptions opt;
  if (!Number(args, "fps", 30, &opt.fps, &err)) return false;
  opt.angles_in_degrees = args.value("angles_in_degrees", false);
  tydra::EpisodeResult res;
  if (!tydra::BuildEpisodeLayer(*NativeStage(ctx.stage), csv, opt, &res, &err)) return false;
  result["frames"] = res.frames;
  result["channels"] = res.channels;
  result["start_time_code"] = res.start_time_code;
  result["end_time_code"] = res.end_time_code;
  result["time_codes_per_second"] = opt.fps;
  result["warnings"] = res.warnings;
  if (res.layer.size() <= kMaxInlineBytes) result["layer"] = res.layer;
  else result["layer_omitted"] = "larger than 4 MiB; use the usd-episode tool";
  return true;
}

bool CollisionDecompose(Context& ctx, const json& args, json& result, std::string& err) {
  if (!RequireStage(ctx, &err)) return false;
  tydra::DecomposeOptions opt;
  long long parts = 16;
  if (!Integer(args, "max_parts", 16, 1, 64, &parts, &err)) return false;
  if (!Number(args, "concavity", 0.02, &opt.concavity, &err)) return false;
  if (!(opt.concavity > 0)) { err = "'concavity' must be positive"; return false; }
  opt.max_parts = static_cast<size_t>(parts);
  opt.include_hull = args.value("include_hull", false);
  tydra::DecomposeResult res;
  if (!tydra::DecomposeColliders(*NativeStage(ctx.stage), opt, &res, &err)) return false;
  json meshes = json::array();
  for (const auto& m : res.meshes)
    meshes.push_back({{"path", m.path}, {"triangles", m.input_triangles}, {"parts", m.parts.size()},
                      {"hull_concavity", m.hull_concavity}, {"final_concavity", m.final_concavity}});
  result["meshes"] = std::move(meshes);
  result["warnings"] = res.warnings;
  const std::string layer = tydra::DecompositionToUsda(res);
  result["layer_bytes"] = layer.size();
  if (args.value("include_layer", true)) {
    if (layer.size() <= kMaxInlineBytes) result["layer"] = layer;
    else result["layer_omitted"] = "larger than 4 MiB; use the usd-collision-gen tool";
  }
  return true;
}

#else  // no Tydra in this build

#define LIGHTUSD_MCP_NO_SIM(fn, name)                                      \
  bool fn(Context&, const json&, json&, std::string& err) {                \
    err = name " is not available in this build (needs the Tydra library)"; \
    return false;                                                          \
  }
LIGHTUSD_MCP_NO_SIM(PhysicsRandomize, "physics_randomize")
LIGHTUSD_MCP_NO_SIM(SensorCast, "sensor_cast")
LIGHTUSD_MCP_NO_SIM(EpisodeLayer, "episode_layer")
LIGHTUSD_MCP_NO_SIM(CollisionDecompose, "collision_decompose")

#endif

}  // namespace mcp
}  // namespace lightusd
