// SPDX-License-Identifier: Apache-2.0
// usdFBX scene model (see fbx-scene.hh). Transform conventions follow the
// publicly documented FBX node transform chain:
//   World = Parent * T * Roff * Rp * Rpre * R * Rpost^-1 * Rp^-1 * Soff * Sp * S * Sp^-1
// (column vectors), composed here in the row-vector order.
#include "fbx-scene.hh"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace lightusd {
namespace fbx {
namespace {

constexpr double kDeg = 3.14159265358979323846 / 180.0;

Mat Translate(double x, double y, double z) {
  Mat m = skel::Identity();
  m[12] = x;
  m[13] = y;
  m[14] = z;
  return m;
}
Mat Translate(const double v[3], double sign = 1.0) { return Translate(sign * v[0], sign * v[1], sign * v[2]); }
Mat Scale(const double v[3]) {
  Mat m = skel::Identity();
  m[0] = v[0];
  m[5] = v[1];
  m[10] = v[2];
  return m;
}
Mat AxisRotation(int axis, double deg) {
  const double a = deg * kDeg, c = std::cos(a), s = std::sin(a);
  Mat m = skel::Identity();
  // row-vector form (transpose of the column-vector rotation)
  if (axis == 0) {
    m[5] = c, m[6] = s, m[9] = -s, m[10] = c;
  } else if (axis == 1) {
    m[0] = c, m[2] = -s, m[8] = s, m[10] = c;
  } else {
    m[0] = c, m[1] = s, m[4] = -s, m[5] = c;
  }
  return m;
}
bool Zero3(const double v[3]) { return v[0] == 0 && v[1] == 0 && v[2] == 0; }

std::string ObjectName(const Property* p, bool binary, std::string_view* cls_out) {
  if (!p || !p->IsString()) return {};
  std::string_view s = p->data;
  if (binary) {
    const size_t k = s.find(std::string_view("\x00\x01", 2));
    if (k != std::string_view::npos) {
      if (cls_out) *cls_out = s.substr(k + 2);
      return std::string(s.substr(0, k));
    }
    return std::string(s);
  }
  const size_t k = s.find("::");
  if (k != std::string_view::npos) {
    if (cls_out) *cls_out = s.substr(0, k);
    return std::string(s.substr(k + 2));
  }
  return std::string(s);
}

}  // namespace

Mat EulerMatrix(const double deg[3], int order) {
  // FBX EOrder: XYZ, XZY, YZX, YXZ, ZXY, ZYX, SphericXYZ; the letters give
  // the order the axes apply in (eEulerXYZ: X first).
  static const int kOrders[7][3] = {{0, 1, 2}, {0, 2, 1}, {1, 2, 0}, {1, 0, 2},
                                    {2, 0, 1}, {2, 1, 0}, {0, 1, 2}};
  if (order < 0 || order > 6) order = 0;
  Mat m = skel::Identity();
  for (int k = 0; k < 3; ++k) {
    const int axis = kOrders[order][k];
    if (deg[axis] != 0) m = skel::Mul(m, AxisRotation(axis, deg[axis]));
  }
  return m;
}

void Curve::Resolve(const std::vector<float>& data) {
  const size_t n = times.size();
  right.assign(n, 0.0f);
  left.assign(n, 0.0f);
  weight_right.assign(n, 1.0f / 3);
  weight_next_left.assign(n, 1.0f / 3);
  constexpr uint32_t kConstant = 0x2, kLinear = 0x4, kCubic = 0x8, kTCB = 0x200, kUser = 0x400,
                     kClamp = 0x1000, kTimeIndependent = 0x2000, kClampProgressive = 0x4000,
                     kWeightedRight = 0x1000000, kWeightedNextLeft = 0x2000000;
  (void)kLinear;
  for (size_t k = 0; k < n; ++k) {
    const uint32_t f = flags[k];
    const float* d = &data[4 * k];
    float rs = d[0], nls = d[1];
    if (f & (kWeightedRight | kWeightedNextLeft)) {
      uint32_t packed;
      std::memcpy(&packed, &d[2], 4);
      if (f & kWeightedRight) weight_right[k] = SatFloat((packed & 0xffff) * 0.0001);
      if (f & kWeightedNextLeft) weight_next_left[k] = SatFloat((packed >> 16) * 0.0001);
    }
    const bool has_prev = k > 0 && times[k] > times[k - 1];
    const bool has_next = k + 1 < n && times[k + 1] > times[k];
    if (f & kConstant) {
      rs = nls = 0;
      weight_right[k] = weight_next_left[k] = 1.0f / 3;
    } else if (f & kCubic) {
      if (!(f & (kTCB | kUser))) {
        // automatic tangents
        double s = 0;
        const double v = values[k];
        if (has_prev && has_next) {
          const double pv = values[k - 1], nv = values[k + 1];
          const double pt = times[k - 1], t = times[k], nt = times[k + 1];
          if ((f & kClamp) && std::min(std::fabs(pv - v), std::fabs(nv - v)) <= 1e-6) {
            s = 0;
          } else {
            s = (nv - pv) / (nt - pt);
            if (!(f & kTimeIndependent)) {
              const double sl = (v - pv) / (t - pt), sr = (nv - v) / (nt - t), dl = (t - pt) / (nt - pt);
              s = 0.5 * s + 0.5 * (sl * (1 - dl) + sr * dl);
            }
            if (f & kClampProgressive) {
              const double sign = s >= 0 ? 1 : -1;
              double mag = sign * s;
              const double rl = (1.0 / 3) * (t - pt), rr = (1.0 / 3) * (nt - t);
              double ml = rl > 0 ? sign * (v - pv) / rl : 0, mr = rr > 0 ? sign * (nv - v) / rr : 0;
              if (!(ml > 0)) ml = 0;
              if (!(mr > 0)) mr = 0;
              mag = std::min(mag, std::min(ml, mr));
              s = sign * mag;
            }
          }
        } else if (has_prev) {
          s = (f & kClampProgressive) ? 0 : (v - values[k - 1]) / (times[k] - times[k - 1]);
        } else if (has_next) {
          s = (f & kClampProgressive) ? 0 : (values[k + 1] - v) / (times[k + 1] - times[k]);
        }
        left[k] = SatFloat(s);
        rs = SatFloat(s);
      }
    } else {
      // linear (and unknown): slopes matching the straight segment
      weight_right[k] = weight_next_left[k] = 1.0f / 3;
      rs = nls = has_next ? SatFloat((values[k + 1] - values[k]) / (times[k + 1] - times[k])) : 0.0f;
    }
    right[k] = rs;
    if (k + 1 < n) left[k + 1] = nls;
  }
}

double Curve::Eval(double t) const {
  const size_t n = times.size();
  if (n == 0) return 0;
  if (t <= times[0]) return values[0];
  if (t >= times[n - 1]) return values[n - 1];
  size_t k = size_t(std::upper_bound(times.begin(), times.end(), t) - times.begin()) - 1;
  if (k + 1 >= n) return values[n - 1];
  const double t0 = times[k], t1 = times[k + 1], v0 = values[k], v1 = values[k + 1];
  const double dt = t1 - t0;
  if (!(dt > 0)) return v1;
  const uint32_t f = flags[k];
  if (f & 0x2) return (f & 0x100) ? v1 : v0;  // constant (next)
  const double u = (t - t0) / dt;
  if (!(f & 0x8)) return v0 + (v1 - v0) * u;  // linear (and unknown)
  const double wr = weight_right[k], wl = weight_next_left[k];
  const double p1 = v0 + double(right[k]) * wr * dt, p2 = v1 - double(left[k + 1]) * wl * dt;
  // x(s) = Bezier(0, wr, 1 - wl, 1); solve x(s) = u by bisection when the
  // weights make it non-linear.
  double s = u;
  if (std::fabs(wr - 1.0 / 3.0) > 1e-6 || std::fabs(wl - 1.0 / 3.0) > 1e-6) {
    double lo = 0, hi = 1;
    for (int it = 0; it < 48; ++it) {
      s = 0.5 * (lo + hi);
      const double is = 1 - s;
      const double x = 3 * is * is * s * wr + 3 * is * s * s * (1 - wl) + s * s * s;
      (x < u ? lo : hi) = s;
    }
  }
  const double is = 1 - s;
  return is * is * is * v0 + 3 * is * is * s * p1 + 3 * is * s * s * p2 + s * s * s * v1;
}

bool Scene::AddObject(Object o, std::string* err) {
  if (!doc->Charge(sizeof(Object) + o.name.size() + 64, err)) return false;
  if (by_id_.count(o.id)) return true;  // duplicate id: keep the first
  by_id_[o.id] = uint32_t(objects.size());
  objects.push_back(std::move(o));
  return true;
}

bool Scene::AddConnection(uint32_t child, uint32_t parent, std::string_view prop, std::string* err) {
  if (!doc->Charge(sizeof(Connection) + 16, err)) return false;
  Connection cn;
  cn.child = child;
  cn.parent = parent;
  cn.prop = prop;
  const uint32_t k = uint32_t(connections.size());
  connections.push_back(cn);
  parents[cn.child].push_back(k);
  if (cn.parent == UINT32_MAX) root_children.push_back(k);
  else children[cn.parent].push_back(k);
  return true;
}

bool Scene::BuildLegacy(std::string* err) {
  const Document& d = *doc;
  legacy_ = true;
  value_index_ = 3;
  // Objects are keyed by their full "Class::Name" (binary: "Name\0\1Class")
  // string; ids are synthesized in file order.
  std::unordered_map<std::string_view, int64_t> ids;
  int64_t next = 1;
  const uint32_t objs = d.Child(0, "Objects");
  std::vector<std::pair<uint32_t, uint32_t>> owned;  // (synthetic object, owner model object)
  if (objs != UINT32_MAX) {
    bool ok = true;
    d.ForChildren(objs, [&](uint32_t n) {
      if (!ok) return;
      if (d.nodes[n].name == "GlobalSettings") {
        settings_node_ = n;
        return;
      }
      const Property* key = d.Prop(n, 0);
      if (!key || !key->IsString() || ids.count(key->data)) return;
      Object o;
      o.id = next++;
      o.node = n;
      o.cls = d.nodes[n].name;
      o.name = ObjectName(key, d.binary, nullptr);
      const Property* sub = d.Prop(n, 1);
      if (sub && sub->IsString()) o.sub = sub->data;
      ids[key->data] = o.id;
      const std::string_view cls = o.cls, osub = o.sub;
      const size_t before = objects.size();
      if (!AddObject(std::move(o), err)) {
        ok = false;
        return;
      }
      if (objects.size() == before || cls != "Model") return;
      // The model's own data as separate objects: its mesh, or its camera /
      // light attribute (properties on the model node).
      Object part;
      part.node = n;
      part.name = objects.back().name;
      if (osub == "Mesh" && d.Child(n, "Vertices") != UINT32_MAX) {
        part.cls = "Geometry";
        part.sub = "Mesh";
      } else if (osub == "Camera" || osub == "Light") {
        part.cls = "NodeAttribute";
        part.sub = osub;
      } else {
        return;
      }
      part.id = next++;
      const uint32_t model = uint32_t(objects.size() - 1);
      if (!AddObject(std::move(part), err)) {
        ok = false;
        return;
      }
      owned.push_back({uint32_t(objects.size() - 1), model});
    });
    if (!ok) return false;
  }
  children.assign(objects.size(), {});
  parents.assign(objects.size(), {});
  for (const auto& o : owned)
    if (!AddConnection(o.first, o.second, {}, err)) return false;
  // Connect: "OO", child, parent | "OP", child, parent, property. The scene
  // root is "Model::Scene" (binary "Scene\0\1Model").
  auto find = [&](const Property* p, uint32_t* out) {
    if (!p || !p->IsString()) return false;
    const std::string_view k = p->data;
    if (k == "Model::Scene" || k == std::string_view("Scene\x00\x01Model", 12)) {
      *out = UINT32_MAX;
      return true;
    }
    auto it = ids.find(k);
    if (it == ids.end()) return false;
    *out = by_id_[it->second];
    return true;
  };
  // Deformers and shapes attach to the mesh model; geometry-level users look
  // them up on the mesh object.
  std::unordered_map<uint32_t, uint32_t> mesh_of;  // model object -> synthetic mesh object
  for (const auto& o : owned)
    if (objects[o.first].cls == "Geometry") mesh_of[o.second] = o.first;
  const uint32_t conns = d.Child(0, "Connections");
  if (conns != UINT32_MAX) {
    bool ok = true;
    d.ForChildren(conns, [&](uint32_t n) {
      if (!ok || d.nodes[n].name != "Connect") return;
      const Property* type = d.Prop(n, 0);
      if (!type || !type->IsString() || (type->data != "OO" && type->data != "OP")) return;
      uint32_t c, p;
      if (!find(d.Prop(n, 1), &c) || c == UINT32_MAX || !find(d.Prop(n, 2), &p)) return;
      std::string_view prop;
      if (type->data == "OP") {
        const Property* name = d.Prop(n, 3);
        if (name && name->IsString()) prop = name->data;
      }
      if (p != UINT32_MAX && objects[c].cls == "Deformer" && mesh_of.count(p)) p = mesh_of[p];
      if (!AddConnection(c, p, prop, err)) ok = false;
    });
    if (!ok) return false;
  }
  if (d.Child(0, "Takes") != UINT32_MAX) {
    bool any = false;
    d.ForChildren(d.Child(0, "Takes"), [&](uint32_t t) { any |= d.nodes[t].name == "Take"; });
    if (any) Note("fbx.legacy_takes", "FBX 6.x take animation is not imported (static scene only)");
  }
  return ReadSettings(err) && ReadModels(err);
}

bool Scene::Build(const Document& d, std::string* err) {
  doc = &d;
  if (d.version < 7000) return BuildLegacy(err);
  // Templates: Definitions/ObjectType "<Class>"/PropertyTemplate/Properties70
  const uint32_t defs = d.Child(0, "Definitions");
  if (defs != UINT32_MAX)
    d.ForChildren(defs, [&](uint32_t ot) {
      if (d.nodes[ot].name != "ObjectType") return;
      const Property* cls = d.Prop(ot, 0);
      if (!cls || !cls->IsString()) return;
      const uint32_t pt = d.Child(ot, "PropertyTemplate");
      const uint32_t p70 = pt == UINT32_MAX ? UINT32_MAX : d.Child(pt, "Properties70");
      if (p70 != UINT32_MAX) templates_[std::string(cls->data)] = p70;
    });
  const uint32_t objs = d.Child(0, "Objects");
  if (objs != UINT32_MAX) {
    std::string e;
    bool ok = true;
    d.ForChildren(objs, [&](uint32_t n) {
      if (!ok) return;
      const Property* id = d.Prop(n, 0);
      if (!id || !id->IsNumber()) return;  // not an object record
      Object o;
      o.id = id->AsInt();
      o.node = n;
      o.cls = d.nodes[n].name;
      o.name = ObjectName(d.Prop(n, 1), d.binary, nullptr);
      const Property* sub = d.Prop(n, 2);
      if (sub && sub->IsString()) o.sub = sub->data;
      if (!d.Charge(sizeof(Object) + o.name.size() + 64, &e)) {
        ok = false;
        return;
      }
      if (by_id_.count(o.id)) return;  // duplicate id: keep the first
      by_id_[o.id] = uint32_t(objects.size());
      objects.push_back(std::move(o));
    });
    if (!ok) {
      if (err) *err = e;
      return false;
    }
  }
  children.assign(objects.size(), {});
  parents.assign(objects.size(), {});
  const uint32_t conns = d.Child(0, "Connections");
  if (conns != UINT32_MAX) {
    std::string e;
    bool ok = true;
    d.ForChildren(conns, [&](uint32_t n) {
      if (!ok || d.nodes[n].name != "C") return;
      const Property* type = d.Prop(n, 0);
      const Property* c = d.Prop(n, 1);
      const Property* p = d.Prop(n, 2);
      if (!type || !type->IsString() || !c || !p || !c->IsNumber() || !p->IsNumber()) return;
      const bool op = type->data == "OP";
      if (!op && type->data != "OO") return;
      auto ci = by_id_.find(c->AsInt());
      if (ci == by_id_.end()) return;
      Connection cn;
      cn.child = ci->second;
      if (p->AsInt() != 0) {
        auto pi = by_id_.find(p->AsInt());
        if (pi == by_id_.end()) return;
        cn.parent = pi->second;
      }
      if (op) {
        const Property* name = d.Prop(n, 3);
        if (name && name->IsString()) cn.prop = name->data;
      }
      if (!d.Charge(sizeof(Connection) + 16, &e)) {
        ok = false;
        return;
      }
      const uint32_t k = uint32_t(connections.size());
      connections.push_back(cn);
      parents[cn.child].push_back(k);
      if (cn.parent == UINT32_MAX) root_children.push_back(k);
      else children[cn.parent].push_back(k);
    });
    if (!ok) {
      if (err) *err = e;
      return false;
    }
  }
  return ReadSettings(err) && ReadModels(err);
}

uint32_t Scene::FindProp(uint32_t object, std::string_view name) const {
  auto search = [&](uint32_t p70) -> uint32_t {
    for (uint32_t c = doc->nodes[p70].first_child; c != UINT32_MAX; c = doc->nodes[c].next_sibling) {
      const Property* n = doc->Prop(c, 0);
      if (n && n->IsString() && n->data == name) return c;
    }
    return UINT32_MAX;
  };
  if (object < objects.size()) {
    const uint32_t p70 = doc->Child(objects[object].node, legacy_ ? "Properties60" : "Properties70");
    if (p70 != UINT32_MAX) {
      const uint32_t r = search(p70);
      if (r != UINT32_MAX) return r;
    }
    auto t = templates_.find(std::string(objects[object].cls));
    if (t != templates_.end()) return search(t->second);
  }
  return UINT32_MAX;
}

double Scene::PropNumber(uint32_t object, std::string_view name, double fallback) const {
  const uint32_t p = FindProp(object, name);
  const Property* v = p == UINT32_MAX ? nullptr : doc->Prop(p, value_index_);
  return v && v->IsNumber() ? v->AsDouble() : fallback;
}

bool Scene::PropVec3(uint32_t object, std::string_view name, double out[3]) const {
  const uint32_t p = FindProp(object, name);
  if (p == UINT32_MAX) return false;
  double v[3];
  for (int k = 0; k < 3; ++k) {
    const Property* c = doc->Prop(p, uint32_t(value_index_ + k));
    if (!c || !c->IsNumber()) return false;
    v[k] = c->AsDouble();
  }
  for (int k = 0; k < 3; ++k) out[k] = v[k];
  return true;
}

std::string Scene::PropString(uint32_t object, std::string_view name) const {
  const uint32_t p = FindProp(object, name);
  const Property* v = p == UINT32_MAX ? nullptr : doc->Prop(p, value_index_);
  return v && v->IsString() ? std::string(v->data) : std::string();
}

std::vector<uint32_t> Scene::Sources(uint32_t object, std::string_view cls) const {
  std::vector<uint32_t> out;
  if (object >= objects.size()) return out;
  for (uint32_t k : children[object]) {
    const uint32_t c = connections[k].child;
    if (cls.empty() || objects[c].cls == cls) out.push_back(c);
  }
  return out;
}

std::vector<uint32_t> Scene::Destinations(uint32_t object, std::string_view cls) const {
  std::vector<uint32_t> out;
  if (object >= objects.size()) return out;
  for (uint32_t k : parents[object]) {
    const uint32_t p = connections[k].parent;
    if (p != UINT32_MAX && (cls.empty() || objects[p].cls == cls)) out.push_back(p);
  }
  return out;
}

bool Scene::ReadSettings(std::string* err) {
  (void)err;
  // GlobalSettings is not an object; read its Properties70 directly.
  const uint32_t gs = settings_node_ != UINT32_MAX ? settings_node_ : doc->Child(0, "GlobalSettings");
  const uint32_t p70 = gs == UINT32_MAX ? UINT32_MAX : doc->Child(gs, legacy_ ? "Properties60" : "Properties70");
  auto number = [&](std::string_view name, double fallback) {
    if (p70 == UINT32_MAX) return fallback;
    for (uint32_t c = doc->nodes[p70].first_child; c != UINT32_MAX; c = doc->nodes[c].next_sibling) {
      const Property* n = doc->Prop(c, 0);
      const Property* v = doc->Prop(c, value_index_);
      if (n && n->IsString() && n->data == name) return v && v->IsNumber() ? v->AsDouble() : fallback;
    }
    return fallback;
  };
  double unit = number("UnitScaleFactor", 1.0) * 0.01;
  // snap to the nearest power of ten when within float precision
  for (int e = -8; e <= 9; ++e) {
    const double target = std::pow(10.0, e);
    if (std::fabs(unit - target) <= target * 9.5367431640625e-7) {
      unit = target;
      break;
    }
  }
  if (!(unit > 0) || !std::isfinite(unit)) unit = 0.01;
  settings.unit_meters = unit;
  // Frame rate: TimeMode (FBX ETimeMode), CustomFrameRate for custom.
  static const double kFps[] = {30,  120, 100, 60,     50,         48,   30, 30, 29.97002997,
                                29.97002997, 25, 24, 1000, 23.976023976, 0, 96, 72, 59.94005994};
  const double mode = number("TimeMode", 11);
  int m = (mode >= 0 && mode <= 17) ? int(mode) : 11;
  double fps = kFps[m];
  if (m == 14) fps = number("CustomFrameRate", 24.0);
  settings.fps = fps > 0 && std::isfinite(fps) ? fps : 24.0;
  // Axes: CoordAxis (right), UpAxis, FrontAxis with signs -> target +X, +Y, +Z.
  const int right = SatInt32(number("CoordAxis", 0)), up = SatInt32(number("UpAxis", 1)),
            front = SatInt32(number("FrontAxis", 2));
  const double rs = number("CoordAxisSign", 1) < 0 ? -1 : 1, us = number("UpAxisSign", 1) < 0 ? -1 : 1,
               fs = number("FrontAxisSign", 1) < 0 ? -1 : 1;
  Mat c{};
  c[15] = 1;
  const bool valid = right >= 0 && right < 3 && up >= 0 && up < 3 && front >= 0 && front < 3 &&
                     right != up && up != front && right != front;
  if (valid) {
    c[4 * right + 0] = rs;
    c[4 * up + 1] = us;
    c[4 * front + 2] = fs;
    // determinant of the 3x3 (a reflection means a left-handed source)
    const double det = c[0] * (c[5] * c[10] - c[6] * c[9]) - c[1] * (c[4] * c[10] - c[6] * c[8]) +
                       c[2] * (c[4] * c[9] - c[5] * c[8]);
    settings.left_handed = det < 0;
  } else {
    c = skel::Identity();
    settings.axes_valid = false;
  }
  for (int i = 0; i < 3; ++i)
    for (int j = 0; j < 3; ++j) c[4 * i + j] *= unit;
  settings.axis = c;
  // Creator (application conventions, e.g. Blender's shininess mapping)
  const uint32_t cr = doc->Child(0, "Creator");
  const Property* cp = cr == UINT32_MAX ? nullptr : doc->Prop(cr, 0);
  if (cp && cp->IsString()) settings.creator = std::string(cp->data);
  if (settings.creator.empty()) {
    const uint32_t hx = doc->Child(0, "FBXHeaderExtension");
    const uint32_t c2 = hx == UINT32_MAX ? UINT32_MAX : doc->Child(hx, "Creator");
    const Property* p2 = c2 == UINT32_MAX ? nullptr : doc->Prop(c2, 0);
    if (p2 && p2->IsString()) settings.creator = std::string(p2->data);
  }
  if (!settings.axes_valid) Note("fbx.axes", "invalid GlobalSettings axes; assuming Y-up");
  if (settings.left_handed)
    Note("fbx.left_handed_axes", "left-handed source axes are converted with a reflection");
  return true;
}

bool Scene::ReadModels(std::string* err) {
  model_of.assign(objects.size(), -1);
  for (uint32_t i = 0; i < objects.size(); ++i) {
    if (objects[i].cls != "Model") continue;
    model_of[i] = int(models.size());
    Model m;
    m.object = i;
    models.push_back(m);
  }
  if (!doc->Charge(models.size() * sizeof(Model), err)) return false;
  for (Model& m : models) {
    const uint32_t o = m.object;
    PropVec3(o, "Lcl Translation", m.t);
    PropVec3(o, "Lcl Rotation", m.r);
    PropVec3(o, "Lcl Scaling", m.s);
    PropVec3(o, "RotationOffset", m.roff);
    PropVec3(o, "RotationPivot", m.rp);
    PropVec3(o, "ScalingOffset", m.soff);
    PropVec3(o, "ScalingPivot", m.sp);
    PropVec3(o, "PreRotation", m.pre);
    PropVec3(o, "PostRotation", m.post);
    PropVec3(o, "GeometricTranslation", m.gt);
    PropVec3(o, "GeometricRotation", m.gr);
    PropVec3(o, "GeometricScaling", m.gs);
    m.order = SatInt32(PropNumber(o, "RotationOrder", 0));
    m.rotation_active = PropNumber(o, "RotationActive", 1) != 0 &&
                        PropNumber(o, "RotationSpaceForLimitOnly", 0) == 0;
    m.inherit = SatInt32(PropNumber(o, "InheritType", 1));
    m.visible = PropNumber(o, "Visibility", 1) != 0;
    const std::string_view sub = objects[o].sub;
    m.bone = sub == "LimbNode" || sub == "Limb" || sub == "Root";
    for (uint32_t k : children[o]) {
      const Connection& c = connections[k];
      const Object& src = objects[c.child];
      if (src.cls == "NodeAttribute" && (src.sub == "LimbNode" || src.sub == "Limb" || src.sub == "Root"))
        m.bone = true;
      else if (src.cls == "NodeAttribute" && (src.sub == "Camera" || src.sub == "Light") && m.attribute < 0)
        m.attribute = int(c.child);
      else if (src.cls == "Geometry" && src.sub == "Mesh" && m.geometry < 0)
        m.geometry = int(c.child);
      else if (src.cls == "Geometry" && src.sub != "Mesh" && src.sub != "Shape")
        Note("fbx.geometry_" + std::string(src.sub), "geometry type '" + std::string(src.sub) +
                                                         "' of '" + objects[o].name + "' is not imported");
      else if (src.cls == "Material")
        m.materials.push_back(c.child);
      else if (src.cls == "Texture" && legacy_)
        Note("fbx.legacy_texture", "FBX 6.x texture '" + src.name + "' on model '" + objects[o].name +
                                       "' (not on a material property) is not imported");
    }
  }
  // Parents: the first Model destination (OO); scene root otherwise.
  for (size_t i = 0; i < models.size(); ++i) {
    for (uint32_t k : parents[models[i].object]) {
      const Connection& c = connections[k];
      if (c.parent == UINT32_MAX || !c.prop.empty()) continue;
      const int pm = model_of[c.parent];
      if (pm >= 0 && pm != int(i)) {
        models[i].parent = pm;
        break;
      }
    }
  }
  // Break cycles: walk up from each model with a step bound.
  for (size_t i = 0; i < models.size(); ++i) {
    size_t steps = 0;
    for (int p = models[i].parent; p >= 0; p = models[size_t(p)].parent)
      if (++steps > models.size()) {
        models[i].parent = -1;
        Note("fbx.cycle", "cyclic node parenting broken at '" + objects[models[i].object].name + "'");
        break;
      }
  }
  // Children in connection order.
  for (size_t i = 0; i < models.size(); ++i)
    for (uint32_t k : children[models[i].object]) {
      const int cm = model_of[connections[k].child];
      if (cm >= 0 && models[size_t(cm)].parent == int(i)) models[i].children.push_back(cm);
    }
  for (const Model& m : models) {
    if (m.inherit == 0)
      Note("fbx.inherit_type", "InheritType RrSs (component-wise scale) of '" + objects[m.object].name +
                                   "' is approximated as RSrs");
  }
  return true;
}

void Scene::Evaluate(const std::vector<AnimProp>* anim, double time, std::vector<Mat>* node_world,
                     std::vector<Mat>* geometry_world) const {
  const size_t n = models.size();
  // per-model overridden T/R/S
  std::vector<std::array<double, 9>> trs(n);
  for (size_t i = 0; i < n; ++i) {
    const Model& m = models[i];
    trs[i] = {m.t[0], m.t[1], m.t[2], m.r[0], m.r[1], m.r[2], m.s[0], m.s[1], m.s[2]};
  }
  // Rotations added by additive layers (composed after the base rotation,
  // in the model's rotation order); cleared by an overriding layer.
  std::vector<std::vector<Mat>> extra_rot;
  if (anim)
    for (const AnimProp& a : *anim) {
      const int mi = a.object < model_of.size() ? model_of[a.object] : -1;
      if (mi < 0) continue;
      int base = a.prop == "Lcl Translation" ? 0 : a.prop == "Lcl Rotation" ? 3 : a.prop == "Lcl Scaling" ? 6 : -1;
      if (base < 0) continue;
      auto& v = trs[size_t(mi)];
      double x[3];
      for (int k = 0; k < 3; ++k) x[k] = a.Value(curves, k, time);
      if (!a.additive) {
        for (int k = 0; k < 3; ++k) v[size_t(base + k)] = x[k];
        if (base == 3 && !extra_rot.empty()) extra_rot[size_t(mi)].clear();
      } else if (base == 3 && a.compose_rotation) {
        if (extra_rot.empty()) extra_rot.resize(n);
        extra_rot[size_t(mi)].push_back(EulerMatrix(x, models[size_t(mi)].order));
      } else if (base == 6 && a.compose_scale) {
        for (int k = 0; k < 3; ++k) v[size_t(base + k)] *= x[k];
      } else {
        for (int k = 0; k < 3; ++k) v[size_t(base + k)] += x[k];
      }
    }
  std::vector<Mat> world(n), unscaled(n);
  std::vector<std::array<double, 3>> inherit_scale(n);
  // parents before children: iterative DFS from the roots
  std::vector<int> stack;
  for (size_t i = 0; i < n; ++i)
    if (models[i].parent < 0) stack.push_back(int(i));
  std::vector<char> done(n, 0);
  while (!stack.empty()) {
    const int i = stack.back();
    stack.pop_back();
    if (done[size_t(i)]) continue;
    done[size_t(i)] = 1;
    const Model& m = models[size_t(i)];
    const auto& v = trs[size_t(i)];
    const double t[3] = {v[0], v[1], v[2]}, r[3] = {v[3], v[4], v[5]};
    double s[3] = {v[6], v[7], v[8]};
    // rotation part: Rpre * R * Rpost^-1 (column) == Rpost^-1 R Rpre (row)
    Mat rot;
    if (m.rotation_active) {
      Mat post_inv;
      const Mat post = EulerMatrix(m.post, 0);
      if (!skel::Invert(post, &post_inv)) post_inv = skel::Identity();
      Mat lr = EulerMatrix(r, m.order);
      // additive layer rotations apply before the base (row vectors: first)
      if (!extra_rot.empty())
        for (const Mat& e : extra_rot[size_t(i)]) lr = skel::Mul(e, lr);
      rot = skel::Mul(skel::Mul(post_inv, lr), EulerMatrix(m.pre, 0));
    } else {
      rot = EulerMatrix(r, 0);
    }
    const int p = m.parent;
    double tt[3] = {t[0], t[1], t[2]};
    if (p >= 0 && m.inherit == 2) {
      // Rrs: ignore the parent's scale (translation still in the scaled space)
      for (int k = 0; k < 3; ++k) tt[k] *= inherit_scale[size_t(p)][size_t(k)];
    }
    auto local = [&](bool scaled) {
      Mat l = skel::Identity();
      if (scaled) {
        l = skel::Mul(l, Translate(m.sp, -1));
        l = skel::Mul(l, Scale(s));
        l = skel::Mul(l, Translate(m.sp));
      }
      l = skel::Mul(l, Translate(m.soff));
      l = skel::Mul(l, Translate(m.rp, -1));
      l = skel::Mul(l, rot);
      l = skel::Mul(l, Translate(m.rp));
      l = skel::Mul(l, Translate(m.roff));
      l = skel::Mul(l, Translate(tt));
      return l;
    };
    const Mat l = local(true), lu = local(false);
    inherit_scale[size_t(i)] = {s[0], s[1], s[2]};
    if (p < 0) {
      world[size_t(i)] = skel::Mul(l, settings.axis);
      unscaled[size_t(i)] = skel::Mul(lu, settings.axis);
    } else if (m.inherit == 2) {
      world[size_t(i)] = skel::Mul(l, unscaled[size_t(p)]);
      unscaled[size_t(i)] = skel::Mul(lu, unscaled[size_t(p)]);
    } else {
      world[size_t(i)] = skel::Mul(l, world[size_t(p)]);
      unscaled[size_t(i)] = skel::Mul(lu, world[size_t(p)]);
    }
    for (size_t c = m.children.size(); c-- > 0;) stack.push_back(m.children[c]);
  }
  if (node_world) *node_world = world;
  if (geometry_world) {
    geometry_world->resize(n);
    for (size_t i = 0; i < n; ++i) {
      const Model& m = models[i];
      if (Zero3(m.gt) && Zero3(m.gr) && m.gs[0] == 1 && m.gs[1] == 1 && m.gs[2] == 1) {
        (*geometry_world)[i] = world[i];
        continue;
      }
      Mat g = skel::Mul(skel::Mul(Scale(m.gs), EulerMatrix(m.gr, 0)), Translate(m.gt));
      (*geometry_world)[i] = skel::Mul(g, world[i]);
    }
  }
}

double AnimProp::Value(const std::vector<Curve>& curves_, int k, double t) const {
  if (k < 0 || k > 2) return 0;
  const int c = curves[k];
  return c >= 0 && size_t(c) < curves_.size() ? curves_[size_t(c)].Eval(t) : defaults[k];
}

double Scene::EvalProp(const std::vector<AnimProp>& anim, uint32_t object, const char* prop,
                       double fallback, double time, int comp) const {
  double v = fallback;
  if (comp == 0) {
    v = PropNumber(object, prop, fallback);
  } else {
    double d[3];
    if (comp > 0 && comp < 3 && PropVec3(object, prop, d)) v = d[comp];
  }
  for (const AnimProp& a : anim)
    if (a.object == object && a.prop == prop) {
      const double x = a.Value(curves, comp, time);
      v = a.additive ? v + x : x;
    }
  return v;
}

bool Scene::Animated(const std::vector<AnimProp>& anim, uint32_t object, const char* prop) {
  for (const AnimProp& a : anim)
    if (a.object == object && a.prop == prop) return true;
  return false;
}

std::vector<uint32_t> Scene::Stacks() const {
  std::vector<uint32_t> out;
  for (uint32_t i = 0; i < objects.size(); ++i)
    if (objects[i].cls == "AnimationStack") out.push_back(i);
  return out;
}

bool Scene::StackRange(uint32_t stack, double* begin, double* end) const {
  uint32_t b = FindProp(stack, "LocalStart"), e = FindProp(stack, "LocalStop");
  if (b == UINT32_MAX || e == UINT32_MAX) {
    b = FindProp(stack, "ReferenceStart");
    e = FindProp(stack, "ReferenceStop");
  }
  const Property* bv = b == UINT32_MAX ? nullptr : doc->Prop(b, 4);
  const Property* ev = e == UINT32_MAX ? nullptr : doc->Prop(e, 4);
  if (!bv || !ev || !bv->IsNumber() || !ev->IsNumber()) {
    *begin = *end = 0;
    return false;
  }
  *begin = double(bv->AsInt()) / double(kTicksPerSecond);
  *end = double(ev->AsInt()) / double(kTicksPerSecond);
  return true;
}

bool Scene::Animation(uint32_t stack, std::vector<AnimProp>* out, std::string* err) {
  out->clear();
  const std::vector<uint32_t> layers = Sources(stack, "AnimationLayer");
  if (layers.empty()) return true;
  bool solo = false;
  for (uint32_t layer : layers) solo |= PropNumber(layer, "Solo", 0) != 0;
  if (solo)
    Note("fbx.anim_layer_solo", "animation stack '" + objects[stack].name +
                                    "': layer solo flags are ignored (all unmuted layers are blended)");
  for (size_t li = 0; li < layers.size(); ++li) {
    const uint32_t layer = layers[li];
    const std::string lname = "animation layer '" + objects[layer].name + "' of '" + objects[stack].name + "'";
    if (PropNumber(layer, "Mute", 0) != 0) {
      Note("fbx.anim_layer_muted", lname + " is muted; skipped");
      continue;
    }
    const double weight = PropNumber(layer, "Weight", 100.0);
    if (li > 0 && std::fabs(weight - 100.0) > 1e-3) {
      Note("fbx.anim_layer_weight", lname + " has weight " + std::to_string(weight) +
                                        "%; only full-weight layers are blended, skipped");
      continue;
    }
    if (li > 0) {
      // an animated layer weight cannot be blended either
      bool animated_weight = false;
      for (uint32_t k : children[layer]) {
        const Connection& c = connections[k];
        if (objects[c.child].cls == "AnimationCurveNode" && c.prop == "Weight") animated_weight = true;
      }
      if (animated_weight) {
        Note("fbx.anim_layer_weight", lname + " has an animated weight; skipped");
        continue;
      }
    }
    const int mode = SatInt32(PropNumber(layer, "BlendMode", 0));
    const bool additive = li > 0 && mode == 0;  // the bottom layer replaces the static values
    if (li > 0 && mode != 0 && mode != 1 && mode != 2)
      Note("fbx.anim_layer_blend", lname + " has an unknown blend mode; treated as override");
    const bool compose_rotation = PropNumber(layer, "RotationAccumulationMode", 0) == 0;
    const bool compose_scale = PropNumber(layer, "ScaleAccumulationMode", 0) == 0;
    if (!LayerProps(layer, int(li), additive, compose_rotation, compose_scale, out, err)) return false;
  }
  return true;
}

bool Scene::LayerProps(uint32_t layer, int index, bool additive, bool compose_rotation, bool compose_scale,
                       std::vector<AnimProp>* out, std::string* err) {
  for (uint32_t cn : Sources(layer, "AnimationCurveNode")) {
    // destination property (OP connection from the curve node)
    for (uint32_t k : parents[cn]) {
      const Connection& c = connections[k];
      if (c.parent == UINT32_MAX || c.prop.empty()) continue;
      AnimProp a;
      a.object = c.parent;
      a.prop = std::string(c.prop);
      a.layer = index;
      a.additive = additive;
      a.compose_rotation = compose_rotation;
      a.compose_scale = compose_scale;
      static const char* kComp[3][3] = {{"d|X", "d|Y", "d|Z"}, {"d|R", "d|G", "d|B"}, {"", "", ""}};
      // single-channel nodes (d|DeformPercent, d|Visibility, ...) use slot 0
      int slot = 0;
      for (uint32_t q : children[cn]) {
        const Connection& cc = connections[q];
        if (objects[cc.child].cls != "AnimationCurve") continue;
        int comp = -1;
        for (int g = 0; g < 2 && comp < 0; ++g)
          for (int x = 0; x < 3; ++x)
            if (cc.prop == kComp[g][x]) comp = x;
        if (comp < 0) comp = slot < 3 ? slot++ : -1;
        if (comp < 0) continue;
        // decode the curve
        const uint32_t co = cc.child;
        Curve cv;
        std::vector<int64_t> ktime, kflags, krefs;
        std::vector<double> kval, kdata;
        if (!doc->Ints(Child(co, "KeyTime"), &ktime, err) || !doc->Doubles(Child(co, "KeyValueFloat"), &kval, err) ||
            !doc->Ints(Child(co, "KeyAttrFlags"), &kflags, err) ||
            !doc->Doubles(Child(co, "KeyAttrDataFloat"), &kdata, err) ||
            !doc->Ints(Child(co, "KeyAttrRefCount"), &krefs, err))
          return false;
        if (ktime.size() != kval.size()) {
          Note("fbx.anim_curve", "animation curve with mismatched key arrays ignored");
          continue;
        }
        const size_t nk = ktime.size();
        if (!doc->Charge(nk * (8 + 4 + 4 + 16), err)) return false;
        cv.times.resize(nk);
        cv.values.resize(nk);
        cv.flags.assign(nk, 0x4);
        std::vector<float> attr(4 * nk, 0.0f);
        bool sorted = true;
        for (size_t i = 0; i < nk; ++i) {
          cv.times[i] = double(ktime[i]) / double(kTicksPerSecond);
          cv.values[i] = SatFloat(kval[i]);
          if (i && cv.times[i] < cv.times[i - 1]) sorted = false;
        }
        if (!sorted) {
          Note("fbx.anim_curve", "animation curve with unsorted key times ignored");
          continue;
        }
        // expand run-length attributes (RefCount keys share one attribute)
        size_t key = 0;
        for (size_t a2 = 0; a2 < kflags.size() && key < nk; ++a2) {
          const int64_t refs = a2 < krefs.size() ? krefs[a2] : int64_t(nk - key);
          for (int64_t r = 0; r < refs && key < nk; ++r, ++key) {
            cv.flags[key] = uint32_t(kflags[a2]);
            for (int q2 = 0; q2 < 4; ++q2)
              attr[4 * key + size_t(q2)] = 4 * a2 + size_t(q2) < kdata.size() ? SatFloat(kdata[4 * a2 + size_t(q2)]) : 0.0f;
          }
        }
        cv.Resolve(attr);
        a.curves[comp] = int(curves.size());
        curves.push_back(std::move(cv));
      }
      // defaults from the curve node (d|X, d|Y, d|Z or the single channel)
      const uint32_t p70 = Child(cn, "Properties70");
      if (p70 != UINT32_MAX) {
        int idx = 0;
        doc->ForChildren(p70, [&](uint32_t pn) {
          const Property* nm = doc->Prop(pn, 0);
          const Property* v = doc->Prop(pn, 4);
          if (!nm || !nm->IsString() || !v || !v->IsNumber()) return;
          int comp = -1;
          for (int g = 0; g < 2 && comp < 0; ++g)
            for (int x = 0; x < 3; ++x)
              if (nm->data == kComp[g][x]) comp = x;
          if (comp < 0 && nm->data.substr(0, 2) == "d|") comp = idx < 3 ? idx : -1;
          ++idx;
          if (comp >= 0) a.defaults[comp] = v->AsDouble();
        });
      }
      out->push_back(std::move(a));
    }
  }
  return true;
}

// ------------------------------------------------------------ geometry

bool Scene::ReadLayer(uint32_t geom_node, const char* element, const char* values_name,
                      const char* index_name, int width, uint32_t el,
                      const std::vector<int32_t>& corner_vertex, const std::vector<int32_t>& corner_face,
                      size_t num_points, size_t num_faces, LayerData* out, std::string* err) const {
  (void)geom_node;
  out->width = width;
  const uint32_t mapn = doc->Child(el, "MappingInformationType");
  const uint32_t refn = doc->Child(el, "ReferenceInformationType");
  const Property* mp = mapn == UINT32_MAX ? nullptr : doc->Prop(mapn, 0);
  const Property* rp = refn == UINT32_MAX ? nullptr : doc->Prop(refn, 0);
  const std::string_view mapping = mp && mp->IsString() ? mp->data : "ByPolygonVertex";
  const std::string_view ref = rp && rp->IsString() ? rp->data : "Direct";
  const uint32_t nm = doc->Child(el, "Name");
  const Property* np = nm == UINT32_MAX ? nullptr : doc->Prop(nm, 0);
  if (np && np->IsString()) out->name = std::string(np->data);
  if (!doc->Doubles(doc->Child(el, values_name), &out->values, err)) return false;
  const size_t nvalues = out->values.size() / size_t(width);
  std::vector<int64_t> index;
  const bool indexed = ref == "IndexToDirect" || ref == "Index";
  if (indexed && !doc->Ints(doc->Child(el, index_name), &index, err)) return false;
  const size_t corners = corner_vertex.size();
  if (!doc->Charge(corners * 4, err)) return false;
  out->indices.resize(corners);
  size_t bad = 0;
  for (size_t c = 0; c < corners; ++c) {
    size_t slot;
    if (mapping == "ByPolygonVertex") slot = c;
    else if (mapping == "ByVertice" || mapping == "ByVertex" || mapping == "ByControlPoint")
      slot = size_t(corner_vertex[c]);
    else if (mapping == "ByPolygon") slot = size_t(corner_face[c]);
    else if (mapping == "AllSame") slot = 0;
    else {
      out->indices.clear();
      return true;  // ByEdge and unknown mappings: dropped by the caller
    }
    int64_t v = int64_t(slot);
    if (indexed) v = slot < index.size() ? index[slot] : -1;
    if (v < 0 || size_t(v) >= nvalues) {
      ++bad;
      v = 0;
    }
    out->indices[c] = int32_t(v);
  }
  (void)num_points;
  (void)num_faces;
  if (bad && nvalues == 0) {
    out->indices.clear();
    return true;
  }
  if (bad) {
    std::string msg = std::string(element) + ": " + std::to_string(bad) + " out-of-range indices clamped to 0";
    const_cast<Scene*>(this)->Note("fbx.layer_index", msg);
  }
  return true;
}

bool Scene::ReadMesh(uint32_t geometry, MeshGeom* out, std::string* err) const {
  *out = MeshGeom{};
  const uint32_t g = objects[geometry].node;
  if (!doc->Doubles(doc->Child(g, "Vertices"), &out->points, err)) return false;
  if (out->points.size() % 3) {
    if (err) *err = "FBX: Vertices of '" + objects[geometry].name + "' is not a multiple of 3";
    return false;
  }
  const size_t np = out->points.size() / 3;
  std::vector<int64_t> pvi;
  if (!doc->Ints(doc->Child(g, "PolygonVertexIndex"), &pvi, err)) return false;
  const size_t corners = pvi.size();
  if (!doc->Charge(corners * 12, err)) return false;
  std::vector<int32_t> corner_vertex(corners), corner_face(corners);
  std::vector<std::pair<size_t, size_t>> faces;  // [begin, end) corners
  size_t begin = 0, face = 0;
  for (size_t c = 0; c < corners; ++c) {
    int64_t v = pvi[c];
    const bool last = v < 0;
    if (last) v = ~v;
    if (v < 0 || size_t(v) >= np) {
      if (err) *err = "FBX: polygon vertex index out of range in '" + objects[geometry].name + "'";
      return false;
    }
    corner_vertex[c] = int32_t(v);
    corner_face[c] = int32_t(face);
    if (last || c + 1 == corners) {
      faces.push_back({begin, c + 1});
      begin = c + 1;
      ++face;
    }
  }
  const size_t nfaces = faces.size();
  // layer elements (lowest index first)
  auto element = [&](const char* name, std::vector<uint32_t>* all) {
    std::vector<std::pair<int64_t, uint32_t>> found;
    doc->ForChildren(g, [&](uint32_t c) {
      if (doc->nodes[c].name != name) return;
      const Property* ix = doc->Prop(c, 0);
      found.push_back({ix && ix->IsNumber() ? ix->AsInt() : 0, c});
    });
    std::stable_sort(found.begin(), found.end(),
                     [](const std::pair<int64_t, uint32_t>& a, const std::pair<int64_t, uint32_t>& b) {
                       return a.first < b.first;
                     });
    all->clear();
    for (auto& f : found) all->push_back(f.second);
  };
  std::vector<uint32_t> els;
  LayerData normals;
  std::vector<LayerData> uvs, colors;
  element("LayerElementNormal", &els);
  if (!els.empty() && !ReadLayer(g, "normals", "Normals", "NormalsIndex", 3, els[0], corner_vertex,
                                 corner_face, np, nfaces, &normals, err))
    return false;
  element("LayerElementUV", &els);
  for (uint32_t e : els) {
    LayerData uv;
    if (!ReadLayer(g, "uv", "UV", "UVIndex", 2, e, corner_vertex, corner_face, np, nfaces, &uv, err))
      return false;
    if (!uv.indices.empty()) uvs.push_back(std::move(uv));
  }
  element("LayerElementColor", &els);
  for (uint32_t e : els) {
    LayerData col;
    if (!ReadLayer(g, "colors", "Colors", "ColorIndex", 4, e, corner_vertex, corner_face, np, nfaces, &col, err))
      return false;
    if (!col.indices.empty()) colors.push_back(std::move(col));
  }
  // materials per polygon
  std::vector<int64_t> mats;
  bool all_same = false;
  element("LayerElementMaterial", &els);
  if (!els.empty()) {
    if (!doc->Ints(doc->Child(els[0], "Materials"), &mats, err)) return false;
    const uint32_t mapn = doc->Child(els[0], "MappingInformationType");
    const Property* mp = mapn == UINT32_MAX ? nullptr : doc->Prop(mapn, 0);
    all_same = mp && mp->IsString() && mp->data == "AllSame";
  }
  // emit faces of >= 3 vertices
  auto keep = [&](const LayerData& l) { return !l.indices.empty() && l.indices.size() == corners; };
  out->has_normals = keep(normals);
  if (out->has_normals) {
    out->normals.values = std::move(normals.values);
    out->normals.width = 3;
    out->normals.name = normals.name;
  }
  std::vector<const std::vector<int32_t>*> color_src;
  for (auto& col : colors)
    if (keep(col)) {
      LayerData l;
      l.values = std::move(col.values);
      l.width = 4;
      l.name = col.name;
      l.indices.reserve(corners);
      out->colors.push_back(std::move(l));
      color_src.push_back(&col.indices);
    }
  for (auto& uv : uvs)
    if (keep(uv)) {
      LayerData l;
      l.values = std::move(uv.values);
      l.width = 2;
      l.name = uv.name;
      l.indices.reserve(corners);
      out->uvs.push_back(std::move(l));
    }
  std::vector<const std::vector<int32_t>*> uv_src;
  for (auto& uv : uvs)
    if (keep(uv)) uv_src.push_back(&uv.indices);
  for (size_t f = 0; f < nfaces; ++f) {
    const size_t b = faces[f].first, e = faces[f].second;
    if (e - b < 3) continue;
    out->counts.push_back(int32_t(e - b));
    for (size_t c = b; c < e; ++c) {
      out->indices.push_back(corner_vertex[c]);
      if (out->has_normals) out->normals.indices.push_back(normals.indices[c]);
      for (size_t u = 0; u < color_src.size(); ++u) out->colors[u].indices.push_back((*color_src[u])[c]);
      for (size_t u = 0; u < uv_src.size(); ++u) out->uvs[u].indices.push_back((*uv_src[u])[c]);
    }
    int32_t m = -1;
    if (all_same && !mats.empty()) m = int32_t(mats[0]);
    else if (f < mats.size()) m = int32_t(mats[f]);
    out->face_materials.push_back(m);
  }
  return true;
}

}  // namespace fbx
}  // namespace lightusd
