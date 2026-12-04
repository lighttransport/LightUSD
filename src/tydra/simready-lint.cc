// SPDX-License-Identifier: Apache-2.0
//
// Sim-readiness linter. See simready-lint.hh.
#include "tydra/simready-lint.hh"
#include "tydra/affordance.hh"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <numeric>
#include <set>
#include <unordered_map>

#include "tydra/stage-physics-util.hh"

namespace lightusd {
namespace tydra {
namespace {

using namespace phys;

constexpr double kPi = 3.14159265358979323846;

bool IsJointType(const std::string& t) {
  return t.size() >= 12 && t.compare(0, 7, "Physics") == 0 && t.compare(t.size() - 5, 5, "Joint") == 0;
}

bool IsShapeType(const std::string& t) {
  return t == "Sphere" || t == "Capsule" || t == "Cylinder" || t == "Cube" || t == "Plane" || t == "Mesh";
}

// path `a` is `b` or an ancestor of `b`
bool AncestorOrSelf(const std::string& a, const std::string& b) {
  return b.compare(0, a.size(), a) == 0 && (b.size() == a.size() || b[a.size()] == '/');
}

struct Vec3 { double v[3] = {0, 0, 0}; };

Vec3 Transform(const Mat& m, double x, double y, double z) {
  Vec3 r;
  for (int c = 0; c < 3; ++c) r.v[c] = x * m.m[c] + y * m.m[4 + c] + z * m.m[8 + c] + m.m[12 + c];
  return r;
}

void RowScales(const Mat& m, double s[3]) {
  for (int r = 0; r < 3; ++r)
    s[r] = std::sqrt(m.m[r * 4] * m.m[r * 4] + m.m[r * 4 + 1] * m.m[r * 4 + 1] + m.m[r * 4 + 2] * m.m[r * 4 + 2]);
}

double Det3(const Mat& m) {
  return m.m[0] * (m.m[5] * m.m[10] - m.m[6] * m.m[9]) - m.m[1] * (m.m[4] * m.m[10] - m.m[6] * m.m[8]) +
         m.m[2] * (m.m[4] * m.m[9] - m.m[5] * m.m[8]);
}

struct Aabb {
  double lo[3] = {1e300, 1e300, 1e300}, hi[3] = {-1e300, -1e300, -1e300};
  bool valid = false;
  void Add(const Vec3& p) {
    valid = true;
    for (int i = 0; i < 3; ++i) lo[i] = std::min(lo[i], p.v[i]), hi[i] = std::max(hi[i], p.v[i]);
  }
};

bool Overlap(const Aabb& a, const Aabb& b) {
  if (!a.valid || !b.valid) return false;
  for (int i = 0; i < 3; ++i)
    if (a.hi[i] < b.lo[i] || b.hi[i] < a.lo[i]) return false;
  return true;
}

struct MeshData {
  std::vector<double> pts;      // local x y z
  std::vector<size_t> tris;     // triangulated local indices, 3 per triangle
};

MeshData ReadMesh(const UsdPrim& prim) {
  MeshData m;
  const Value* pv = Prop(prim, "points");
  if (pv) {
    if (auto a = pv->as_float_array()) m.pts.assign(a.begin(), a.end());
    else m.pts = Arr(pv);
  }
  const std::vector<double> counts = Arr(Prop(prim, "faceVertexCounts"));
  const std::vector<double> idx = Arr(Prop(prim, "faceVertexIndices"));
  const size_t n = m.pts.size() / 3;
  size_t at = 0;
  for (double c : counts) {
    const size_t k = static_cast<size_t>(c);
    if (k >= 3 && at + k <= idx.size()) {
      bool ok = true;
      for (size_t i = 0; i < k; ++i) ok = ok && idx[at + i] >= 0 && static_cast<size_t>(idx[at + i]) < n;
      if (ok)
        for (size_t i = 1; i + 1 < k; ++i) {
          m.tris.push_back(static_cast<size_t>(idx[at]));
          m.tris.push_back(static_cast<size_t>(idx[at + i]));
          m.tris.push_back(static_cast<size_t>(idx[at + i + 1]));
        }
    }
    at += k;
  }
  return m;
}

// Every directed edge has its reverse: the surface is a closed (watertight, consistently wound) manifold.
bool Closed(const MeshData& m) {
  if (m.tris.empty()) return false;
  std::unordered_map<uint64_t, int> edges;
  for (size_t t = 0; t < m.tris.size(); t += 3)
    for (int e = 0; e < 3; ++e) {
      const uint64_t a = m.tris[t + e], b = m.tris[t + (e + 1) % 3];
      ++edges[(a << 32) | b];
    }
  for (const auto& kv : edges) {
    const uint64_t a = kv.first >> 32, b = kv.first & 0xffffffffu;
    auto it = edges.find((b << 32) | a);
    if (it == edges.end() || it->second != kv.second) return false;
  }
  return true;
}

struct Collider {
  UsdPrim prim;
  int body = -1;
  Mat world = Identity();
};

struct Body {
  UsdPrim prim;
  std::string path;
  bool dynamic = true;
  bool has_mass = false;
  double mass = 0;
  std::vector<int> colliders;
};

struct JointInfo {
  UsdPrim prim;
  std::string type;
  int b0 = -1, b1 = -1;
  bool equality = false;
  bool has0 = false, has1 = false;  // the relationship is authored (b0/b1 < 0 then means it is not a rigid body)
};

class Linter {
 public:
  Linter(const Stage& stage, const SimReadyOptions& opt, SimReadyReport* out) : stage_(stage), opt_(opt), out_(out) {}

