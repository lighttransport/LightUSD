// SPDX-License-Identifier: Apache-2.0
//
// USD Physics -> MuJoCo MJCF exporter. See usd-to-mjcf.hh.
//
// Layout of the MJCF: one <body> per PhysicsRigidBodyAPI prim, nested by the
// joint graph (body0 = parent, body1 = child; a body with no incoming joint is a
// child of the world, with a free joint when it is dynamic). Every pose is
// computed from world transforms, so it does not matter whether the stage nests
// its links or lists them flat.
#include "tydra/usd-to-mjcf.hh"
#include "tydra/stage-physics-util.hh"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <unordered_map>

#include "eval/xform-eval.hh"
#include "layer/prim-spec.hh"
#include "stage/stage.hh"
#include "types/value.hh"

namespace lightusd {
namespace tydra {
namespace {

constexpr double kPi = 3.14159265358979323846;

using namespace phys;

// -------------------------------------------------------------------- numbers
std::string F(double v) {
  if (std::fabs(v) < 1e-300) v = 0.0;
  char buf[48];
  // A value read from a float attribute is exactly a float32: print the shortest text that reads back as that float
  // (9.81, not 9.81000042).
  const float f = static_cast<float>(v);
  if (static_cast<double>(f) == v && std::isfinite(f)) {
    for (int digits = 1; digits <= 9; ++digits) {
      std::snprintf(buf, sizeof buf, "%.*g", digits, v);
      const double mag = std::fabs(v);
      if (std::strchr(buf, 'e') && mag >= 1e-4 && mag < 1e9) continue;  // write 100, not 1e+02
      if (static_cast<float>(std::strtod(buf, nullptr)) == f) return buf;
    }
  }
  std::snprintf(buf, sizeof buf, "%.10g", v);
  return buf;
}

// `snap`: a pose or axis component below 1e-12 is rotation round-off, not data (inertia and mass are never snapped).
std::string Join(const double* v, size_t n, bool snap = false) {
  std::string s;
  for (size_t i = 0; i < n; ++i) {
    if (i) s += ' ';
    s += F(snap && std::fabs(v[i]) < 1e-12 ? 0.0 : v[i]);
  }
  return s;
}
std::string Join(const std::vector<double>& v) { return Join(v.data(), v.size()); }

std::string XmlEscape(const std::string& s) {
  std::string o;
  for (char c : s) {
    switch (c) {
      case '&': o += "&amp;"; break;
      case '<': o += "&lt;"; break;
      case '>': o += "&gt;"; break;
      case '"': o += "&quot;"; break;
      default: o += c;
    }
  }
  return o;
}

struct Quat { double w = 1, x = 0, y = 0, z = 0; };

Quat QMul(const Quat& a, const Quat& b) {
  return {a.w*b.w - a.x*b.x - a.y*b.y - a.z*b.z, a.w*b.x + a.x*b.w + a.y*b.z - a.z*b.y,
          a.w*b.y - a.x*b.z + a.y*b.w + a.z*b.x, a.w*b.z + a.x*b.y - a.y*b.x + a.z*b.w};
}

void QRotate(const Quat& q, const double* v, double* out) {
  // v' = q v q*
  const double tx = 2 * (q.y * v[2] - q.z * v[1]);
  const double ty = 2 * (q.z * v[0] - q.x * v[2]);
  const double tz = 2 * (q.x * v[1] - q.y * v[0]);
  out[0] = v[0] + q.w * tx + (q.y * tz - q.z * ty);
  out[1] = v[1] + q.w * ty + (q.z * tx - q.x * tz);
  out[2] = v[2] + q.w * tz + (q.x * ty - q.y * tx);
}

Quat QNormalized(Quat q) {
  const double n = std::sqrt(q.w*q.w + q.x*q.x + q.y*q.y + q.z*q.z);
  if (n < 1e-300) return Quat{};
  return {q.w / n, q.x / n, q.y / n, q.z / n};
}

// Rotation (column convention r[row][col]) to quaternion.
Quat QFromRot(const double r[3][3]) {
  Quat q;
  const double tr = r[0][0] + r[1][1] + r[2][2];
  if (tr > 0) {
    const double s = std::sqrt(tr + 1.0) * 2;
    q = {0.25 * s, (r[2][1] - r[1][2]) / s, (r[0][2] - r[2][0]) / s, (r[1][0] - r[0][1]) / s};
  } else if (r[0][0] > r[1][1] && r[0][0] > r[2][2]) {
    const double s = std::sqrt(1.0 + r[0][0] - r[1][1] - r[2][2]) * 2;
    q = {(r[2][1] - r[1][2]) / s, 0.25 * s, (r[0][1] + r[1][0]) / s, (r[0][2] + r[2][0]) / s};
  } else if (r[1][1] > r[2][2]) {
    const double s = std::sqrt(1.0 + r[1][1] - r[0][0] - r[2][2]) * 2;
    q = {(r[0][2] - r[2][0]) / s, (r[0][1] + r[1][0]) / s, 0.25 * s, (r[1][2] + r[2][1]) / s};
  } else {
    const double s = std::sqrt(1.0 + r[2][2] - r[0][0] - r[1][1]) * 2;
    q = {(r[1][0] - r[0][1]) / s, (r[0][2] + r[2][0]) / s, (r[1][2] + r[2][1]) / s, 0.25 * s};
  }
  return QNormalized(q);
}

struct Pose {
  double pos[3] = {0, 0, 0};
  Quat quat;
  double scale[3] = {1, 1, 1};
};

// Decompose a row-vector matrix into translation, rotation and per-axis scale.
Pose Decompose(const Mat& a) {
  Pose p;
  for (int i = 0; i < 3; ++i) p.pos[i] = a.m[12 + i];
  double r[3][3];
  for (int row = 0; row < 3; ++row) {
    double n = std::sqrt(a.m[row*4]*a.m[row*4] + a.m[row*4+1]*a.m[row*4+1] + a.m[row*4+2]*a.m[row*4+2]);
    p.scale[row] = n;
    if (n < 1e-300) n = 1;
    // column convention: R[col][row] = row-vector matrix[row][col]
    for (int col = 0; col < 3; ++col) r[col][row] = a.m[row*4 + col] / n;
  }
  // A mirrored transform (negative determinant) is a reflection along the first axis plus a proper rotation.
  const double det = r[0][0] * (r[1][1] * r[2][2] - r[1][2] * r[2][1]) - r[0][1] * (r[1][0] * r[2][2] - r[1][2] * r[2][0]) +
                     r[0][2] * (r[1][0] * r[2][1] - r[1][1] * r[2][0]);
  if (det < 0) {
    p.scale[0] = -p.scale[0];
    for (int row = 0; row < 3; ++row) r[row][0] = -r[row][0];
  }
  p.quat = QFromRot(r);
  return p;
}

// The frame of a rigid body: `world` without its scale, which goes to *scale.
// MJCF bodies are rigid, so the scale belongs to what they hold.
Mat RigidFrame(const Mat& world, double* scale) {
  const Pose p = Decompose(world);
  bool unit = true;
  for (int i = 0; i < 3; ++i) {
    scale[i] = p.scale[i];
    unit = unit && std::fabs(p.scale[i] - 1) < 1e-6;
  }
  if (unit) {
    scale[0] = scale[1] = scale[2] = 1;
    return world;
  }
  Mat r = Identity();
  for (int row = 0; row < 3; ++row) {
    const double axis[3] = {row == 0 ? 1.0 : 0.0, row == 1 ? 1.0 : 0.0, row == 2 ? 1.0 : 0.0};
    QRotate(p.quat, axis, r.m + row * 4);
    r.m[12 + row] = p.pos[row];
  }
  return r;
}

// ---------------------------------------------------------------- stage model
struct Joint {
  UsdPrim prim;
  std::string type;   // Revolute, Prismatic, Spherical, Fixed, ...
  std::string name;
  int parent = -1;    // body index, -1 = world
  int child = -1;
};

struct Body {
  UsdPrim prim;
  std::string name;
  Mat world = Identity();       // rigid: without `scale`
  double scale[3] = {1, 1, 1};  // of the prim, for the points authored in its space
  std::vector<int> incoming;  // joint indices; several when MJCF joints are stacked on one body
  std::vector<int> children;  // body indices
  std::vector<UsdPrim> geoms;
};

class Exporter {
 public:
  Exporter(const Stage& stage, const MjcfExportOptions& opt, MjcfExportResult* out)
      : stage_(stage), opt_(opt), out_(out) {}

  bool Run(std::string* err) {
    Collect();
    if (bodies_.empty() && world_geoms_.empty()) {
      if (err) *err = "stage has no PhysicsRigidBodyAPI bodies or colliders";
      return false;
    }
    // Everything is written in stage units, which MuJoCo accepts as long as
    // they are consistent; only its default density assumes meters.
    default_density_ = DefaultDensity(stage_, 1000);
    if (default_density_ != 1000)
      Warn(std::string(stage_.GetMeta().metersPerUnit_set ? "the stage is not in meters and kilograms"
                                                           : "metersPerUnit is not authored, which means centimeters") +
           "; the MJCF keeps the stage units (lengths, masses and gravity)");
    BuildTree();
    Emit();
    return true;
  }

 private:
  void Warn(const std::string& w) { out_->warnings.push_back(w); }

  // The MJCF name of a prim: the source name the importer kept as displayName,
  // else the prim name; unique within one MJCF namespace (`used`).
  static std::string SourceName(const UsdPrim& p) {
    const PrimMetadata& meta = p.GetMeta();
    return meta.displayName().empty() ? p.GetName() : meta.displayName();
  }

  std::string Assign(std::set<std::string>* used, const UsdPrim& p) {
    std::string base = SourceName(p), name = base;
    for (int n = 1; !used->insert(name).second; ++n) name = base + "_" + std::to_string(n);
    names_[p.GetPath().str()] = name;
    return name;
  }

  std::string NameFor(const std::string& path) const {
    auto it = names_.find(path);
    return it == names_.end() ? std::string() : it->second;
  }

  // HasAPI knows registered schemas only; NewtonMimicAPI, for one, is not.
  static bool HasApi(const UsdPrim& p, const char* api) {
    if (p.HasAPI(api)) return true;
    const std::vector<std::string> applied = p.GetAppliedSchemas();
    return std::find(applied.begin(), applied.end(), api) != applied.end();
  }

  static bool IsJointType(const std::string& t) {
    return t.size() >= 12 && t.compare(0, 7, "Physics") == 0 &&
           t.compare(t.size() - 5, 5, "Joint") == 0;
  }

