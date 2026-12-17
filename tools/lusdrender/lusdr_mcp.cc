// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
//
// lusdrender -mcp: a native MCP server (JSON-RPC 2.0) that keeps one scene and
// its BVH resident and renders it on request, for coding agents.
//
// Transports: stdio (one JSON message per line; the default) and HTTP
// (-mcpHttp PORT: POST /mcp on 127.0.0.1, one JSON-RPC message per request).
// Renders go through the same functions as the CLI (BuildRenderContext,
// AdvanceToTime, RenderCaptureProducts), so an MCP render with the same
// options, camera and time is byte-identical to a CLI render.
//
// Tools: load, set_time, render, render_frames, set_resolution, set_camera,
// orbit, autoframe, list_cameras, use_camera, list_prims, inspect_prim,
// compare, get_scene_info (alias stats), bounds, and eval (QuickJS builds).
// Long render_frames calls report notifications/progress when the request
// carries _meta.progressToken and stop between frames on
// notifications/cancelled.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "external/jsonhpp/nlohmann/json.hpp"
#include "image-loader.hh"
#include "lusdr_context.hh"
#include "writer/value-printer.hh"

#ifdef LUSDRENDER_WITH_STREAM
#include "civetweb.h"
#endif

#if defined(_WIN32)
#include <process.h>
#define LUSDR_GETPID _getpid
#else
#include <unistd.h>
#define LUSDR_GETPID getpid
#endif

namespace lusdr {
namespace {

using json = nlohmann::json;
constexpr double kPi = 3.14159265358979323846;

std::string Base64(const std::string &in) {
  static const char *k = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve((in.size() + 2) / 3 * 4);
  size_t i = 0;
  for (; i + 2 < in.size(); i += 3) {
    const uint32_t v = (uint8_t(in[i]) << 16) | (uint8_t(in[i + 1]) << 8) | uint8_t(in[i + 2]);
    out += k[(v >> 18) & 63]; out += k[(v >> 12) & 63]; out += k[(v >> 6) & 63]; out += k[v & 63];
  }
  if (i + 1 == in.size()) {
    const uint32_t v = uint8_t(in[i]) << 16;
    out += k[(v >> 18) & 63]; out += k[(v >> 12) & 63]; out += "==";
  } else if (i + 2 == in.size()) {
    const uint32_t v = (uint8_t(in[i]) << 16) | (uint8_t(in[i + 1]) << 8);
    out += k[(v >> 18) & 63]; out += k[(v >> 12) & 63]; out += k[(v >> 6) & 63]; out += '=';
  }
  return out;
}

bool ReadBytes(const std::string &path, std::string *out) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return false;
  std::stringstream ss;
  ss << f.rdbuf();
  *out = ss.str();
  return true;
}

json Vec3J(const Vec3 &v) { return json::array({v.x, v.y, v.z}); }

bool Vec3Arg(const json &args, const char *key, Vec3 *out) {
  if (!args.contains(key)) return false;
  const json &a = args[key];
  if (!a.is_array() || a.size() != 3) return false;
  for (const json &e : a)
    if (!e.is_number()) return false;
  *out = Vec3{a[0].get<float>(), a[1].get<float>(), a[2].get<float>()};
  return true;
}


struct ToolError {
  std::string message;
};
[[noreturn]] void Fail(const std::string &m) { throw ToolError{m}; }

// Per-pixel comparison of two 8-bit images (RGB or RGBA; RGB counts as opaque).
json ComparePngs(const std::string &a, const std::string &b, int threshold) {
  auto load = [](const std::string &p) {
    auto r = lightusd::image::LoadImageFromFile(p);
    if (!r) Fail("cannot read image " + p + ": " + r.error());
    lightusd::Image im = std::move(r->image);
    if (im.bpp != 8 || (im.channels != 3 && im.channels != 4))
      Fail("compare needs 8-bit RGB/RGBA images: " + p);
    return im;
  };
  const lightusd::Image A = load(a), B = load(b);
  if (A.width != B.width || A.height != B.height)
    Fail("image sizes differ: " + std::to_string(A.width) + "x" + std::to_string(A.height) +
         " vs " + std::to_string(B.width) + "x" + std::to_string(B.height));
  const size_t n = size_t(A.width) * size_t(A.height);
  size_t changed = 0, differing = 0;
  int max_diff = 0;
  double sum = 0.0;
  int x0 = A.width, y0 = A.height, x1 = -1, y1 = -1;
  for (size_t i = 0; i < n; ++i) {
    int d = 0;
    for (int c = 0; c < 4; ++c) {
      const int va = c < A.channels ? A.data[i * A.channels + c] : 255;
      const int vb = c < B.channels ? B.data[i * B.channels + c] : 255;
      const int e = std::abs(va - vb);
      d = std::max(d, e);
      sum += e;
    }
    if (d > 0) ++differing;
    max_diff = std::max(max_diff, d);
    if (d > threshold) {
      ++changed;
      const int x = int(i % size_t(A.width)), y = int(i / size_t(A.width));
      x0 = std::min(x0, x); y0 = std::min(y0, y); x1 = std::max(x1, x); y1 = std::max(y1, y);
    }
  }
  json r = {{"width", A.width}, {"height", A.height}, {"threshold", threshold},
            {"changed_pixels", changed}, {"differing_pixels", differing},
            {"changed_percent", n ? 100.0 * double(changed) / double(n) : 0.0},
            {"max_diff", max_diff}, {"mean_abs_diff", n ? sum / (4.0 * double(n)) : 0.0},
            {"identical", differing == 0}};
  if (changed) r["changed_bbox"] = {x0, y0, x1, y1};
  return r;
}

class Server {
 public:
  explicit Server(const Options &opt) : base_(opt) {}