  void Run() {
    Collect();
    CheckStage();
    CheckBodies();
    CheckJoints();
    CheckArticulations();
    CheckColliders();
    CheckAdjacent();
    if (opt_.check_affordances) CheckAffordances();
    Score();
  }

 private:
  void Add(const char* rule, LintSeverity sev, const std::string& path, const std::string& msg) {
    out_->issues.push_back({rule, sev, path, msg});
  }

  Mat World(const UsdPrim& p) const {
    Mat m = Identity();
    ComputeWorldTransform(stage_, p, m.m);
    return m;
  }

  int OwnerBody(const UsdPrim& p) const {
    for (UsdPrim a = p; a; a = a.GetParent()) {
      auto it = body_index_.find(a.GetPath().str());
      if (it != body_index_.end()) return it->second;
    }
    return -1;
  }

  void CheckAffordances() {
    AffordanceReport rep;
    std::string e;
    if (!ValidateAffordances(stage_, AffordanceOptions(), &rep, &e)) return;
    for (const AffordanceIssue& i : rep.issues)
      Add("simready.affordance.invalid", i.error ? LintSeverity::Error : LintSeverity::Warning, i.path, i.rule + ": " + i.message);
    std::set<std::string> grasp_bodies;
    for (const Affordance& a : rep.affordances)
      if (a.type == "grasp" && !a.owner_body.empty()) grasp_bodies.insert(a.owner_body);
    for (const Body& b : bodies_)
      if (b.dynamic && b.has_mass && b.mass <= opt_.max_graspable_mass && !b.colliders.empty() && !grasp_bodies.count(b.path))
        Add("simready.affordance.missing", LintSeverity::Info, b.path,
            "light dynamic body (" + std::to_string(b.mass) + " kg) has no grasp affordance; add one with usd-affordance");
  }

