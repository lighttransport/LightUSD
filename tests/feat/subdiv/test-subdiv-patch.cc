// SPDX-License-Identifier: Apache-2.0
// Copyright 2026-Present Light Transport Entertainment Inc.
//
// feat-subdiv-patch: tsd::BuildPatchTable against tsd's own limit surface.
//
// For every mesh (the built-in corpus, plus OpenSubdiv regression shapes
// when a directory is given) and isolation levels 1..4:
//   1. every patch corner coincides with a limit position of the uniform
//      refinement (all patch types; exact for end caps by construction);
//   2. on quad base faces, the patches evaluated at the exact base-face
//      parameter of every vertex of a uniform refinement two levels deeper
//      reproduce its limit position (the parameter is carried by a linear
//      faceVarying channel). Exact patches (regular / boundary / corner) must
//      agree to float precision; end caps are fitted, their error is bounded
//      and shrinks with the isolation level;
//   3. patch parameters tile each base face exactly once (area sums to 1).
//
// usage: feat-subdiv-patch [opensubdiv/regression/shapes]

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "subdiv-mesh-corpus.hh"
#include "tsd/tinysubdiv.hh"

using namespace lightusd;
using corpus::Mesh;

namespace {

int g_fail = 0;
#define CHECK(c, ...)                                         \
  do {                                                        \
    if (!(c)) {                                               \
      std::fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
      std::fprintf(stderr, __VA_ARGS__);                      \
      std::fprintf(stderr, "\n");                             \
      g_fail++;                                               \
    }                                                         \
  } while (0)

struct Shape {
  Mesh mesh;
  tsd::Options opt;
  bool skip = false;  // hierarchical edits etc.
};

// --- OpenSubdiv regression shape (.h holding an OBJ string) ---------------
bool LoadOsdShape(const std::string &path, Shape *out) {
  std::ifstream f(path);
  if (!f) return false;
  std::string text, line;
  while (std::getline(f, line)) {
    size_t a = line.find('"');
    size_t b = line.rfind('"');
    if (a == std::string::npos || b <= a) continue;
    std::string s = line.substr(a + 1, b - a - 1);
    size_t p;
    while ((p = s.find("\\n")) != std::string::npos) s.replace(p, 2, "\n");
    text += s;
  }
  Mesh &m = out->mesh;
  size_t slash = path.find_last_of('/');
  m.name = path.substr(slash == std::string::npos ? 0 : slash + 1);
  std::istringstream in(text);
  while (std::getline(in, line)) {
    std::istringstream ls(line);
    std::string tag;
    ls >> tag;
    if (tag == "v") {
      float x, y, z;
      ls >> x >> y >> z;
      m.points.push_back(x);
      m.points.push_back(y);
      m.points.push_back(z);
    } else if (tag == "f") {
      std::string tok;
      uint32_t n = 0;
      while (ls >> tok) {
        int idx = std::atoi(tok.c_str());
        if (idx <= 0) return false;
        m.face_vertex_indices.push_back(uint32_t(idx - 1));
        n++;
      }
      m.face_vertex_counts.push_back(n);
    } else if (tag == "t") {
      std::string name, counts;
      ls >> name >> counts;
      int ni = 0, nf = 0, ns = 0;
      std::sscanf(counts.c_str(), "%d/%d/%d", &ni, &nf, &ns);
      std::vector<int> iv(size_t(std::max(ni, 0)));
      std::vector<float> fv(size_t(std::max(nf, 0)));
      std::vector<std::string> sv(size_t(std::max(ns, 0)));
      for (auto &x : iv) ls >> x;
      for (auto &x : fv) ls >> x;
      for (auto &x : sv) ls >> x;
      if (name == "crease" && ni >= 2 && nf >= 1) {
        // chain of ni vertices, one sharpness (or per edge)
        for (int k = 0; k < ni; k++) m.crease_indices.push_back(iv[size_t(k)]);
        m.crease_lengths.push_back(ni);
        m.crease_sharpnesses.push_back(fv[0]);
      } else if (name == "corner") {
        for (int k = 0; k < ni; k++) {
          m.corner_indices.push_back(iv[size_t(k)]);
          m.corner_sharpnesses.push_back(fv[size_t(std::min(k, nf - 1))]);
        }
      } else if (name == "hole") {
        for (int x : iv) m.hole_indices.push_back(x);
      } else if (name == "interpolateboundary" && ni >= 1) {
        out->opt.boundary = iv[0] == 0 ? tsd::BoundaryInterpolation::None
                            : iv[0] == 1 ? tsd::BoundaryInterpolation::EdgeOnly
                                         : tsd::BoundaryInterpolation::EdgeAndCorner;
      } else if (name == "creasemethod") {
        if (!sv.empty() && sv[0] == "chaikin") out->opt.creasing = tsd::CreasingMethod::Chaikin;
      } else if (name == "smoothtriangles") {
        out->opt.triangle_subdivision = tsd::TriangleSubdivision::Smooth;
      } else if (name == "vertexedit" || name == "edgeedit" || name == "faceedit") {
        out->skip = true;  // hierarchical edits: not USD
      }
    }
  }
  return !m.points.empty() && !m.face_vertex_counts.empty();
}

tsd::MeshView View(const Mesh &m) {
  tsd::MeshView v;
  v.points = m.points.data();
  v.num_points = uint32_t(m.points.size() / 3);
  v.face_vertex_counts = m.face_vertex_counts.data();
  v.num_faces = uint32_t(m.face_vertex_counts.size());
  v.face_vertex_indices = m.face_vertex_indices.data();
  v.num_face_vertex_indices = uint32_t(m.face_vertex_indices.size());
  v.corner_indices = m.corner_indices.data();
  v.num_corners = uint32_t(m.corner_indices.size());
  v.corner_sharpnesses = m.corner_sharpnesses.data();
  v.crease_indices = m.crease_indices.data();
  v.num_crease_indices = uint32_t(m.crease_indices.size());
  v.crease_lengths = m.crease_lengths.data();
  v.num_crease_lengths = uint32_t(m.crease_lengths.size());
  v.crease_sharpnesses = m.crease_sharpnesses.data();
  v.num_crease_sharpnesses = uint32_t(m.crease_sharpnesses.size());
  v.hole_indices = m.hole_indices.data();
  v.num_holes = uint32_t(m.hole_indices.size());
  return v;
}

double Diag(const Mesh &m) {
  float mn[3] = {1e30f, 1e30f, 1e30f}, mx[3] = {-1e30f, -1e30f, -1e30f};
  for (size_t i = 0; i < m.points.size(); i += 3)
    for (int c = 0; c < 3; c++) {
      mn[c] = std::min(mn[c], m.points[i + c]);
      mx[c] = std::max(mx[c], m.points[i + c]);
    }
  double d = 0;
  for (int c = 0; c < 3; c++) d += double(mx[c] - mn[c]) * (mx[c] - mn[c]);
  return std::sqrt(d);
}

// Spatial hash of points for nearest-distance queries.
struct PointHash {
  double cell;
  std::unordered_map<uint64_t, std::vector<uint32_t>> grid;
  const float *pts = nullptr;
  uint64_t Key(long x, long y, long z) const {
    return (uint64_t(x) * 73856093ull) ^ (uint64_t(y) * 19349663ull) ^ (uint64_t(z) * 83492791ull);
  }
  void Build(const float *p, size_t n, double c) {
    pts = p;
    cell = c;
    for (size_t i = 0; i < n; i++)
      grid[Key(long(std::floor(p[3 * i] / c)), long(std::floor(p[3 * i + 1] / c)),
               long(std::floor(p[3 * i + 2] / c)))]
          .push_back(uint32_t(i));
  }
  double Nearest(const float *q) const {
    long x = long(std::floor(q[0] / cell)), y = long(std::floor(q[1] / cell)),
         z = long(std::floor(q[2] / cell));
    double best = 1e300;
    for (long dz = -1; dz <= 1; dz++)
      for (long dy = -1; dy <= 1; dy++)
        for (long dx = -1; dx <= 1; dx++) {
          auto it = grid.find(Key(x + dx, y + dy, z + dz));
          if (it == grid.end()) continue;
          for (uint32_t i : it->second) {
            double d = 0;
            for (int c = 0; c < 3; c++) d += double(q[c] - pts[3 * i + c]) * (q[c] - pts[3 * i + c]);
            best = std::min(best, d);
          }
        }
    return std::sqrt(best);
  }
};

struct Stats {
  double corner_max = 0;       // relative to diagonal
  double exact_max = 0;        // regular/boundary/corner interior
  double cap_max = 0;          // end caps
  size_t samples = 0;
};

bool CheckShape(const Shape &sh, int iso, Stats *st, tsd::PatchTable *pt_out) {
  const Mesh &m = sh.mesh;
  tsd::MeshView mv = View(m);
  tsd::Options opt = sh.opt;
  opt.scheme = tsd::Scheme::CatmullClark;
  tsd::PatchTableOptions po;
  po.isolation_level = iso;
  po.crease_isolation_level = 8;  // exact crease regions (limit-surface check)
  po.block_faces = 7;  // small blocks: exercise block halos
  tsd::PatchTable pt;
  std::string err;
  tsd::Result r = tsd::BuildPatchTable(mv, opt, po, &pt, &err);
  CHECK(r == tsd::Result::Success, "%s iso %d: %s", m.name.c_str(), iso, err.c_str());
  if (r != tsd::Result::Success) return false;
  const double diag = Diag(m);

  // 3. area tiling per base face (sub-faces of n-gons each tile 1)
  std::map<std::pair<uint32_t, uint32_t>, double> area;
  for (const auto &pi : pt.info) {
    double a = std::fabs(double(pi.du[0]) * pi.dv[1] - double(pi.du[1]) * pi.dv[0]);
    area[{pi.base_face, pi.subface}] += a;
  }
  for (const auto &kv : area)
    CHECK(std::fabs(kv.second - 1.0) < 1e-9, "%s iso %d face %u sub %u area %.9f",
          m.name.c_str(), iso, kv.first.first, kv.first.second, kv.second);
  size_t expected_regions = 0;
  for (uint32_t f = 0; f < mv.num_faces; f++) {
    bool hole = std::find(m.hole_indices.begin(), m.hole_indices.end(), int32_t(f)) !=
                m.hole_indices.end();
    if (!hole) expected_regions += m.face_vertex_counts[f] == 4 ? 1 : m.face_vertex_counts[f];
  }
  if (opt.boundary != tsd::BoundaryInterpolation::None) {
    CHECK(area.size() == expected_regions, "%s iso %d: %zu regions tiled, %zu expected",
          m.name.c_str(), iso, area.size(), expected_regions);
  }

  // 2. interior on quad base faces via a linear fvar (s, t) channel
  std::vector<float> st_vals;
  std::vector<uint32_t> st_idx;
  static const float kST[4][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
  uint32_t corner = 0;
  for (uint32_t f = 0; f < mv.num_faces; f++) {
    for (uint32_t k = 0; k < m.face_vertex_counts[f]; k++) {
      float s = 0, t = 0;
      if (m.face_vertex_counts[f] == 4) {
        s = kST[k][0];
        t = kST[k][1];
      }
      st_vals.push_back(s);
      st_vals.push_back(t);
      st_idx.push_back(corner++);
    }
  }
  tsd::FVarChannelView ch;
  ch.values = st_vals.data();
  ch.num_values = uint32_t(st_vals.size() / 2);
  ch.indices = st_idx.data();
  ch.stride = 2;
  ch.interpolation = tsd::FVarLinearInterpolation::All;
  tsd::Options dopt = opt;
  // tsd isolates semi-sharp creases deeper than `iso` (until the sharpness has
  // decayed), so the reference goes two levels below the deepest patch.
  int deepest = iso;
  for (const auto &pi : pt.info) deepest = std::max(deepest, int(pi.depth));
  // capped: deep crease isolation (up to 8) would make this uniform refine
  // explode; patches deeper than level - 2 are skipped by the corner check.
  dopt.level = std::max(iso + 2, std::min(deepest + 2, 6));
  dopt.remove_holes = false;
  tsd::RefinedMesh dm;
  r = tsd::Refine(mv, &ch, 1, nullptr, 0, dopt, &dm, &err);
  CHECK(r == tsd::Result::Success, "%s deep refine: %s", m.name.c_str(), err.c_str());
  if (r != tsd::Result::Success) return false;
  r = tsd::SnapToLimit(mv, dopt, &dm, &err);
  CHECK(r == tsd::Result::Success, "%s deep snap: %s", m.name.c_str(), err.c_str());
  // 1. corners on the limit surface (uniform refinement to deepest + 2, snapped:
  //    tsd's snap is not level-invariant at semi-sharp / valence-2 vertices,
  //    so compare at the level the end caps are fitted at)
  PointHash ph;
  ph.Build(dm.points.data(), dm.points.size() / 3, diag * 1e-3 + 1e-12);
  for (size_t p = 0; p < pt.info.size(); p++) {
    if (int(pt.info[p].depth) + 2 > dopt.level) continue;
    const float *B = &pt.bezier[p * 48];
    const int corner_idx[4] = {0, 3, 12, 15};
    for (int c : corner_idx) {
      double d = ph.Nearest(&B[c * 3]) / diag;
      if (!(d < 1e-5) && std::getenv("TSD_PATCH_DEBUG")) {
        const tsd::PatchInfo &pi = pt.info[p];
        std::fprintf(stderr, "  %s iso %d patch %zu type %d depth %d face %u sub %u corner %d (%g %g %g) d %.3g o(%g,%g) du(%g,%g) dv(%g,%g)\n",
                     m.name.c_str(), iso, p, int(pi.type), pi.depth, pi.base_face, pi.subface, c,
                     B[c * 3], B[c * 3 + 1], B[c * 3 + 2], d, pi.origin[0], pi.origin[1], pi.du[0],
                     pi.du[1], pi.dv[0], pi.dv[1]);
      }
      if (!(d == d) || d > 1e100) d = 1e9;
      st->corner_max = std::max(st->corner_max, d);
    }
  }

  std::vector<std::vector<uint32_t>> by_face(mv.num_faces);
  for (size_t p = 0; p < pt.info.size(); p++) by_face[pt.info[p].base_face].push_back(uint32_t(p));
  const std::vector<float> &fv = dm.fvar[0];
  size_t c0 = 0;
  for (size_t f = 0; f < dm.face_vertex_counts.size(); f++) {
    const uint32_t bf = dm.face_source[f];
    const uint32_t n = dm.face_vertex_counts[f];
    if (m.face_vertex_counts[bf] != 4) {
      c0 += n;
      continue;
    }
    for (uint32_t k = 0; k < n; k++, c0 += 0) {
      const float s = fv[(c0 + k) * 2], t = fv[(c0 + k) * 2 + 1];
      const float *L = &dm.points[size_t(dm.face_vertex_indices[c0 + k]) * 3];
      for (uint32_t p : by_face[bf]) {
        const tsd::PatchInfo &pi = pt.info[p];
        if (int(pi.depth) + 2 > dopt.level) continue;  // reference too coarse
        // invert (s,t) = o + u du + v dv (axis-aligned dyadic frames)
        double det = double(pi.du[0]) * pi.dv[1] - double(pi.du[1]) * pi.dv[0];
        double ds = s - pi.origin[0], dt = t - pi.origin[1];
        double u = (ds * pi.dv[1] - dt * pi.dv[0]) / det;
        double v = (dt * pi.du[0] - ds * pi.du[1]) / det;
        if (u < -1e-6 || u > 1 + 1e-6 || v < -1e-6 || v > 1 + 1e-6) continue;
        float P[3];
        tsd::EvaluateBezierPatch(&pt.bezier[size_t(p) * 48], float(u), float(v), P, nullptr, nullptr);
        double d = 0;
        for (int c = 0; c < 3; c++) d += double(P[c] - L[c]) * (P[c] - L[c]);
        d = std::sqrt(d) / diag;
        if (pi.type == tsd::PatchType::EndCap) st->cap_max = std::max(st->cap_max, d);
        else st->exact_max = std::max(st->exact_max, d);
        st->samples++;
      }
    }
    c0 += n;
  }
  if (pt_out) *pt_out = std::move(pt);
  return true;
}


// Exact-rational B-spline -> Bezier vectors from the Lean model (lightrt
// formal/SubdVec.lean). A grid whose rows all repeat one curve converts, row by
// row, to that curve's Bezier points (the v conversion of a constant is the
// constant), so every row of tsd::BsplineToBezier must match the vector.
static int CheckBsplineVectors(const char *path) {
  FILE *f = std::fopen(path, "r");
  if (!f) {
    std::printf("bspline vectors: cannot open %s\n", path);
    return 1;
  }
  auto rat = [](const char *tok) {
    const char *slash = std::strchr(tok, '/');
    double n = std::strtod(tok, nullptr);
    double d = slash ? std::strtod(slash + 1, nullptr) : 1.0;
    return n / d;
  };
  char line[1024];
  int n = 0, fails = 0;
  double maxe = 0.0;
  while (std::fgets(line, sizeof(line), f)) {
    if (std::strncmp(line, "bsp ", 4) != 0) continue;
    char *tok[16];
    int nt = 0;
    for (char *t = std::strtok(line, " \n"); t && nt < 16; t = std::strtok(nullptr, " \n"))
      tok[nt++] = t;
    if (nt != 9) continue;
    float G[48], B[48];
    for (int j = 0; j < 4; j++)
      for (int i = 0; i < 4; i++)
        for (int c = 0; c < 3; c++)
          G[(4 * j + i) * 3 + c] = c == 0 ? float(rat(tok[1 + i])) : 0.0f;
    tsd::BsplineToBezier(G, B);
    for (int j = 0; j < 4; j++)
      for (int i = 0; i < 4; i++) {
        double e = std::fabs(double(B[(4 * j + i) * 3]) - rat(tok[5 + i]));
        maxe = std::max(maxe, e);
        if (e > 1e-6) fails++;
      }
    n++;
  }
  std::fclose(f);
  std::printf("bspline->bezier vs Lean vectors: %d cases, max |err| %.3g, %d failures\n", n,
              maxe, fails);
  return (n == 0 || fails) ? 1 : 0;
}

// 6x6 grid with infinitely sharp creases: "line" (straight across), "bend" (an L
// whose bend is also a sharp corner), "cross" (four creases meeting). Every face
// is regular on its own side of the crease, so no end cap is needed, except for
// the three faces around the outside of the bend. "side" puts
// an irregular vertex next to the crease: only that side may need end caps.
Mesh InfiniteCreaseGrid(const char *kind) {
  Mesh m = corpus::QuadGrid(6, 6, (std::string("infcrease_") + kind).c_str());
  auto id = [](int i, int j) { return int32_t(7 * j + i); };
  auto run = [&](int i, int j, int di, int dj, int n) {
    for (int k = 0; k <= n; k++) m.crease_indices.push_back(id(i + k * di, j + k * dj));
    m.crease_lengths.push_back(n + 1);
    m.crease_sharpnesses.push_back(10.0f);
  };
  const std::string k = kind;
  if (k == "line" || k == "cross" || k == "side") run(3, 0, 0, 1, 6);
  if (k == "cross") run(0, 3, 1, 0, 6);
  if (k == "bend") {
    run(3, 0, 0, 1, 3);
    run(3, 3, 1, 0, 3);
    m.corner_indices.push_back(id(3, 3));
    m.corner_sharpnesses.push_back(10.0f);
  }
  if (k == "side") {  // split the quad at (1, 2) into two triangles
    std::vector<uint32_t> c, v;
    size_t at = 0;
    for (size_t f = 0; f < m.face_vertex_counts.size(); f++, at += 4) {
      const uint32_t *q = &m.face_vertex_indices[at];
      if (f == 6 * 2 + 1) {
        c.insert(c.end(), {3, 3});
        v.insert(v.end(), {q[0], q[1], q[2], q[0], q[2], q[3]});
      } else {
        c.push_back(4);
        v.insert(v.end(), q, q + 4);
      }
    }
    m.face_vertex_counts = c;
    m.face_vertex_indices = v;
  }
  return m;
}

}  // namespace

int main(int argc, char **argv) {
#ifdef LIGHTUSD_TSD_BSPLINE_VECTORS
  if (CheckBsplineVectors(LIGHTUSD_TSD_BSPLINE_VECTORS)) return 1;
#endif
  std::vector<Shape> shapes;
  for (Mesh m : {corpus::Cube(), corpus::QuadGrid(5, 4, "grid5x4"), corpus::QuadTorus(8, 6),
                 corpus::NGons(), corpus::MixedDegree(), corpus::CreasedCube(2.5f, "crease2.5"),
                 corpus::CreasedCube(10.0f, "crease_inf"), corpus::PerEdgeCreasedCube(),
                 corpus::CorneredGrid(), corpus::CubeWithHoles(),
                 InfiniteCreaseGrid("line"), InfiniteCreaseGrid("bend"), InfiniteCreaseGrid("cross"),
                 InfiniteCreaseGrid("side")}) {
    Shape s;
    corpus::Jitter(&m);
    s.mesh = std::move(m);
    shapes.push_back(std::move(s));
  }
  if (argc > 1) {
    std::string dir = argv[1];
    const char *names[] = {
        "catmark_cube", "catmark_cube_creases0", "catmark_cube_creases1",
        "catmark_cube_creases2", "catmark_cube_corner0", "catmark_cube_corner1",
        "catmark_cube_corner2", "catmark_cube_corner3", "catmark_cube_corner4",
        "catmark_dart_edgecorner", "catmark_dart_edgeonly", "catmark_edgecorner",
        "catmark_edgeonly", "catmark_chaikin0", "catmark_chaikin1",
        "catmark_chaikin2", "catmark_fan", "catmark_flap", "catmark_flap2",
        "catmark_gregory_test0", "catmark_gregory_test1", "catmark_gregory_test2",
        "catmark_gregory_test3", "catmark_gregory_test4", "catmark_gregory_test5",
        "catmark_gregory_test6", "catmark_gregory_test7", "catmark_gregory_test8",
        "catmark_helmet", "catmark_hole_test1", "catmark_hole_test2",
        "catmark_hole_test3", "catmark_hole_test4", "catmark_lefthanded",
        "catmark_righthanded", "catmark_pole8", "catmark_pole64",
        "catmark_pyramid", "catmark_pyramid_creases0", "catmark_pyramid_creases1",
        "catmark_pyramid_creases2", "catmark_quadstrips", "catmark_single_crease",
        "catmark_smoothtris0", "catmark_smoothtris1", "catmark_square_hedit0",
        "catmark_tent", "catmark_tent_creases0", "catmark_tent_creases1",
        "catmark_toroidal_tet", "catmark_torus", "catmark_torus_creases0",
        "catmark_torus_creases1", "catmark_val2_back2back", "catmark_val2_foldover",
        "catmark_val2_interior", "catmark_val2_nonman", "catmark_xord_interior",
        "catmark_xord_boundary", "catmark_nonman_edges", "catmark_nonman_verts",
        "catmark_nonquads", "catmark_bishop", "catmark_car", "catmark_rook",
        "catmark_pawn", "catmark_king", "catmark_queen", "catmark_knight"};
    for (const char *n : names) {
      Shape s;
      if (!LoadOsdShape(dir + "/" + n + ".h", &s)) continue;
      if (s.skip) continue;
      shapes.push_back(std::move(s));
    }
  }
  int tested = 0, rejected = 0;
  for (const Shape &sh : shapes) {
    for (int iso = 1; iso <= 4; iso++) {
      // non-manifold / invalid inputs are rejected by tsd (intentional)
      tsd::MeshView mv = View(sh.mesh);
      tsd::Options o = sh.opt;
      tsd::RefinedMesh tmp;
      o.level = 1;  // level 0 skips topology (non-manifold) checks
      std::string e;
      if (tsd::Refine(mv, o, &tmp, &e) != tsd::Result::Success) {
        if (iso == 1) {
          std::printf("%-28s rejected by tsd: %s", sh.mesh.name.c_str(), e.c_str());
          rejected++;
        }
        break;
      }
      Stats st;
      tsd::PatchTable pt;
      if (!CheckShape(sh, iso, &st, &pt)) continue;
      tested++;
      std::printf("%-28s iso %d: %6zu patches (reg %u bnd %u cor %u cap %u) corner %.1e exact %.1e cap %.1e\n",
                  sh.mesh.name.c_str(), iso, pt.info.size(), pt.num_by_type[0], pt.num_by_type[1],
                  pt.num_by_type[2], pt.num_by_type[3], st.corner_max, st.exact_max, st.cap_max);
      if (sh.mesh.name == "infcrease_bend")
        for (const tsd::PatchInfo &pi : pt.info)
          CHECK(pi.depth == 0 || pi.base_face == 14 || pi.base_face == 20 || pi.base_face == 21,
                "%s iso %d: regular face %u was refined", sh.mesh.name.c_str(), iso, pi.base_face);
      if (sh.mesh.name == "infcrease_line" || sh.mesh.name == "infcrease_cross")
        CHECK(pt.num_by_type[3] == 0 && pt.info.size() == 36,
              "%s iso %d: %u end caps, %zu patches", sh.mesh.name.c_str(), iso, pt.num_by_type[3],
              pt.info.size());
      // Faces right of the crease do not see the triangles on its left.
      if (sh.mesh.name == "infcrease_side")
        for (const tsd::PatchInfo &pi : pt.info) {
          const uint32_t col = pi.base_face > 13 ? (pi.base_face - 1) % 6 : pi.base_face % 6;
          CHECK(col < 3 || (pi.depth == 0 && pi.type != tsd::PatchType::EndCap),
                "%s iso %d: face %u right of the crease was refined", sh.mesh.name.c_str(), iso,
                pi.base_face);
        }
      CHECK(st.corner_max < 1e-5, "%s iso %d: patch corner off the limit surface (%.3g)",
            sh.mesh.name.c_str(), iso, st.corner_max);
      CHECK(st.exact_max < 1e-5, "%s iso %d: exact patch deviates (%.3g)", sh.mesh.name.c_str(),
            iso, st.exact_max);
      CHECK(st.cap_max < 2e-2, "%s iso %d: end-cap fit error %.3g", sh.mesh.name.c_str(), iso,
            st.cap_max);
    }
  }
  std::printf("%d shape/level combinations checked, %d shapes rejected by tsd\n", tested, rejected);
  if (g_fail) {
    std::fprintf(stderr, "%d failure(s)\n", g_fail);
    return 1;
  }
  std::printf("feat-subdiv-patch: ok\n");
  return 0;
}