  // Optional initial scene (the CLI input).
  bool LoadInitial() {
    if (base_.input.empty()) return true;
    try {
      Load(base_);
      return true;
    } catch (const ToolError &e) {
      std::cerr << "mcp: " << e.message << "\n";
      return false;
    }
  }

  // JSON-RPC: returns the response, or null for notifications. `emit` sends
  // out-of-band messages (progress notifications).
  json Handle(const json &req, const std::function<void(const json &)> &emit) {
    const std::string method = req.value("method", std::string());
    const bool has_id = req.contains("id");
    if (method == "notifications/cancelled") {
      Cancel(req.value("params", json::object()));
      return nullptr;
    }
    if (!has_id) return nullptr;  // other notifications
    json resp = {{"jsonrpc", "2.0"}, {"id", req["id"]}};
    if (method == "initialize") {
      resp["result"] = {{"protocolVersion", "2025-06-18"},
                        {"serverInfo", {{"name", "lusdrender"}, {"version", "1.1"}}},
                        {"capabilities", {{"tools", json::object()}}},
                        {"instructions", Instructions()}};
    } else if (method == "ping") {
      resp["result"] = json::object();
    } else if (method == "tools/list") {
      resp["result"] = {{"tools", ToolList()}};
    } else if (method == "tools/call") {
      const json params = req.value("params", json::object());
      const std::string name = params.value("name", std::string());
      const json args = params.value("arguments", json::object());
      json progress_token;
      if (params.contains("_meta") && params["_meta"].contains("progressToken"))
        progress_token = params["_meta"]["progressToken"];
      {
        std::lock_guard<std::mutex> lk(cancel_mu_);
        current_id_ = req["id"];
        // A cancellation can arrive while the request is still queued.
        auto it = std::find(cancelled_.begin(), cancelled_.end(), current_id_);
        cancel_.store(it != cancelled_.end());
        if (it != cancelled_.end()) cancelled_.erase(it);
      }
      json content = json::array();
      bool is_error = false;
      std::lock_guard<std::mutex> lk(work_mu_);
      try {
        if (!args.is_object()) Fail("arguments must be an object");
        content = Call(name, args, progress_token, emit);
      } catch (const ToolError &e) {
        is_error = true;
        content = json::array({{{"type", "text"}, {"text", e.message}}});
      } catch (const std::exception &e) {
        is_error = true;
        content = json::array({{{"type", "text"}, {"text", std::string("error: ") + e.what()}}});
      }
      {
        std::lock_guard<std::mutex> lk2(cancel_mu_);
        current_id_ = nullptr;
      }
      resp["result"] = {{"content", content}};
      if (is_error) resp["result"]["isError"] = true;
    } else {
      resp["error"] = {{"code", -32601}, {"message", "method not found: " + method}};
    }
    return resp;
  }

  // Called from the transport without the work lock, so it can stop a
  // running render_frames between frames.
  void Cancel(const json &params) {
    std::lock_guard<std::mutex> lk(cancel_mu_);
    if (!params.contains("requestId")) return;
    if (!current_id_.is_null() && params["requestId"] == current_id_) {
      cancel_.store(true);
    } else {
      // Not started yet (or already done): remember a few ids.
      cancelled_.push_back(params["requestId"]);
      if (cancelled_.size() > 64) cancelled_.pop_front();
    }
  }

  bool IsCancelNotification(const json &req) const {
    return req.value("method", std::string()) == "notifications/cancelled";
  }

  ~Server() {
#ifdef LIGHTUSD_WITH_QJS
    McpJsReset();
#endif
  }

 private:
  static std::string Instructions() {
    return "lusdrender keeps one USD scene resident. Call load (path plus optional "
           "lusdrender CLI flags such as -usdrecordLook, -camera /Cam, -w 640) before "
           "rendering; render without a path returns the PNG inline. set_time moves the "
           "scene to a time code; render_frames renders a frame range to files "
           "('#' in the path is the frame number). Renders equal CLI renders for the same "
           "flags, camera and time.";
  }