  void Collect() {
    std::vector<UsdPrim> joints, shapes;
    stage_.TraverseInstanceProxies([&](const UsdPrim& p) {
      const std::string& t = p.GetTypeName();
      if (p.HasAPI("PhysicsRigidBodyAPI")) {
        Body b;
        b.prim = p;
        b.path = p.GetPath().str();
        bool enabled = true, kinematic = false;
        GetBool(p, "physics:rigidBodyEnabled", &enabled);
        GetBool(p, "physics:kinematicEnabled", &kinematic);
        b.dynamic = enabled && !kinematic;
        double mass = 0;
        b.has_mass = GetNum(p, "physics:mass", &mass) && mass != 0;
        b.mass = mass;
        body_index_[b.path] = static_cast<int>(bodies_.size());
        bodies_.push_back(std::move(b));
      }
      if (p.HasAPI("PhysicsArticulationRootAPI")) roots_.push_back(p.GetPath().str());
      if (t == "PhysicsScene") scenes_.push_back(p);
      if (IsJointType(t)) joints.push_back(p);
      if (IsShapeType(t) && p.HasAPI("PhysicsCollisionAPI")) shapes.push_back(p);
      if (t == "MjcActuator") ++actuators_;
      for (const std::string& api : p.GetAppliedSchemas())
        if (api.compare(0, 16, "PhysicsDriveAPI:") == 0) ++drives_;
      return true;
    });
    for (const UsdPrim& s : shapes) {
      Collider c;
      c.prim = s;
      c.body = OwnerBody(s);
      c.world = World(s);
      if (c.body >= 0) bodies_[c.body].colliders.push_back(static_cast<int>(colliders_.size()));
      colliders_.push_back(std::move(c));
    }
    for (const UsdPrim& j : joints) {
      JointInfo ji;
      ji.prim = j;
      ji.type = j.GetTypeName().substr(7, j.GetTypeName().size() - 12);
      ji.equality = j.HasAPI("MjcEqualityConnectAPI") || j.HasAPI("MjcEqualityWeldAPI");
      auto lookup = [&](const char* rel, bool* present) {
        const auto t = Targets(j, rel);
        *present = !t.empty();
        if (t.empty()) return -1;
        auto it = body_index_.find(t[0]);
        return it == body_index_.end() ? -1 : it->second;
      };
      bool p0 = false, p1 = false;
      ji.b0 = lookup("physics:body0", &p0);
      ji.b1 = lookup("physics:body1", &p1);
      ji.has0 = p0;
      ji.has1 = p1;
      joints_.push_back(std::move(ji));
    }
    out_->bodies = bodies_.size();
    out_->joints = joints_.size();
    out_->colliders = colliders_.size();
  }

  // ------------------------------------------------------------------- stage
  void CheckStage() {
    const StageMeta& m = stage_.GetMeta();
    if (!m.upAxis_set)
      Add("simready.stage.upAxis", LintSeverity::Warning, "/", "upAxis is not authored; consumers may assume Y or Z");
    if (!m.metersPerUnit_set)
      Add("simready.stage.metersPerUnit", LintSeverity::Warning, "/",
          "metersPerUnit is not authored; lengths have no declared unit");
    else if (std::fabs(m.metersPerUnit - 1.0) > 1e-9)
      Add("simready.stage.metersPerUnit", LintSeverity::Info, "/",
          "metersPerUnit is " + F(m.metersPerUnit) + "; physics values in SI engines expect meters (1.0)");
    if (!m.kilogramsPerUnit_set)
      Add("simready.stage.kilogramsPerUnit", LintSeverity::Info, "/",
          "kilogramsPerUnit is not authored; masses are assumed to be kilograms");
    else if (std::fabs(m.kilogramsPerUnit - 1.0) > 1e-9)
      Add("simready.stage.kilogramsPerUnit", LintSeverity::Info, "/",
          "kilogramsPerUnit is " + F(m.kilogramsPerUnit) + "; masses are not kilograms");
    if (!bodies_.empty() && scenes_.empty())
      Add("simready.scene.missing", LintSeverity::Error, "/",
          "the stage has rigid bodies but no PhysicsScene (gravity and solver settings are undefined)");
    if (scenes_.size() > 1)
      Add("simready.scene.missing", LintSeverity::Info, scenes_[1].GetPath().str(),
          "more than one PhysicsScene; most engines use only the first");
  }

  static std::string F(double v) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.6g", v);
    return buf;
  }