  static bool IsGeomType(const std::string& t) {
    return t == "Sphere" || t == "Capsule" || t == "Cylinder" || t == "Cube" || t == "Plane" || t == "Mesh";
  }

  Mat World(const UsdPrim& p) const {
    Mat m = Identity();
    ComputeWorldTransform(stage_, p, m.m);
    return m;
  }

  // Nearest rigid-body ancestor (by prim hierarchy), or -1.
  // Body that owns an affordance: the prim itself when it is a body, else the nearest body ancestor, or -1.
  int AffordanceOwner(const UsdPrim& p) const {
    auto it = body_index_.find(p.GetPath().str());
    return it != body_index_.end() ? it->second : OwnerBody(p);
  }

  // Grasp / handle poses become hidden sites (group 4) on the owning body, so MuJoCo planners can read them.
  void EmitAffordanceSites(int depth, int owner, const Mat& body_world) {
    for (const auto& pr : affordance_prims_) {
      if (AffordanceOwner(pr.first) != owner) continue;
      const std::string pre = "affordance:" + pr.second + ":";
      const std::string type = GetTok(pr.first, (pre + "type").c_str());
      if (type != "grasp" && type != "handle") continue;
      const Value* v = Prop(pr.first, (pre + "pose").c_str());
      const double* pm = v ? v->as_matrix4d() : nullptr;
      if (!pm) continue;
      Mat local;
      std::memcpy(local.m, pm, sizeof local.m);
      Mat rel = Mul(local, World(pr.first));
      Mat inv;
      if (Invert(body_world, &inv)) rel = Mul(rel, inv);
      double width = 0;
      GetNum(pr.first, (pre + "width").c_str(), &width);
      // radius = half the opening width (1 mm when there is none); AffordancesFromSites reads it back
      const double radius = width > 0.0022 ? width / 2 : 0.001;
      std::string base = "aff_" + type + "__" + pr.second, name = base;
      for (int n = 1; !used_site_.insert(name).second; ++n) name = base + "_" + std::to_string(n);
      Line(depth, "<site name=\"" + XmlEscape(name) + "\" type=\"sphere\" size=\"" + F(radius) + "\" group=\"4\"" + PoseAttrs(Decompose(rel)) + "/>");
    }
  }

  int OwnerBody(const UsdPrim& p) const {
    for (UsdPrim a = p.GetParent(); a; a = a.GetParent()) {
      auto it = body_index_.find(a.GetPath().str());
      if (it != body_index_.end()) return it->second;
    }
    return -1;
  }

  void Collect() {
    std::vector<UsdPrim> joints, geoms, actuators, keyframes;
    stage_.TraverseInstanceProxies([&](const UsdPrim& p) {
      const std::string& t = p.GetTypeName();
      for (const std::string& api : p.GetAppliedSchemas())
        if (api.compare(0, 18, "LusdAffordanceAPI:") == 0) affordance_prims_.push_back({p, api.substr(18)});
      if (HasApi(p, "MjcEqualityConnectAPI") || HasApi(p, "MjcEqualityWeldAPI") ||
          HasApi(p, "MjcEqualityJointAPI") || HasApi(p, "MjcEqualityTendonAPI") || HasApi(p, "NewtonMimicAPI"))
        equalities_.push_back(p);
      if (HasApi(p, "PhysicsRigidBodyAPI")) {
        Body b;
        b.prim = p;
        b.name = Assign(&used_body_, p);
        b.world = RigidFrame(World(p), b.scale);
        body_index_[p.GetPath().str()] = static_cast<int>(bodies_.size());
        bodies_.push_back(std::move(b));
        // A rigid body may itself be the shape (a Cube with PhysicsRigidBodyAPI).
        if (IsGeomType(t)) bodies_.back().geoms.push_back(p);
      } else if (IsJointType(t)) {
        joints.push_back(p);
      } else if (IsGeomType(t)) {
        if (HasApi(p, "MjcSiteAPI")) sites_.push_back(p);
        else geoms.push_back(p);
      } else if (t == "MjcActuator") {
        actuators.push_back(p);
      } else if (t == "MjcKeyframe") {
        keyframes.push_back(p);
      } else if (t == "MjcTendon") {
        tendons_.push_back(p);
      } else if (t == "MjcSensor") {
        sensors_.push_back(p);
      } else if (t == "Camera") {
        cameras_.push_back(p);
      } else if (t.size() > 5 && t.compare(t.size() - 5, 5, "Light") == 0 && t != "DomeLight") {
        lights_.push_back(p);
      } else if (p.GetParent() && p.GetParent().GetName() == "Contacts" && !GetTok(p, "mjc:geom1").empty()) {
        pairs_.push_back(p);
      } else if (t == "PhysicsScene" && !scene_) {
        scene_ = p;
      }
      return true;
    });
    for (const UsdPrim& j : joints) {
      // Loop-closing joints that implement a connect/weld equality are constraints, not tree edges.
      if (HasApi(j, "MjcEqualityConnectAPI") || HasApi(j, "MjcEqualityWeldAPI")) continue;
      bool enabled = true;
      if (GetBool(j, "physics:jointEnabled", &enabled) && !enabled) {
        Warn("joint " + SourceName(j) + " is disabled (physics:jointEnabled = false); not exported");
        continue;
      }
      Joint jt;
      jt.prim = j;
      jt.type = j.GetTypeName().substr(7, j.GetTypeName().size() - 12);
      jt.name = SourceName(j);
      auto lookup = [&](const char* rel) {
        auto t = Targets(j, rel);
        if (t.empty()) return -1;
        auto it = body_index_.find(t[0]);
        return it == body_index_.end() ? -1 : it->second;
      };
      jt.parent = lookup("physics:body0");
      jt.child = lookup("physics:body1");
      joints_.push_back(std::move(jt));
    }
    for (const UsdPrim& g : geoms) {
      const int owner = OwnerBody(g);
      if (owner >= 0) bodies_[owner].geoms.push_back(g);
      else world_geoms_.push_back(g);
    }
    actuators_ = std::move(actuators);
    keyframes_ = std::move(keyframes);
  }

  void BuildTree() {
    for (size_t i = 0; i < joints_.size(); ++i) {
      Joint& j = joints_[i];
      if (j.child < 0) {
        Warn("joint " + j.name + " has no rigid-body physics:body1; skipped");
        continue;
      }
      Body& child = bodies_[j.child];
      // Several MJCF joints on one body are stacked between the same body pair in USD.
      if (!child.incoming.empty() && joints_[child.incoming[0]].parent == j.parent) {
        child.incoming.push_back(static_cast<int>(i));
        continue;
      }
      // Joint pointing at an ancestor of its parent (a loop) cannot be a tree edge.
      bool cycle = false;
      for (int a = j.parent; a >= 0;
           a = bodies_[a].incoming.empty() ? -1 : joints_[bodies_[a].incoming[0]].parent)
        if (a == j.child) { cycle = true; break; }
      if (!child.incoming.empty() || cycle) {
        Warn("joint " + j.name + " closes a loop (needs an equality constraint); not exported");
        continue;
      }
      child.incoming.push_back(static_cast<int>(i));
      if (j.parent >= 0) bodies_[j.parent].children.push_back(j.child);
      else roots_.push_back(j.child);
    }
    for (size_t i = 0; i < bodies_.size(); ++i)
      if (bodies_[i].incoming.empty()) roots_.push_back(static_cast<int>(i));
  }

  // ------------------------------------------------------------------- output
  void Line(int depth, const std::string& s) {
    xml_.append(static_cast<size_t>(depth) * 2, ' ');
    xml_ += s;
    xml_ += '\n';
  }

  void Emit() {
    xml_.clear();
    Line(0, "<mujoco model=\"" + XmlEscape(opt_.model_name) + "\">");
    EmitCompilerOptionFlags();
    std::string head;
    std::swap(head, xml_);
    // Names first: tendons, sensors, pairs and equalities refer to bodies, joints, geoms and sites by name.
    for (Joint& j : joints_) j.name = Assign(&used_joint_, j.prim);
    for (const UsdPrim& s : sites_) Assign(&used_site_, s);
    for (Body& b : bodies_)
      for (const UsdPrim& g : b.geoms) NameGeom(g);
    for (const UsdPrim& g : world_geoms_) NameGeom(g);
    for (const UsdPrim& t : tendons_) Assign(&used_tendon_, t);
    for (const UsdPrim& a : actuators_) Assign(&used_act_, a);
    Line(1, "<worldbody>");
    for (const UsdPrim& g : world_geoms_) EmitGeom(2, g, nullptr, Identity());
    for (const UsdPrim& s : sites_) if (OwnerBody(s) < 0) EmitSite(2, s, Identity());
    EmitAffordanceSites(2, -1, Identity());
    for (const UsdPrim& c : cameras_) if (OwnerBody(c) < 0) EmitCamera(2, c, Identity());
    for (const UsdPrim& l : lights_) if (OwnerBody(l) < 0) EmitLight(2, l, Identity());
    for (int r : roots_) EmitBody(2, r, nullptr);
    Line(1, "</worldbody>");
    std::string body_xml;
    std::swap(body_xml, xml_);
    xml_ = head;
    if (!mesh_lines_.empty()) {
      Line(1, "<asset>");
      for (const std::string& m : mesh_lines_) Line(2, m);
      Line(1, "</asset>");
    }
    xml_ += body_xml;
    EmitContact();
    EmitExtension();
    EmitEqualities();
    EmitTendons();
    EmitActuators();
    EmitSensors();
    EmitKeyframes();
    Line(0, "</mujoco>");
    out_->xml = xml_;
    out_->bodies = bodies_.size();
    out_->joints = emitted_joints_;
    out_->geoms = emitted_geoms_;
  }