  static json Tool(const char *name, const char *desc, json props,
                   std::vector<std::string> required = {}) {
    json schema = {{"type", "object"}, {"properties", props}};
    if (!required.empty()) schema["required"] = required;
    return {{"name", name}, {"description", desc}, {"inputSchema", schema}};
  }

  static json ToolList() {
    const json num = {{"type", "number"}};
    const json integer = {{"type", "integer"}};
    const json str = {{"type", "string"}};
    const json vec3 = {{"type", "array"}, {"items", num}, {"minItems", 3}, {"maxItems", 3}};
    json tools = json::array();
    tools.push_back(Tool("load",
        "Load a USD file and build its BVH, replacing the current scene. `args` are "
        "lusdrender CLI flags (e.g. [\"-usdrecordLook\", \"-camera\", \"/Cam\", \"-w\", "
        "\"640\", \"-timecode\", \"12\"]); renders then match the CLI with those flags.",
        {{"path", str}, {"args", {{"type", "array"}, {"items", str}}}}, {"path"}));
    tools.push_back(Tool("set_time",
        "Move the scene to a time code (omit `time` for the default time). Only the "
        "meshes that change are re-streamed. Returns whether the frame was updated in "
        "place or rebuilt.",
        {{"time", num}}));
    tools.push_back(Tool("render",
        "Render the current camera and time. With `path`, writes the PNG there; "
        "without, returns it inline. `width`, `height` and `msaa` change the session's "
        "settings for this and later renders.",
        {{"path", str}, {"width", integer}, {"height", integer}, {"msaa", integer}}));
    tools.push_back(Tool("render_frames",
        "Render an animation: one PNG per time code. `frames` uses usdrecord syntax "
        "(t | start:end | start:end x stride, comma-separated); `path` needs '#' for "
        "the frame number. Reports progress and stops between frames when cancelled.",
        {{"frames", str}, {"path", str}}, {"frames", "path"}));
    tools.push_back(Tool("set_resolution", "Set the output size in pixels.",
        {{"width", integer}, {"height", integer}}));
    tools.push_back(Tool("set_camera",
        "Place a free camera at `eye` looking at `target` (optional `up`, vertical "
        "`fov` in degrees, or `ortho_height` in scene units for an orthographic "
        "camera). Kept across set_time until use_camera or autoframe.",
        {{"eye", vec3}, {"target", vec3}, {"up", vec3}, {"fov", num},
         {"ortho_height", num}}, {"eye", "target"}));
    tools.push_back(Tool("orbit",
        "Free camera around the scene bounds centre: azimuth and elevation in degrees, "
        "distance in bounds radii (defaults 0, 20, 2.5).",
        {{"azimuth", num}, {"elevation", num}, {"distance", num}}));
    tools.push_back(Tool("autoframe", "Frame the whole scene (usdrecord's free camera).",
        json::object()));
    tools.push_back(Tool("list_cameras", "List the stage's Camera prims.", json::object()));
    tools.push_back(Tool("use_camera", "Render through a Camera prim.", {{"path", str}},
                         {"path"}));
    tools.push_back(Tool("list_prims",
        "List prims under `root` (default /) to `depth` levels (default 2), optionally "
        "only of `type`; at most `limit` (default 200).",
        {{"root", str}, {"depth", integer}, {"type", str}, {"limit", integer}}));
    tools.push_back(Tool("inspect_prim",
        "A prim's type, children, attributes (value at `time` or the current time, "
        "with arrays over 16 elements summarized) and relationships.",
        {{"path", str}, {"time", num}}, {"path"}));
    tools.push_back(Tool("compare",
        "Compare two 8-bit PNGs pixel by pixel: pixels whose largest channel difference "
        "is above `threshold` (default 8), the largest difference, mean absolute "
        "difference and the changed bounding box.",
        {{"a", str}, {"b", str}, {"threshold", integer}}, {"a", "b"}));
    tools.push_back(Tool("get_scene_info",
        "Input, time range, current time, triangles, meshes, bounds, camera, size.",
        json::object()));
    tools.push_back(Tool("stats", "Alias of get_scene_info.", json::object()));
    tools.push_back(Tool("bounds", "Scene bounds: lo, hi, center, radius.", json::object()));
#ifdef LIGHTUSD_WITH_QJS
    tools.push_back(Tool("eval",
        "Run JavaScript against the resident scene (lusdrender.* API); returns the "
        "script's value.",
        {{"script", str}}, {"script"}));
#endif
    return tools;
  }

  RenderContext &Ctx() {
    if (!ctx_) Fail("no scene loaded: call load first");
    return *ctx_;
  }