  // ------------------------------------------------------------------ volumes
  // Collider volume in world units^3; false when it cannot be determined (open mesh, plane).
  bool Volume(const Collider& c, double* vol) const {
    const std::string& t = c.prim.GetTypeName();
    double s[3];
    RowScales(c.world, s);
    const double sp = s[0] * s[1] * s[2];
    double r = 1, h = 1, size = 2;
    GetNum(c.prim, "radius", &r);
    GetNum(c.prim, "height", &h);
    GetNum(c.prim, "size", &size);
    if (t == "Sphere") return *vol = 4.0 / 3.0 * kPi * r * r * r * sp, true;
    if (t == "Cube") return *vol = size * size * size * sp, true;
    if (t == "Cylinder") return *vol = kPi * r * r * h * sp, true;
    if (t == "Capsule") return *vol = (kPi * r * r * h + 4.0 / 3.0 * kPi * r * r * r) * sp, true;
    if (t == "Mesh") {
      const MeshData m = ReadMesh(c.prim);
      if (!Closed(m)) return false;
      double sum = 0;
      for (size_t i = 0; i < m.tris.size(); i += 3) {
        const Vec3 a = Transform(c.world, m.pts[3 * m.tris[i]], m.pts[3 * m.tris[i] + 1], m.pts[3 * m.tris[i] + 2]);
        const Vec3 b = Transform(c.world, m.pts[3 * m.tris[i + 1]], m.pts[3 * m.tris[i + 1] + 1], m.pts[3 * m.tris[i + 1] + 2]);
        const Vec3 d = Transform(c.world, m.pts[3 * m.tris[i + 2]], m.pts[3 * m.tris[i + 2] + 1], m.pts[3 * m.tris[i + 2] + 2]);
        sum += a.v[0] * (b.v[1] * d.v[2] - b.v[2] * d.v[1]) - a.v[1] * (b.v[0] * d.v[2] - b.v[2] * d.v[0]) +
               a.v[2] * (b.v[0] * d.v[1] - b.v[1] * d.v[0]);
      }
      return *vol = std::fabs(sum) / 6.0, true;
    }
    return false;
  }

  Aabb Bounds(const Collider& c) const {
    Aabb box;
    const std::string& t = c.prim.GetTypeName();
    double r = 1, h = 1, size = 2;
    GetNum(c.prim, "radius", &r);
    GetNum(c.prim, "height", &h);
    GetNum(c.prim, "size", &size);
    const std::string axis = GetTok(c.prim, "axis");
    double half[3] = {0, 0, 0};
    if (t == "Mesh") {
      const MeshData m = ReadMesh(c.prim);
      for (size_t i = 0; i + 2 < m.pts.size(); i += 3) box.Add(Transform(c.world, m.pts[i], m.pts[i + 1], m.pts[i + 2]));
      return box;
    }
    if (t == "Sphere") half[0] = half[1] = half[2] = r;
    else if (t == "Cube") half[0] = half[1] = half[2] = size / 2;
    else if (t == "Capsule" || t == "Cylinder") {
      const double axial = h / 2 + (t == "Capsule" ? r : 0);
      const int a = axis == "X" ? 0 : axis == "Y" ? 1 : 2;
      for (int i = 0; i < 3; ++i) half[i] = i == a ? axial : r;
    } else return box;  // plane: infinite
    for (int corner = 0; corner < 8; ++corner)
      box.Add(Transform(c.world, (corner & 1 ? 1 : -1) * half[0], (corner & 2 ? 1 : -1) * half[1],
                        (corner & 4 ? 1 : -1) * half[2]));
    return box;
  }

  // ------------------------------------------------------------------ bodies
  void CheckBodies() {
    for (size_t bi = 0; bi < bodies_.size(); ++bi) {
      const Body& b = bodies_[bi];
      double mass = 0;
      const bool authored = GetNum(b.prim, "physics:mass", &mass);
      // A link with explicit mass is a legitimate virtual body (MJCF has many); one with neither a mass source nor a
      // collider has no dynamics defined at all.
      if (b.dynamic && b.colliders.empty())
        Add("simready.body.noCollider", authored && mass > 0 ? LintSeverity::Info : LintSeverity::Warning, b.path,
            authored && mass > 0 ? "dynamic rigid body has no collider (mass is authored, so it is a virtual link)"
                                 : "dynamic rigid body has no collider and no mass; its dynamics are undefined");
      if (authored && (!std::isfinite(mass) || mass < 0))
        Add("simready.mass.invalid", LintSeverity::Error, b.path, "physics:mass is " + F(mass) + " (must be positive)");
      if (b.dynamic && (!authored || mass == 0)) {
        bool density = false;
        double d = 0;
        for (int ci : b.colliders)
          if (GetNum(colliders_[ci].prim, "physics:density", &d) && d > 0) density = true;
        if (GetNum(b.prim, "physics:density", &d) && d > 0) density = true;
        if (!density)
          Add("simready.mass.missing", LintSeverity::Warning, b.path,
              "no physics:mass or physics:density; the engine falls back to its default density times the collider volume (usd-mass-props computes it)");
      }
      CheckInertia(b);
      if (b.dynamic && authored && mass > 0) CheckDensity(b, mass);
    }
  }