  void EmitCompilerOptionFlags() {
    std::string compiler = "<compiler angle=\"radian\"";
    if (opt_.write_meshes && !opt_.mesh_dir.empty()) compiler += " meshdir=\"" + XmlEscape(opt_.mesh_dir) + "\"";
    double v = 0;
    source_radians_ = scene_ && GetTok(scene_, "mjc:compiler:angle") == "radian";
    if (scene_) {
      if (GetNum(scene_, "mjc:compiler:boundMass", &v)) compiler += " boundmass=\"" + F(v) + "\"";
      if (GetNum(scene_, "mjc:compiler:boundInertia", &v)) compiler += " boundinertia=\"" + F(v) + "\"";
      if (GetNum(scene_, "mjc:compiler:setTotalMass", &v)) compiler += " settotalmass=\"" + F(v) + "\"";
    }
    Line(1, compiler + "/>");
    if (!scene_) return;
    std::string option = "<option";
    // UsdPhysics fallbacks: a zero direction is the stage's down axis, and a
    // negative (or infinite) magnitude is Earth gravity in stage units.
    const StageMeta& meta = stage_.GetMeta();
    double dir[3] = {0, 0, 0};
    double mag = -1;
    const bool has_dir = Vec(Prop(scene_, "physics:gravityDirection"), 3, dir);
    const bool has_mag = GetNum(scene_, "physics:gravityMagnitude", &mag);
    if (has_dir || has_mag) {
      double length = std::sqrt(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);
      if (!(length > 0) || !std::isfinite(length)) {
        dir[0] = dir[1] = dir[2] = 0;
        const std::string up = meta.upAxis;
        dir[up == "Z" ? 2 : up == "X" ? 0 : 1] = -1;
        length = 1;
      }
      if (!(mag >= 0) || !std::isfinite(mag)) mag = meta.metersPerUnit > 0 ? 9.81 / meta.metersPerUnit : 9.81;
      double g[3];
      for (int i = 0; i < 3; ++i) g[i] = std::fabs(length - 1) > 1e-6 ? dir[i] / length * mag : dir[i] * mag;
      option += " gravity=\"" + Join(g, 3) + "\"";
    }
    if (GetNum(scene_, "mjc:option:timestep", &v)) option += " timestep=\"" + F(v) + "\"";
    else if (GetNum(scene_, "newton:timeStepsPerSecond", &v) && v > 0) option += " timestep=\"" + F(1.0 / v) + "\"";
    for (const char* k : {"impratio", "density", "viscosity", "o_margin", "tolerance", "ls_tolerance",
                          "noslip_tolerance", "ccd_tolerance"})
      if (GetNum(scene_, (std::string("mjc:option:") + k).c_str(), &v)) option += std::string(" ") + k + "=\"" + F(v) + "\"";
    for (const char* k : {"iterations", "ls_iterations", "noslip_iterations", "ccd_iterations"}) {
      if (GetNum(scene_, (std::string("mjc:option:") + k).c_str(), &v)) option += std::string(" ") + k + "=\"" + F(v) + "\"";
      else if (std::strcmp(k, "iterations") == 0 && GetNum(scene_, "newton:maxSolverIterations", &v) && v >= 0)
        option += " iterations=\"" + F(v) + "\"";
    }
    for (const char* k : {"integrator", "cone", "jacobian", "solver"}) {
      std::string t = GetTok(scene_, (std::string("mjc:option:") + k).c_str());
      // MJCF keywords are case sensitive: Euler, RK4, implicit, implicitfast; PGS, CG, Newton.
      static const std::pair<const char*, const char*> kCase[] = {
          {"euler", "Euler"}, {"rk4", "RK4"}, {"pgs", "PGS"}, {"cg", "CG"}, {"newton", "Newton"}};
      std::string lower = t;
      for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      for (const auto& kv : kCase)
        if (lower == kv.first) t = kv.second;
      if (!t.empty()) option += std::string(" ") + k + "=\"" + XmlEscape(t) + "\"";
    }
    double w[3];
    if (Vec(Prop(scene_, "mjc:option:wind"), 3, w)) option += " wind=\"" + Join(w, 3) + "\"";
    if (Vec(Prop(scene_, "mjc:option:magnetic"), 3, w)) option += " magnetic=\"" + Join(w, 3) + "\"";
    std::string flags;
    for (const char* k : {"constraint", "equality", "frictionloss", "limit", "contact", "spring", "damper",
                          "gravity", "clampctrl", "warmstart", "filterparent", "actuation", "refsafe", "sensor",
                          "midphase", "nativeccd", "eulerdamp", "autoreset", "island", "override", "energy",
                          "fwdinv", "invdiscrete", "multiccd"}) {
      bool b;
      if (GetBool(scene_, (std::string("mjc:flag:") + k).c_str(), &b))
        flags += std::string(" ") + k + "=\"" + (b ? "enable" : "disable") + "\"";
    }
    if (option == "<option" && flags.empty()) return;
    if (flags.empty()) Line(1, option + "/>");
    else {
      Line(1, option + ">");
      Line(2, "<flag" + flags + "/>");
      Line(1, "</option>");
    }
    std::string stat;
    for (const char* k : {"meaninertia", "meanmass", "meansize", "extent"})
      if (GetNum(scene_, (std::string("mjc:statistic:") + k).c_str(), &v)) stat += std::string(" ") + k + "=\"" + F(v) + "\"";
    double c[3];
    if (Vec(Prop(scene_, "mjc:statistic:center"), 3, c)) stat += " center=\"" + Join(c, 3) + "\"";
    if (!stat.empty()) Line(1, "<statistic" + stat + "/>");
  }

  std::string PoseAttrs(const Pose& p) const {
    std::string s;
    if (std::fabs(p.pos[0]) + std::fabs(p.pos[1]) + std::fabs(p.pos[2]) > 1e-12) s += " pos=\"" + Join(p.pos, 3, true) + "\"";
    if (std::fabs(p.quat.w - 1) > 1e-12 || std::fabs(p.quat.x) > 1e-12 || std::fabs(p.quat.y) > 1e-12 || std::fabs(p.quat.z) > 1e-12) {
      const double q[4] = {p.quat.w, p.quat.x, p.quat.y, p.quat.z};
      s += " quat=\"" + Join(q, 4, true) + "\"";
    }
    return s;
  }

  void EmitBody(int depth, int index, const Body* parent) {
    const Body& b = bodies_[index];
    Mat rel = b.world;
    if (parent) {
      Mat inv;
      if (Invert(parent->world, &inv)) rel = Mul(b.world, inv);
    }
    const Pose pose = Decompose(rel);
    std::string body_attrs;
    double gravcomp = 0;
    if (GetNum(b.prim, "mjc:gravcomp", &gravcomp) && gravcomp != 0) body_attrs += " gravcomp=\"" + F(gravcomp) + "\"";
    bool kinematic = false;
    if (GetBool(b.prim, "physics:kinematicEnabled", &kinematic) && kinematic) {
      const bool jointed = std::any_of(b.incoming.begin(), b.incoming.end(),
                                       [this](int j) { return joints_[j].type != "Fixed"; });
      if (!parent && !jointed) body_attrs += " mocap=\"true\"";
      else Warn("body " + b.name + " is kinematic but not a jointless child of the world; it cannot be a mocap body");
    }
    Line(depth, "<body name=\"" + XmlEscape(b.name) + "\"" + PoseAttrs(pose) + body_attrs + ">");
    EmitInertial(depth + 1, b);
    EmitJoint(depth + 1, b);
    for (const UsdPrim& g : b.geoms) EmitGeom(depth + 1, g, &b, b.world);
    for (const UsdPrim& site : sites_)
      if (OwnerBody(site) == index) EmitSite(depth + 1, site, b.world);
    EmitAffordanceSites(depth + 1, index, b.world);
    for (const UsdPrim& c : cameras_) if (OwnerBody(c) == index) EmitCamera(depth + 1, c, b.world);
    for (const UsdPrim& l : lights_) if (OwnerBody(l) == index) EmitLight(depth + 1, l, b.world);
    for (int c : b.children) EmitBody(depth + 1, c, &b);
    Line(depth, "</body>");
  }

  void EmitInertial(int depth, const Body& b) {
    double mass = 0;
    if (!GetNum(b.prim, "physics:mass", &mass) || !(mass > 0)) return;
    // The UsdPhysics fallbacks mean "unset": centerOfMass (-inf,-inf,-inf), diagonalInertia (0,0,0), principalAxes (0,0,0,0).
    double com[3] = {0, 0, 0}, di[3] = {0, 0, 0}, q[4] = {1, 0, 0, 0};
    double v3[3];
    if (Vec(Prop(b.prim, "physics:centerOfMass"), 3, v3) && std::isfinite(v3[0]) && std::isfinite(v3[1]) && std::isfinite(v3[2]))
      for (int i = 0; i < 3; ++i) com[i] = v3[i] * b.scale[i];
    const bool have_inertia = Vec(Prop(b.prim, "physics:diagonalInertia"), 3, di) && di[0] >= 0 && di[1] >= 0 && di[2] >= 0 &&
                              di[0] + di[1] + di[2] > 0;
    if (!have_inertia) {
      // MuJoCo rejects an <inertial> without inertia, and a static body never uses it: keep the authored mass and
      // center of mass with a negligible inertia. A moving body in this state needs real inertia authored.
      Line(depth, "<inertial pos=\"" + Join(com, 3) + "\" mass=\"" + F(mass) + "\" diaginertia=\"1e-9 1e-9 1e-9\"/>");
      Warn("body " + b.name + ": mass without diagonalInertia; wrote a negligible placeholder inertia");
      return;
    }
    double pa[4];
    if (Vec(Prop(b.prim, "physics:principalAxes"), 4, pa) && pa[0] * pa[0] + pa[1] * pa[1] + pa[2] * pa[2] + pa[3] * pa[3] > 0)
      for (int i = 0; i < 4; ++i) q[i] = pa[i];
    std::string s = "<inertial pos=\"" + Join(com, 3) + "\" mass=\"" + F(mass) + "\" diaginertia=\"" + Join(di, 3) + "\"";
    // w alone is not enough: in float32 it rounds to 1 for small rotations whose x, y, z still matter
    if (std::fabs(q[0] - 1) > 1e-12 || std::fabs(q[1]) > 1e-12 || std::fabs(q[2]) > 1e-12 || std::fabs(q[3]) > 1e-12)
      s += " quat=\"" + Join(q, 4) + "\"";
    Line(depth, s + "/>");
  }

  void EmitJoint(int depth, const Body& b) {
    if (b.incoming.empty()) {
      bool enabled = true, kinematic = false;
      GetBool(b.prim, "physics:rigidBodyEnabled", &enabled);
      GetBool(b.prim, "physics:kinematicEnabled", &kinematic);
      if (enabled && !kinematic) {
        // <freejoint> takes no dynamics; a free joint with armature / damping needs the <joint type="free"> form
        std::string attrs;
        for (const char* k : {"armature", "damping", "frictionloss", "stiffness"}) {
          double v = 0;
          if (GetNum(b.prim, (std::string("lusd:freeJoint:") + k).c_str(), &v) && v != 0) attrs += std::string(" ") + k + "=\"" + F(v) + "\"";
        }
        const std::string name = "name=\"" + XmlEscape(b.name) + "_free\"";
        Line(depth, attrs.empty() ? "<freejoint " + name + "/>" : "<joint " + name + " type=\"free\"" + attrs + "/>");
        ++emitted_joints_;
      }
      return;
    }
    for (int ji : b.incoming) EmitOneJoint(depth, joints_[ji]);
  }