  void Load(Options opt) {
    opt.mcp = true;
    opt.frames.clear();
    opt.output.clear();
#ifdef LIGHTUSD_WITH_QJS
    McpJsReset();
#endif
    ctx_.reset();
    ApplyCoreLookGlobals(opt);
    auto ctx = std::make_unique<RenderContext>();
    if (!BuildRenderContext(opt, *ctx)) Fail("failed to load " + opt.input + " (see stderr)");
    loaded_opt_ = opt;
    geom_animated_ = ctx->geometry_animated;
    manual_camera_ = false;
    ctx_ = std::move(ctx);
  }

  json Text(const json &value) {
    return json::array({{{"type", "text"}, {"text", value.dump()}}});
  }

  json SceneInfo() {
    RenderContext &c = Ctx();
    json info = {{"input", loaded_opt_.input},
                 {"triangles", c.tris.size()},
                 {"meshes", c.stats.meshes},
                 {"width", c.width},
                 {"height", c.height},
                 {"msaa", c.opt.msaa},
                 {"geometry_animated", geom_animated_},
                 {"time", std::isnan(c.frame_time) ? json(nullptr) : json(c.frame_time)},
                 {"camera_prim", manual_camera_ ? json(nullptr) : json(c.opt.camera)},
                 {"camera", {{"origin", Vec3J(c.camera.origin)},
                             {"forward", Vec3J(c.camera.forward)},
                             {"up", Vec3J(c.camera.up)},
                             {"yfov_deg", double(c.camera.yfov) * 180.0 / kPi},
                             {"ortho", c.camera.ortho}}},
                 {"bounds", Bounds()}};
    const auto &meta = c.stage.GetMeta();
    if (meta.startTimeCode_set) info["start_time"] = c.stage.GetStartTimeCode();
    info["end_time"] = c.stage.GetEndTimeCode();
    info["time_codes_per_second"] = c.stage.GetTimeCodesPerSecond();
    return info;
  }

  json Bounds() {
    RenderContext &c = Ctx();
    const Vec3 center = Mul(Add(c.bounds.lo, c.bounds.hi), 0.5f);
    return {{"lo", Vec3J(c.bounds.lo)}, {"hi", Vec3J(c.bounds.hi)}, {"center", Vec3J(center)},
            {"radius", Length(Sub(c.bounds.hi, c.bounds.lo)) * 0.5f}};
  }

  // Advance to t, keeping a free camera placed by set_camera/orbit.
  bool Advance(double t, bool *updated) {
    RenderContext &c = Ctx();
    const CameraFrame keep = c.camera;
    if (!AdvanceToTime(c, t, geom_animated_, updated)) return false;
    if (manual_camera_) c.camera = keep;
    return true;
  }

  double RenderTo(const std::string &path) {
    RenderContext &c = Ctx();
    const double secs = RenderCaptureProducts(c, c.opt, path);
    if (secs < 0.0) Fail("render failed (see stderr)");
    return secs;
  }

  void SetSize(const json &args) {
    RenderContext &c = Ctx();
    auto get = [&](const char *k, int *out) {
      if (!args.contains(k)) return false;
      if (!args[k].is_number_integer() || args[k].get<int>() < 1 || args[k].get<int>() > 32768)
        Fail(std::string(k) + " must be an integer in 1..32768");
      *out = args[k].get<int>();
      return true;
    };
    int w = c.width, h = c.height;
    const bool hw = get("width", &w), hh = get("height", &h);
    if (hw && !hh && c.width > 0) h = std::max(1, int(std::lround(double(c.height) * w / c.width)));
    if (hh && !hw && c.height > 0) w = std::max(1, int(std::lround(double(c.width) * h / c.height)));
    if (hw || hh) {
      c.width = w;
      c.height = h;
      c.opt.width = w;
      c.opt.height = h;
      if (!manual_camera_) ResolveCameraCore(c);  // aspect-dependent framing
      else if (c.camera.ortho && manual_ortho_)  // free ortho camera: refit width
        SetOrthographic(c.camera, c.camera.ymag, float(w) / float(h));
    }
  }

