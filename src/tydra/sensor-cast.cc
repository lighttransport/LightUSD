// SPDX-License-Identifier: Apache-2.0
#include "tydra/sensor-cast.hh"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>

#include "eval/xform-eval.hh"
#include "stage/stage.hh"
#include "tydra/render-extract.hh"
#include "tydra/stage-physics-util.hh"

namespace lightusd {
namespace tydra {

using namespace phys;

namespace {

constexpr double kInf = 1e300;
const double kPi = 3.14159265358979323846;

void XformPoint(const double* m, const double* p, double* o) {
  for (int c = 0; c < 3; ++c) o[c] = p[0] * m[c] + p[1] * m[4 + c] + p[2] * m[8 + c] + m[12 + c];
}
void XformDir(const double* m, const double* d, double* o) {
  for (int c = 0; c < 3; ++c) o[c] = d[0] * m[c] + d[1] * m[4 + c] + d[2] * m[8 + c];
}
double Dot(const double* a, const double* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
void Normalize(double* v) {
  const double l = std::sqrt(Dot(v, v));
  if (l > 0) for (int i = 0; i < 3; ++i) v[i] /= l;
}

// Both are inherited: one invisible ancestor hides a prim, and the nearest
// authored purpose applies.
bool Skip(const UsdPrim& p) {
  std::string purpose;
  for (UsdPrim a = p; a; a = a.GetParent()) {
    if (GetTok(a, "visibility") == "invisible") return true;
    if (purpose.empty() && a.HasAuthoredProperty("purpose")) purpose = GetTok(a, "purpose");
  }
  return purpose == "guide" || purpose == "proxy";
}

std::string LabelOf(const UsdPrim& prim) {
  for (UsdPrim a = prim; a; a = a.GetParent()) {
    for (const std::string& name : a.GetPropertyNames()) {
      if (name.compare(0, 17, "semantics:labels:") != 0) continue;
      const Value* v = a.GetPropertyValue(name);
      if (!v) continue;
      auto arr = v->as_token_array();
      if (arr && arr.size()) return std::string(arr[0]);
    }
  }
  return {};
}

// Intersection in object space; d is not normalized so t is the same parameter as in world space.
// Returns the nearest t in (tmin, tmax] and the object-space normal.
bool HitSphere(const double* o, const double* d, const double* c, double r, double tmin, double tmax, double* t, double* n) {
  const double oc[3] = {o[0] - c[0], o[1] - c[1], o[2] - c[2]};
  const double a = Dot(d, d), b = Dot(oc, d), cc = Dot(oc, oc) - r * r;
  const double disc = b * b - a * cc;
  if (disc < 0 || a == 0) return false;
  const double sq = std::sqrt(disc);
  for (double s : {(-b - sq) / a, (-b + sq) / a}) {
    if (s > tmin && s <= tmax) {
      *t = s;
      for (int i = 0; i < 3; ++i) n[i] = (o[i] + s * d[i] - c[i]) / r;
      return true;
    }
  }
  return false;
}

// Cylinder along `axis`, radius r, half-length hh; caps optional (capsule uses the open side only).
bool HitCylinder(const double* o, const double* d, int axis, double r, double hh, bool caps, double tmin, double tmax, double* t, double* n) {
  const int u = (axis + 1) % 3, v = (axis + 2) % 3;
  double best = tmax;
  bool found = false;
  const double a = d[u] * d[u] + d[v] * d[v], b = o[u] * d[u] + o[v] * d[v], c = o[u] * o[u] + o[v] * o[v] - r * r;
  if (a > 0) {
    const double disc = b * b - a * c;
    if (disc >= 0) {
      const double sq = std::sqrt(disc);
      for (double s : {(-b - sq) / a, (-b + sq) / a}) {
        if (s > tmin && s <= best && std::fabs(o[axis] + s * d[axis]) <= hh) {
          best = s, found = true;
          n[axis] = 0, n[u] = (o[u] + s * d[u]) / r, n[v] = (o[v] + s * d[v]) / r;
          break;
        }
      }
    }
  }
  if (caps && d[axis] != 0) {
    for (double sign : {-1.0, 1.0}) {
      const double s = (sign * hh - o[axis]) / d[axis];
      if (s > tmin && s <= best) {
        const double x = o[u] + s * d[u], y = o[v] + s * d[v];
        if (x * x + y * y <= r * r) {
          best = s, found = true;
          n[u] = n[v] = 0, n[axis] = sign;
        }
      }
    }
  }
  if (found) *t = best;
  return found;
}

bool HitBox(const double* o, const double* d, double half, double tmin, double tmax, double* t, double* n) {
  double t0 = -kInf, t1 = kInf;
  int axis = -1, exit_axis = -1;
  double sign = 0, exit_sign = 0;
  for (int i = 0; i < 3; ++i) {
    if (d[i] == 0) {
      if (std::fabs(o[i]) > half) return false;
      continue;
    }
    double a = (-half - o[i]) / d[i], b = (half - o[i]) / d[i], sg = -1;
    if (a > b) std::swap(a, b), sg = 1;
    if (a > t0) t0 = a, axis = i, sign = sg;
    if (b < t1) t1 = b, exit_axis = i, exit_sign = -sg;
    if (t0 > t1) return false;
  }
  // the entry face, or the exit face when the range starts inside
  if (!(t0 > tmin)) t0 = t1, axis = exit_axis, sign = exit_sign;
  if (axis < 0 || !(t0 > tmin && t0 <= tmax)) return false;
  *t = t0;
  n[0] = n[1] = n[2] = 0;
  n[axis] = sign;
  return true;
}

uint64_t Mix(uint64_t x) {
  x += 0x9E3779B97F4A7C15ull;
  x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
  x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
  return x ^ (x >> 31);
}
double U01(uint64_t k) { return (static_cast<double>(Mix(k) >> 11) + 0.5) * (1.0 / 9007199254740992.0); }

}  // namespace

bool ApplySensorNoise(const SensorNoise& n, uint64_t index, double* range) {
  if (n.dropout > 0 && U01(Mix(n.seed) ^ Mix(index * 2 + 1)) < n.dropout) return false;
  if (*range >= 0 && n.sigma > 0) {
    const double u1 = U01(Mix(n.seed ^ 0x1234) ^ Mix(index * 4 + 2)), u2 = U01(Mix(n.seed ^ 0x5678) ^ Mix(index * 4 + 3));
    *range += n.sigma * std::sqrt(-2.0 * std::log(u1)) * std::cos(2 * kPi * u2);
    if (*range < 0) *range = 0;
  }
  if (n.cutoff > 0) *range = std::max(-n.cutoff, std::min(n.cutoff, *range));
  return true;
}

bool SensorScene::Build(const Stage& stage, double time, SensorScene* out, std::string* err) {
  *out = SensorScene();
  std::map<std::string, int> label_ids;
  std::string failure;
  stage.TraverseInstanceProxies([&](const UsdPrim& p) {
    const std::string& t = p.GetTypeName();
    int kind = -1;
    if (t == "Mesh") kind = 0;
    else if (t == "Sphere") kind = 1;
    else if (t == "Cube") kind = 2;
    else if (t == "Cylinder") kind = 3;
    else if (t == "Capsule") kind = 4;
    if (kind < 0 || Skip(p)) return true;
    SensorObject o;
    o.path = p.GetPath().str();
    o.kind = kind;
    Mat w = Identity(), inv;
    ComputeWorldTransform(stage, p, w.m, time);
    if (!Invert(w, &inv)) return true;
    std::memcpy(o.world, w.m, sizeof o.world);
    std::memcpy(o.inverse, inv.m, sizeof o.inverse);
    GetNum(p, "radius", &o.radius);
    GetNum(p, "height", &o.height);
    o.size = 2;
    GetNum(p, "size", &o.size);
    if (kind == 1 && o.radius == 0) o.radius = 1;
    if (kind >= 3) {
      if (o.radius == 0) o.radius = 1;
      if (o.height == 0) o.height = 2;
      const std::string ax = GetTok(p, "axis");
      o.axis = ax == "X" ? 0 : ax == "Y" ? 1 : 2;
    }
    o.semantic = LabelOf(p);
    if (!o.semantic.empty()) {
      auto it = label_ids.find(o.semantic);
      if (it == label_ids.end()) {
        out->labels.push_back(o.semantic);
        it = label_ids.emplace(o.semantic, static_cast<int>(out->labels.size())).first;
      }
      o.semantic_id = it->second;
    }
    for (UsdPrim a = p; a && !o.affordance_id; a = a.GetParent()) {
      bool has = false;
      for (const std::string& api : a.GetAppliedSchemas())
        if (api.compare(0, 18, "LusdAffordanceAPI:") == 0) has = true;
      if (!has) continue;
      const std::string ap = a.GetPath().str();
      size_t k = 0;
      while (k < out->affordance_prims.size() && out->affordance_prims[k] != ap) ++k;
      if (k == out->affordance_prims.size()) out->affordance_prims.push_back(ap);
      o.affordance_id = static_cast<int>(k) + 1;
    }
    const int index = static_cast<int>(out->objects.size());
    if (kind == 0) {
      std::vector<double> pts;
      ValueArrayRead<float> rest;
      if (ReadFloatArray(p, "points", time, &rest)) {
        std::vector<float> skinned;
        std::string why;
        if (!EvaluateSkinnedPoints(stage, p, time, rest, &skinned, &why)) {
          failure = "cannot skin " + o.path + ": " + why;
          return false;
        }
        if (skinned.empty()) pts.assign(rest.begin(), rest.end());
        else pts.assign(skinned.begin(), skinned.end());
      } else if (const Value* pv = Prop(p, "points")) {
        pts = Arr(pv);  // point types other than float3[]
      }
      const std::vector<double> idx = Arr(Prop(p, "faceVertexIndices")), counts = Arr(Prop(p, "faceVertexCounts"));
      const size_t nv = pts.size() / 3;
      size_t at = 0;
      for (double cd : counts) {
        const size_t c = phys::FaceCount(cd);
        if (c >= 3 && at + c <= idx.size()) {
          double v[3][3];
          auto load = [&](size_t k, double* dst) {
            const size_t i = phys::FaceIndex(idx[at + k]);
            if (i >= nv) return false;
            XformPoint(o.world, &pts[3 * i], dst);
            return true;
          };
          bool ok = load(0, v[0]);
          for (size_t k = 1; ok && k + 1 < c; ++k) {
            ok = load(k, v[1]) && load(k + 1, v[2]);
            if (ok) {
              for (auto& q : v) out->tri_.insert(out->tri_.end(), q, q + 3);
              out->tri_object_.push_back(index);
            }
          }
        }
        at += c;
      }
    }
    out->objects.push_back(std::move(o));
    return true;
  });
  if (!failure.empty()) {
    *err = failure;
    return false;
  }
  if (out->objects.empty()) {
    *err = "no castable geometry (Mesh, Sphere, Cube, Cylinder, Capsule) in the stage";
    return false;
  }
  if (!out->tri_object_.empty()) {
    std::vector<int> ids(out->tri_object_.size());
    for (size_t i = 0; i < ids.size(); ++i) ids[i] = static_cast<int>(i);
    out->nodes_.reserve(ids.size() / 2 + 2);
    out->BuildNode(&ids, 0, ids.size());
    out->order_ = std::move(ids);
  }
  return true;
}

int SensorScene::BuildNode(std::vector<int>* ids, size_t a, size_t b) {
  const int index = static_cast<int>(nodes_.size());
  nodes_.emplace_back();
  Node node;
  for (int c = 0; c < 3; ++c) node.lo[c] = kInf, node.hi[c] = -kInf;
  double clo[3] = {kInf, kInf, kInf}, chi[3] = {-kInf, -kInf, -kInf};
  for (size_t i = a; i < b; ++i) {
    const double* t = &tri_[9 * static_cast<size_t>((*ids)[i])];
    double cen[3] = {0, 0, 0};
    for (int v = 0; v < 3; ++v)
      for (int c = 0; c < 3; ++c) {
        node.lo[c] = std::min(node.lo[c], t[3 * v + c]);
        node.hi[c] = std::max(node.hi[c], t[3 * v + c]);
        cen[c] += t[3 * v + c] / 3;
      }
    for (int c = 0; c < 3; ++c) clo[c] = std::min(clo[c], cen[c]), chi[c] = std::max(chi[c], cen[c]);
  }
  if (b - a <= 4) {
    node.first = static_cast<int>(a), node.count = static_cast<int>(b - a);
    nodes_[static_cast<size_t>(index)] = node;
    return index;
  }
  int axis = 0;
  for (int c = 1; c < 3; ++c) if (chi[c] - clo[c] > chi[axis] - clo[axis]) axis = c;
  const size_t mid = (a + b) / 2;
  std::nth_element(ids->begin() + static_cast<long>(a), ids->begin() + static_cast<long>(mid), ids->begin() + static_cast<long>(b), [&](int x, int y) {
    const double* tx = &tri_[9 * static_cast<size_t>(x)];
    const double* ty = &tri_[9 * static_cast<size_t>(y)];
    return tx[axis] + tx[3 + axis] + tx[6 + axis] < ty[axis] + ty[3 + axis] + ty[6 + axis];
  });
  node.left = BuildNode(ids, a, mid);
  node.right = BuildNode(ids, mid, b);
  nodes_[static_cast<size_t>(index)] = node;
  return index;
}

bool SensorScene::Cast(const double o[3], const double dir[3], double tmin, double tmax, SensorHit* hit) const {
  *hit = SensorHit();
  double d[3] = {dir[0], dir[1], dir[2]};
  Normalize(d);
  double best = tmax;
  int best_obj = -1, best_tri = -1;
  double bu = 0, bv = 0;
  double bn[3] = {0, 0, 0};
  // triangles
  if (!nodes_.empty()) {
    const double inv[3] = {d[0] != 0 ? 1.0 / d[0] : kInf, d[1] != 0 ? 1.0 / d[1] : kInf, d[2] != 0 ? 1.0 / d[2] : kInf};
    int stack[128];
    int sp = 0;
    stack[sp++] = 0;
    while (sp) {
      const Node& nd = nodes_[static_cast<size_t>(stack[--sp])];
      double t0 = tmin, t1 = best;
      for (int c = 0; c < 3; ++c) {
        double a = (nd.lo[c] - o[c]) * inv[c], b = (nd.hi[c] - o[c]) * inv[c];
        if (a > b) std::swap(a, b);
        t0 = std::max(t0, a), t1 = std::min(t1, b);
      }
      if (t0 > t1) continue;
      if (nd.count == 0) {
        if (sp + 2 <= 128) stack[sp++] = nd.left, stack[sp++] = nd.right;
        continue;
      }
      for (int k = 0; k < nd.count; ++k) {
        const int ti = order_[static_cast<size_t>(nd.first + k)];
        const double* t = &tri_[9 * static_cast<size_t>(ti)];
        const double e1[3] = {t[3] - t[0], t[4] - t[1], t[5] - t[2]}, e2[3] = {t[6] - t[0], t[7] - t[1], t[8] - t[2]};
        const double p[3] = {d[1] * e2[2] - d[2] * e2[1], d[2] * e2[0] - d[0] * e2[2], d[0] * e2[1] - d[1] * e2[0]};
        const double det = Dot(e1, p);
        if (std::fabs(det) < 1e-18) continue;
        const double id = 1.0 / det;
        const double s[3] = {o[0] - t[0], o[1] - t[1], o[2] - t[2]};
        const double u = Dot(s, p) * id;
        if (u < 0 || u > 1) continue;
        const double q[3] = {s[1] * e1[2] - s[2] * e1[1], s[2] * e1[0] - s[0] * e1[2], s[0] * e1[1] - s[1] * e1[0]};
        const double v = Dot(d, q) * id;
        if (v < 0 || u + v > 1) continue;
        const double tt = Dot(e2, q) * id;
        if (tt > tmin && tt < best) {
          best = tt, best_obj = tri_object_[static_cast<size_t>(ti)];
          best_tri = ti, bu = u, bv = v;
          bn[0] = e1[1] * e2[2] - e1[2] * e2[1], bn[1] = e1[2] * e2[0] - e1[0] * e2[2], bn[2] = e1[0] * e2[1] - e1[1] * e2[0];
        }
      }
    }
  }
  // analytic shapes, in their own space
  for (size_t i = 0; i < objects.size(); ++i) {
    const SensorObject& ob = objects[i];
    if (ob.kind == 0) continue;
    double lo[3], ld[3];
    XformPoint(ob.inverse, o, lo);
    XformDir(ob.inverse, d, ld);
    double t = 0, n[3] = {0, 0, 0};
    bool ok = false;
    if (ob.kind == 1) {
      const double c[3] = {0, 0, 0};
      ok = HitSphere(lo, ld, c, ob.radius, tmin, best, &t, n);
    } else if (ob.kind == 2) {
      ok = HitBox(lo, ld, ob.size / 2, tmin, best, &t, n);
    } else if (ob.kind == 3) {
      ok = HitCylinder(lo, ld, ob.axis, ob.radius, ob.height / 2, true, tmin, best, &t, n);
    } else {
      double tb = best, nb[3] = {0, 0, 0};
      double ts, ns[3];
      bool found = false;
      if (HitCylinder(lo, ld, ob.axis, ob.radius, ob.height / 2, false, tmin, tb, &ts, ns)) tb = ts, found = true, std::memcpy(nb, ns, sizeof nb);
      for (double sign : {-1.0, 1.0}) {
        double c[3] = {0, 0, 0};
        c[ob.axis] = sign * ob.height / 2;
        if (HitSphere(lo, ld, c, ob.radius, tmin, tb, &ts, ns) && sign * (lo[ob.axis] + ts * ld[ob.axis]) >= ob.height / 2 - 1e-12)
          tb = ts, found = true, std::memcpy(nb, ns, sizeof nb);
      }
      ok = found;
      t = tb;
      std::memcpy(n, nb, sizeof n);
    }
    if (ok && t < best) {
      best = t, best_obj = static_cast<int>(i), best_tri = -1;
      // normal to world: row-vector n * inverse^T
      for (int c = 0; c < 3; ++c) bn[c] = n[0] * ob.inverse[4 * c] + n[1] * ob.inverse[4 * c + 1] + n[2] * ob.inverse[4 * c + 2];
    }
  }
  if (best_obj < 0) return false;
  hit->hit = true;
  hit->t = best;
  hit->object = best_obj;
  hit->triangle = best_tri;
  if (best_tri >= 0) hit->u = bu, hit->v = bv;
  for (int c = 0; c < 3; ++c) hit->point[c] = o[c] + best * d[c];
  Normalize(bn);
  if (Dot(bn, d) > 0) for (double& x : bn) x = -x;
  std::memcpy(hit->normal, bn, sizeof bn);
  return true;
}

bool SensorScene::TrianglePoint(int triangle, double u, double v, double out[3]) const {
  if (triangle < 0 || static_cast<size_t>(triangle) >= tri_object_.size()) return false;
  const double* t = &tri_[9 * static_cast<size_t>(triangle)];
  for (int c = 0; c < 3; ++c) out[c] = (1 - u - v) * t[c] + u * t[3 + c] + v * t[6 + c];
  return true;
}

bool SensorScene::SameTopology(const SensorScene& other) const {
  if (objects.size() != other.objects.size() || tri_object_ != other.tri_object_) return false;
  for (size_t i = 0; i < objects.size(); ++i)
    if (objects[i].path != other.objects[i].path) return false;
  return true;
}

bool SensorFrame(const Stage& stage, const std::string& path, double time, double m[16], std::string* err) {
  const UsdPrim p = stage.GetPrimAtPath(Path(path));
  if (!p || !ComputeWorldTransform(stage, p, m, time)) {
    *err = "no such prim: " + path;
    return false;
  }
  return true;
}

double RangefinderCast(const SensorScene& scene, const double f[16], double cutoff) {
  const double o[3] = {f[12], f[13], f[14]};
  const double z[3] = {0, 0, 1};
  double d[3];
  XformDir(f, z, d);
  SensorHit h;
  double r = scene.Cast(o, d, 1e-9, 1e30, &h) ? h.t : -1.0;
  if (cutoff > 0 && r > cutoff) r = cutoff;
  return r;
}

bool LidarScan(const Stage& stage, const std::string& sensor_path, const LidarSpec& spec, double time, std::vector<LidarPoint>* points,
               std::vector<std::string>* object_paths, std::string* err) {
  points->clear();
  SensorScene scene;
  if (!SensorScene::Build(stage, time, &scene, err)) return false;
  double f[16];
  if (!SensorFrame(stage, sensor_path, time, f, err)) return false;
  if (spec.elevations_deg.empty() || spec.azimuth_count < 1) { *err = "lidar needs at least one ring and one azimuth step"; return false; }
  const double o[3] = {f[12], f[13], f[14]};
  uint64_t index = 0;
  for (size_t r = 0; r < spec.elevations_deg.size(); ++r) {
    const double el = spec.elevations_deg[r] * kPi / 180;
    for (int c = 0; c < spec.azimuth_count; ++c, ++index) {
      const double frac = spec.azimuth_count == 1 ? 0.0 : static_cast<double>(c) / spec.azimuth_count;
      const double az = (spec.azimuth_min_deg + (spec.azimuth_max_deg - spec.azimuth_min_deg) * frac) * kPi / 180;
      const double ls[3] = {std::cos(el) * std::cos(az), std::cos(el) * std::sin(az), std::sin(el)};
      double d[3];
      XformDir(f, ls, d);
      SensorHit h;
      if (!scene.Cast(o, d, spec.range_min, spec.range_max, &h)) continue;
      double range = h.t;
      if (!ApplySensorNoise(spec.noise, index, &range)) continue;
      if (range < spec.range_min) continue;
      double dn[3] = {d[0], d[1], d[2]};
      Normalize(dn);
      LidarPoint pt;
      for (int k = 0; k < 3; ++k) pt.xyz[k] = static_cast<float>(ls[k] * range);
      pt.range = static_cast<float>(range);
      pt.intensity = static_cast<float>(-Dot(h.normal, dn));
      pt.ring = static_cast<int>(r);
      pt.column = c;
      pt.object = h.object;
      points->push_back(pt);
    }
  }
  if (object_paths)
    for (const SensorObject& ob : scene.objects) object_paths->push_back(ob.path);
  return true;
}

bool RenderCameraImages(const Stage& stage, const std::string& camera_path, const CameraOptions& opt, CameraImages* out,
                        std::vector<std::string>* instance_paths, std::vector<std::string>* labels, std::string* err) {
  *out = CameraImages();
  if (opt.width < 1 || opt.height < 1) { *err = "image size must be positive"; return false; }
  const UsdPrim cam = stage.GetPrimAtPath(Path(camera_path));
  if (!cam || cam.GetTypeName() != "Camera") { *err = "not a Camera prim: " + camera_path; return false; }
  const bool ortho = GetTok(cam, "projection") == "orthographic";
  double focal = 50, ha = 20.955;
  GetNum(cam, "focalLength", &focal);
  GetNum(cam, "horizontalAperture", &ha);
  if (!(focal > 0) || !(ha > 0)) { *err = "invalid camera lens"; return false; }
  const double tan_x = ha / 2 / focal, tan_y = tan_x * opt.height / opt.width;
  // Orthographic: USD gives apertures in tenths of a scene unit; the focal length plays no part.
  const double half_x = ha / 20, half_y = half_x * opt.height / opt.width;
  // Aperture offsets shift the view window (same units as the aperture).
  double h_off = 0, v_off = 0;
  GetNum(cam, "horizontalApertureOffset", &h_off);
  GetNum(cam, "verticalApertureOffset", &v_off);
  const double off_x = ortho ? h_off / 10 : h_off / focal, off_y = ortho ? v_off / 10 : v_off / focal;
  // An authored clippingRange limits z-depth. USD's fallback (near = 1) is not applied: it would cut close objects.
  double clip[2] = {1e-9, 1e30};
  const Value* cr = cam.HasAuthoredProperty("clippingRange") ? Prop(cam, "clippingRange") : nullptr;
  if (cr) {
    if (!Vec(cr, 2, clip) || !(clip[0] >= 0) || !(clip[1] > clip[0])) { *err = "invalid clippingRange"; return false; }
    clip[0] = std::max(clip[0], 1e-9);
  }
  double c0[16], c1[16];
  if (!SensorFrame(stage, camera_path, opt.time, c0, err)) return false;
  SensorScene s0, s1;
  if (!SensorScene::Build(stage, opt.time, &s0, err)) return false;
  if (opt.with_flow) {
    if (!SensorFrame(stage, camera_path, opt.time1, c1, err) || !SensorScene::Build(stage, opt.time1, &s1, err)) return false;
    if (!s0.SameTopology(s1)) { *err = "the scene changes between the two times; flow needs the same prims and mesh topology"; return false; }
  }
  const size_t n = static_cast<size_t>(opt.width) * static_cast<size_t>(opt.height);
  out->width = opt.width, out->height = opt.height;
  out->depth.assign(n, 0), out->range.assign(n, 0), out->normal.assign(3 * n, 0);
  out->instance.assign(n, 0), out->semantic.assign(n, 0), out->affordance.assign(n, 0);
  if (opt.with_flow) out->flow.assign(2 * n, 0);
  const double o[3] = {c0[12], c0[13], c0[14]};
  double fwd[3];
  const double mz[3] = {0, 0, -1};
  XformDir(c0, mz, fwd);
  Normalize(fwd);
  // Camera axes and position without any scale, for the parallel rays of an orthographic camera.
  auto axes = [](const double* m, double right[3], double up[3]) {
    for (int c = 0; c < 3; ++c) right[c] = m[c], up[c] = m[4 + c];
    Normalize(right);
    Normalize(up);
  };
  double right0[3], up0[3], right1[3] = {1, 0, 0}, up1[3] = {0, 1, 0};
  axes(c0, right0, up0);
  if (opt.with_flow) axes(c1, right1, up1);
  Mat inv1 = Identity();
  if (opt.with_flow) {
    Mat m1;
    std::memcpy(m1.m, c1, sizeof m1.m);
    if (!Invert(m1, &inv1)) { *err = "singular camera transform"; return false; }
  }
  for (int j = 0; j < opt.height; ++j) {
    for (int i = 0; i < opt.width; ++i) {
      const size_t k = static_cast<size_t>(j) * static_cast<size_t>(opt.width) + static_cast<size_t>(i);
      const double nx = (i + 0.5) / opt.width * 2 - 1, ny = 1 - (j + 0.5) / opt.height * 2;
      const double dc[3] = {nx * tan_x + off_x, ny * tan_y + off_y, -1};
      double d[3], from[3] = {o[0], o[1], o[2]};
      if (ortho) {
        for (int c = 0; c < 3; ++c) {
          d[c] = fwd[c];
          from[c] += right0[c] * (nx * half_x + off_x) + up0[c] * (ny * half_y + off_y);
        }
      } else {
        XformDir(c0, dc, d);
      }
      double dn[3] = {d[0], d[1], d[2]};
      Normalize(dn);
      const double along = Dot(dn, fwd);  // cosine to the view axis: converts the clipping planes to ray distances
      if (!(along > 1e-9)) continue;
      SensorHit h;
      if (!s0.Cast(from, d, clip[0] / along, clip[1] / along, &h)) continue;
      out->range[k] = static_cast<float>(h.t);
      out->depth[k] = static_cast<float>(h.t * Dot(dn, fwd));
      for (int c = 0; c < 3; ++c) out->normal[3 * k + static_cast<size_t>(c)] = static_cast<float>(h.normal[c]);
      out->instance[k] = static_cast<uint32_t>(h.object + 1);
      out->semantic[k] = static_cast<uint32_t>(s0.objects[static_cast<size_t>(h.object)].semantic_id);
      out->affordance[k] = static_cast<uint32_t>(s0.objects[static_cast<size_t>(h.object)].affordance_id);
      if (opt.with_flow) {
        double pl[3], p1[3], pc[3];
        // where the same surface point is at the second time: by barycentrics for meshes (deformation, skinning),
        // by the prim's transform for analytic shapes
        if (!s1.TrianglePoint(h.triangle, h.u, h.v, p1)) {
          XformPoint(s0.objects[static_cast<size_t>(h.object)].inverse, h.point, pl);
          XformPoint(s1.objects[static_cast<size_t>(h.object)].world, pl, p1);
        }
        XformPoint(inv1.m, p1, pc);
        if (pc[2] < -1e-9) {
          double sx = (pc[0] / -pc[2] - off_x) / tan_x, sy = (pc[1] / -pc[2] - off_y) / tan_y;  // -1..1 over the image
          if (ortho) {
            const double rel[3] = {p1[0] - c1[12], p1[1] - c1[13], p1[2] - c1[14]};
            sx = (Dot(rel, right1) - off_x) / half_x, sy = (Dot(rel, up1) - off_y) / half_y;
          }
          const double px = (sx + 1) / 2 * opt.width, py = (1 - sy) / 2 * opt.height;
          out->flow[2 * k] = static_cast<float>(px - (i + 0.5));
          out->flow[2 * k + 1] = static_cast<float>(py - (j + 0.5));
        }
      }
    }
  }
  if (instance_paths)
    for (const SensorObject& ob : s0.objects) instance_paths->push_back(ob.path);
  if (labels) *labels = s0.labels;
  out->affordance_paths = s0.affordance_prims;
  return true;
}

}  // namespace tydra
}  // namespace lightusd