  // `p` (3 components, in the space of the body prim) in the body's rigid frame.
  static void ScalePoint(const Body& b, double* p) {
    for (int i = 0; i < 3; ++i) p[i] *= b.scale[i];
  }

  // A generic (D6) joint: one MJCF joint per free axis of the joint frame.
  void EmitGenericJoint(int depth, const Joint& j) {
    static const char* const kDof[6] = {"transX", "transY", "transZ", "rotX", "rotY", "rotZ"};
    double pos[3] = {0, 0, 0}, rot[4] = {1, 0, 0, 0};
    Vec(Prop(j.prim, "physics:localPos1"), 3, pos);
    if (j.child >= 0) ScalePoint(bodies_[j.child], pos);
    Vec(Prop(j.prim, "physics:localRot1"), 4, rot);
    const Quat q = QNormalized({rot[0], rot[1], rot[2], rot[3]});
    double lo[6], hi[6];
    std::vector<int> open;
    for (int d = 0; d < 6; ++d) {
      lo[d] = -std::numeric_limits<double>::infinity();
      hi[d] = std::numeric_limits<double>::infinity();
      if (HasApi(j.prim, (std::string("PhysicsLimitAPI:") + kDof[d]).c_str())) {
        GetAuthoredNum(j.prim, (std::string("limit:") + kDof[d] + ":physics:low").c_str(), &lo[d]);
        GetAuthoredNum(j.prim, (std::string("limit:") + kDof[d] + ":physics:high").c_str(), &hi[d]);
      }
      if (lo[d] <= hi[d]) open.push_back(d);  // low > high locks the axis
    }
    for (int d : open) {
      const bool angular = d >= 3;
      double a[3] = {0, 0, 0}, w[3];
      a[d % 3] = 1;
      QRotate(q, a, w);
      std::string name = j.name;
      if (open.size() > 1) {
        const std::string base = j.name + "_" + kDof[d];
        name = base;
        for (int n = 1; !used_joint_.insert(name).second; ++n) name = base + "_" + std::to_string(n);
      }
      std::string s = "<joint name=\"" + XmlEscape(name) + "\" type=\"" + (angular ? "hinge" : "slide") + "\"";
      if (std::fabs(pos[0]) + std::fabs(pos[1]) + std::fabs(pos[2]) > 0) s += " pos=\"" + Join(pos, 3) + "\"";
      s += " axis=\"" + Join(w, 3, true) + "\"";
      if (std::isfinite(lo[d]) && std::isfinite(hi[d])) {
        const double unit = angular ? kPi / 180.0 : 1.0;
        s += " limited=\"true\" range=\"" + F(lo[d] * unit) + " " + F(hi[d] * unit) + "\"";
      } else {
        if (std::isfinite(lo[d]) || std::isfinite(hi[d]))
          Warn("joint " + j.name + ": one-sided limit on " + kDof[d] + " is not exported");
        s += " limited=\"false\"";
      }
      Line(depth, s + "/>");
      ++emitted_joints_;
    }
  }

  void EmitOneJoint(int depth, const Joint& j) {
    if (j.type == "Fixed") return;  // a body with no joint is welded to its parent
    if (j.type.empty()) return EmitGenericJoint(depth, j);
    const char* kind = nullptr;
    if (j.type == "Revolute") kind = "hinge";
    else if (j.type == "Prismatic") kind = "slide";
    else if (j.type == "Spherical") kind = "ball";
    if (!kind) {
      Warn("joint " + j.name + ": " + j.type + " is not exported (no MJCF equivalent); the body is welded");
      return;
    }
    // Anchor and axis in the child body frame.
    double pos[3] = {0, 0, 0}, rot[4] = {1, 0, 0, 0};
    Vec(Prop(j.prim, "physics:localPos1"), 3, pos);
    if (j.child >= 0) ScalePoint(bodies_[j.child], pos);
    Vec(Prop(j.prim, "physics:localRot1"), 4, rot);
    const Quat q = QNormalized({rot[0], rot[1], rot[2], rot[3]});
    std::string s = "<joint name=\"" + XmlEscape(j.name) + "\" type=\"" + kind + "\"";
    if (std::fabs(pos[0]) + std::fabs(pos[1]) + std::fabs(pos[2]) > 0) s += " pos=\"" + Join(pos, 3) + "\"";
    if (std::strcmp(kind, "ball") != 0) {
      const std::string ax = GetTok(j.prim, "physics:axis");
      double a[3] = {1, 0, 0}, w[3];
      if (ax == "Y") a[0] = 0, a[1] = 1;
      else if (ax == "Z") a[0] = 0, a[2] = 1;
      QRotate(q, a, w);
      s += " axis=\"" + Join(w, 3, true) + "\"";
    }
    double lo = 0, hi = 0;
    const bool has_lo = GetNum(j.prim, "physics:lowerLimit", &lo), has_hi = GetNum(j.prim, "physics:upperLimit", &hi);
    // UsdPhysics: a lower limit above the upper one locks the axis.
    if (std::strcmp(kind, "ball") != 0 && has_lo && has_hi && lo > hi) {
      Warn("joint " + j.name + ": its axis is locked (lowerLimit > upperLimit); the body is welded");
      return;
    }
    if (std::strcmp(kind, "ball") == 0) {
      double cone = 0;
      if (GetNum(j.prim, "physics:coneAngle0Limit", &cone) && cone > 0) s += " range=\"0 " + F(cone * kPi / 180.0) + "\"";
    } else if (has_lo && has_hi && std::isfinite(lo) && std::isfinite(hi) && std::fabs(lo) < 1e30 && std::fabs(hi) < 1e30) {
      const double scale = std::strcmp(kind, "hinge") == 0 ? kPi / 180.0 : 1.0;
      // USD stores float degrees: the radian value rounded to float is the one that was authored (1, not 1.000000012)
      auto rounded = [&](double x) { return static_cast<double>(static_cast<float>(x * scale)); };
      s += " limited=\"true\" range=\"" + F(rounded(lo)) + " " + F(rounded(hi)) + "\"";
    } else {
      s += " limited=\"false\"";
    }
    double v = 0;
    const bool hinge = std::strcmp(kind, "hinge") == 0 || std::strcmp(kind, "ball") == 0;
    if (GetNum(j.prim, "mjc:damping", &v) || (GetNum(j.prim, "newton:damping", &v) && ((v *= hinge ? 180.0 / kPi : 1.0), true)))
      if (v != 0) s += " damping=\"" + F(v) + "\"";
    if (GetNum(j.prim, "mjc:armature", &v) || GetNum(j.prim, "newton:armature", &v))
      if (v != 0) s += " armature=\"" + F(v) + "\"";
    if (GetNum(j.prim, "mjc:frictionloss", &v) || GetNum(j.prim, "newton:friction", &v))
      if (v != 0) s += " frictionloss=\"" + F(v) + "\"";
    if (GetNum(j.prim, "mjc:stiffness", &v) && v != 0) s += " stiffness=\"" + F(v) + "\"";
    const std::vector<double> sd = Arr(Prop(j.prim, "mjc:springdamper"));
    if (sd.size() >= 2 && (sd[0] != 0 || sd[1] != 0)) s += " springdamper=\"" + Join(sd.data(), 2) + "\"";
    for (const char* k : {"solreflimit", "solimplimit", "solreffriction", "solimpfriction"}) {
      const std::vector<double> a = Arr(Prop(j.prim, (std::string("mjc:") + k).c_str()));
      if (!a.empty()) s += std::string(" ") + k + "=\"" + Join(a) + "\"";
    }
    for (const char* k : {"margin", "springref", "ref"}) {
      if (!GetNum(j.prim, (std::string("mjc:") + k).c_str(), &v)) continue;
      // The importer keeps ref and springref of a hinge in the source compiler's angle unit (degrees unless the MJCF
      // said angle="radian"); this file is written in radians. margin is a distance for every joint type.
      if (std::strcmp(k, "margin") != 0 && std::strcmp(kind, "hinge") == 0 && !source_radians_)
        v = static_cast<double>(static_cast<float>(v * kPi / 180.0));
      s += std::string(" ") + k + "=\"" + F(v) + "\"";
    }
    if (GetNum(j.prim, "mjc:group", &v) && v != 0) s += " group=\"" + std::to_string(static_cast<int>(v)) + "\"";
    bool agc = false;
    if (GetBool(j.prim, "mjc:actuatorgravcomp", &agc) && agc) s += " actuatorgravcomp=\"true\"";
    // the force the joint's actuators may apply (clamps the sum of actuator forces on it)
    double frc_lo = 0, frc_hi = 0;
    if (GetNum(j.prim, "mjc:actuatorfrcrange:min", &frc_lo) && GetNum(j.prim, "mjc:actuatorfrcrange:max", &frc_hi))
      s += " actuatorfrcrange=\"" + F(frc_lo) + " " + F(frc_hi) + "\"";
    const std::string frc_limited = GetTok(j.prim, "mjc:actuatorfrclimited");
    if (!frc_limited.empty()) s += " actuatorfrclimited=\"" + frc_limited + "\"";
    Line(depth, s + "/>");
    ++emitted_joints_;
  }