  void CheckInertia(const Body& b) {
    double mass = 0;
    const bool have_mass = GetNum(b.prim, "physics:mass", &mass) && mass > 0;
    double di[3] = {0, 0, 0};
    const bool vec = Vec(Prop(b.prim, "physics:diagonalInertia"), 3, di);
    const bool set = vec && (di[0] != 0 || di[1] != 0 || di[2] != 0);  // (0,0,0) is the UsdPhysics "unset" fallback
    if (!set) {
      if (have_mass && b.dynamic)
        Add("simready.inertia.missing", LintSeverity::Warning, b.path,
            "mass is authored without diagonalInertia; the inertia is derived from collider shapes, which exporters and "
            "other engines cannot reproduce (usd-mass-props computes it)");
      return;
    }
    if (!(di[0] > 0 && di[1] > 0 && di[2] > 0) || !std::isfinite(di[0] + di[1] + di[2])) {
      Add("simready.inertia.invalid", LintSeverity::Error, b.path,
          "diagonalInertia (" + F(di[0]) + ", " + F(di[1]) + ", " + F(di[2]) + ") has a non-positive principal moment");
      return;
    }
    // principal moments of a physical body satisfy the triangle inequality: Ixx + Iyy >= Izz, and permutations
    const double tol = 1e-6 * (di[0] + di[1] + di[2]);
    const double mx = std::max({di[0], di[1], di[2]});
    if (di[0] + di[1] + di[2] - mx + tol < mx)
      Add("simready.inertia.invalid", LintSeverity::Error, b.path,
          "diagonalInertia (" + F(di[0]) + ", " + F(di[1]) + ", " + F(di[2]) +
              ") violates the triangle inequality; no rigid body has these principal moments");
  }

  void CheckDensity(const Body& b, double mass) {
    if (b.colliders.empty()) return;
    double volume = 0;
    for (int ci : b.colliders) {
      double v = 0;
      if (!Volume(colliders_[ci], &v)) return;  // an open mesh or a plane: volume unknown, say nothing
      volume += v;
    }
    if (volume <= 1e-12) return;
    const double density = mass / volume;
    if (density < opt_.min_density || density > opt_.max_density)
      Add("simready.mass.density", LintSeverity::Warning, b.path,
          "mass " + F(mass) + " over collider volume " + F(volume) + " gives " + F(density) +
              " kg/m^3, outside the plausible " + F(opt_.min_density) + ".." + F(opt_.max_density) +
              " range (units, or a collider that does not match the link)");
  }

