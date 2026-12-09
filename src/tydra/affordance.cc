// SPDX-License-Identifier: Apache-2.0
#include "tydra/affordance.hh"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>

#include "eval/xform-eval.hh"
#include "stage/stage.hh"
#include "tydra/sensor-cast.hh"
#include "tydra/stage-physics-util.hh"

namespace lightusd {
namespace tydra {

using namespace phys;

namespace {

const char kApi[] = "LusdAffordanceAPI:";
const char* kTypes[] = {"grasp", "handle", "push", "open", "press", "support"};

std::string F(double v) {
  char b[40];
  std::snprintf(b, sizeof b, "%.9g", v);
  return b;
}

std::string Owner(const UsdPrim& p) {
  for (UsdPrim a = p; a; a = a.GetParent())
    if (a.HasAPI("PhysicsRigidBodyAPI")) return a.GetPath().str();
  return {};
}

bool IsUnder(const std::string& path, const std::string& root) {
  return path == root || (path.size() > root.size() && path.compare(0, root.size(), root) == 0 && path[root.size()] == '/');
}

// rows of an orthonormal rotation with det +1 and a bottom row (0 0 0 1)
bool RigidPose(const double* m) {
  for (int i = 0; i < 16; ++i) if (!std::isfinite(m[i])) return false;
  if (std::fabs(m[3]) > 1e-9 || std::fabs(m[7]) > 1e-9 || std::fabs(m[11]) > 1e-9 || std::fabs(m[15] - 1) > 1e-9) return false;
  for (int i = 0; i < 3; ++i)
    for (int j = i; j < 3; ++j) {
      double d = 0;
      for (int k = 0; k < 3; ++k) d += m[4 * i + k] * m[4 * j + k];
      if (std::fabs(d - (i == j ? 1.0 : 0.0)) > 1e-4) return false;
    }
  const double det = m[0] * (m[5] * m[10] - m[6] * m[9]) - m[1] * (m[4] * m[10] - m[6] * m[8]) + m[2] * (m[4] * m[9] - m[5] * m[8]);
  return det > 0;
}

}  // namespace

void ListAffordances(const Stage& stage, std::vector<Affordance>* out) {
  out->clear();
  stage.TraverseInstanceProxies([&](const UsdPrim& p) {
    for (const std::string& api : p.GetAppliedSchemas()) {
      if (api.compare(0, sizeof(kApi) - 1, kApi) != 0) continue;
      Affordance a;
      a.prim = p.GetPath().str();
      a.name = api.substr(sizeof(kApi) - 1);
      const std::string pre = "affordance:" + a.name + ":";
      a.type = GetTok(p, (pre + "type").c_str());
      a.label = GetTok(p, (pre + "label").c_str());
      if (const Value* v = Prop(p, (pre + "pose").c_str())) {
        if (const double* m = v->as_matrix4d()) std::memcpy(a.pose, m, sizeof a.pose), a.has_pose = true;
        else if (const float* mf = v->as_matrix4f()) {
          for (int i = 0; i < 16; ++i) a.pose[i] = mf[i];
          a.has_pose = true;
        }
      }
      a.has_width = GetNum(p, (pre + "width").c_str(), &a.width);
      GetNum(p, (pre + "approachDistance").c_str(), &a.approach_distance);
      GetNum(p, (pre + "quality").c_str(), &a.quality);
      const std::vector<std::string> j = Targets(p, (pre + "joint").c_str());
      if (!j.empty()) a.joint = j[0];
      a.owner_body = Owner(p);
      out->push_back(std::move(a));
    }
    return true;
  });
  std::stable_sort(out->begin(), out->end(), [](const Affordance& x, const Affordance& y) {
    return x.prim != y.prim ? x.prim < y.prim : x.name < y.name;
  });
}

bool ValidateAffordances(const Stage& stage, const AffordanceOptions& opt, AffordanceReport* out, std::string* err) {
  *out = AffordanceReport();
  (void)err;  // reserved: nothing here fails without still producing a report
  ListAffordances(stage, &out->affordances);
  auto add = [&](const Affordance& a, const char* rule, bool error, const std::string& msg) {
    out->issues.push_back({rule, error, a.prim + "#" + a.name, msg});
    (error ? out->errors : out->warnings)++;
  };
  SensorScene scene;
  bool have_scene = false;
  const std::string& up_name = stage.GetMeta().upAxis;
  const int up_axis = up_name == "Z" ? 2 : up_name == "X" ? 0 : 1;
  if (opt.geometry && !out->affordances.empty()) {
    std::string e;
    have_scene = SensorScene::Build(stage, opt.time, &scene, &e);
    if (!have_scene) {
      // no castable geometry: structural checks still run, geometric ones are skipped
    }
  }
  for (const Affordance& a : out->affordances) {
    if (std::find(std::begin(kTypes), std::end(kTypes), a.type) == std::end(kTypes))
      add(a, "affordance.type", true, "type must be one of grasp, handle, push, open, press, support (got \"" + a.type + "\")");
    if (!a.has_pose) add(a, "affordance.pose", true, "no pose authored");
    else if (!RigidPose(a.pose)) add(a, "affordance.pose", true, "pose is not a rigid transform (finite, orthonormal, right-handed)");
    if (a.type == "grasp" && !(a.has_width && a.width > 0)) add(a, "affordance.width", true, "a grasp needs a positive width");
    if (a.has_width && !(a.width > 0) && a.type != "grasp") add(a, "affordance.width", false, "width should be positive when authored");
    if (a.quality != -1 && (a.quality < 0 || a.quality > 1)) add(a, "affordance.quality", false, "quality should be in [0, 1]");
    if (!a.joint.empty()) {
      const UsdPrim j = stage.GetPrimAtPath(Path(a.joint));
      const std::string jt = j ? j.GetTypeName() : std::string();
      if (jt != "PhysicsRevoluteJoint" && jt != "PhysicsPrismaticJoint")
        add(a, "affordance.joint", true, "joint " + a.joint + " is not a revolute or prismatic joint in the stage");
    } else if (a.type == "open" || a.type == "press") {
      add(a, "affordance.joint", true, a.type + " affordances must name the joint they operate");
    }
    // a handle / open / press affordance with a joint must sit on one of the bodies that joint connects
    if (!a.joint.empty() && !a.owner_body.empty() && (a.type == "handle" || a.type == "open" || a.type == "press")) {
      const UsdPrim j = stage.GetPrimAtPath(Path(a.joint));
      if (j) {
        bool connected = false, authored = false;
        for (const char* rel : {"physics:body0", "physics:body1"})
          for (const std::string& t : Targets(j, rel)) authored = true, connected = connected || IsUnder(a.owner_body, t) || IsUnder(t, a.owner_body);
        if (authored && !connected) add(a, "affordance.joint", false, "joint " + a.joint + " does not connect " + a.owner_body);
      }
    }
    if (!have_scene || !a.has_pose || !RigidPose(a.pose)) continue;
    if (std::find(std::begin(kTypes), std::end(kTypes), a.type) == std::end(kTypes) || a.owner_body.empty()) continue;
    const UsdPrim prim = stage.GetPrimAtPath(Path(a.prim));
    Mat w = Identity();
    ComputeWorldTransform(stage, prim, w.m, opt.time);
    Mat pose;
    std::memcpy(pose.m, a.pose, sizeof pose.m);
    const Mat world = Mul(pose, w);
    const double o[3] = {world.m[12], world.m[13], world.m[14]};
    const double x[3] = {world.m[0], world.m[1], world.m[2]}, z[3] = {world.m[8], world.m[9], world.m[10]};
    auto owned = [&](const SensorHit& h) { return h.hit && IsUnder(scene.objects[static_cast<size_t>(h.object)].path, a.owner_body); };
    // approach: from the standoff point toward the part
    {
      double start[3];
      for (int c = 0; c < 3; ++c) start[c] = o[c] - z[c] * a.approach_distance;
      SensorHit h;
      scene.Cast(start, z, 0, 1e30, &h);
      if (!owned(h)) {
        add(a, "affordance.approach", false, "the approach ray from the standoff point along +Z does not reach " + a.owner_body);
      } else if (a.type == "support") {
        // something resting there needs a surface that faces up
        const int up = up_axis;
        if (h.normal[up] < 0.7071)
          add(a, "affordance.support", false, "the surface reached is not facing up (normal " + F(h.normal[0]) + " " + F(h.normal[1]) + " " + F(h.normal[2]) + ")");
      }
    }
    if (a.type != "grasp" && a.type != "handle") continue;
    // closing span: first surface met from each side
    if (a.has_width && a.width > 0) {
      const double reach = a.width * 0.5 + 0.05;
      double t[2] = {-1, -1};
      for (int s = 0; s < 2; ++s) {
        const double sign = s == 0 ? 1.0 : -1.0;
        double start[3], dir[3];
        for (int c = 0; c < 3; ++c) start[c] = o[c] + sign * x[c] * reach, dir[c] = -sign * x[c];
        SensorHit h;
        scene.Cast(start, dir, 0, 2 * reach + 1, &h);
        if (owned(h)) t[s] = h.t;
      }
      if (t[0] < 0 || t[1] < 0) {
        add(a, "affordance.span", false, "the closing rays along +-X do not both meet " + a.owner_body);
      } else {
        const double span = 2 * reach - t[0] - t[1];
        if (std::fabs(span - a.width) > opt.width_tolerance * a.width)
          add(a, "affordance.span", false, "the part is " + F(span) + " m across along the closing axis, width says " + F(a.width));
      }
    }
  }
  return true;
}

void AffordancesFromSites(const Stage& stage, std::vector<Affordance>* out) {
  out->clear();
  stage.TraverseInstanceProxies([&](const UsdPrim& p) {
    if (!p.HasAPI("MjcSiteAPI")) return true;
    const std::string path = p.GetPath().str();
    if (BelowInstance(stage, path.substr(0, path.rfind('/')))) return true;  // no override can go there
    const std::string name = path.substr(path.rfind('/') + 1);
    const size_t sep = name.find("__");
    if (name.compare(0, 4, "aff_") != 0 || sep == std::string::npos || sep <= 4) return true;
    Affordance a;
    a.type = name.substr(4, sep - 4);
    if (std::find(std::begin(kTypes), std::end(kTypes), a.type) == std::end(kTypes)) return true;
    a.name = name.substr(sep + 2);
    const UsdPrim parent = p.GetParent();
    if (!parent || a.name.empty()) return true;
    a.prim = parent.GetPath().str();
    // the site's local transform is the pose; its scale is folded into the radius
    Mat m = Identity();
    ComputeLocalTransform(p, m.m);
    double radius = 0.005, scale = 1;
    GetNum(p, "radius", &radius);
    for (int r = 0; r < 3; ++r) {
      const double len = std::sqrt(m.m[4 * r] * m.m[4 * r] + m.m[4 * r + 1] * m.m[4 * r + 1] + m.m[4 * r + 2] * m.m[4 * r + 2]);
      if (len > 0)
        for (int c = 0; c < 3; ++c) m.m[4 * r + c] /= len;
      if (r == 0) scale = len;
    }
    std::memcpy(a.pose, m.m, sizeof a.pose);
    a.has_pose = true;
    radius *= scale;
    if (radius > 0.0011) a.width = 2 * radius, a.has_width = true;  // 1 mm radius marks "no width"
    a.owner_body = Owner(parent);
    out->push_back(std::move(a));
    return true;
  });
}

std::string AffordancesToUsda(const std::vector<Affordance>& affs) {
  struct Node {
    std::map<std::string, Node> kids;
    std::vector<const Affordance*> items;
  };
  Node root;
  for (const Affordance& a : affs) {
    Node* n = &root;
    size_t at = 1;
    while (at <= a.prim.size()) {
      const size_t slash = a.prim.find('/', at);
      n = &n->kids[a.prim.substr(at, slash == std::string::npos ? std::string::npos : slash - at)];
      if (slash == std::string::npos) break;
      at = slash + 1;
    }
    n->items.push_back(&a);
  }
  std::string out = "#usda 1.0\n(\n    doc = \"Affordance annotations (usd-affordance)\"\n)\n";
  std::function<void(const Node&, const std::string&, int)> emit = [&](const Node& node, const std::string& name, int depth) {
    const std::string pad(static_cast<size_t>(depth) * 4, ' ');
    out += pad + "over \"" + name + "\"";
    if (!node.items.empty()) {
      out += " (\n" + pad + "    prepend apiSchemas = [";
      for (size_t i = 0; i < node.items.size(); ++i) out += (i ? ", \"" : "\"") + std::string(kApi) + node.items[i]->name + "\"";
      out += "]\n" + pad + ")";
    }
    out += "\n" + pad + "{\n";
    for (const Affordance* a : node.items) {
      const std::string pre = pad + "    ", ns = "affordance:" + a->name + ":";
      out += pre + "uniform token " + ns + "type = \"" + a->type + "\"\n";
      out += pre + "matrix4d " + ns + "pose = (";
      for (int r = 0; r < 4; ++r) {
        out += std::string(r ? ", (" : "(");
        for (int c = 0; c < 4; ++c) out += (c ? ", " : "") + F(a->pose[4 * r + c]);
        out += ")";
      }
      out += ")\n";
      if (a->has_width) out += pre + "float " + ns + "width = " + F(a->width) + "\n";
      out += pre + "float " + ns + "approachDistance = " + F(a->approach_distance) + "\n";
      if (a->quality != -1) out += pre + "float " + ns + "quality = " + F(a->quality) + "\n";
      if (!a->label.empty()) out += pre + "uniform token " + ns + "label = \"" + a->label + "\"\n";
      if (!a->joint.empty()) out += pre + "rel " + ns + "joint = <" + a->joint + ">\n";
    }
    for (const auto& kv : node.kids) emit(kv.second, kv.first, depth + 1);
    out += pad + "}\n";
  };
  for (const auto& kv : root.kids) emit(kv.second, kv.first, 0);
  return out;
}

}  // namespace tydra
}  // namespace lightusd