  // ---------------------------------------------------------------- geometry
  std::string MeshAsset(const std::string& base, const UsdPrim& prim, const double scale[3]) {
    std::vector<double> pts = Arr(Prop(prim, "points"));
    if (pts.empty()) {
      // point3f[] is not a plain float array: read through the vec3 view
      if (const Value* v = Prop(prim, "points")) {
        if (auto a = v->as_float_array()) pts.assign(a.begin(), a.end());
      }
    }
    std::vector<double> counts = Arr(Prop(prim, "faceVertexCounts"));
    std::vector<double> idx = Arr(Prop(prim, "faceVertexIndices"));
    if (pts.size() < 9 || idx.empty()) return {};
    std::string obj;
    char buf[160];
    for (size_t i = 0; i + 2 < pts.size(); i += 3) {
      std::snprintf(buf, sizeof buf, "v %.9g %.9g %.9g\n", pts[i] * scale[0], pts[i + 1] * scale[1], pts[i + 2] * scale[2]);
      obj += buf;
    }
    size_t at = 0;
    bool any_face = false;
    const bool flip = (scale[0] * scale[1] * scale[2] < 0) != (GetTok(prim, "orientation") == "leftHanded");
    for (double c : counts) {
      const size_t n = phys::FaceCount(c);
      if (n < 3 || at + n > idx.size()) { at += n; continue; }
      bool in_range = true;
      for (size_t k = 0; k < n; ++k) in_range = in_range && phys::FaceIndex(idx[at + k]) < pts.size() / 3;
      if (!in_range) { at += n; continue; }
      any_face = true;
      for (size_t k = 1; k + 1 < n; ++k) {
        const size_t a = static_cast<size_t>(idx[at]) + 1, b = static_cast<size_t>(idx[at + k]) + 1,
                     d = static_cast<size_t>(idx[at + k + 1]) + 1;
        std::snprintf(buf, sizeof buf, flip ? "f %zu %zu %zu\n" : "f %zu %zu %zu\n", a, flip ? d : b, flip ? b : d);
        obj += buf;
      }
      at += n;
    }
    if (!any_face) return {};
    // Visual-only meshes never contribute inertia; "shell" lets MuJoCo accept open or flat meshes that have no volume.
    std::string inertia = GetTok(prim, "mjc:inertia");
    if (!HasApi(prim, "PhysicsCollisionAPI") && (inertia.empty() || inertia == "legacy")) inertia = "shell";
    const std::string key = inertia + "|" + obj;   // the same vertices with another inertia mode are another mesh
    auto it = mesh_by_content_.find(key);
    if (it != mesh_by_content_.end()) return it->second;
    std::string name = base;
    int n = 0;
    while (mesh_names_.count(name)) name = base + "_" + std::to_string(++n);
    mesh_names_.insert(name);
    mesh_by_content_[key] = name;
    out_->meshes.emplace_back(name + ".obj", obj);
    mesh_lines_.push_back("<mesh name=\"" + XmlEscape(name) + "\" file=\"" + XmlEscape(name) + ".obj\"" +
                          (inertia.empty() ? std::string() : " inertia=\"" + XmlEscape(inertia) + "\"") + "/>");
    return name;
  }

  void EmitGeom(int depth, const UsdPrim& g, const Body* body, const Mat& body_world) {
    const std::string& t = g.GetTypeName();
    Mat rel = World(g);
    if (body) {
      Mat inv;
      if (Invert(body_world, &inv)) rel = Mul(rel, inv);
    }
    Pose pose = Decompose(rel);
    const bool collider = HasApi(g, "PhysicsCollisionAPI");
    bool collision_enabled = true;
    GetBool(g, "physics:collisionEnabled", &collision_enabled);
    std::string s = "<geom name=\"" + XmlEscape(NameFor(g.GetPath().str())) + "\"";
    double v = 0;
    std::string size;
    std::string type;
    // The MJCF capsule/cylinder axis is local Z; other USD axes are an extra rotation.
    Quat axis_rot;
    const std::string axis = GetTok(g, "axis");
    if (t == "Capsule" || t == "Cylinder") {
      double r = 1, h = 1;
      GetNum(g, "radius", &r);
      GetNum(g, "height", &h);
      if (axis == "X") axis_rot = QNormalized({std::sqrt(0.5), 0, std::sqrt(0.5), 0});
      else if (axis == "Y") axis_rot = QNormalized({std::sqrt(0.5), -std::sqrt(0.5), 0, 0});
      const double radial = std::max(std::fabs(pose.scale[0]), std::fabs(pose.scale[1]));
      type = t == "Capsule" ? "capsule" : "cylinder";
      size = F(r * radial) + " " + F(h * std::fabs(pose.scale[2]) * 0.5);
    } else if (t == "Sphere") {
      double r = 1;
      GetNum(g, "radius", &r);
      const double sx = std::fabs(pose.scale[0]), sy = std::fabs(pose.scale[1]), sz = std::fabs(pose.scale[2]);
      const double hi = std::max({sx, sy, sz}), lo = std::min({sx, sy, sz});
      if (hi - lo > 1e-6 * hi) {   // a non-uniformly scaled sphere is an ellipsoid
        type = "ellipsoid";
        size = F(r * sx) + " " + F(r * sy) + " " + F(r * sz);
      } else {
        type = "sphere";
        size = F(r * hi);
      }
    } else if (t == "Cube") {
      double sz = 2;
      GetNum(g, "size", &sz);
      type = "box";
      size = F(sz * std::fabs(pose.scale[0]) * 0.5) + " " + F(sz * std::fabs(pose.scale[1]) * 0.5) + " " +
             F(sz * std::fabs(pose.scale[2]) * 0.5);
    } else if (t == "Plane") {
      type = "plane";
      size = "0 0 0.05";  // USD planes are finite patches; MuJoCo's are infinite (size 0)
    } else if (t == "Mesh" && GetTok(g, "mjc:geomType") == "ellipsoid" && Arr(Prop(g, "mjc:geomSize")).size() == 3) {
      // a non-uniform MJCF ellipsoid the importer baked into a mesh: write the ellipsoid back (contacts differ)
      const std::vector<double> radii = Arr(Prop(g, "mjc:geomSize"));
      type = "ellipsoid";
      size = F(radii[0] * std::fabs(pose.scale[0])) + " " + F(radii[1] * std::fabs(pose.scale[1])) + " " +
             F(radii[2] * std::fabs(pose.scale[2]));
    } else if (t == "Mesh") {
      if (!opt_.write_meshes) return;
      std::string base = (body ? body->name + "_" : std::string()) + g.GetName();
      for (char& c : base) if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_') c = '_';
      const std::string mesh = MeshAsset(base, g, pose.scale);
      if (mesh.empty()) { Warn("mesh " + g.GetPath().str() + " has no usable points/faces"); return; }
      type = "mesh";
      s += " mesh=\"" + XmlEscape(mesh) + "\"";
    }
    pose.quat = QMul(pose.quat, axis_rot);
    s += " type=\"" + type + "\"";
    if (!size.empty()) s += " size=\"" + size + "\"";
    s += PoseAttrs(pose);
    int iv = 0;
    int group = 0;
    if (GetNum(g, "mjc:group", &v)) group = static_cast<int>(v);
    if (!collider || !collision_enabled) {
      s += " contype=\"0\" conaffinity=\"0\"";
    } else {
      if (GetNum(g, "mjc:contype", &v)) s += " contype=\"" + std::to_string(iv = static_cast<int>(v)) + "\"";
      if (GetNum(g, "mjc:conaffinity", &v)) s += " conaffinity=\"" + std::to_string(static_cast<int>(v)) + "\"";
      EmitContactAttrs(g, &s);
    }
    if (group != 0) s += " group=\"" + std::to_string(group) + "\"";
    // A geom's own mass or density (MJCF geom mass/density, authored by the importer as PhysicsMassAPI on the shape)
    // decides the inertia MuJoCo computes for a body without an <inertial>.
    if (GetNum(g, "physics:mass", &v) && v > 0) s += " mass=\"" + F(v) + "\"";
    else if (GetAuthoredNum(g, "physics:density", &v) && v >= 0) s += " density=\"" + F(v) + "\"";
    else if (default_density_ != 1000) s += " density=\"" + F(default_density_) + "\"";
    Line(depth, s + "/>");
    ++emitted_geoms_;
  }

  void EmitContactAttrs(const UsdPrim& g, std::string* s) {
    double v = 0;
    if (GetNum(g, "mjc:condim", &v)) *s += " condim=\"" + std::to_string(static_cast<int>(v)) + "\"";
    if (GetNum(g, "mjc:priority", &v)) *s += " priority=\"" + std::to_string(static_cast<int>(v)) + "\"";
    if (GetNum(g, "mjc:solmix", &v)) *s += " solmix=\"" + F(v) + "\"";
    double a[5];
    std::vector<double> sr = Arr(Prop(g, "mjc:solref"));
    if (sr.size() >= 2) *s += " solref=\"" + Join(sr.data(), 2) + "\"";
    std::vector<double> si = Arr(Prop(g, "mjc:solimp"));
    if (si.size() >= 5) *s += " solimp=\"" + Join(si.data(), 5) + "\"";
    (void)a;
    if (GetNum(g, "mjc:margin", &v) || GetNum(g, "newton:contactMargin", &v)) *s += " margin=\"" + F(v) + "\"";
    if (GetNum(g, "mjc:gap", &v) || GetNum(g, "newton:contactGap", &v)) *s += " gap=\"" + F(v) + "\"";
    auto mat = Targets(g, "material:binding:physics");
    if (!mat.empty()) {
      UsdPrim m = stage_.GetPrimAtPath(mat[0]);
      double sliding = 1, torsional = 0.005, rolling = 0.0001;
      bool any = GetNum(m, "physics:dynamicFriction", &sliding);
      any |= GetNum(m, "newton:torsionalFriction", &torsional);
      any |= GetNum(m, "newton:rollingFriction", &rolling);
      if (any) {
        const double f[3] = {sliding, torsional, rolling};
        *s += " friction=\"" + Join(f, 3) + "\"";
      }
    }
  }


  // ------------------------------------------------------------ names, sites
  void NameGeom(const UsdPrim& g) {
    const std::string name = Assign(&used_geom_, g);
    const std::string source = SourceName(g);
    if (!geom_by_source_.count(source)) geom_by_source_[source] = name;  // first one wins for pair lookups
  }

  void EmitSite(int depth, const UsdPrim& site, const Mat& body_world) {
    const std::string& t = site.GetTypeName();
    Mat rel = World(site);
    Mat inv;
    if (Invert(body_world, &inv)) rel = Mul(rel, inv);
    Pose pose = Decompose(rel);
    std::string s = "<site name=\"" + XmlEscape(NameFor(site.GetPath().str())) + "\"";
    double r = 1, h = 1, sz = 2;
    Quat axis_rot;
    if (t == "Sphere") {
      GetNum(site, "radius", &r);
      const double sx = std::fabs(pose.scale[0]), sy = std::fabs(pose.scale[1]), sz3 = std::fabs(pose.scale[2]);
      const double hi = std::max({sx, sy, sz3}), lo = std::min({sx, sy, sz3});
      if (hi - lo > 1e-6 * hi)
        s += " type=\"ellipsoid\" size=\"" + F(r * sx) + " " + F(r * sy) + " " + F(r * sz3) + "\"";
      else
        s += " type=\"sphere\" size=\"" + F(r * hi) + "\"";
    } else if (t == "Capsule" || t == "Cylinder") {
      GetNum(site, "radius", &r);
      GetNum(site, "height", &h);
      const std::string axis = GetTok(site, "axis");
      if (axis == "X") axis_rot = QNormalized({std::sqrt(0.5), 0, std::sqrt(0.5), 0});
      else if (axis == "Y") axis_rot = QNormalized({std::sqrt(0.5), -std::sqrt(0.5), 0, 0});
      s += std::string(" type=\"") + (t == "Capsule" ? "capsule" : "cylinder") + "\" size=\"" +
           F(r * std::max(std::fabs(pose.scale[0]), std::fabs(pose.scale[1]))) + " " +
           F(h * std::fabs(pose.scale[2]) * 0.5) + "\"";
    } else if (t == "Cube") {
      GetNum(site, "size", &sz);
      s += " type=\"box\" size=\"" + F(sz * std::fabs(pose.scale[0]) * 0.5) + " " + F(sz * std::fabs(pose.scale[1]) * 0.5) +
           " " + F(sz * std::fabs(pose.scale[2]) * 0.5) + "\"";
    } else {
      return;
    }
    pose.quat = QMul(pose.quat, axis_rot);
    s += PoseAttrs(pose);
    double g = 0;
    if (GetNum(site, "mjc:group", &g) && g != 0) s += " group=\"" + std::to_string(static_cast<int>(g)) + "\"";
    Line(depth, s + "/>");
  }