  // ------------------------------------------------------------------ joints
  void CheckJoints() {
    bool articulated = false;
    for (const JointInfo& j : joints_) {
      const std::string path = j.prim.GetPath().str();
      if (!j.has1)
        Add("simready.joint.bodies", LintSeverity::Error, path, "joint has no physics:body1 target");
      else if (j.b1 < 0)
        Add("simready.joint.bodies", LintSeverity::Error, path, "physics:body1 does not target a PhysicsRigidBodyAPI prim");
      if (j.has0 && j.b0 < 0)
        Add("simready.joint.bodies", LintSeverity::Warning, path,
            "physics:body0 does not target a PhysicsRigidBodyAPI prim (it is treated as the world)");
      if (j.has0 && j.has1 && j.b0 >= 0 && j.b0 == j.b1)
        Add("simready.joint.bodies", LintSeverity::Error, path, "physics:body0 and physics:body1 are the same body");
      if (j.type != "Fixed") articulated = true;
      if (j.type == "Revolute" || j.type == "Prismatic") {
        double lo = 0, hi = 0;
        const bool has_lo = GetNum(j.prim, "physics:lowerLimit", &lo) && std::isfinite(lo) && std::fabs(lo) < 1e30;
        const bool has_hi = GetNum(j.prim, "physics:upperLimit", &hi) && std::isfinite(hi) && std::fabs(hi) < 1e30;
        if (has_lo && has_hi && lo > hi)
          Add("simready.joint.limits", LintSeverity::Error, path,
              "lowerLimit " + F(lo) + " is above upperLimit " + F(hi));
        if (!has_lo && !has_hi) {
          if (j.type == "Prismatic")
            Add("simready.joint.limits", LintSeverity::Warning, path, "prismatic joint has no travel limits");
          else
            Add("simready.joint.limits", LintSeverity::Info, path, "revolute joint is unlimited (continuous)");
        } else if (has_lo != has_hi) {
          Add("simready.joint.limits", LintSeverity::Warning, path, "only one side of the joint limit is authored");
        }
      }
      for (const std::string& api : j.prim.GetAppliedSchemas()) {
        if (api.compare(0, 16, "PhysicsDriveAPI:") != 0) continue;
        const std::string dof = api.substr(16);
        const std::string base = "drive:" + dof + ":physics:";
        double k = 0, d = 0, f = 0;
        GetNum(j.prim, (base + "stiffness").c_str(), &k);
        GetNum(j.prim, (base + "damping").c_str(), &d);
        const bool has_f = GetNum(j.prim, (base + "maxForce").c_str(), &f) && f > 0 && std::isfinite(f);
        if (k == 0 && d == 0)
          Add("simready.drive.gains", LintSeverity::Warning, path,
              "drive:" + dof + " has zero stiffness and damping; it applies no force");
        else if (k < 0 || d < 0)
          Add("simready.drive.gains", LintSeverity::Error, path, "drive:" + dof + " has a negative gain");
        (void)has_f;
      }
    }
    if (articulated && drives_ == 0 && actuators_ == 0)
      Add("simready.control.none", LintSeverity::Warning, "/",
          "the stage has movable joints but no PhysicsDriveAPI drive or MjcActuator; nothing can move the robot");
  }

  // ----------------------------------------------------------- articulations
  int Find(std::vector<int>& parent, int x) {
    while (parent[x] != x) x = parent[x] = parent[parent[x]];
    return x;
  }

  void CheckArticulations() {
    std::vector<int> parent(bodies_.size());
    std::iota(parent.begin(), parent.end(), 0);
    std::set<std::pair<int, int>> seen;
    for (const JointInfo& j : joints_) {
      if (j.equality || j.b0 < 0 || j.b1 < 0) continue;
      const std::pair<int, int> key{std::min(j.b0, j.b1), std::max(j.b0, j.b1)};
      if (!seen.insert(key).second) continue;  // stacked joints between one pair are one edge
      const int a = Find(parent, j.b0), b = Find(parent, j.b1);
      if (a == b)
        Add("simready.articulation.loop", LintSeverity::Warning, j.prim.GetPath().str(),
            "joint closes a kinematic loop; reduced-coordinate articulations cannot contain loops (use a constraint)");
      else
        parent[a] = b;
    }
    // components that actually articulate: at least one non-fixed joint
    std::map<int, bool> movable;
    std::map<int, std::vector<std::string>> paths;  // component -> body and joint paths
    for (size_t i = 0; i < bodies_.size(); ++i) paths[Find(parent, static_cast<int>(i))].push_back(bodies_[i].path);
    for (const JointInfo& j : joints_) {
      const int b = j.b1 >= 0 ? j.b1 : j.b0;
      if (b < 0) continue;
      const int comp = Find(parent, b);
      paths[comp].push_back(j.prim.GetPath().str());
      if (j.type != "Fixed" && !j.equality) movable[comp] = true;
    }
    for (const auto& kv : movable) {
      std::set<std::string> covering;
      for (const std::string& root : roots_)
        for (const std::string& p : paths[kv.first])
          if (AncestorOrSelf(root, p)) { covering.insert(root); break; }
      ++out_->articulations;
      const std::string where = bodies_[kv.first].path;
      if (covering.empty())
        Add("simready.articulation.root", LintSeverity::Warning, where,
            "the joint tree containing this body has no PhysicsArticulationRootAPI (engines treat it as loose bodies)");
      else if (covering.size() > 1)
        Add("simready.articulation.root", LintSeverity::Error, *covering.begin(),
            "more than one PhysicsArticulationRootAPI covers one joint tree (" + std::to_string(covering.size()) + " roots)");
    }
    // roots with nothing to articulate
    for (const std::string& root : roots_) {
      bool used = false;
      for (const auto& kv : movable)
        for (const std::string& p : paths[kv.first])
          if (AncestorOrSelf(root, p)) used = true;
      if (!used) Add("simready.articulation.root", LintSeverity::Info, root, "articulation root covers no jointed bodies");
    }
  }

