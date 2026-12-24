// SPDX-License-Identifier: Apache-2.0
//
// Mass properties from collider shapes. See mass-properties.hh.
#include "tydra/mass-properties.hh"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <map>
#include <unordered_map>

#include "tydra/stage-physics-util.hh"

namespace lightusd {
namespace tydra {
namespace {

using namespace phys;

constexpr double kPi = 3.14159265358979323846;

// Zeroth, first and second moments of a solid of unit density, about the origin of some frame:
// V = integral dV, m1 = integral x dV, S = integral x x^T dV (row-major 3x3).
struct Moments {
  double V = 0, m1[3] = {0, 0, 0}, S[9] = {0, 0, 0, 0, 0, 0, 0, 0, 0};

  void Add(const Moments& o, double k = 1.0) {
    V += k * o.V;
    for (int i = 0; i < 3; ++i) m1[i] += k * o.m1[i];
    for (int i = 0; i < 9; ++i) S[i] += k * o.S[i];
  }
};

// The same solid translated by t.
Moments Shifted(const Moments& m, const double t[3]) {
  Moments r;
  r.V = m.V;
  for (int i = 0; i < 3; ++i) r.m1[i] = m.m1[i] + m.V * t[i];
  for (int i = 0; i < 3; ++i)
    for (int j = 0; j < 3; ++j) r.S[i * 3 + j] = m.S[i * 3 + j] + m.m1[i] * t[j] + t[i] * m.m1[j] + m.V * t[i] * t[j];
  return r;
}

// The solid under x' = A x + t (A row-major 3x3). V scales by |det A|.
Moments Mapped(const Moments& m, const double A[9], const double t[3]) {
  const double det = A[0] * (A[4] * A[8] - A[5] * A[7]) - A[1] * (A[3] * A[8] - A[5] * A[6]) +
                     A[2] * (A[3] * A[7] - A[4] * A[6]);
  const double k = std::fabs(det);
  double Am[3], AS[9], ASA[9];
  for (int i = 0; i < 3; ++i) Am[i] = A[i * 3] * m.m1[0] + A[i * 3 + 1] * m.m1[1] + A[i * 3 + 2] * m.m1[2];
  for (int i = 0; i < 3; ++i)
    for (int j = 0; j < 3; ++j) AS[i * 3 + j] = A[i * 3] * m.S[j] + A[i * 3 + 1] * m.S[3 + j] + A[i * 3 + 2] * m.S[6 + j];
  for (int i = 0; i < 3; ++i)
    for (int j = 0; j < 3; ++j) ASA[i * 3 + j] = AS[i * 3] * A[j * 3] + AS[i * 3 + 1] * A[j * 3 + 1] + AS[i * 3 + 2] * A[j * 3 + 2];
  Moments r;
  r.V = k * m.V;
  for (int i = 0; i < 3; ++i) r.m1[i] = k * (Am[i] + t[i] * m.V);
  for (int i = 0; i < 3; ++i)
    for (int j = 0; j < 3; ++j) r.S[i * 3 + j] = k * (ASA[i * 3 + j] + Am[i] * t[j] + t[i] * Am[j] + t[i] * t[j] * m.V);
  return r;
}

Moments Diagonal(double V, double sx, double sy, double sz) {
  Moments m;
  m.V = V;
  m.S[0] = sx, m.S[4] = sy, m.S[8] = sz;
  return m;
}

Moments SphereMoments(double r) {
  const double V = 4.0 / 3.0 * kPi * r * r * r;
  return Diagonal(V, V * r * r / 5, V * r * r / 5, V * r * r / 5);
}

Moments CubeMoments(double size) {
  const double V = size * size * size, s = V * size * size / 12.0;  // (size/2)^2 / 3
  return Diagonal(V, s, s, s);
}

// axis: 0, 1, 2
Moments CylinderMoments(double r, double h, int axis) {
  const double V = kPi * r * r * h, radial = V * r * r / 4.0, axial = V * h * h / 12.0;
  return Diagonal(V, axis == 0 ? axial : radial, axis == 1 ? axial : radial, axis == 2 ? axial : radial);
}

// A hemisphere whose flat face is at the origin and which extends along +axis.
Moments HemisphereMoments(double r, int axis) {
  const double V = 2.0 / 3.0 * kPi * r * r * r;
  Moments m = Diagonal(V, V * r * r / 5, V * r * r / 5, V * r * r / 5);
  m.m1[axis] = V * 3.0 * r / 8.0;
  return m;
}

Moments CapsuleMoments(double r, double h, int axis) {
  Moments m = CylinderMoments(r, h, axis);
  double up[3] = {0, 0, 0}, down[3] = {0, 0, 0};
  up[axis] = h / 2, down[axis] = -h / 2;
  m.Add(Shifted(HemisphereMoments(r, axis), up));
  // the lower cap is the upper one mirrored through the origin
  Moments cap = HemisphereMoments(r, axis);
  cap.m1[axis] = -cap.m1[axis];
  m.Add(Shifted(cap, down));
  return m;
}

// Exact moments of a closed triangle mesh already in the target frame: signed tetrahedra against the origin.
Moments MeshMoments(const std::vector<double>& pts, const std::vector<double>& idx, const std::vector<double>& counts) {
  Moments m;
  const size_t n = pts.size() / 3;
  size_t at = 0;
  for (double c : counts) {
    const size_t k = phys::FaceCount(c);
    if (k >= 3 && at + k <= idx.size()) {
      for (size_t i = 1; i + 1 < k; ++i) {
        const size_t ia = phys::FaceIndex(idx[at]), ib = phys::FaceIndex(idx[at + i]), ic = phys::FaceIndex(idx[at + i + 1]);
        if (ia >= n || ib >= n || ic >= n) continue;
        const double *a = &pts[3 * ia], *b = &pts[3 * ib], *d = &pts[3 * ic];
        const double det = a[0] * (b[1] * d[2] - b[2] * d[1]) - a[1] * (b[0] * d[2] - b[2] * d[0]) + a[2] * (b[0] * d[1] - b[1] * d[0]);
        m.V += det / 6.0;
        const double sum[3] = {a[0] + b[0] + d[0], a[1] + b[1] + d[1], a[2] + b[2] + d[2]};
        for (int x = 0; x < 3; ++x) m.m1[x] += det / 24.0 * sum[x];
        for (int x = 0; x < 3; ++x)
          for (int y = 0; y < 3; ++y)
            m.S[x * 3 + y] += det / 120.0 * (a[x] * a[y] + b[x] * b[y] + d[x] * d[y] + sum[x] * sum[y]);
      }
    }
    at += k;
  }
  if (m.V < 0) {  // inside-out winding (or a mirrored transform)
    m.V = -m.V;
    for (double& v : m.m1) v = -v;
    for (double& v : m.S) v = -v;
  }
  return m;
}

// Every directed edge has a matching reverse edge: a closed, consistently wound surface.
bool WatertightMesh(const std::vector<double>& idx, const std::vector<double>& counts) {
  std::map<std::pair<size_t, size_t>, int> edges;
  size_t at = 0;
  for (double c : counts) {
    const size_t k = phys::FaceCount(c);
    if (k >= 3 && at + k <= idx.size())
      for (size_t i = 0; i < k; ++i) ++edges[{phys::FaceIndex(idx[at + i]), phys::FaceIndex(idx[at + (i + 1) % k])}];
    at += k;
  }
  if (edges.empty()) return false;
  for (const auto& kv : edges) {
    auto it = edges.find({kv.first.second, kv.first.first});
    if (it == edges.end() || it->second != kv.second) return false;
  }
  return true;
}

// Jacobi eigen-decomposition of a symmetric 3x3: eigenvalues in e, eigenvectors as the columns of v (row-major).
void Jacobi(const double in[9], double e[3], double v[9]) {
  double a[9];
  std::copy(in, in + 9, a);
  const double identity[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
  std::copy(identity, identity + 9, v);
  for (int sweep = 0; sweep < 64; ++sweep) {
    const double off = std::fabs(a[1]) + std::fabs(a[2]) + std::fabs(a[5]);
    const double diag = std::fabs(a[0]) + std::fabs(a[4]) + std::fabs(a[8]);
    if (off <= 1e-15 * (diag > 0 ? diag : 1.0)) break;
    for (int p = 0; p < 2; ++p)
      for (int q = p + 1; q < 3; ++q) {
        if (std::fabs(a[p * 3 + q]) < 1e-300) continue;
        const double theta = (a[q * 3 + q] - a[p * 3 + p]) / (2.0 * a[p * 3 + q]);
        const double t = (theta >= 0 ? 1.0 : -1.0) / (std::fabs(theta) + std::sqrt(theta * theta + 1.0));
        const double c = 1.0 / std::sqrt(t * t + 1.0), s = t * c;
        for (int k = 0; k < 3; ++k) {  // columns p, q
          const double akp = a[k * 3 + p], akq = a[k * 3 + q];
          a[k * 3 + p] = c * akp - s * akq;
          a[k * 3 + q] = s * akp + c * akq;
        }
        for (int k = 0; k < 3; ++k) {  // rows p, q
          const double apk = a[p * 3 + k], aqk = a[q * 3 + k];
          a[p * 3 + k] = c * apk - s * aqk;
          a[q * 3 + k] = s * apk + c * aqk;
        }
        for (int k = 0; k < 3; ++k) {
          const double vkp = v[k * 3 + p], vkq = v[k * 3 + q];
          v[k * 3 + p] = c * vkp - s * vkq;
          v[k * 3 + q] = s * vkp + c * vkq;
        }
      }
  }
  for (int i = 0; i < 3; ++i) e[i] = a[i * 3 + i];
  // right-handed
  const double det = v[0] * (v[4] * v[8] - v[5] * v[7]) - v[1] * (v[3] * v[8] - v[5] * v[6]) + v[2] * (v[3] * v[7] - v[4] * v[6]);
  if (det < 0)
    for (int k = 0; k < 3; ++k) v[k * 3 + 2] = -v[k * 3 + 2];
}

void QuatFromRot(const double r[9], double q[4]) {
  const double tr = r[0] + r[4] + r[8];
  if (tr > 0) {
    const double s = std::sqrt(tr + 1.0) * 2;
    q[0] = 0.25 * s, q[1] = (r[7] - r[5]) / s, q[2] = (r[2] - r[6]) / s, q[3] = (r[3] - r[1]) / s;
  } else if (r[0] > r[4] && r[0] > r[8]) {
    const double s = std::sqrt(1.0 + r[0] - r[4] - r[8]) * 2;
    q[0] = (r[7] - r[5]) / s, q[1] = 0.25 * s, q[2] = (r[1] + r[3]) / s, q[3] = (r[2] + r[6]) / s;
  } else if (r[4] > r[8]) {
    const double s = std::sqrt(1.0 + r[4] - r[0] - r[8]) * 2;
    q[0] = (r[2] - r[6]) / s, q[1] = (r[1] + r[3]) / s, q[2] = 0.25 * s, q[3] = (r[5] + r[7]) / s;
  } else {
    const double s = std::sqrt(1.0 + r[8] - r[0] - r[4]) * 2;
    q[0] = (r[3] - r[1]) / s, q[1] = (r[2] + r[6]) / s, q[2] = (r[5] + r[7]) / s, q[3] = 0.25 * s;
  }
  const double n = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
  for (int i = 0; i < 4; ++i) q[i] /= n;
  if (q[0] < 0)
    for (int i = 0; i < 4; ++i) q[i] = -q[i];
}

bool IsShape(const std::string& t) { return t == "Sphere" || t == "Capsule" || t == "Cylinder" || t == "Cube" || t == "Mesh"; }

std::string SourceName(const UsdPrim& p) {
  const PrimMetadata& meta = p.GetMeta();
  return meta.displayName().empty() ? p.GetName() : meta.displayName();
}

std::string F(double v) {
  char buf[40];
  std::snprintf(buf, sizeof buf, "%.9g", v);
  return buf;
}

class Generator {
 public:
  Generator(const Stage& stage, const MassPropertiesOptions& opt, MassPropertiesResult* out) : stage_(stage), opt_(opt), out_(out) {}

  void Run() {
    std::vector<UsdPrim> bodies, shapes;
    stage_.TraverseInstanceProxies([&](const UsdPrim& p) {
      // A disabled body takes no part: it gets no mass properties, and the colliders below it belong to the nearest
      // enabled body above (UsdPhysics 26.11).
      if (p.HasAPI("PhysicsRigidBodyAPI") && Enabled(p, "physics:rigidBodyEnabled")) {
        index_[p.GetPath().str()] = bodies.size();
        bodies.push_back(p);
      }
      const bool collides = p.HasAPI("PhysicsCollisionAPI") && Enabled(p, "physics:collisionEnabled");
      if (IsShape(p.GetTypeName()) && (opt_.all_shapes || collides)) shapes.push_back(p);
      return true;
    });
    std::vector<std::vector<UsdPrim>> owned(bodies.size());
    for (const UsdPrim& s : shapes)
      for (UsdPrim a = s; a; a = a.GetParent()) {
        auto it = index_.find(a.GetPath().str());
        if (it != index_.end()) {
          owned[it->second].push_back(s);
          break;
        }
      }
    for (size_t i = 0; i < bodies.size(); ++i) Body(bodies[i], owned[i]);
  }

 private:
  static bool Enabled(const UsdPrim& p, const char* name) {
    bool enabled = true;
    GetBool(p, name, &enabled);
    return enabled;
  }

  Mat World(const UsdPrim& p) const {
    Mat m = Identity();
    ComputeWorldTransform(stage_, p, m.m);
    return m;
  }

  // Unit-density moments of one shape in the body frame; false when the shape has no usable volume.
  bool ShapeMoments(const UsdPrim& s, const Mat& rel, Moments* out, bool* open = nullptr) {
    const std::string& t = s.GetTypeName();
    double A[9], tr[3];
    for (int i = 0; i < 3; ++i) {
      tr[i] = rel.m[12 + i];
      for (int j = 0; j < 3; ++j) A[i * 3 + j] = rel.m[j * 4 + i];
    }
    double r = 1, h = 1, size = 2;
    GetNum(s, "radius", &r);
    GetNum(s, "height", &h);
    GetNum(s, "size", &size);
    const std::string axis = GetTok(s, "axis");
    const int a = axis == "X" ? 0 : axis == "Y" ? 1 : 2;
    Moments local;
    if (t == "Sphere") local = SphereMoments(r);
    else if (t == "Cube") local = CubeMoments(size);
    else if (t == "Cylinder") local = CylinderMoments(r, h, a);
    else if (t == "Capsule") local = CapsuleMoments(r, h, a);
    else if (t == "Mesh") {
      std::vector<double> pts;
      if (const Value* pv = Prop(s, "points")) {
        if (auto arr = pv->as_float_array()) pts.assign(arr.begin(), arr.end());
        else pts = Arr(pv);
      }
      if (pts.size() < 9) return false;
      for (size_t i = 0; i + 2 < pts.size(); i += 3) {
        const double x = pts[i], y = pts[i + 1], z = pts[i + 2];
        for (int c = 0; c < 3; ++c) pts[i + c] = x * rel.m[c] + y * rel.m[4 + c] + z * rel.m[8 + c] + rel.m[12 + c];
      }
      const std::vector<double> idx = Arr(Prop(s, "faceVertexIndices")), counts = Arr(Prop(s, "faceVertexCounts"));
      if (open) *open = !WatertightMesh(idx, counts);
      *out = MeshMoments(pts, idx, counts);
      return out->V > 1e-18;
    } else return false;
    *out = Mapped(local, A, tr);
    return out->V > 1e-18;
  }

  void Body(const UsdPrim& body, const std::vector<UsdPrim>& shapes) {
    BodyMassProperties r;
    r.path = body.GetPath().str();
    r.name = SourceName(body);
    double authored_mass = 0;
    const bool has_mass = GetNum(body, "physics:mass", &authored_mass) && authored_mass > 0 && std::isfinite(authored_mass);
    double di[3] = {0, 0, 0}, com_a[3] = {0, 0, 0};
    const bool has_inertia = Vec(Prop(body, "physics:diagonalInertia"), 3, di) && di[0] > 0 && di[1] > 0 && di[2] > 0;
    const bool has_com = Vec(Prop(body, "physics:centerOfMass"), 3, com_a) && std::isfinite(com_a[0]) &&
                         std::isfinite(com_a[1]) && std::isfinite(com_a[2]);
    if (has_mass && has_inertia && !opt_.overwrite) return;
    if (BelowInstance(stage_, r.path)) {
      out_->warnings.push_back(r.path + ": body is inside an instance, where an override is ignored; skipped");
      return;
    }

    double body_density = 0;
    const bool body_has_density = GetNum(body, "physics:density", &body_density) && body_density > 0;
    // The body frame is rigid: its scale applies to the shapes, and points in
    // the space of the prim (the center of mass) are divided by it.
    Mat body_world = World(body);
    double body_scale[3];
    for (int i = 0; i < 3; ++i) {
      double* row = body_world.m + i * 4;
      const double n = std::sqrt(row[0] * row[0] + row[1] * row[1] + row[2] * row[2]);
      body_scale[i] = std::fabs(n - 1) < 1e-6 || !(n > 0) ? 1 : n;
      for (int c = 0; c < 3; ++c) row[c] /= body_scale[i];
    }
    Mat inv;
    if (!Invert(body_world, &inv)) {
      out_->warnings.push_back(r.path + ": singular body transform; skipped");
      return;
    }
    Moments total;  // density-weighted: V holds mass
    double volume = 0;
    for (const UsdPrim& s : shapes) {
      Moments m;
      bool open = false;
      if (!ShapeMoments(s, Mul(World(s), inv), &m, &open)) {
        if (s.GetTypeName() == "Mesh")
          out_->warnings.push_back(s.GetPath().str() + ": mesh is empty or has no volume; ignored");
        continue;
      }
      double density = body_has_density ? body_density : DefaultDensity(stage_, opt_.default_density), v = 0;
      // A disabled collider's own MassAPI is ignored; only all_shapes gets such a shape here.
      const bool mass_ignored = s.HasAPI("PhysicsCollisionAPI") && !Enabled(s, "physics:collisionEnabled");
      if (!mass_ignored && GetNum(s, "physics:mass", &v) && v > 0) density = v / m.V;
      else if (!mass_ignored && GetAuthoredNum(s, "physics:density", &v)) density = v;  // 0: the shape carries no mass
      if (!(density > 0)) continue;
      if (!body_has_density && !stage_.GetMeta().metersPerUnit_set && !units_reported_) {
        units_reported_ = true;
        out_->warnings.push_back("metersPerUnit is not authored: the default density assumes centimeters");
      }
      if (open) {
        r.approximate = true;
        out_->warnings.push_back(s.GetPath().str() + ": mesh is not watertight; mass properties are approximate");
      }
      total.Add(m, density);
      volume += m.V;
      ++r.shapes;
    }
    if (r.shapes == 0 || !(total.V > 0)) return;

    // Scale a body with an authored mass: same distribution, the authored total.
    const double scale = has_mass && !opt_.overwrite ? authored_mass / total.V : 1.0;
    r.mass = total.V * scale;
    r.volume = volume;
    double com[3];
    for (int i = 0; i < 3; ++i) com[i] = total.m1[i] / total.V;
    // inertia about the reported center of mass (an authored one is kept)
    const bool keep_com = has_com && !opt_.overwrite;
    if (keep_com)
      for (int i = 0; i < 3; ++i) com_a[i] *= body_scale[i];
    const double* at = keep_com ? com_a : com;
    double S[9];
    for (int i = 0; i < 3; ++i)
      for (int j = 0; j < 3; ++j) S[i * 3 + j] = total.S[i * 3 + j] - total.m1[i] * at[j] - at[i] * total.m1[j] + total.V * at[i] * at[j];
    for (double& v : S) v *= scale;
    const double trace = S[0] + S[4] + S[8];
    double I[9];
    for (int i = 0; i < 3; ++i)
      for (int j = 0; j < 3; ++j) I[i * 3 + j] = (i == j ? trace : 0.0) - S[i * 3 + j];
    double e[3], vec[9];
    Jacobi(I, e, vec);
    for (int i = 0; i < 3; ++i) {
      r.com[i] = at[i] / body_scale[i];
      r.diagonal_inertia[i] = e[i];
    }
    QuatFromRot(vec, r.principal_axes);
    r.write_mass = !has_mass || opt_.overwrite;
    r.write_com = !keep_com;
    r.write_inertia = !has_inertia || opt_.overwrite;
    out_->bodies.push_back(std::move(r));
  }

  const Stage& stage_;
  const MassPropertiesOptions& opt_;
  MassPropertiesResult* out_;
  bool units_reported_ = false;
  std::unordered_map<std::string, size_t> index_;
};

}  // namespace

bool ComputeMassProperties(const Stage& stage, const MassPropertiesOptions& options, MassPropertiesResult* out,
                           std::string* err) {
  if (!out) {
    if (err) *err = "null result";
    return false;
  }
  *out = MassPropertiesResult{};
  Generator(stage, options, out).Run();
  return true;
}

std::string MassPropertiesToUsda(const MassPropertiesResult& result) {
  struct Node {
    std::map<std::string, Node> children;
    const BodyMassProperties* body = nullptr;
  };
  Node root;
  for (const BodyMassProperties& b : result.bodies) {
    Node* n = &root;
    size_t at = 1;
    while (at <= b.path.size()) {
      const size_t slash = b.path.find('/', at);
      const std::string part = b.path.substr(at, slash == std::string::npos ? std::string::npos : slash - at);
      n = &n->children[part];
      if (slash == std::string::npos) break;
      at = slash + 1;
    }
    n->body = &b;
  }
  std::string out = "#usda 1.0\n(\n    doc = \"Mass properties generated from collider shapes (usd-mass-props)\"\n)\n";
  std::function<void(const Node&, const std::string&, int)> emit = [&](const Node& node, const std::string& name, int depth) {
    const std::string pad(static_cast<size_t>(depth) * 4, ' ');
    if (node.body) {
      const BodyMassProperties& b = *node.body;
      out += pad + "over \"" + name + "\" (\n" + pad + "    prepend apiSchemas = [\"PhysicsMassAPI\"]\n" + pad + ")\n" + pad + "{\n";
      if (b.write_mass) out += pad + "    float physics:mass = " + F(b.mass) + "\n";
      if (b.write_com) out += pad + "    point3f physics:centerOfMass = (" + F(b.com[0]) + ", " + F(b.com[1]) + ", " + F(b.com[2]) + ")\n";
      if (b.write_inertia) {
        out += pad + "    float3 physics:diagonalInertia = (" + F(b.diagonal_inertia[0]) + ", " + F(b.diagonal_inertia[1]) + ", " +
               F(b.diagonal_inertia[2]) + ")\n";
        out += pad + "    quatf physics:principalAxes = (" + F(b.principal_axes[0]) + ", " + F(b.principal_axes[1]) + ", " +
               F(b.principal_axes[2]) + ", " + F(b.principal_axes[3]) + ")\n";
      }
    } else {
      out += pad + "over \"" + name + "\"\n" + pad + "{\n";
    }
    for (const auto& kv : node.children) emit(kv.second, kv.first, depth + 1);
    out += pad + "}\n";
  };
  for (const auto& kv : root.children) emit(kv.second, kv.first, 0);
  return out;
}

}  // namespace tydra
}  // namespace lightusd