  // Pose of a prim relative to the body that owns it (the world for owner -1).
  Mat RelativeTo(const UsdPrim& p, const Mat& body_world) const {
    Mat rel = World(p);
    Mat inv;
    if (Invert(body_world, &inv)) rel = Mul(rel, inv);
    return rel;
  }

  void EmitCamera(int depth, const UsdPrim& cam, const Mat& body_world) {
    const Pose pose = Decompose(RelativeTo(cam, body_world));
    std::string s = "<camera name=\"" + XmlEscape(Assign(&used_cam_, cam)) + "\"" + PoseAttrs(pose);
    double f = 0, ha = 0, va = 0, ho = 0, vo = 0;
    GetNum(cam, "focalLength", &f);
    GetNum(cam, "horizontalAperture", &ha);
    GetNum(cam, "verticalAperture", &va);
    GetNum(cam, "horizontalApertureOffset", &ho);
    GetNum(cam, "verticalApertureOffset", &vo);
    if (GetTok(cam, "projection") == "orthographic") s += " orthographic=\"true\"";
    if (f > 0 && va > 0) {
      if (std::fabs(ha - va) > 1e-6 * va || ho != 0 || vo != 0) {
        // Pinhole camera: the importer folded fx/fy into the apertures (aperture = sensor * 50 / focal) and the
        // principal point into the aperture offsets; the absolute sensor size is not stored, so use 1 unit = 1 mm.
        const double k = 1e-3;
        const double sensor[2] = {ha * k, va * k}, focal[2] = {f * k, f * k}, principal[2] = {ho * k, -vo * k};
        s += " resolution=\"1 1\" sensorsize=\"" + Join(sensor, 2) + "\" focal=\"" + Join(focal, 2) + "\"";
        if (ho != 0 || vo != 0) s += " principal=\"" + Join(principal, 2) + "\"";
      } else {
        s += " fovy=\"" + F(2.0 * std::atan(va / (2.0 * f)) * 180.0 / kPi) + "\"";
      }
    }
    Line(depth, s + "/>");
  }

  void EmitLight(int depth, const UsdPrim& light, const Mat& body_world) {
    const Mat w = RelativeTo(light, body_world);
    const Pose pose = Decompose(w);
    // The importer aligns the light's -Z axis with MuJoCo's dir.
    const double neg_z[3] = {-w.m[8], -w.m[9], -w.m[10]};
    double n = std::sqrt(neg_z[0] * neg_z[0] + neg_z[1] * neg_z[1] + neg_z[2] * neg_z[2]);
    if (n < 1e-12) n = 1;
    const double dir[3] = {neg_z[0] / n, neg_z[1] / n, neg_z[2] / n};
    std::string s = "<light name=\"" + XmlEscape(Assign(&used_light_, light)) + "\" pos=\"" + Join(pose.pos, 3) +
                    "\" dir=\"" + Join(dir, 3) + "\"";
    if (light.GetTypeName() == "DistantLight") s += " directional=\"true\"";
    double c[3];
    if (Vec(Prop(light, "inputs:color"), 3, c)) s += " diffuse=\"" + Join(c, 3) + "\"";
    bool shadow = true;
    if (GetBool(light, "inputs:shadow:enable", &shadow) && !shadow) s += " castshadow=\"false\"";
    double cone = 0;
    if (GetNum(light, "inputs:shaping:cone:angle", &cone) && light.GetTypeName() != "DistantLight")
      s += " cutoff=\"" + F(cone) + "\"";
    Line(depth, s + "/>");
  }

  // ------------------------------------------------------- contacts, excludes
  void EmitContact() {
    std::vector<std::string> lines;
    for (const UsdPrim& p : pairs_) {
      auto lookup = [&](const std::string& source) {
        auto it = geom_by_source_.find(source);
        return it == geom_by_source_.end() ? std::string() : it->second;
      };
      const std::string g1 = lookup(GetTok(p, "mjc:geom1")), g2 = lookup(GetTok(p, "mjc:geom2"));
      if (g1.empty() || g2.empty()) {
        Warn("contact pair " + p.GetName() + ": geom not exported; skipped");
        continue;
      }
      std::string s = "<pair geom1=\"" + XmlEscape(g1) + "\" geom2=\"" + XmlEscape(g2) + "\"";
      double v = 0;
      if (GetNum(p, "mjc:condim", &v)) s += " condim=\"" + std::to_string(static_cast<int>(v)) + "\"";
      if (GetNum(p, "mjc:margin", &v)) s += " margin=\"" + F(v) + "\"";
      if (GetNum(p, "mjc:gap", &v)) s += " gap=\"" + F(v) + "\"";
      for (const char* k : {"friction", "solref", "solimp"}) {
        std::vector<double> a = Arr(Prop(p, (std::string("mjc:") + k).c_str()));
        if (!a.empty()) s += std::string(" ") + k + "=\"" + Join(a) + "\"";
      }
      lines.push_back(s + "/>");
    }
    std::set<std::pair<std::string, std::string>> excluded;
    for (const Body& b : bodies_) {
      for (const std::string& target : Targets(b.prim, "physics:filteredPairs")) {
        // MJCF excludes bodies: a filtered shape stands for the body that has it.
        const UsdPrim p = stage_.GetPrimAtPath(Path(target));
        if (!p) continue;
        const int owner = AffordanceOwner(p);
        const std::string other = owner < 0 ? std::string("world") : bodies_[owner].name;
        if (other == b.name || !excluded.insert(std::minmax(b.name, other)).second) continue;
        lines.push_back("<exclude body1=\"" + XmlEscape(b.name) + "\" body2=\"" + XmlEscape(other) + "\"/>");
      }
    }
    if (lines.empty()) return;
    Line(1, "<contact>");
    for (const std::string& l : lines) Line(2, l);
    Line(1, "</contact>");
  }

  // ---------------------------------------------------------------- equalities
  std::string SolverAttrs(const UsdPrim& p) const {
    std::string s;
    std::vector<double> a = Arr(Prop(p, "mjc:solref"));
    if (a.size() >= 2) s += " solref=\"" + Join(a.data(), 2) + "\"";
    a = Arr(Prop(p, "mjc:solimp"));
    if (a.size() >= 5) s += " solimp=\"" + Join(a.data(), 5) + "\"";
    return s;
  }

  // Exported name of the site whose source (MJCF) name is `source`, or empty.
  std::string ExportedSite(const std::string& source) const {
    if (source.empty()) return {};
    for (const UsdPrim& s : sites_)
      if (SourceName(s) == source) return NameFor(s.GetPath().str());
    return {};
  }