  // --------------------------------------------------------------- colliders
  void CheckColliders() {
    size_t no_material = 0;
    std::string first_no_material;
    for (const Collider& c : colliders_) {
      const std::string path = c.prim.GetPath().str();
      const std::string& t = c.prim.GetTypeName();
      double s[3];
      RowScales(c.world, s);
      const double lo = std::min({s[0], s[1], s[2]}), hi = std::max({s[0], s[1], s[2]});
      // boxes and meshes are scaled per axis by every engine; round shapes are not (PhysX takes one radius)
      const bool round_shape = t == "Sphere" || t == "Capsule" || t == "Cylinder";
      if (round_shape && lo > 0 && (hi - lo) > 1e-4 * hi)
        Add("simready.collision.scale", LintSeverity::Warning, path,
            t + " collider has a non-uniform world scale (" + F(s[0]) + ", " + F(s[1]) + ", " + F(s[2]) +
                "); engines apply it inconsistently, bake it into radius and height");
      else if (Det3(c.world) < 0)
        Add("simready.collision.scale", LintSeverity::Info, path,
            "collider has a mirrored (negative) world scale; the winding flips, bake the mirror into the points");
      if (t == "Mesh") {
        const bool dynamic = c.body >= 0 && bodies_[c.body].dynamic;
        std::string approx = GetTok(c.prim, "physics:approximation");
        if (approx.empty()) approx = "none";
        if (dynamic && (approx == "none" || approx == "meshSimplification"))
          Add("simready.collision.dynamicMesh", LintSeverity::Warning, path,
              "triangle-mesh collider (approximation \"" + approx +
                  "\") on a dynamic body; use convexHull or convexDecomposition");
        // only a triangle-mesh collider is used as authored; convex approximations are cooked down by the engine
        const bool as_authored = approx == "none" || approx == "meshSimplification";
        const size_t tris = as_authored ? ReadMesh(c.prim).tris.size() / 3 : 0;
        if (tris > opt_.max_collider_triangles)
          Add("simready.collision.heavyMesh", LintSeverity::Warning, path,
              "collision mesh has " + std::to_string(tris) + " triangles (limit " +
                  std::to_string(opt_.max_collider_triangles) + "); simplify or use a convex approximation");
      }
      bool bound = false;
      for (UsdPrim a = c.prim; a && !bound; a = a.GetParent()) bound = a.GetRelationship("material:binding:physics") != nullptr;
      if (!bound && ++no_material == 1) first_no_material = path;
    }
    if (no_material)
      Add("simready.material.default", LintSeverity::Info, first_no_material,
          std::to_string(no_material) + " of " + std::to_string(colliders_.size()) +
              " colliders have no physics material binding; friction and restitution use engine defaults");
  }