  json Call(const std::string &name, const json &args, const json &progress_token,
            const std::function<void(const json &)> &emit) {
    if (name == "load") {
      if (!args.contains("path") || !args["path"].is_string()) Fail("load requires a path");
      std::vector<std::string> argv_s = {"lusdrender", args["path"].get<std::string>()};
      if (args.contains("args")) {
        if (!args["args"].is_array()) Fail("args must be an array of strings");
        for (const json &a : args["args"]) {
          if (!a.is_string()) Fail("args must be an array of strings");
          argv_s.push_back(a.get<std::string>());
        }
      }
      argv_s.push_back("-mcp");
      std::vector<char *> argv;
      for (std::string &s : argv_s) argv.push_back(s.data());
      Options opt;
      if (!ParseArgs(int(argv.size()), argv.data(), &opt))
        Fail("invalid lusdrender flags (see stderr)");
      opt.mcp_http = base_.mcp_http;
      Load(opt);
      return Text(SceneInfo());
    }
    if (name == "set_time") {
      double t = std::numeric_limits<double>::quiet_NaN();
      if (args.contains("time")) {
        if (!args["time"].is_number()) Fail("time must be a number");
        t = args["time"].get<double>();
      }
      bool updated = false;
      const auto t0 = std::chrono::steady_clock::now();
      if (!Advance(t, &updated)) Fail("failed to evaluate the scene at that time");
      const double secs =
          std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
      return Text({{"time", std::isnan(t) ? json(nullptr) : json(t)},
                   {"geometry", !geom_animated_ ? "static" : updated ? "updated" : "rebuilt"},
                   {"triangles", Ctx().tris.size()},
                   {"seconds", secs}});
    }
    if (name == "render") {
      RenderContext &c = Ctx();
      SetSize(args);
      if (args.contains("msaa")) {
        if (!args["msaa"].is_number_integer() || args["msaa"].get<int>() < 0 ||
            args["msaa"].get<int>() > 16)
          Fail("msaa must be an integer in 0..16");
        c.opt.msaa = args["msaa"].get<int>();
      }
      if (args.contains("path")) {
        if (!args["path"].is_string() || args["path"].get<std::string>().empty())
          Fail("path must be a non-empty string");
        const std::string path = args["path"].get<std::string>();
        const double secs = RenderTo(path);
        return Text({{"path", path}, {"width", c.width}, {"height", c.height},
                     {"seconds", secs}});
      }
      const std::filesystem::path tmp =
          std::filesystem::temp_directory_path() /
          ("lusdrender-mcp-" + std::to_string(LUSDR_GETPID()) + "-" +
           std::to_string(++serial_) + ".png");
      const double secs = RenderTo(tmp.string());
      std::string png;
      const bool ok = ReadBytes(tmp.string(), &png);
      std::error_code ec;
      std::filesystem::remove(tmp, ec);
      if (!ok) Fail("could not read the rendered image back");
      json content = json::array();
      content.push_back({{"type", "image"}, {"data", Base64(png)}, {"mimeType", "image/png"}});
      content.push_back({{"type", "text"},
                         {"text", json({{"width", c.width}, {"height", c.height},
                                        {"seconds", secs}}).dump()}});
      return content;
    }
    if (name == "render_frames") {
      Ctx();
      if (!args.contains("frames") || !args["frames"].is_string()) Fail("frames is required");
      if (!args.contains("path") || !args["path"].is_string()) Fail("path is required");
      const std::string pattern = args["path"].get<std::string>();
      if (pattern.find('#') == std::string::npos) Fail("path needs '#' for the frame number");
      std::vector<double> times;
      if (!ParseFrameSpec(args["frames"].get<std::string>(), &times) || times.empty())
        Fail("invalid frames spec");
      json frames = json::array();
      size_t updated_count = 0;
      const auto t0 = std::chrono::steady_clock::now();
      bool cancelled = false;
      for (size_t i = 0; i < times.size(); ++i) {
        if (cancel_.load()) { cancelled = true; break; }
        bool updated = false;
        if (!Advance(times[i], &updated)) Fail("failed to evaluate time " + std::to_string(times[i]));
        updated_count += updated ? 1 : 0;
        const std::string out = SubstituteFrame(pattern, std::lround(times[i]));
        const double secs = RenderTo(out);
        frames.push_back({{"time", times[i]}, {"path", out}, {"seconds", secs},
                          {"geometry", !geom_animated_ ? "static" : updated ? "updated" : "rebuilt"}});
        if (!progress_token.is_null())
          emit({{"jsonrpc", "2.0"}, {"method", "notifications/progress"},
                {"params", {{"progressToken", progress_token}, {"progress", i + 1},
                            {"total", times.size()},
                            {"message", "frame " + std::to_string(std::lround(times[i]))}}}});
      }
      const double secs =
          std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
      return Text({{"frames", frames}, {"rendered", frames.size()}, {"requested", times.size()},
                   {"cancelled", cancelled}, {"updated_frames", updated_count},
                   {"seconds", secs}});
    }
    if (name == "set_resolution") {
      SetSize(args);
      return Text({{"width", Ctx().width}, {"height", Ctx().height}});
    }
    if (name == "set_camera") {
      RenderContext &c = Ctx();
      Vec3 eye, target, up = AxisVec(c.up_axis);
      if (!Vec3Arg(args, "eye", &eye) || !Vec3Arg(args, "target", &target))
        Fail("eye and target must be [x, y, z]");
      if (args.contains("up") && !Vec3Arg(args, "up", &up)) Fail("up must be [x, y, z]");
      float fov = float(double(c.camera.yfov) * 180.0 / kPi);
      if (args.contains("fov")) {
        if (!args["fov"].is_number() || args["fov"].get<double>() <= 0.0 ||
            args["fov"].get<double>() >= 180.0)
          Fail("fov must be in (0, 180) degrees");
        fov = args["fov"].get<float>();
      }
      LookAtCamera(c.camera, eye, target, up, fov);
      manual_ortho_ = false;
      if (args.contains("ortho_height")) {
        if (!args["ortho_height"].is_number() || args["ortho_height"].get<double>() <= 0.0)
          Fail("ortho_height must be a positive height in scene units");
        SetOrthographic(c.camera, args["ortho_height"].get<float>(),
                        float(c.width) / float(std::max(c.height, 1)));
        manual_ortho_ = true;
      }
      manual_camera_ = true;
      return Text(SceneInfo()["camera"]);
    }
    if (name == "orbit") {
      RenderContext &c = Ctx();
      auto num = [&](const char *k, double d) {
        if (!args.contains(k)) return d;
        if (!args[k].is_number()) Fail(std::string(k) + " must be a number");
        return args[k].get<double>();
      };
      const Vec3 center = Mul(Add(c.bounds.lo, c.bounds.hi), 0.5f);
      const float radius = std::max(1.0e-3f, Length(Sub(c.bounds.hi, c.bounds.lo)) * 0.5f);
      const double az = num("azimuth", 0.0) * kPi / 180.0;
      const double el = num("elevation", 20.0) * kPi / 180.0;
      const double dist = radius * num("distance", 2.5);
      const Vec3 up = AxisVec(c.up_axis);
      const Vec3 ref = (std::fabs(up.y) < 0.9f) ? Vec3{0, 1, 0} : Vec3{1, 0, 0};
      const Vec3 e0 = Normalize(Cross(up, ref));
      const Vec3 e1 = Normalize(Cross(up, e0));
      const float ce = float(std::cos(el)), se = float(std::sin(el));
      const Vec3 dir = Add(Add(Mul(e0, float(std::cos(az)) * ce), Mul(e1, float(std::sin(az)) * ce)),
                           Mul(up, se));
      LookAtCamera(c.camera, Add(center, Mul(dir, float(dist))), center, up,
                   float(double(c.camera.yfov) * 180.0 / kPi));
      c.camera.znear = std::max(1.0e-4f, float(dist) * 1.0e-3f);
      c.camera.zfar = float(dist) + radius * 4.0f;
      manual_camera_ = true;
      return Text(SceneInfo()["camera"]);
    }
    if (name == "autoframe") {
      RenderContext &c = Ctx();
      c.opt.camera.clear();
      c.opt.autoframe = true;
      manual_camera_ = false;
      ResolveCameraCore(c);
      return Text(SceneInfo()["camera"]);
    }
    if (name == "list_cameras") {
      json cams = json::array();
      Walk(Ctx().stage, "/", 1 << 20, [&](const lightusd::UsdPrim &p, int) {
        if (p.GetTypeName() == "Camera") cams.push_back(p.GetPath().str());
        return cams.size() < 1000;
      });
      return Text({{"cameras", cams}});
    }
    if (name == "use_camera") {
      RenderContext &c = Ctx();
      if (!args.contains("path") || !args["path"].is_string()) Fail("path is required");
      const std::string path = args["path"].get<std::string>();
      const lightusd::UsdPrim prim = c.stage.GetPrimAtPath(path);
      if (!prim || prim.GetTypeName() != "Camera") Fail("not a Camera prim: " + path);
      c.opt.camera = path;
      c.opt.autoframe = false;
      manual_camera_ = false;
      ResolveCameraCore(c);
      return Text(SceneInfo()["camera"]);
    }
    if (name == "list_prims") {
      RenderContext &c = Ctx();
      const std::string root = args.value("root", std::string("/"));
      const int depth = args.contains("depth") && args["depth"].is_number_integer()
                            ? std::max(0, args["depth"].get<int>()) : 2;
      const size_t limit = args.contains("limit") && args["limit"].is_number_integer()
                               ? size_t(std::clamp(args["limit"].get<int>(), 1, 5000)) : 200;
      const std::string type = args.value("type", std::string());
      json prims = json::array();
      bool truncated = false;
      if (!Walk(c.stage, root, depth, [&](const lightusd::UsdPrim &p, int d) {
            if (!type.empty() && p.GetTypeName() != type) return true;
            if (prims.size() >= limit) { truncated = true; return false; }
            prims.push_back({{"path", p.GetPath().str()}, {"type", p.GetTypeName()},
                             {"depth", d}, {"active", p.IsActive()},
                             {"children", p.GetChildren().size()}});
            return true;
          }))
        Fail("no prim at " + root);
      return Text({{"prims", prims}, {"truncated", truncated}});
    }
    if (name == "inspect_prim") {
      RenderContext &c = Ctx();
      if (!args.contains("path") || !args["path"].is_string()) Fail("path is required");
      const std::string path = args["path"].get<std::string>();
      const lightusd::UsdPrim prim = c.stage.GetPrimAtPath(path);
      if (!prim) Fail("no prim at " + path);
      double t = c.frame_time;
      if (args.contains("time")) {
        if (!args["time"].is_number()) Fail("time must be a number");
        t = args["time"].get<double>();
      }
      json attrs = json::array();
      for (const std::string &n : prim.GetPropertyNames()) {
        json a = {{"name", n}, {"time_sampled", prim.HasTimeSamples(n)}};
        if (const lightusd::Value *v = prim.GetValueAtTime(n, t)) {
          if (v->is_array() && v->array_size() > 16) {
            a["value"] = "array of " + std::to_string(v->array_size());
          } else {
            std::string s = lightusd::PrintValue(*v);
            if (s.size() > 1024) s = s.substr(0, 1024) + "...";
            a["value"] = s;
          }
        }
        attrs.push_back(a);
      }
      json rels = json::array();
      for (const std::string &n : prim.GetRelationshipNames()) {
        json targets = json::array();
        if (const std::vector<lightusd::Path> *ts = prim.GetRelationship(n))
          for (const lightusd::Path &p : *ts) targets.push_back(p.str());
        rels.push_back({{"name", n}, {"targets", targets}});
      }
      json children = json::array();
      for (const lightusd::UsdPrim &ch : prim.GetChildren()) children.push_back(ch.GetName());
      return Text({{"path", path}, {"type", prim.GetTypeName()}, {"active", prim.IsActive()},
                   {"time", std::isnan(t) ? json(nullptr) : json(t)},
                   {"attributes", attrs}, {"relationships", rels}, {"children", children}});
    }
    if (name == "compare") {
      if (!args.contains("a") || !args["a"].is_string() || !args.contains("b") ||
          !args["b"].is_string())
        Fail("a and b must be image paths");
      int threshold = 8;
      if (args.contains("threshold")) {
        if (!args["threshold"].is_number_integer() || args["threshold"].get<int>() < 0 ||
            args["threshold"].get<int>() > 255)
          Fail("threshold must be an integer in 0..255");
        threshold = args["threshold"].get<int>();
      }
      return Text(ComparePngs(args["a"].get<std::string>(), args["b"].get<std::string>(),
                              threshold));
    }
    if (name == "get_scene_info" || name == "stats") return Text(SceneInfo());
    if (name == "bounds") return Text(Bounds());
#ifdef LIGHTUSD_WITH_QJS
    if (name == "eval") {
      if (!args.contains("script") || !args["script"].is_string()) Fail("eval requires a script");
      std::string out, err;
      if (!McpJsEval(&Ctx(), args["script"].get<std::string>(), &out, &err)) Fail(err);
      return json::array({{{"type", "text"}, {"text", out}}});
    }
#endif
    Fail("unknown tool: " + name);
  }

