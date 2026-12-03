// SPDX-License-Identifier: Apache-2.0
#include "tydra/collision-decompose.hh"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <functional>
#include <map>

#include "stage/stage.hh"
#include "tydra/asset-import/convex-hull.hh"
#include "tydra/stage-physics-util.hh"

namespace lightusd {
namespace tydra {

using namespace phys;
using V3 = std::array<double, 3>;

namespace {

struct Plane {
  int axis;
  double offset;
};

struct Piece {
  std::vector<V3> tris;  // 3 consecutive points per triangle
  std::vector<Plane> cuts;
  ConvexPart hull;
  bool hull_ok = false;
  double diag = 0;
  bool unsplittable = false;
};

double Dist(const V3& a, const V3& b) {
  return std::sqrt((a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2]));
}

void Bounds(const std::vector<V3>& pts, V3* lo, V3* hi) {
  *lo = {1e300, 1e300, 1e300};
  *hi = {-1e300, -1e300, -1e300};
  for (const V3& p : pts)
    for (int c = 0; c < 3; ++c) *lo = {std::min((*lo)[0], p[0]), std::min((*lo)[1], p[1]), std::min((*lo)[2], p[2])},
                                *hi = {std::max((*hi)[0], p[0]), std::max((*hi)[1], p[1]), std::max((*hi)[2], p[2])};
}


// Squared distance from p to triangle abc (Ericson, Real-Time Collision Detection 5.1.5).
double PointTri2(const V3& p, const V3& a, const V3& b, const V3& c) {
  auto sub = [](const V3& x, const V3& y) { return V3{x[0] - y[0], x[1] - y[1], x[2] - y[2]}; };
  auto dot = [](const V3& x, const V3& y) { return x[0] * y[0] + x[1] * y[1] + x[2] * y[2]; };
  const V3 ab = sub(b, a), ac = sub(c, a), ap = sub(p, a);
  auto d2 = [&](const V3& q) { const V3 d = sub(p, q); return dot(d, d); };
  auto at = [&](double u, double v) { return V3{a[0] + u * ab[0] + v * ac[0], a[1] + u * ab[1] + v * ac[1], a[2] + u * ab[2] + v * ac[2]}; };
  const double d1 = dot(ab, ap), d2v = dot(ac, ap);
  if (d1 <= 0 && d2v <= 0) return d2(a);
  const V3 bp = sub(p, b);
  const double d3 = dot(ab, bp), d4 = dot(ac, bp);
  if (d3 >= 0 && d4 <= d3) return d2(b);
  const double vc = d1 * d4 - d3 * d2v;
  if (vc <= 0 && d1 >= 0 && d3 <= 0) return d2(at(d1 / (d1 - d3), 0));
  const V3 cp = sub(p, c);
  const double d5 = dot(ab, cp), d6 = dot(ac, cp);
  if (d6 >= 0 && d5 <= d6) return d2(c);
  const double vb = d5 * d2v - d1 * d6;
  if (vb <= 0 && d2v >= 0 && d6 <= 0) return d2(at(0, d2v / (d2v - d6)));
  const double va = d3 * d6 - d5 * d4;
  if (va <= 0 && (d4 - d3) >= 0 && (d5 - d6) >= 0) {
    const double w = (d4 - d3) / ((d4 - d3) + (d5 - d6));
    return d2(V3{b[0] + w * (c[0] - b[0]), b[1] + w * (c[1] - b[1]), b[2] + w * (c[2] - b[2])});
  }
  const double den = 1.0 / (va + vb + vc);
  return d2(at(vb * den, vc * den));
}

double HullVolume(const ConvexPart& h) {
  double v = 0;
  for (size_t i = 0; i + 2 < h.triangles.size(); i += 3) {
    const float* a = &h.points[3 * static_cast<size_t>(h.triangles[i])];
    const float* b = &h.points[3 * static_cast<size_t>(h.triangles[i + 1])];
    const float* c = &h.points[3 * static_cast<size_t>(h.triangles[i + 2])];
    v += a[0] * (b[1] * c[2] - b[2] * c[1]) - a[1] * (b[0] * c[2] - b[2] * c[0]) + a[2] * (b[0] * c[1] - b[1] * c[0]);
  }
  return v / 6.0;
}

// Build the hull of the piece's vertices and measure its concavity.
void Evaluate(Piece* p, double norm = 0) {
  p->hull_ok = false;
  p->hull = ConvexPart();
  std::vector<V3> pts = p->tris;
  std::sort(pts.begin(), pts.end());
  pts.erase(std::unique(pts.begin(), pts.end()), pts.end());
  V3 lo, hi;
  Bounds(p->tris, &lo, &hi);
  p->diag = Dist(lo, hi);
  if (pts.size() < 4 || p->diag <= 0) return;
  std::vector<float> f;
  for (const V3& q : pts) f.insert(f.end(), {static_cast<float>(q[0]), static_cast<float>(q[1]), static_cast<float>(q[2])});
  std::vector<int32_t> tri;
  if (import_asset::BuildConvexHull(f.data(), pts.size(), &tri) != import_asset::HullStatus::Ok) return;
  std::vector<int> remap(pts.size(), -1);
  for (int32_t i : tri) {
    if (remap[static_cast<size_t>(i)] < 0) {
      remap[static_cast<size_t>(i)] = static_cast<int>(p->hull.points.size() / 3);
      p->hull.points.insert(p->hull.points.end(), f.begin() + 3 * i, f.begin() + 3 * i + 3);
    }
    p->hull.triangles.push_back(remap[static_cast<size_t>(i)]);
  }
  p->hull.volume = HullVolume(p->hull);
  p->hull_ok = true;

  const size_t ntri = p->tris.size() / 3;
  const double eps = 1e-5 * p->diag;
  double worst = 0;
  for (size_t i = 0; i + 2 < p->hull.triangles.size(); i += 3) {
    V3 v[3];
    for (int k = 0; k < 3; ++k) {
      const float* q = &p->hull.points[3 * static_cast<size_t>(p->hull.triangles[i + static_cast<size_t>(k)])];
      v[k] = {q[0], q[1], q[2]};
    }
    bool on_cut = false;
    for (const Plane& pl : p->cuts)
      if (std::fabs(v[0][static_cast<size_t>(pl.axis)] - pl.offset) < eps && std::fabs(v[1][static_cast<size_t>(pl.axis)] - pl.offset) < eps &&
          std::fabs(v[2][static_cast<size_t>(pl.axis)] - pl.offset) < eps)
        on_cut = true;
    if (on_cut) continue;
    const V3 q[4] = {{(v[0][0] + v[1][0] + v[2][0]) / 3, (v[0][1] + v[1][1] + v[2][1]) / 3, (v[0][2] + v[1][2] + v[2][2]) / 3},
                     {(v[0][0] + v[1][0]) / 2, (v[0][1] + v[1][1]) / 2, (v[0][2] + v[1][2]) / 2},
                     {(v[1][0] + v[2][0]) / 2, (v[1][1] + v[2][1]) / 2, (v[1][2] + v[2][2]) / 2},
                     {(v[2][0] + v[0][0]) / 2, (v[2][1] + v[0][1]) / 2, (v[2][2] + v[0][2]) / 2}};
    for (const V3& x : q) {
      double best = 1e300;
      for (size_t t = 0; t < ntri; ++t) {
        best = std::min(best, PointTri2(x, p->tris[3 * t], p->tris[3 * t + 1], p->tris[3 * t + 2]));
        if (best <= worst * worst) break;  // cannot raise the maximum
      }
      worst = std::max(worst, std::sqrt(best));
    }
  }
  p->hull.concavity = worst / (norm > 0 ? norm : p->diag);
}

// Clip every triangle against axis = offset; the part on the plane's positive side goes to `pos`, the rest to `neg`.
void Split(const Piece& src, int axis, double offset, Piece* pos, Piece* neg) {
  const size_t a = static_cast<size_t>(axis);
  auto emit = [](Piece* dst, const std::vector<V3>& poly) {
    for (size_t i = 1; i + 1 < poly.size(); ++i) {
      dst->tris.push_back(poly[0]), dst->tris.push_back(poly[i]), dst->tris.push_back(poly[i + 1]);
    }
  };
  for (size_t t = 0; t + 2 < src.tris.size(); t += 3) {
    std::vector<V3> in = {src.tris[t], src.tris[t + 1], src.tris[t + 2]};
    double d[3];
    int np = 0, nn = 0;
    for (int k = 0; k < 3; ++k) {
      d[k] = in[static_cast<size_t>(k)][a] - offset;
      np += d[k] > 0, nn += d[k] < 0;
    }
    if (nn == 0) { emit(pos, in); continue; }
    if (np == 0) { emit(neg, in); continue; }
    std::vector<V3> P, N;
    for (size_t k = 0; k < 3; ++k) {
      const size_t j = (k + 1) % 3;
      (d[k] >= 0 ? P : N).push_back(in[k]);
      if (d[k] > 0 && d[j] < 0 || d[k] < 0 && d[j] > 0) {
        const double s = d[k] / (d[k] - d[j]);
        V3 x;
        for (size_t c = 0; c < 3; ++c) x[c] = in[k][c] + s * (in[j][c] - in[k][c]);
        x[a] = offset;
        P.push_back(x), N.push_back(x);
      }
    }
    if (P.size() >= 3) emit(pos, P);
    if (N.size() >= 3) emit(neg, N);
  }
  pos->cuts = neg->cuts = src.cuts;
  pos->cuts.push_back({axis, offset});
  neg->cuts.push_back({axis, offset});
}

}  // namespace

bool DecomposeMesh(const std::vector<float>& points, const std::vector<int>& counts, const std::vector<int>& indices,
                   const DecomposeOptions& opt, MeshDecomposition* out, std::string* err) {
  *out = MeshDecomposition();
  Piece whole;
  size_t at = 0;
  const size_t nv = points.size() / 3;
  for (int c : counts) {
    if (c >= 3 && at + static_cast<size_t>(c) <= indices.size()) {
      auto P = [&](size_t k) {
        const size_t i = static_cast<size_t>(indices[at + k]);
        return V3{points[3 * (i < nv ? i : 0)], points[3 * (i < nv ? i : 0) + 1], points[3 * (i < nv ? i : 0) + 2]};
      };
      for (size_t k = 1; k + 1 < static_cast<size_t>(c); ++k) whole.tris.push_back(P(0)), whole.tris.push_back(P(k)), whole.tris.push_back(P(k + 1));
    }
    at += static_cast<size_t>(std::max(c, 0));
  }
  out->input_triangles = whole.tris.size() / 3;
  Evaluate(&whole);
  const double norm = whole.diag;  // concavity is relative to the whole mesh so slivers do not keep splitting
  if (!whole.hull_ok) {
    *err = "mesh has no volume (fewer than 4 distinct points or all coplanar)";
    return false;
  }
  out->hull_concavity = whole.hull.concavity;
  out->hull_volume = whole.hull.volume;
  std::vector<Piece> pieces;
  pieces.push_back(std::move(whole));
  while (pieces.size() < opt.max_parts) {
    int worst = -1;
    for (size_t i = 0; i < pieces.size(); ++i)
      if (!pieces[i].unsplittable && pieces[i].hull_ok && pieces[i].hull.concavity > opt.concavity &&
          pieces[i].tris.size() / 3 >= opt.min_triangles && (worst < 0 || pieces[i].hull.concavity > pieces[static_cast<size_t>(worst)].hull.concavity))
        worst = static_cast<int>(i);
    if (worst < 0) break;
    Piece& p = pieces[static_cast<size_t>(worst)];
    V3 lo, hi;
    Bounds(p.tris, &lo, &hi);
    int order[3] = {0, 1, 2};
    std::sort(order, order + 3, [&](int x, int y) { return hi[static_cast<size_t>(x)] - lo[static_cast<size_t>(x)] > hi[static_cast<size_t>(y)] - lo[static_cast<size_t>(y)]; });
    bool done = false;
    for (int axis : order) {
      std::vector<double> cs;
      for (size_t t = 0; t + 2 < p.tris.size(); t += 3)
        cs.push_back((p.tris[t][static_cast<size_t>(axis)] + p.tris[t + 1][static_cast<size_t>(axis)] + p.tris[t + 2][static_cast<size_t>(axis)]) / 3);
      std::nth_element(cs.begin(), cs.begin() + static_cast<long>(cs.size() / 2), cs.end());
      const double offset = cs[cs.size() / 2];
      Piece a, b;
      Split(p, axis, offset, &a, &b);
      if (a.tris.empty() || b.tris.empty()) continue;
      Evaluate(&a, norm);
      Evaluate(&b, norm);
      p = std::move(a);
      pieces.push_back(std::move(b));
      done = true;
      break;
    }
    if (!done) p.unsplittable = true;
  }
  for (Piece& p : pieces) {
    if (!p.hull_ok || p.hull.volume <= 1e-12 * out->hull_volume) continue;  // a sliver with no volume
    out->final_concavity = std::max(out->final_concavity, p.hull.concavity);
    out->parts.push_back(std::move(p.hull));
  }
  if (out->parts.empty()) {
    *err = "decomposition produced no parts";
    return false;
  }
  return true;
}

bool DecomposeColliders(const Stage& stage, const DecomposeOptions& opt, DecomposeResult* out, std::string* err) {
  *out = DecomposeResult();
  stage.Traverse([&](const UsdPrim& p) {
    if (p.GetTypeName() != "Mesh" || !p.HasAPI("PhysicsCollisionAPI")) return true;
    const std::string approx = GetTok(p, "physics:approximation");
    const bool wanted = approx.empty() || approx == "none" || approx == "convexDecomposition" || (opt.include_hull && approx == "convexHull");
    if (!wanted) return true;
    const Value* pv = Prop(p, "points");
    std::vector<float> pts;
    if (pv) {
      if (auto a = pv->as_float_array()) pts.assign(a.begin(), a.end());
      else for (double d : Arr(pv)) pts.push_back(static_cast<float>(d));
    }
    std::vector<int> counts, idx;
    for (double d : Arr(Prop(p, "faceVertexCounts"))) counts.push_back(static_cast<int>(d));
    for (double d : Arr(Prop(p, "faceVertexIndices"))) idx.push_back(static_cast<int>(d));
    MeshDecomposition m;
    m.path = p.GetPath().str();
    std::string e;
    if (!DecomposeMesh(pts, counts, idx, opt, &m, &e)) {
      out->warnings.push_back(m.path + ": " + e);
      return true;
    }
    m.path = p.GetPath().str();
    out->meshes.push_back(std::move(m));
    return true;
  });
  (void)err;
  return true;
}

std::string DecompositionToUsda(const DecomposeResult& result) {
  auto F = [](double v) { char b[40]; std::snprintf(b, sizeof b, "%.9g", v); return std::string(b); };
  struct Node {
    std::map<std::string, Node> kids;
    const MeshDecomposition* m = nullptr;
  };
  Node root;
  for (const MeshDecomposition& m : result.meshes) {
    Node* n = &root;
    size_t at = 1;
    while (at <= m.path.size()) {
      const size_t slash = m.path.find('/', at);
      n = &n->kids[m.path.substr(at, slash == std::string::npos ? std::string::npos : slash - at)];
      if (slash == std::string::npos) break;
      at = slash + 1;
    }
    n->m = &m;
  }
  std::string out = "#usda 1.0\n(\n    doc = \"Convex decomposition of mesh colliders (usd-collision-gen)\"\n)\n";
  std::function<void(const Node&, const std::string&, int)> emit = [&](const Node& node, const std::string& name, int depth) {
    const std::string pad(static_cast<size_t>(depth) * 4, ' ');
    out += pad + "over \"" + name + "\"\n" + pad + "{\n";
    if (node.m) {
      const MeshDecomposition& m = *node.m;
      if (m.parts.size() == 1) {
        out += pad + "    uniform token physics:approximation = \"convexHull\"\n";
      } else {
        out += pad + "    bool physics:collisionEnabled = false\n";
        for (size_t i = 0; i < m.parts.size(); ++i) {
          const ConvexPart& c = m.parts[i];
          out += pad + "    def Mesh \"convex_part_" + std::to_string(i) + "\" (\n" + pad + "        prepend apiSchemas = [\"PhysicsCollisionAPI\"]\n" + pad + "    )\n" +
                 pad + "    {\n";
          out += pad + "        uniform token purpose = \"guide\"\n" + pad + "        uniform token physics:approximation = \"convexHull\"\n";
          out += pad + "        point3f[] points = [";
          for (size_t k = 0; k + 2 < c.points.size(); k += 3)
            out += std::string(k ? ", (" : "(") + F(c.points[k]) + ", " + F(c.points[k + 1]) + ", " + F(c.points[k + 2]) + ")";
          out += "]\n" + pad + "        int[] faceVertexCounts = [";
          for (size_t k = 0; k < c.triangles.size() / 3; ++k) out += k ? ", 3" : "3";
          out += "]\n" + pad + "        int[] faceVertexIndices = [";
          for (size_t k = 0; k < c.triangles.size(); ++k) out += (k ? ", " : "") + std::to_string(c.triangles[k]);
          out += "]\n" + pad + "    }\n";
        }
      }
    }
    for (const auto& kv : node.kids) emit(kv.second, kv.first, depth + 1);
    out += pad + "}\n";
  };
  for (const auto& kv : root.kids) emit(kv.second, kv.first, 0);
  return out;
}

}  // namespace tydra
}  // namespace lightusd
