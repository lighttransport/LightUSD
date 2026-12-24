// SPDX-License-Identifier: Apache-2.0
#include "tydra/episode.hh"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <sstream>

#include "stage/stage.hh"
#include "tydra/stage-physics-util.hh"
#include "writer/dtoa.hh"

namespace lightusd {
namespace tydra {

using namespace phys;

namespace {

struct Channel {
  std::string path;
  enum Kind { JointState, DriveTarget, Pos, Quat } kind = JointState;
  std::string axis;  // "angular" | "linear" for joints
  int comp = 0;      // component for Pos (0..2) and Quat (0..3 = w, x, y, z)
  bool degrees = false;  // convert the CSV value from radians
  size_t column = 0;
};

std::vector<std::string> Split(const std::string& line) {
  std::vector<std::string> out;
  std::string cur;
  for (char c : line) {
    if (c == ',') out.push_back(cur), cur.clear();
    else if (c != '\r') cur += c;
  }
  out.push_back(cur);
  for (std::string& s : out) {
    const size_t a = s.find_first_not_of(" \t"), b = s.find_last_not_of(" \t");
    s = a == std::string::npos ? "" : s.substr(a, b - a + 1);
  }
  return out;
}

std::string F(double v) {
  char b[40];
  std::snprintf(b, sizeof b, "%.9g", v);
  return b;
}

// Nine digits, or all of them where nine would move the sample.
std::string TimeCode(double v) {
  const std::string s = F(v);
  return std::fabs(std::strtod(s.c_str(), nullptr) - v) < 1e-6 ? s : lightusd::dtos(v);
}

}  // namespace

bool BuildEpisodeLayer(const Stage& stage, const std::string& csv, const EpisodeOptions& opt, EpisodeResult* out, std::string* err) {
  *out = EpisodeResult();
  if (!(opt.fps > 0)) { *err = "fps must be positive"; return false; }
  // name -> paths of joints and bodies
  std::map<std::string, std::vector<std::string>> joints, bodies;
  std::map<std::string, std::string> axis_of;  // joint path -> angular | linear
  stage.TraverseInstanceProxies([&](const UsdPrim& p) {
    const std::string& t = p.GetTypeName();
    const std::string path = p.GetPath().str();
    const std::string name = path.substr(path.rfind('/') + 1);
    if (t == "PhysicsRevoluteJoint" || t == "PhysicsPrismaticJoint") {
      axis_of[path] = t == "PhysicsRevoluteJoint" ? "angular" : "linear";
      joints[name].push_back(path), joints[path].push_back(path);
    }
    if (p.HasAPI("PhysicsRigidBodyAPI")) bodies[name].push_back(path), bodies[path].push_back(path);
    return true;
  });
  auto find = [&](const std::map<std::string, std::vector<std::string>>& m, const std::string& key, std::string* path, std::string* why) {
    auto it = m.find(key);
    if (it == m.end()) { *why = "no such prim"; return false; }
    if (it->second.size() != 1) { *why = "ambiguous name, use the full path"; return false; }
    *path = it->second[0];
    if (BelowInstance(stage, *path)) { *why = "inside an instance, where time samples are ignored"; return false; }
    return true;
  };

  std::istringstream in(csv);
  std::string line;
  std::vector<std::string> header;
  while (std::getline(in, line))
    if (line.find_first_not_of(" \t\r") != std::string::npos) { header = Split(line); break; }
  if (header.size() < 2 || header[0] != "time") { *err = "first column must be named \"time\" (seconds)"; return false; }
  std::vector<Channel> chans;
  for (size_t c = 1; c < header.size(); ++c) {
    Channel ch;
    ch.column = c;
    std::string name = header[c], why;
    if (name.compare(0, 7, "target:") == 0) { ch.kind = Channel::DriveTarget; name = name.substr(7); }
    else {
      const size_t dot = name.rfind('.');
      static const std::map<std::string, std::pair<Channel::Kind, int>> comps = {
          {"tx", {Channel::Pos, 0}}, {"ty", {Channel::Pos, 1}}, {"tz", {Channel::Pos, 2}},
          {"qw", {Channel::Quat, 0}}, {"qx", {Channel::Quat, 1}}, {"qy", {Channel::Quat, 2}}, {"qz", {Channel::Quat, 3}}};
      if (dot != std::string::npos && comps.count(name.substr(dot + 1)) && (name.rfind('/') == std::string::npos || name.rfind('/') < dot)) {
        const auto& k = comps.at(name.substr(dot + 1));
        ch.kind = k.first, ch.comp = k.second;
        name = name.substr(0, dot);
      }
    }
    if (ch.kind == Channel::Pos || ch.kind == Channel::Quat) {
      if (!find(bodies, name, &ch.path, &why)) { *err = "column \"" + header[c] + "\": " + why + " (rigid body)"; return false; }
    } else {
      if (!find(joints, name, &ch.path, &why)) { *err = "column \"" + header[c] + "\": " + why + " (revolute or prismatic joint)"; return false; }
      ch.axis = axis_of[ch.path];
      ch.degrees = ch.axis == "angular" && !opt.angles_in_degrees;
    }
    for (const Channel& other : chans)
      if (other.kind == ch.kind && other.comp == ch.comp && other.path == ch.path) {
        *err = "column \"" + header[c] + "\" repeats column \"" + header[other.column] + "\"";
        return false;
      }
    chans.push_back(ch);
  }

  std::vector<double> times;
  std::vector<std::vector<double>> rows;
  size_t lineno = 1;
  while (std::getline(in, line)) {
    ++lineno;
    if (line.find_first_not_of(" \t\r") == std::string::npos) continue;
    const std::vector<std::string> cells = Split(line);
    if (cells.size() != header.size()) { *err = "line " + std::to_string(lineno) + ": expected " + std::to_string(header.size()) + " columns"; return false; }
    std::vector<double> v;
    for (const std::string& s : cells) {
      char* end = nullptr;
      const double d = std::strtod(s.c_str(), &end);
      if (s.empty() || *end || !std::isfinite(d)) { *err = "line " + std::to_string(lineno) + ": not a finite number: \"" + s + "\""; return false; }
      v.push_back(d);
    }
    if (!times.empty() && !(v[0] > times.back())) { *err = "line " + std::to_string(lineno) + ": time must increase"; return false; }
    times.push_back(v[0]);
    rows.push_back(std::move(v));
  }
  if (times.empty()) { *err = "no data rows"; return false; }

  const double kDeg = 180.0 / 3.14159265358979323846;
  struct Series {
    std::string type, attr;
    std::vector<std::string> values;  // one text value per frame
    std::vector<std::string> apis;
  };
  struct Node {
    std::map<std::string, Node> kids;
    std::map<std::string, Series> series;
    std::vector<std::string> apis;
    bool pose = false;
  };
  Node root;
  auto node_for = [&](const std::string& path) {
    Node* n = &root;
    size_t at = 1;
    while (at <= path.size()) {
      const size_t slash = path.find('/', at);
      n = &n->kids[path.substr(at, slash == std::string::npos ? std::string::npos : slash - at)];
      if (slash == std::string::npos) break;
      at = slash + 1;
    }
    return n;
  };
  auto add_api = [](Node* n, const std::string& a) {
    for (const std::string& x : n->apis) if (x == a) return;
    n->apis.push_back(a);
  };
  // joint / drive scalars
  for (const Channel& ch : chans) {
    if (ch.kind != Channel::JointState && ch.kind != Channel::DriveTarget) continue;
    Node* n = node_for(ch.path);
    const bool state = ch.kind == Channel::JointState;
    const std::string attr = (state ? "state:" : "drive:") + ch.axis + (state ? ":physics:position" : ":physics:targetPosition");
    add_api(n, (state ? "PhysicsJointStateAPI:" : "PhysicsDriveAPI:") + ch.axis);
    Series& s = n->series[attr];
    s.type = "float";
    for (const auto& r : rows) s.values.push_back(F(ch.degrees ? r[ch.column] * kDeg : r[ch.column]));
  }
  // body poses: translate (double3) and orient (quatf), assembled from the component columns
  std::map<std::string, std::vector<const Channel*>> pose_cols;
  for (const Channel& ch : chans)
    if (ch.kind == Channel::Pos || ch.kind == Channel::Quat) pose_cols[ch.path].push_back(&ch);
  for (const auto& kv : pose_cols) {
    Node* n = node_for(kv.first);
    n->pose = true;
    int have_pos = 0, have_quat = 0;
    const Channel* pc[3] = {nullptr, nullptr, nullptr};
    const Channel* qc[4] = {nullptr, nullptr, nullptr, nullptr};
    for (const Channel* c : kv.second) {
      if (c->kind == Channel::Pos) pc[c->comp] = c, ++have_pos;
      else qc[c->comp] = c, ++have_quat;
    }
    if (have_pos && have_pos != 3) { *err = "body " + kv.first + ": give all of .tx .ty .tz or none"; return false; }
    if (have_quat && have_quat != 4) { *err = "body " + kv.first + ": give all of .qw .qx .qy .qz or none"; return false; }
    if (have_pos) {
      Series& s = n->series["xformOp:translate"];
      s.type = "double3";
      for (const auto& r : rows) s.values.push_back("(" + F(r[pc[0]->column]) + ", " + F(r[pc[1]->column]) + ", " + F(r[pc[2]->column]) + ")");
    }
    if (have_quat) {
      Series& s = n->series["xformOp:orient"];
      s.type = "quatf";
      for (const auto& r : rows) {
        double q[4] = {r[qc[0]->column], r[qc[1]->column], r[qc[2]->column], r[qc[3]->column]};
        const double len = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
        if (len < 1e-9) { out->warnings.push_back("zero quaternion for " + kv.first + " replaced by identity"); q[0] = 1, q[1] = q[2] = q[3] = 0; }
        else for (double& x : q) x /= len;
        s.values.push_back("(" + F(q[0]) + ", " + F(q[1]) + ", " + F(q[2]) + ", " + F(q[3]) + ")");
      }
    }
  }

  const double start = times.front() * opt.fps, end = times.back() * opt.fps;
  std::string text = "#usda 1.0\n(\n    doc = \"Episode playback (usd-episode)\"\n    timeCodesPerSecond = " + F(opt.fps) + "\n    startTimeCode = " + TimeCode(start) +
                     "\n    endTimeCode = " + TimeCode(end) + "\n)\n";
  std::function<void(const Node&, const std::string&, int)> emit = [&](const Node& node, const std::string& name, int depth) {
    const std::string pad(static_cast<size_t>(depth) * 4, ' ');
    text += pad + "over \"" + name + "\"";
    if (!node.apis.empty()) {
      text += " (\n" + pad + "    prepend apiSchemas = [";
      for (size_t i = 0; i < node.apis.size(); ++i) text += (i ? ", \"" : "\"") + node.apis[i] + "\"";
      text += "]\n" + pad + ")";
    }
    text += "\n" + pad + "{\n";
    for (const auto& kv : node.series) {
      text += pad + "    " + kv.second.type + " " + kv.first + ".timeSamples = {\n";
      for (size_t i = 0; i < times.size(); ++i)
        text += pad + "        " + TimeCode(times[i] * opt.fps) + ": " + kv.second.values[i] + (i + 1 < times.size() ? ",\n" : ",\n");
      text += pad + "    }\n";
    }
    if (node.pose) {
      std::string order;
      if (node.series.count("xformOp:translate")) order += "\"xformOp:translate\"";
      if (node.series.count("xformOp:orient")) order += std::string(order.empty() ? "" : ", ") + "\"xformOp:orient\"";
      text += pad + "    uniform token[] xformOpOrder = [" + order + "]\n";
    }
    for (const auto& kv : node.kids) emit(kv.second, kv.first, depth + 1);
    text += pad + "}\n";
  };
  for (const auto& kv : root.kids) emit(kv.second, kv.first, 0);

  out->layer = std::move(text);
  out->frames = times.size();
  out->channels = chans.size();
  out->start_time_code = start;
  out->end_time_code = end;
  return true;
}

}  // namespace tydra
}  // namespace lightusd