  // Pre-order walk from `root` to `max_depth` levels; `visit` returns false to stop.
  static bool Walk(const lightusd::Stage &stage, const std::string &root, int max_depth,
                   const std::function<bool(const lightusd::UsdPrim &, int)> &visit) {
    std::vector<std::pair<lightusd::UsdPrim, int>> stack;
    if (root.empty() || root == "/") {
      const auto roots = stage.GetRootPrims();
      for (auto it = roots.rbegin(); it != roots.rend(); ++it) stack.emplace_back(*it, 1);
    } else {
      const lightusd::UsdPrim p = stage.GetPrimAtPath(root);
      if (!p) return false;
      stack.emplace_back(p, 0);
    }
    while (!stack.empty()) {
      auto [p, d] = stack.back();
      stack.pop_back();
      if (!visit(p, d)) return true;
      if (d >= max_depth) continue;
      const auto children = p.GetChildren();
      for (auto it = children.rbegin(); it != children.rend(); ++it) stack.emplace_back(*it, d + 1);
    }
    return true;
  }

  Options base_;
  Options loaded_opt_;
  std::unique_ptr<RenderContext> ctx_;
  bool geom_animated_{false};
  bool manual_camera_{false};
  bool manual_ortho_{false};  // set_camera with ortho_height (width follows the image)
  uint64_t serial_{0};
  std::mutex work_mu_;  // one tool call at a time
  std::mutex cancel_mu_;
  json current_id_;
  std::deque<json> cancelled_;  // cancellations of requests not yet started
  std::atomic<bool> cancel_{false};
};

// stdio: a reader thread handles cancellation at once and queues the rest for
// the worker, so a long render_frames can be stopped.
int RunStdio(Server &server) {
  std::mutex out_mu;
  auto write = [&](const json &m) {
    std::lock_guard<std::mutex> lk(out_mu);
    std::cout << m.dump() << "\n";
    std::cout.flush();
  };
  std::mutex q_mu;
  std::condition_variable q_cv;
  std::deque<json> queue;
  bool eof = false;
  std::thread reader([&] {
    std::string line;
    while (std::getline(std::cin, line)) {
      if (line.empty() || line == "\r") continue;
      json req;
      try {
        req = json::parse(line);
      } catch (...) {
        write({{"jsonrpc", "2.0"}, {"id", nullptr},
               {"error", {{"code", -32700}, {"message", "parse error"}}}});
        continue;
      }
      if (server.IsCancelNotification(req)) {
        server.Cancel(req.value("params", json::object()));
        continue;
      }
      std::lock_guard<std::mutex> lk(q_mu);
      queue.push_back(std::move(req));
      q_cv.notify_one();
    }
    std::lock_guard<std::mutex> lk(q_mu);
    eof = true;
    q_cv.notify_one();
  });
  for (;;) {
    json req;
    {
      std::unique_lock<std::mutex> lk(q_mu);
      q_cv.wait(lk, [&] { return eof || !queue.empty(); });
      if (queue.empty()) break;
      req = std::move(queue.front());
      queue.pop_front();
    }
    const json resp = server.Handle(req, write);
    if (!resp.is_null()) write(resp);
  }
  reader.join();
  return EXIT_SUCCESS;
}

#ifdef LUSDRENDER_WITH_STREAM
struct HttpState {
  Server *server;
};

int McpHttpHandler(struct mg_connection *conn, void *cbdata) {
  Server &server = *static_cast<HttpState *>(cbdata)->server;
  const struct mg_request_info *ri = mg_get_request_info(conn);
  auto reply = [&](int code, const char *status, const std::string &body,
                   const char *type = "application/json") {
    mg_printf(conn,
              "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
              "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
              code, status, type, body.size());
    if (!body.empty()) mg_write(conn, body.data(), body.size());
    return code;
  };
  if (std::strcmp(ri->request_method, "POST") != 0)
    return reply(405, "Method Not Allowed", "POST a JSON-RPC message to /mcp\n", "text/plain");
  // Requests from a browser page on another origin are refused.
  if (const char *origin = mg_get_header(conn, "Origin")) {
    const std::string o = origin;
    if (o.rfind("http://127.0.0.1", 0) != 0 && o.rfind("http://localhost", 0) != 0)
      return reply(403, "Forbidden", "origin not allowed\n", "text/plain");
  }
  const long long len = ri->content_length;
  if (len <= 0 || len > (16ll << 20)) return reply(413, "Payload Too Large", "", "text/plain");
  std::string body(size_t(len), '\0');
  size_t got = 0;
  while (got < body.size()) {
    const int n = mg_read(conn, &body[got], body.size() - got);
    if (n <= 0) break;
    got += size_t(n);
  }
  body.resize(got);
  json req;
  try {
    req = json::parse(body);
  } catch (...) {
    return reply(400, "Bad Request",
                 json({{"jsonrpc", "2.0"}, {"id", nullptr},
                       {"error", {{"code", -32700}, {"message", "parse error"}}}}).dump());
  }
  // HTTP answers one message per request; progress notifications are dropped.
  const json resp = server.Handle(req, [](const json &) {});
  if (resp.is_null()) return reply(202, "Accepted", "", "text/plain");
  return reply(200, "OK", resp.dump());
}

int RunHttp(Server &server, int port) {
  const std::string ports = "127.0.0.1:" + std::to_string(port);
  const char *options[] = {"listening_ports", ports.c_str(), "num_threads", "4", nullptr};
  mg_init_library(0);
  HttpState state{&server};
  struct mg_context *web = mg_start(nullptr, nullptr, options);
  if (!web) {
    std::cerr << "mcp: cannot listen on " << ports << "\n";
    mg_exit_library();
    return EXIT_FAILURE;
  }
  mg_set_request_handler(web, "/mcp", McpHttpHandler, &state);
  std::cerr << "lusdrender MCP server on http://" << ports << "/mcp (stop with Ctrl-C or EOF "
            << "on stdin)\n";
  std::string line;
  while (std::getline(std::cin, line)) {
  }
  mg_stop(web);
  mg_exit_library();
  return EXIT_SUCCESS;
}
#endif

}  // namespace

int RunMCPServer(const Options &opt) {
  Server server(opt);
  if (!server.LoadInitial()) return EXIT_FAILURE;
  if (opt.mcp_http > 0) {
#ifdef LUSDRENDER_WITH_STREAM
    return RunHttp(server, opt.mcp_http);
#else
    std::cerr << "-mcpHttp needs a build with LUSDRENDER_WITH_STREAM (civetweb).\n";
    return EXIT_FAILURE;
#endif
  }
  std::cerr << "lusdrender MCP server ready (stdio JSON-RPC).\n";
  return RunStdio(server);
}

}  // namespace lusdr