  void EmitEqualities() {
    std::vector<std::string> lines;
    for (const UsdPrim& e : equalities_) {
      const bool connect = HasApi(e, "MjcEqualityConnectAPI"), weld = HasApi(e, "MjcEqualityWeldAPI"),
                 joint_eq = HasApi(e, "MjcEqualityJointAPI") || HasApi(e, "NewtonMimicAPI");
      std::string s;
      bool active = true;
      if (joint_eq) {
        // joint1 follows joint2: q1 = c0 + c1*q2 + c2*q2^2 + ... (MJCF units: radians for hinges)
        const std::string follower = NameFor(e.GetPath().str());
        std::vector<std::string> t = Targets(e, "newton:mimicJoint");
        if (t.empty()) t = Targets(e, "mjc:target");
        const UsdPrim fp = e;
        const bool angular = e.GetTypeName() == "PhysicsRevoluteJoint";
        double c[5] = {0, 1, 0, 0, 0}, v = 0;
        bool have_mj = false;
        for (int i = 0; i < 5; ++i)
          if (GetNum(e, ("mjc:coef" + std::to_string(i)).c_str(), &v)) { c[i] = v; have_mj = true; }
        if (!have_mj || (!Prop(e, "mjc:coef1") && !t.empty())) {
          if (GetNum(e, "newton:mimicCoef0", &v)) c[0] = angular ? v * kPi / 180.0 : v;
          if (GetNum(e, "newton:mimicCoef1", &v)) c[1] = v;
        }
        GetBool(e, "newton:mimicEnabled", &active);
        if (follower.empty()) continue;
        s = "<joint joint1=\"" + XmlEscape(follower) + "\"";
        if (!t.empty()) {
          const std::string leader = NameFor(t[0]);
          if (leader.empty()) { Warn("joint equality on " + follower + ": leader not exported; skipped"); continue; }
          s += " joint2=\"" + XmlEscape(leader) + "\"";
        }
        s += " polycoef=\"" + Join(c, 5) + "\"";
      } else if (connect || weld) {
        std::vector<std::string> t0 = Targets(e, "physics:body0"), t1 = Targets(e, "physics:body1");
        if (e.GetTypeName() == "Xform") {  // record form: mjc:target lists the two bodies
          std::vector<std::string> mt = Targets(e, "mjc:target");
          t0.clear(); t1.clear();
          if (!mt.empty()) t0.push_back(mt[0]);
          if (mt.size() > 1) t1.push_back(mt[1]);
        }
        const std::string b1 = t0.empty() ? std::string() : NameFor(t0[0]),
                          b2 = t1.empty() ? std::string() : NameFor(t1[0]);
        if (b2.empty() && b1.empty()) { Warn("equality " + e.GetName() + ": bodies not exported; skipped"); continue; }
        double a[3] = {0, 0, 0};
        s = std::string(weld ? "<weld" : "<connect");
        const std::string site1 = ExportedSite(GetTok(e, "lusd:equalitySite1")), site2 = ExportedSite(GetTok(e, "lusd:equalitySite2"));
        if (!site1.empty() && !site2.empty()) {
          s += " site1=\"" + XmlEscape(site1) + "\" site2=\"" + XmlEscape(site2) + "\"";
          double ts = 0;
          if (weld && GetNum(e, "mjc:torqueScale", &ts)) s += " torquescale=\"" + F(ts) + "\"";
          GetBool(e, "physics:jointEnabled", &active);
        } else if (e.GetTypeName() == "Xform") {
          std::vector<double> anchor = Arr(Prop(e, "mjc:anchor"));
          if (anchor.size() >= 3) { a[0] = anchor[0]; a[1] = anchor[1]; a[2] = anchor[2]; }
          s += " body1=\"" + XmlEscape(b1) + "\"";
          if (!b2.empty()) s += " body2=\"" + XmlEscape(b2) + "\"";
          if (std::fabs(a[0]) + std::fabs(a[1]) + std::fabs(a[2]) > 0) s += " anchor=\"" + Join(a, 3) + "\"";
        } else {
          // Loop-closing joint: localPos0/localRot0 is the frame in body0, localPos1/localRot1 in body1.
          double p0[3] = {0, 0, 0}, p1[3] = {0, 0, 0}, r0[4] = {1, 0, 0, 0}, r1[4] = {1, 0, 0, 0};
          Vec(Prop(e, "physics:localPos0"), 3, p0);
          Vec(Prop(e, "physics:localPos1"), 3, p1);
          const auto scale_anchor = [this](const auto& targets, double* p) {
            if (targets.empty()) return;
            auto it = body_index_.find(targets.front());
            if (it != body_index_.end()) ScalePoint(bodies_[it->second], p);
          };
          scale_anchor(t0, p0);
          scale_anchor(t1, p1);
          Vec(Prop(e, "physics:localRot0"), 4, r0);
          Vec(Prop(e, "physics:localRot1"), 4, r1);
          if (t0.empty()) {  // body0 is the world: body1 is the only body
            s += " body1=\"" + XmlEscape(b2) + "\"";
            a[0] = p1[0]; a[1] = p1[1]; a[2] = p1[2];
            if (connect) s += " anchor=\"" + Join(a, 3) + "\"";
          } else {
            s += " body1=\"" + XmlEscape(b1) + "\" body2=\"" + XmlEscape(b2) + "\"";
            if (connect) {
              s += " anchor=\"" + Join(p0, 3) + "\"";
            } else {
              // weld: anchor in body2, relpose = pose of body2 in body1 when the two frames coincide.
              s += " anchor=\"" + Join(p1, 3) + "\"";
              const Quat q0 = QNormalized({r0[0], r0[1], r0[2], r0[3]}), q1 = QNormalized({r1[0], r1[1], r1[2], r1[3]});
              const Quat q1_inv{q1.w, -q1.x, -q1.y, -q1.z};
              const Quat rel = QMul(q0, q1_inv);   // body2 orientation in body1
              double off[3], pos[3];
              QRotate(rel, p1, off);
              for (int i = 0; i < 3; ++i) pos[i] = p0[i] - off[i];
              const double relpose[7] = {pos[0], pos[1], pos[2], rel.w, rel.x, rel.y, rel.z};
              s += " relpose=\"" + Join(relpose, 7) + "\"";
              double ts = 0;
              if (GetNum(e, "mjc:torqueScale", &ts)) s += " torquescale=\"" + F(ts) + "\"";
            }
          }
          bool enabled = true;
          if (GetBool(e, "physics:jointEnabled", &enabled)) active = enabled;
        }
        if (e.GetTypeName() == "Xform") {
          double ts = 0;
          if (weld && GetNum(e, "mjc:torqueScale", &ts)) s += " torquescale=\"" + F(ts) + "\"";
        }
      } else {
        Warn("equality " + e.GetName() + ": tendon equalities are not exported");
        continue;
      }
      s += SolverAttrs(e);
      if (!active) s += " active=\"false\"";
      lines.push_back(s + "/>");
    }
    if (lines.empty()) return;
    Line(1, "<equality>");
    for (const std::string& l : lines) Line(2, l);
    Line(1, "</equality>");
  }

  // ------------------------------------------------------------------ tendons
  void EmitTendons() {
    if (tendons_.empty()) return;
    Line(1, "<tendon>");
    for (const UsdPrim& t : tendons_) {
      const std::string kind = GetTok(t, "mjc:type");
      const std::string name = NameFor(t.GetPath().str());
      std::string head = "name=\"" + XmlEscape(name) + "\"";
      double v = 0, lo = 0, hi = 0;
      for (const char* k : {"stiffness", "damping", "frictionloss", "margin", "armature", "width"})
        if (GetNum(t, (std::string("mjc:") + k).c_str(), &v)) head += std::string(" ") + k + "=\"" + F(v) + "\"";
      if (GetNum(t, "mjc:range:min", &lo) && GetNum(t, "mjc:range:max", &hi)) {
        const std::string limited = GetTok(t, "mjc:limited");
        head += " range=\"" + F(lo) + " " + F(hi) + "\"";
        if (!limited.empty()) head += " limited=\"" + limited + "\"";
      } else {
        const std::string limited = GetTok(t, "mjc:limited");
        if (!limited.empty()) head += " limited=\"" + limited + "\"";
      }
      if (GetNum(t, "mjc:actuatorfrcrange:min", &lo) && GetNum(t, "mjc:actuatorfrcrange:max", &hi))
        head += " actuatorfrcrange=\"" + F(lo) + " " + F(hi) + "\"";
      for (const char* k : {"springlength", "solreflimit", "solimplimit", "solreffriction", "solimpfriction"}) {
        std::vector<double> a = Arr(Prop(t, (std::string("mjc:") + k).c_str()));
        if (!a.empty()) head += std::string(" ") + k + "=\"" + Join(a) + "\"";
      }
      if (GetNum(t, "mjc:group", &v) && v != 0) head += " group=\"" + std::to_string(static_cast<int>(v)) + "\"";
      const std::vector<std::string> targets = Targets(t, "mjc:path");
      std::vector<double> coef = Arr(Prop(t, "mjc:path:coef"));
      if (kind == "fixed") {
        Line(2, "<fixed " + head + ">");
        for (size_t i = 0; i < targets.size(); ++i) {
          const std::string j = NameFor(targets[i]);
          if (j.empty()) continue;
          Line(3, "<joint joint=\"" + XmlEscape(j) + "\" coef=\"" + F(i < coef.size() ? coef[i] : 1.0) + "\"/>");
        }
        Line(2, "</fixed>");
      } else {
        // Spatial: ordered waypoints index the unique target list; segments > 0 start after a pulley.
        std::vector<double> indices = Arr(Prop(t, "mjc:path:indices")), segments = Arr(Prop(t, "mjc:path:segments")),
                            divisors = Arr(Prop(t, "mjc:path:divisors")), side_idx = Arr(Prop(t, "mjc:sideSites:indices"));
        const std::vector<std::string> sides = Targets(t, "mjc:sideSites");
        const size_t n = indices.empty() ? targets.size() : indices.size();
        Line(2, "<spatial " + head + ">");
        double segment = 0;
        for (size_t k = 0; k < n; ++k) {
          const size_t ti = indices.empty() ? k : static_cast<size_t>(indices[k]);
          if (ti >= targets.size()) continue;
          if (k < segments.size() && segments[k] > segment) {
            segment = segments[k];
            const size_t di = static_cast<size_t>(segment);
            Line(3, "<pulley divisor=\"" + F(di < divisors.size() ? divisors[di] : 1.0) + "\"/>");
          }
          const std::string target = NameFor(targets[ti]);
          if (target.empty()) continue;
          const UsdPrim tp = stage_.GetPrimAtPath(targets[ti]);
          if (tp && HasApi(tp, "MjcSiteAPI")) {
            Line(3, "<site site=\"" + XmlEscape(target) + "\"/>");
          } else {
            std::string e = "<geom geom=\"" + XmlEscape(target) + "\"";
            if (k < side_idx.size() && side_idx[k] >= 0 && static_cast<size_t>(side_idx[k]) < sides.size()) {
              const std::string side = NameFor(sides[static_cast<size_t>(side_idx[k])]);
              if (!side.empty()) e += " sidesite=\"" + XmlEscape(side) + "\"";
            }
            Line(3, e + "/>");
          }
        }
        Line(2, "</spatial>");
      }
    }
    Line(1, "</tendon>");
  }

  // ------------------------------------------------------------------ sensors
  void EmitSensors() {
    if (sensors_.empty()) return;
    std::vector<std::string> lines;
    for (const UsdPrim& sp : sensors_) {
      const std::string type = GetTok(sp, "mjc:type");
      if (type.empty()) continue;
      const std::string objtype = GetTok(sp, "mjc:objtype"), objname = GetTok(sp, "mjc:objname");
      const std::string reftype = GetTok(sp, "mjc:reftype"), refname = GetTok(sp, "mjc:refname");
      std::string s = "<" + type + " name=\"" + XmlEscape(Assign(&used_sensor_, sp)) + "\"";
      const bool frame = type.compare(0, 5, "frame") == 0 || type == "user" || type == "plugin";
      if (frame) {
        if (!objtype.empty()) s += " objtype=\"" + objtype + "\" objname=\"" + XmlEscape(objname) + "\"";
        if (!reftype.empty()) s += " reftype=\"" + reftype + "\" refname=\"" + XmlEscape(refname) + "\"";
      } else if (!objtype.empty()) {
        s += " " + objtype + "=\"" + XmlEscape(objname) + "\"";
      }
      double v = 0;
      if (GetNum(sp, "mjc:cutoff", &v)) s += " cutoff=\"" + F(v) + "\"";
      if (GetNum(sp, "mjc:noise", &v)) s += " noise=\"" + F(v) + "\"";
      std::vector<double> user = Arr(Prop(sp, "mjc:user"));
      if (!user.empty()) s += " user=\"" + Join(user) + "\"";
      lines.push_back(s + "/>");
    }
    Line(1, "<sensor>");
    for (const std::string& l : lines) Line(2, l);
    Line(1, "</sensor>");
  }

  // --------------------------------------------------------------- actuators
  std::string JointNameFor(const std::string& path) const {
    UsdPrim p = stage_.GetPrimAtPath(path);
    return p ? p.GetName() : std::string();
  }

