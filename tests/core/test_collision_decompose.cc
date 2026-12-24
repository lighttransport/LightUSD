// SPDX-License-Identifier: Apache-2.0
// Unit test for tydra::DecomposeMesh / DecomposeColliders (src/tydra/collision-decompose.cc): a convex mesh stays one
// part, concave shapes split into parts that fill the shape much better than one hull, every input vertex stays inside
// some part, and the emitted override layer composes with colliders on the parts.
#include <cmath>
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

#include "load-usd.hh"
#include "stage/stage.hh"
#include "tydra/collision-decompose.hh"

namespace {
int g_failures = 0;
void Check(bool ok, const char* what, const std::string& detail = {}) {
  if (!ok) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s %s\n", what, detail.c_str());
  }
}

struct Soup {
  std::vector<float> pts;
  std::vector<int> counts, idx;
  void Box(double x0, double y0, double z0, double x1, double y1, double z1) {
    const int b = static_cast<int>(pts.size() / 3);
    for (int i = 0; i < 8; ++i) {
      pts.push_back(static_cast<float>(i & 1 ? x1 : x0));
      pts.push_back(static_cast<float>(i & 2 ? y1 : y0));
      pts.push_back(static_cast<float>(i & 4 ? z1 : z0));
    }
    static const int q[6][4] = {{0, 4, 6, 2}, {1, 3, 7, 5}, {0, 1, 5, 4}, {2, 6, 7, 3}, {0, 2, 3, 1}, {4, 5, 7, 6}};
    for (const auto& f : q) {
      counts.push_back(4);
      for (int k = 0; k < 4; ++k) idx.push_back(b + f[k]);
    }
  }
  std::string Usda(const char* name) const {
    std::string s = std::string("    def Mesh \"") + name + "\" (prepend apiSchemas = [\"PhysicsCollisionAPI\"])\n    {\n        point3f[] points = [";
    for (size_t i = 0; i < pts.size(); i += 3)
      s += std::string(i ? ", (" : "(") + std::to_string(pts[i]) + ", " + std::to_string(pts[i + 1]) + ", " + std::to_string(pts[i + 2]) + ")";
    s += "]\n        int[] faceVertexCounts = [";
    for (size_t i = 0; i < counts.size(); ++i) s += (i ? ", " : "") + std::to_string(counts[i]);
    s += "]\n        int[] faceVertexIndices = [";
    for (size_t i = 0; i < idx.size(); ++i) s += (i ? ", " : "") + std::to_string(idx[i]);
    return s + "]\n    }\n";
  }
};

bool InsideSomePart(const lightusd::tydra::MeshDecomposition& m, const float* p, double tol) {
  for (const auto& part : m.parts) {
    bool inside = true;
    for (size_t t = 0; t + 2 < part.triangles.size() && inside; t += 3) {
      const float* a = &part.points[3 * static_cast<size_t>(part.triangles[t])];
      const float* b = &part.points[3 * static_cast<size_t>(part.triangles[t + 1])];
      const float* c = &part.points[3 * static_cast<size_t>(part.triangles[t + 2])];
      double u[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]}, v[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
      double n[3] = {u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0]};
      const double len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
      if (len <= 0) continue;
      const double d = ((p[0] - a[0]) * n[0] + (p[1] - a[1]) * n[1] + (p[2] - a[2]) * n[2]) / len;
      if (d > tol) inside = false;
    }
    if (inside) return true;
  }
  return false;
}
}  // namespace