  // --------------------------------------------------------------- adjacency
  void CheckAdjacent() {
    if (!opt_.check_adjacent_overlap) return;
    std::vector<Aabb> boxes(bodies_.size());
    std::vector<bool> built(bodies_.size(), false);
    auto body_box = [&](int bi) -> const Aabb& {
      if (!built[bi]) {
        built[bi] = true;
        for (int ci : bodies_[bi].colliders) {
          const Aabb b = Bounds(colliders_[ci]);
          if (!b.valid) continue;
          for (int k = 0; k < 8; ++k) boxes[bi].Add(Vec3{{k & 1 ? b.hi[0] : b.lo[0], k & 2 ? b.hi[1] : b.lo[1], k & 4 ? b.hi[2] : b.lo[2]}});
        }
      }
      return boxes[bi];
    };
    std::set<std::pair<int, int>> reported;
    for (const JointInfo& j : joints_) {
      if (j.b0 < 0 || j.b1 < 0 || j.equality) continue;
      // UsdPhysicsJoint's physics:collisionEnabled falls back to false: jointed bodies do not collide unless the
      // joint enables it, so only an explicit true can produce the overlap problem.
      bool enabled = false;
      if (!GetBool(j.prim, "physics:collisionEnabled", &enabled) || !enabled) continue;
      const std::pair<int, int> key{std::min(j.b0, j.b1), std::max(j.b0, j.b1)};
      if (reported.count(key)) continue;
      auto filtered = [&](int from, int to) {
        for (const std::string& t : Targets(bodies_[from].prim, "physics:filteredPairs"))
          if (t == bodies_[to].path) return true;
        return false;
      };
      if (filtered(j.b0, j.b1) || filtered(j.b1, j.b0)) continue;
      if (bodies_[j.b0].colliders.empty() || bodies_[j.b1].colliders.empty()) continue;
      if (!Overlap(body_box(j.b0), body_box(j.b1))) continue;
      reported.insert(key);
      Add("simready.collision.adjacent", LintSeverity::Warning, j.prim.GetPath().str(),
          "jointed bodies " + bodies_[j.b0].prim.GetName() + " and " + bodies_[j.b1].prim.GetName() +
              " have overlapping colliders, the joint enables their collision and no physics:filteredPairs excludes them; "
              "they will push each other apart");
    }
    // mass ratio between jointed bodies
    for (const JointInfo& j : joints_) {
      if (j.b0 < 0 || j.b1 < 0 || j.equality || j.type == "Fixed") continue;  // a fixed joint merges the two bodies
      const Body &a = bodies_[j.b0], &b = bodies_[j.b1];
      if (!a.has_mass || !b.has_mass || !a.dynamic || !b.dynamic || a.mass <= 0 || b.mass <= 0) continue;
      const double ratio = std::max(a.mass, b.mass) / std::min(a.mass, b.mass);
      if (ratio > opt_.max_mass_ratio)
        Add("simready.mass.ratio", LintSeverity::Warning, j.prim.GetPath().str(),
            "jointed bodies differ in mass by " + F(ratio) + "x (limit " + F(opt_.max_mass_ratio) +
                "); the articulation is ill-conditioned");
    }
  }

  void Score() {
    // Per rule: weight x count, capped, so one noisy rule cannot zero the score and a long robot is not punished
    // for having many links.
    std::map<std::string, double> per_rule;
    std::map<std::string, double> cap;
    for (const SimReadyIssue& i : out_->issues) {
      double weight = 0, limit = 0;
      switch (i.severity) {
        case LintSeverity::Error: ++out_->errors; weight = 20, limit = 40; break;
        case LintSeverity::Warning: ++out_->warnings; weight = 4, limit = 12; break;
        case LintSeverity::Info: ++out_->infos; weight = 0.5, limit = 2; break;
      }
      per_rule[i.rule] += weight;
      cap[i.rule] = std::max(cap[i.rule], limit);
    }
    double penalty = 0;
    for (const auto& kv : per_rule) penalty += std::min(kv.second, cap[kv.first]);
    out_->score = static_cast<int>(std::max(0.0, std::min(100.0, std::round(100.0 - penalty))));
  }

  const Stage& stage_;
  const SimReadyOptions& opt_;
  SimReadyReport* out_;
  std::vector<Body> bodies_;
  std::vector<Collider> colliders_;
  std::vector<JointInfo> joints_;
  std::vector<UsdPrim> scenes_;
  std::vector<std::string> roots_;
  std::unordered_map<std::string, int> body_index_;
  size_t drives_ = 0, actuators_ = 0;
};

}  // namespace

const char* LintSeverityName(LintSeverity s) {
  switch (s) {
    case LintSeverity::Error: return "error";
    case LintSeverity::Warning: return "warning";
    case LintSeverity::Info: return "info";
  }
  return "info";
}

bool LintSimReady(const Stage& stage, const SimReadyOptions& options, SimReadyReport* out, std::string* err) {
  if (!out) {
    if (err) *err = "null report";
    return false;
  }
  *out = SimReadyReport{};
  Linter(stage, options, out).Run();
  return true;
}

}  // namespace tydra
}  // namespace lightusd