  // <extension>: plugin instances and their config, authored as tokens on /World/MjcPlugins
  // (mjc:plugin:<instance>:plugin = id, mjc:plugin:<instance>:config:<key> = value).
  void EmitExtension() {
    UsdPrim holder;
    stage_.TraverseInstanceProxies([&](const UsdPrim& p) {
      if (!holder && p.GetName() == "MjcPlugins") holder = p;
      return true;
    });
    if (!holder) return;
    std::vector<std::string> order;  // plugin ids, first appearance
    std::map<std::string, std::vector<std::string>> instances;  // plugin id -> instance names
    std::map<std::string, std::vector<std::pair<std::string, std::string>>> config;  // instance -> (key, value)
    std::map<std::string, std::string> plugin_of;
    const std::string prefix = "mjc:plugin:";
    for (const std::string& prop : holder.GetPropertyNames()) {
      if (prop.compare(0, prefix.size(), prefix) != 0) continue;
      const std::string rest = prop.substr(prefix.size());
      const size_t colon = rest.find(':');
      if (colon == std::string::npos) continue;
      const std::string inst = rest.substr(0, colon), what = rest.substr(colon + 1);
      const std::string value = GetTok(holder, prop.c_str());
      if (what == "plugin") plugin_of[inst] = value;
      else if (what.compare(0, 7, "config:") == 0) config[inst].emplace_back(what.substr(7), value);
    }
    for (const auto& kv : plugin_of) {
      if (!instances.count(kv.second)) order.push_back(kv.second);
      instances[kv.second].push_back(kv.first);
    }
    if (order.empty()) return;
    Line(1, "<extension>");
    for (const std::string& id : order) {
      Line(2, "<plugin plugin=\"" + XmlEscape(id) + "\">");
      for (const std::string& inst : instances[id]) {
        Line(3, "<instance name=\"" + XmlEscape(inst) + "\">");
        for (const auto& kv : config[inst])
          Line(4, "<config key=\"" + XmlEscape(kv.first) + "\" value=\"" + XmlEscape(kv.second) + "\"/>");
        Line(3, "</instance>");
      }
      Line(2, "</plugin>");
    }
    Line(1, "</extension>");
  }

  void EmitActuators() {
    std::string lines;
    for (const UsdPrim& a : actuators_) {
      auto tg = Targets(a, "mjc:target");
      if (tg.empty()) continue;
      const UsdPrim target = stage_.GetPrimAtPath(tg[0]);
      // Transmission: joint, tendon, site (with optional refsite / slidersite) or body (adhesion).
      std::string transmission = "joint";
      if (target && target.GetTypeName() == "MjcTendon") transmission = "tendon";
      else if (target && HasApi(target, "MjcSiteAPI")) transmission = "site";
      else if (target && body_index_.count(target.GetPath().str())) transmission = "body";
      else if (!target || !IsJointType(target.GetTypeName())) {
        Warn("actuator " + a.GetName() + ": unsupported transmission target; skipped");
        continue;
      }
      const std::string joint = NameFor(target.GetPath().str());
      if (joint.empty()) {
        Warn("actuator " + a.GetName() + ": transmission target was not exported; skipped");
        continue;
      }
      std::string extra_target;
      for (const char* rel : {"mjc:refSite", "mjc:sliderSite"}) {
        auto r = Targets(a, rel);
        if (!r.empty() && !NameFor(r[0]).empty())
          extra_target += std::string(" ") + (std::strcmp(rel, "mjc:refSite") == 0 ? "refsite" : "slidersite") + "=\"" +
                          XmlEscape(NameFor(r[0])) + "\"";
      }
      std::string s;
      std::vector<double> gain = Arr(Prop(a, "mjc:gainPrm")), bias = Arr(Prop(a, "mjc:biasPrm")),
                          dyn = Arr(Prop(a, "mjc:dynPrm")), gear = Arr(Prop(a, "mjc:gear"));
      const std::string gain_type = GetTok(a, "mjc:gainType"), bias_type = GetTok(a, "mjc:biasType"),
                        dyn_type = GetTok(a, "mjc:dynType");
      const bool dampratio = bias_type == "affine" && gain_type != "affine" && bias.size() > 2 && bias[2] > 0 &&
                             !gain.empty();
      const std::string name = " name=\"" + XmlEscape(NameFor(a.GetPath().str())) + "\" " + transmission + "=\"" +
                               XmlEscape(joint) + "\"" + extra_target;
      const std::string plugin_id = GetTok(a, "mjc:plugin"), plugin_instance = GetTok(a, "mjc:instance");
      if (!plugin_id.empty()) {
        // actuator implemented by a MuJoCo plugin (e.g. mujoco.pid); its instance config goes into <extension>
        s = "<plugin" + name + " plugin=\"" + XmlEscape(plugin_id) + "\"";
        if (!plugin_instance.empty()) s += " instance=\"" + XmlEscape(plugin_instance) + "\"";
        if (!dyn_type.empty() && dyn_type != "none") s += " dyntype=\"" + dyn_type + "\"";
        if (!dyn.empty() && dyn_type != "none" && !dyn_type.empty()) s += " dynprm=\"" + Join(dyn) + "\"";
      } else if (dampratio) {
        s = "<position" + name + " kp=\"" + F(gain[0]) + "\" dampratio=\"" + F(bias[2]) + "\"";
      } else {
        s = "<general" + name;
        if (!gain_type.empty() && gain_type != "fixed") s += " gaintype=\"" + gain_type + "\"";
        if (!bias_type.empty() && bias_type != "none") s += " biastype=\"" + bias_type + "\"";
        if (!dyn_type.empty() && dyn_type != "none") s += " dyntype=\"" + dyn_type + "\"";
        if (!gain.empty()) s += " gainprm=\"" + Join(gain) + "\"";
        if (!bias.empty()) s += " biasprm=\"" + Join(bias) + "\"";
        if (!dyn.empty() && dyn_type != "none" && !dyn_type.empty()) s += " dynprm=\"" + Join(dyn) + "\"";
      }
      double lo = 0, hi = 0, inherit = 0, v = 0;
      auto range = [&](const char* key, const char* limited_key, const char* attr, const char* limited_attr) {
        const std::string kmin = std::string("mjc:") + key + ":min", kmax = std::string("mjc:") + key + ":max";
        const bool have = GetNum(a, kmin.c_str(), &lo) && GetNum(a, kmax.c_str(), &hi);
        const std::string tok = limited_key ? GetTok(a, (std::string("mjc:") + limited_key).c_str()) : std::string();
        if (have) s += std::string(" ") + attr + "=\"" + F(lo) + " " + F(hi) + "\"";
        if (limited_attr && !tok.empty() && tok != "auto") s += std::string(" ") + limited_attr + "=\"" + tok + "\"";
        return have;
      };
      const bool has_ctrl = range("ctrlRange", "ctrlLimited", "ctrlrange", "ctrllimited");
      if (!has_ctrl && GetNum(a, "mjc:inheritRange", &inherit)) s += " inheritrange=\"" + F(inherit) + "\"";
      range("forceRange", "forceLimited", "forcerange", "forcelimited");
      range("actRange", "actLimited", "actrange", "actlimited");
      range("lengthRange", nullptr, "lengthrange", nullptr);
      if (GetNum(a, "mjc:group", &v)) s += " group=\"" + std::to_string(static_cast<int>(v)) + "\"";
      if (GetNum(a, "mjc:actDim", &v)) s += " actdim=\"" + std::to_string(static_cast<int>(v)) + "\"";
      if (GetNum(a, "mjc:crankLength", &v)) s += " cranklength=\"" + F(v) + "\"";
      bool flag = false;
      if (GetBool(a, "mjc:actEarly", &flag)) s += std::string(" actearly=\"") + (flag ? "true" : "false") + "\"";
      if (GetBool(a, "mjc:jointInParent", &flag)) s += std::string(" jointinparent=\"") + (flag ? "true" : "false") + "\"";
      if (!gear.empty() && !(gear[0] == 1 && std::all_of(gear.begin() + 1, gear.end(), [](double x) { return x == 0; })))
        s += " gear=\"" + Join(gear) + "\"";
      lines += "    " + s + "/>\n";
      ++out_->actuators;
    }
    if (lines.empty()) return;
    Line(1, "<actuator>");
    xml_ += lines;
    Line(1, "</actuator>");
  }

  void EmitKeyframes() {
    if (keyframes_.empty()) return;
    Line(1, "<keyframe>");
    for (const UsdPrim& k : keyframes_) {
      std::string s = "<key name=\"" + XmlEscape(SourceName(k)) + "\"";
      for (const char* a : {"qpos", "qvel", "act", "ctrl", "mpos", "mquat"}) {
        std::vector<double> v = Arr(Prop(k, (std::string("mjc:") + a).c_str()));
        if (!v.empty()) s += std::string(" ") + a + "=\"" + Join(v) + "\"";
      }
      Line(2, s + "/>");
    }
    Line(1, "</keyframe>");
  }

  const Stage& stage_;
  MjcfExportOptions opt_;
  MjcfExportResult* out_;
  UsdPrim scene_;
  double default_density_ = 1000;  // of geoms without one, in stage units
  bool source_radians_ = false;  // mjc:compiler:angle = "radian" on the PhysicsScene
  std::vector<Body> bodies_;
  std::vector<Joint> joints_;
  std::vector<int> roots_;
  std::vector<UsdPrim> world_geoms_, actuators_, keyframes_;
  std::unordered_map<std::string, int> body_index_;
  std::unordered_map<std::string, std::string> names_;   // prim path -> emitted MJCF name
  std::set<std::string> used_body_, used_joint_, used_geom_, used_site_, used_tendon_, used_act_, used_sensor_,
      used_eq_, used_cam_, used_light_;
  std::map<std::string, std::string> geom_by_source_;    // source geom name -> emitted name
  std::vector<std::pair<UsdPrim, std::string>> affordance_prims_;
  std::vector<UsdPrim> sites_, tendons_, sensors_, pairs_, cameras_, lights_, equalities_;
  std::map<std::string, std::string> mesh_by_content_;
  std::set<std::string> mesh_names_;
  std::vector<std::string> mesh_lines_;
  std::string xml_;
  size_t emitted_joints_ = 0, emitted_geoms_ = 0;
};

}  // namespace

bool ExportMjcf(const Stage& stage, const MjcfExportOptions& options, MjcfExportResult* out,
                std::string* err) {
  if (!out) {
    if (err) *err = "null result";
    return false;
  }
  *out = MjcfExportResult{};
  Exporter e(stage, options, out);
  return e.Run(err);
}

}  // namespace tydra
}  // namespace lightusd