int main() {
  using namespace lightusd::tydra;
  std::string err;
  DecomposeOptions opt;

  Soup cube;
  cube.Box(0, 0, 0, 1, 1, 1);
  MeshDecomposition mc;
  Check(DecomposeMesh(cube.pts, cube.counts, cube.idx, opt, &mc, &err), "cube", err);
  Check(mc.parts.size() == 1 && mc.hull_concavity < 1e-3, "convex mesh stays one part", std::to_string(mc.parts.size()));

  Soup empty;
  empty.counts = {3};
  empty.idx = {0, 1, 2};
  Check(!DecomposeMesh(empty.pts, empty.counts, empty.idx, opt, &mc, &err) && !err.empty(), "mesh without points is an error");
  err.clear();

  // dumbbell: two cubes joined by a thin bar
  Soup db;
  db.Box(0, 0, 0, 1, 1, 1);
  db.Box(3, 0, 0, 4, 1, 1);
  db.Box(1, 0.45, 0.45, 3, 0.55, 0.55);
  MeshDecomposition md;
  Check(DecomposeMesh(db.pts, db.counts, db.idx, opt, &md, &err), "dumbbell", err);
  double sum = 0;
  for (const auto& p : md.parts) sum += p.volume;
  Check(md.hull_concavity > 0.05, "single hull is concave", std::to_string(md.hull_concavity));
  Check(md.parts.size() >= 2, "dumbbell splits", std::to_string(md.parts.size()));
  Check(sum < 0.6 * md.hull_volume, "parts fill far less than one hull", std::to_string(sum) + " vs " + std::to_string(md.hull_volume));
  Check(md.final_concavity < md.hull_concavity, "concavity drops", std::to_string(md.final_concavity));
  for (size_t i = 0; i + 2 < db.pts.size(); i += 3)
    Check(InsideSomePart(md, &db.pts[i], 1e-4), "input vertex covered by a part", std::to_string(i / 3));

  // L shape and the part budget
  Soup l;
  l.Box(0, 0, 0, 3, 1, 1);
  l.Box(0, 1, 0, 1, 3, 1);
  MeshDecomposition ml;
  Check(DecomposeMesh(l.pts, l.counts, l.idx, opt, &ml, &err), "L", err);
  Check(ml.parts.size() >= 2, "L splits");
  opt.max_parts = 2;
  MeshDecomposition mb;
  Check(DecomposeMesh(db.pts, db.counts, db.idx, opt, &mb, &err) && mb.parts.size() <= 2, "max_parts respected");

  // The middle triangle straddles the median x=0 cut with one vertex on it.
  // Both clipped polygons need that vertex to cover the triangle's interior.
  Soup on_cut;
  on_cut.Box(-4, 0, 0, -3, 1, 1);
  on_cut.Box(3, 0, 0, 4, 1, 1);
  on_cut.pts.insert(on_cut.pts.end(), {-3, 0, 0, 0, 3, 0, 3, 0, 0});
  on_cut.counts.push_back(3);
  on_cut.idx.insert(on_cut.idx.end(), {16, 17, 18});
  MeshDecomposition cut;
  Check(DecomposeMesh(on_cut.pts, on_cut.counts, on_cut.idx, opt, &cut, &err) &&
            cut.parts.size() == 2, "triangle is split at the median", err);
  const float negative_sample[] = {-0.25f, 2.5f, 0.0f};
  Check(InsideSomePart(cut, negative_sample, 1e-4), "surface next to an on-plane vertex stays covered");

  Soup flat;
  flat.pts = {0, 0, 0, 1, 0, 0, 0, 1, 0};
  flat.counts = {3};
  flat.idx = {0, 1, 2};
  MeshDecomposition mf;
  Check(!DecomposeMesh(flat.pts, flat.counts, flat.idx, DecomposeOptions(), &mf, &err), "flat mesh rejected");

  // a dense mesh (a finely tessellated sphere with dents) must finish quickly with every vertex covered
  {
    Soup ball;
    const int nu = 160, nv = 80;
    for (int j = 0; j <= nv; ++j)
      for (int i = 0; i < nu; ++i) {
        const double th = 3.14159265358979 * j / nv, ph = 6.28318530717958 * i / nu;
        const double r = 1.0 - 0.25 * std::pow(std::cos(2 * ph), 8) * std::sin(th);
        ball.pts.push_back(static_cast<float>(r * std::sin(th) * std::cos(ph) + 5));  // far from the origin
        ball.pts.push_back(static_cast<float>(r * std::sin(th) * std::sin(ph) + 5));
        ball.pts.push_back(static_cast<float>(r * std::cos(th) + 5));
      }
    for (int j = 0; j < nv; ++j)
      for (int i = 0; i < nu; ++i) {
        const int a = j * nu + i, b = j * nu + (i + 1) % nu;
        ball.counts.push_back(4);
        ball.idx.insert(ball.idx.end(), {a, a + nu, b + nu, b});
      }
    MeshDecomposition mball;
    Check(DecomposeMesh(ball.pts, ball.counts, ball.idx, DecomposeOptions(), &mball, &err), "dense mesh", err);
    Check(mball.final_concavity <= mball.hull_concavity + 1e-9, "splitting never makes concavity worse");
    size_t uncovered = 0;
    for (size_t i = 0; i + 2 < ball.pts.size(); i += 3) uncovered += !InsideSomePart(mball, &ball.pts[i], 2e-3);
    Check(uncovered == 0, "every vertex of the dense mesh is covered", std::to_string(uncovered));
    for (const auto& part : mball.parts) Check(part.volume > 1e-5 * mball.hull_volume, "no sliver parts", std::to_string(part.volume));
  }

  // stage round trip: the dumbbell collider and a convex one
  {
    std::ofstream f("test_decompose_base.usda", std::ios::binary);
    f << "#usda 1.0\n(\n    defaultPrim = \"World\"\n)\ndef Xform \"World\"\n{\n"
      << db.Usda("dumbbell") << cube.Usda("cube") << "}\n";
    std::ofstream r("test_decompose_root.usda", std::ios::binary);
    r << "#usda 1.0\n(\n    subLayers = [@./test_decompose_layer.usda@, @./test_decompose_base.usda@]\n)\n";
  }
  lightusd::Stage stage;
  std::string warn;
  Check(lightusd::LoadUSDComposed("test_decompose_base.usda", &stage, &warn, &err), "load", err);
  DecomposeResult res;
  DecomposeOptions def;
  Check(DecomposeColliders(stage, def, &res, &err) && res.meshes.size() == 2, "both colliders processed");
  std::ofstream("test_decompose_layer.usda", std::ios::binary) << DecompositionToUsda(res);
  lightusd::Stage comp;
  Check(lightusd::LoadUSDComposed("test_decompose_root.usda", &comp, &warn, &err), "load composed", err);
  const lightusd::UsdPrim db_prim = comp.GetPrimAtPath(lightusd::Path("/World/dumbbell"));
  size_t children = 0;
  for (const lightusd::UsdPrim& c : db_prim.GetChildren())
    if (c.HasAPI("PhysicsCollisionAPI")) ++children;
  Check(children >= 2, "dumbbell has convex part children", std::to_string(children));
  const lightusd::Value* ce = db_prim.GetPropertyValue("physics:collisionEnabled");
  Check(ce && ce->as_bool() && !*ce->as_bool(), "original collider disabled");
  const lightusd::UsdPrim cube_prim = comp.GetPrimAtPath(lightusd::Path("/World/cube"));
  Check(cube_prim.GetChildren().empty(), "convex mesh gets no children");

  std::remove("test_decompose_base.usda");
  std::remove("test_decompose_root.usda");
  std::remove("test_decompose_layer.usda");
  if (g_failures) {
    std::fprintf(stderr, "%d failure(s)\n", g_failures);
    return 1;
  }
  std::puts("collision-decompose tests passed");
  return 0;
}
