// SPDX-License-Identifier: Apache-2.0
// Copyright 2026-Present Light Transport Entertainment Inc.
//
// tinysubdiv: feature-adaptive bicubic patch table (BuildPatchTable).
//
// Driver. Level 0 is the whole base mesh: faces whose four corners are
// regular are emitted as exact B-spline patches; an infinitely sharp crease
// counts as a boundary for the faces on either side. The remaining (irregular,
// non-hole) base faces are processed in blocks. A block is refined one level
// at a time on a submesh holding only the still-irregular ("active") faces and
// a 2-ring halo of the current level: the children of an active face and
// their 1-ring only depend on that halo (vertex children need the full star
// of each 1-ring vertex, which the 2-ring contains), so the values, sharpness
// decay and classification are exactly those of a uniform refinement of the
// whole mesh. After each level the submesh is re-extracted around the faces
// that are still irregular, so the work follows the features (as in
// feature-adaptive subdivision) rather than growing 4x per level.
//
// Faces irregular at isolation_level become end caps: their halo is refined
// two more levels, the closed-form limit positions of the 5x5 grid of
// descendants give corners (interpolated), edge points (least squares on the
// three interior samples per edge, reversal-symmetric so shared edges agree)
// and interior points (least squares).
//
// Lineage: child quad k of a parent face is the quadrant at the parent's
// corner k, child corner 0 = that corner, child corner 1 = midpoint of edge
// k, corner 3 = midpoint of edge k-1 (BuildChildTopologyQuad order). Each
// face carries the affine map from its own (s, t) to its base face's (or
// sub-face's) parameter; all coordinates are dyadic, exact in binary32.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>

#include "tsd-internal.hh"

namespace lightusd {
namespace tsd {

namespace {

struct FaceState {
  uint32_t base_face = 0;
  uint16_t subface = 0xFFFF;
  uint8_t target = 0;   // descends from a block target (not halo)
  uint8_t active = 0;   // all ancestors irregular: still to be resolved
  int32_t cap = -1;     // end-cap index (end-cap refinement only)
  float o[2] = {0, 0}, a[2] = {1, 0}, b[2] = {0, 1};
};

struct Level {
  std::vector<float> P;  // xyz
  std::vector<uint32_t> fvc, fvi;
  Topology topo;
  std::vector<float> es, vs;
  std::vector<uint8_t> hole;
  std::vector<FaceState> fs;
};

inline uint32_t FindEdge(const Topology &t, uint32_t a, uint32_t b) {
  for (uint32_t i = t.vert_edge_offsets[a]; i < t.vert_edge_offsets[a + 1]; i++) {
    const uint32_t e = t.vert_edges[i];
    const uint32_t o = (t.edge_verts[2 * e] == a) ? t.edge_verts[2 * e + 1]
                                                  : t.edge_verts[2 * e];
    if (o == b) {
      return e;
    }
  }
  return kInvalidIndex;
}

// Refines `in` one Catmull-Clark level into `out` (values, topology,
// sharpness, holes, lineage).
Result RefineOnce(const Level &in, const Options &opt, Level *out,
                  std::string *err) {
  ChildTopo child;
  Result r = BuildChildTopologyQuad(in.topo, in.fvi.data(), &child, err);
  if (r != Result::Success) {
    return r;
  }
  out->P.assign(size_t(child.num_points) * 3, 0.0f);
  SharpnessCtx sh;
  sh.edge_sharpness = in.es.empty() ? nullptr : in.es.data();
  sh.vert_sharpness = in.vs.empty() ? nullptr : in.vs.data();
  CatmarkRefineValues(in.topo, in.fvi.data(), in.P.data(), 3, sh, opt,
                      out->P.data());
  out->fvc = std::move(child.fvc);
  out->fvi = std::move(child.fvi);
  out->topo = Topology();
  r = BuildTopology(out->fvc.data(), uint32_t(out->fvc.size()),
                    out->fvi.data(), uint32_t(out->fvi.size()), child.num_points,
                    &out->topo, err);
  if (r != Result::Success) {
    return r;
  }
  out->es.clear();
  out->vs.clear();
  DeriveChildSharpness(in.topo, in.es, in.vs, out->topo, opt.creasing, &out->es,
                       &out->vs);
  const size_t nf = child.face_parent.size();
  out->hole.resize(nf);
  out->fs.resize(nf);
  for (size_t cf = 0; cf < nf; cf++) {
    const uint32_t p = child.face_parent[cf];
    const uint32_t k = uint32_t(cf) - in.topo.face_offsets[p];
    const uint32_t n = in.topo.face_offsets[p + 1] - in.topo.face_offsets[p];
    out->hole[cf] = in.hole[p];
    const FaceState &ps = in.fs[p];
    FaceState &cs = out->fs[cf];
    cs = ps;
    if (n != 4) {
      // a non-quad base face: each child is a sub-face with its own (s,t)
      cs.subface = uint16_t(k);
      cs.o[0] = 0; cs.o[1] = 0;
      cs.a[0] = 1; cs.a[1] = 0;
      cs.b[0] = 0; cs.b[1] = 1;
      continue;
    }
    static const float kC[4][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
    const float *ck = kC[k];
    const float *cn = kC[(k + 1) & 3];
    const float *cp = kC[(k + 3) & 3];
    const float lo[2] = {ck[0], ck[1]};
    const float la[2] = {(cn[0] - ck[0]) * 0.5f, (cn[1] - ck[1]) * 0.5f};
    const float lb[2] = {(cp[0] - ck[0]) * 0.5f, (cp[1] - ck[1]) * 0.5f};
    for (int c = 0; c < 2; c++) {
      cs.o[c] = ps.o[c] + lo[0] * ps.a[c] + lo[1] * ps.b[c];
      cs.a[c] = la[0] * ps.a[c] + la[1] * ps.b[c];
      cs.b[c] = lb[0] * ps.a[c] + lb[1] * ps.b[c];
    }
  }
  return Result::Success;
}

// Marks faces sharing a vertex with any marked face (one ring), in place.
void GrowRing(const Level &L, std::vector<uint8_t> *mark) {
  std::vector<uint8_t> vmark(L.topo.num_points, 0);
  const uint32_t F = L.topo.num_faces;
  for (uint32_t f = 0; f < F; f++) {
    if (!(*mark)[f]) {
      continue;
    }
    for (uint32_t i = L.topo.face_offsets[f]; i < L.topo.face_offsets[f + 1]; i++) {
      vmark[L.fvi[i]] = 1;
    }
  }
  for (uint32_t v = 0; v < L.topo.num_points; v++) {
    if (!vmark[v]) {
      continue;
    }
    for (uint32_t i = L.topo.vert_face_offsets[v]; i < L.topo.vert_face_offsets[v + 1]; i++) {
      (*mark)[L.topo.vert_faces[i]] = 1;
    }
  }
}

// Extracts the faces with keep[f] != 0 into a self-contained Level. Edges
// keep their sharpness; edges that become boundary only because of the cut
// are made infinitely sharp (tsd's boundary convention). Faces kept only as
// halo get target = active = 0 cleared by the caller as needed.
Result Extract(const Level &in, const std::vector<uint8_t> &keep, Level *out,
               std::string *err) {
  const uint32_t F = in.topo.num_faces;
  std::vector<uint32_t> vmap(in.topo.num_points, kInvalidIndex);
  out->fvc.clear();
  out->fvi.clear();
  out->hole.clear();
  out->fs.clear();
  uint32_t nv = 0;
  for (uint32_t f = 0; f < F; f++) {
    if (!keep[f]) {
      continue;
    }
    const uint32_t b = in.topo.face_offsets[f];
    const uint32_t n = in.topo.face_offsets[f + 1] - b;
    out->fvc.push_back(n);
    for (uint32_t k = 0; k < n; k++) {
      const uint32_t v = in.fvi[b + k];
      if (vmap[v] == kInvalidIndex) {
        vmap[v] = nv++;
      }
      out->fvi.push_back(vmap[v]);
    }
    out->hole.push_back(in.hole[f]);
    out->fs.push_back(in.fs[f]);
  }
  std::vector<uint32_t> inv(nv);
  for (uint32_t v = 0; v < in.topo.num_points; v++) {
    if (vmap[v] != kInvalidIndex) {
      inv[vmap[v]] = v;
    }
  }
  out->P.resize(size_t(nv) * 3);
  out->vs.resize(nv);
  for (uint32_t v = 0; v < nv; v++) {
    std::memcpy(&out->P[size_t(v) * 3], &in.P[size_t(inv[v]) * 3], sizeof(float) * 3);
    out->vs[v] = in.vs.empty() ? 0.0f : in.vs[inv[v]];
  }
  out->topo = Topology();
  Result r = BuildTopology(out->fvc.data(), uint32_t(out->fvc.size()),
                           out->fvi.data(), uint32_t(out->fvi.size()), nv,
                           &out->topo, err);
  if (r != Result::Success) {
    return r;
  }
  out->es.assign(out->topo.num_edges, 0.0f);
  for (uint32_t e = 0; e < out->topo.num_edges; e++) {
    const uint32_t a = inv[out->topo.edge_verts[2 * e]];
    const uint32_t b = inv[out->topo.edge_verts[2 * e + 1]];
    const uint32_t oe = FindEdge(in.topo, a, b);
    float s = (oe != kInvalidIndex && !in.es.empty()) ? in.es[oe] : 0.0f;
    if (out->topo.IsBoundaryEdge(e)) {
      s = kInfiniteSharpness;
    }
    out->es[e] = s;
  }
  return Result::Success;
}

// ---- classification --------------------------------------------------------

// Nothing crosses an infinitely sharp crease: points on it only depend on the
// crease, points beside it only on their own side. Each side is therefore a
// boundary (LightRT formal/LightRT/Tsd/Regular.lean), and "hard" edges are the
// mesh boundary and these creases alike.
bool IsHardEdge(const Level &L, uint32_t e) {
  return L.topo.IsBoundaryEdge(e) || (!L.es.empty() && IsInfinitelySharp(L.es[e]));
}

// Face across edge m of face f, or kInvalidIndex at a hard edge.
uint32_t NeighborAcross(const Level &L, uint32_t f, uint32_t m) {
  const Topology &t = L.topo;
  const uint32_t e = t.face_edges[t.face_offsets[f] + m];
  if (IsHardEdge(L, e)) {
    return kInvalidIndex;
  }
  const uint32_t of = t.edge_faces[2 * e];
  return of == f ? t.edge_faces[2 * e + 1] : of;
}

// Whether the surface of quad f near its corner m is that of a regular grid,
// given which of the two edges of f at that corner are hard.
bool IsRegularCorner(const Level &L, uint32_t f, uint32_t m, bool in_hard, bool out_hard) {
  const Topology &t = L.topo;
  const uint32_t v = L.fvi[t.face_offsets[f] + m];
  const float vs = L.vs.empty() ? 0.0f : L.vs[v];
  uint32_t sharp = 0, hard = 0;
  for (uint32_t i = t.vert_edge_offsets[v]; i < t.vert_edge_offsets[v + 1]; i++) {
    const uint32_t e = t.vert_edges[i];
    if (IsHardEdge(L, e)) {
      hard++;
      sharp++;
    } else if (!L.es.empty() && IsSharp(L.es[e])) {
      sharp++;
    }
  }
  auto is_quad = [&](uint32_t g) { return t.face_offsets[g + 1] - t.face_offsets[g] == 4; };
  if (in_hard && out_hard) {
    // f alone between two hard edges: v must stay put at every level
    return IsInfinitelySharp(vs) || hard >= 3;
  }
  if (IsSharp(vs)) {
    return false;
  }
  if (in_hard || out_hard) {
    // crease rule at v, and one more quad up to the other hard edge
    if (sharp != 2 || hard != 2) {
      return false;
    }
    const uint32_t em = out_hard ? ((m + 3) & 3) : m;  // the edge of f that is not hard
    const uint32_t e = t.face_edges[t.face_offsets[f] + em];
    const uint32_t g = NeighborAcross(L, f, em);
    if (g == kInvalidIndex || !is_quad(g)) {
      return false;
    }
    const uint32_t gb = t.face_offsets[g];
    for (uint32_t k = 0; k < 4; k++) {
      if (L.fvi[gb + k] == v) {
        const uint32_t a = t.face_edges[gb + k], b = t.face_edges[gb + ((k + 3) & 3)];
        return IsHardEdge(L, a == e ? b : a);
      }
    }
    return false;
  }
  // smooth vertex of valence 4 among quads
  if (sharp != 0 || t.vert_edge_offsets[v + 1] - t.vert_edge_offsets[v] != 4 ||
      t.vert_face_offsets[v + 1] - t.vert_face_offsets[v] != 4) {
    return false;
  }
  for (uint32_t i = t.vert_face_offsets[v]; i < t.vert_face_offsets[v + 1]; i++) {
    if (!is_quad(t.vert_faces[i])) {
      return false;
    }
  }
  return true;
}

// Returns the patch type of face f, or false when irregular.
bool ClassifyFace(const Level &L, uint32_t f, PatchType *type) {
  const Topology &t = L.topo;
  const uint32_t b = t.face_offsets[f];
  if (t.face_offsets[f + 1] - b != 4) {
    return false;
  }
  bool he[4];
  int nhe = 0;
  for (int m = 0; m < 4; m++) {
    he[m] = IsHardEdge(L, t.face_edges[b + m]);
    nhe += he[m] ? 1 : 0;
  }
  for (uint32_t m = 0; m < 4; m++) {
    // edge m-1 ends at corner m, edge m starts there
    if (!IsRegularCorner(L, f, m, he[(m + 3) & 3], he[m])) {
      return false;
    }
  }
  *type = nhe == 0 ? PatchType::Regular
                   : (nhe == 1 ? PatchType::Boundary : PatchType::Corner);
  return true;
}

// Other face across the edge x->y of the current face; returns its four
// vertices starting at y ([y, x, x2, x3]: x2 adjacent to x, x3 to y), or
// false at a hard edge.
bool Across(const Level &L, uint32_t x, uint32_t y, uint32_t cur, uint32_t q[4]) {
  const Topology &t = L.topo;
  const uint32_t e = FindEdge(t, x, y);
  if (e == kInvalidIndex || IsHardEdge(L, e)) {
    return false;
  }
  uint32_t of = t.edge_faces[2 * e];
  if (of == cur) {
    of = t.edge_faces[2 * e + 1];
  }
  if (of == kInvalidIndex) {
    return false;
  }
  const uint32_t ob = t.face_offsets[of];
  const uint32_t on = t.face_offsets[of + 1] - ob;
  if (on != 4) {
    return false;
  }
  for (uint32_t k = 0; k < 4; k++) {
    if (L.fvi[ob + k] == y && L.fvi[ob + ((k + 1) & 3)] == x) {
      for (uint32_t m = 0; m < 4; m++) {
        q[m] = L.fvi[ob + ((k + m) & 3)];
      }
      return true;
    }
  }
  return false;
}

// 4x4 control grid of a regular face (point (i,j) at G[(4j+i)*3]), phantom
// rows/columns mirrored across hard edges.
void GatherGrid(const Level &L, uint32_t f, float *G) {
  const uint32_t b = L.topo.face_offsets[f];
  const uint32_t c[4] = {L.fvi[b], L.fvi[b + 1], L.fvi[b + 2], L.fvi[b + 3]};
  int32_t idx[16];
  for (int k = 0; k < 16; k++) {
    idx[k] = -1;
  }
  auto set = [&](int i, int j, uint32_t v) { idx[4 * j + i] = int32_t(v); };
  set(1, 1, c[0]);
  set(2, 1, c[1]);
  set(2, 2, c[2]);
  set(1, 2, c[3]);
  // edge neighbours: across edge m gives the two outer points along it
  // e0: c0->c1 row j=0; e1: c1->c2 col i=3; e2: c2->c3 row j=3; e3: c3->c0 col i=0
  static const int kEdgeCells[4][2][2] = {
      {{1, 0}, {2, 0}}, {{3, 1}, {3, 2}}, {{2, 3}, {1, 3}}, {{0, 2}, {0, 1}}};
  // diagonal cell of corner m, and the cell q found next to the corner
  static const int kDiag[4][2] = {{0, 0}, {3, 0}, {3, 3}, {0, 3}};
  for (int m = 0; m < 4; m++) {
    uint32_t q[4];
    const uint32_t x = c[m], y = c[(m + 1) & 3];
    if (!Across(L, x, y, f, q)) {
      continue;
    }
    // q = [y, x, x2, x3]: x2 adjacent to x (corner m), x3 adjacent to y
    set(kEdgeCells[m][0][0], kEdgeCells[m][0][1], q[2]);
    set(kEdgeCells[m][1][0], kEdgeCells[m][1][1], q[3]);
    // diagonal at corner m: face across edge (x, x2) of that neighbour
    uint32_t r[4];
    uint32_t nf = NeighborAcross(L, f, uint32_t(m));
    if (nf != kInvalidIndex && Across(L, x, q[2], nf, r)) {
      // r = [x2, x, x4, x5]: x5 is the diagonal of corner m
      set(kDiag[m][0], kDiag[m][1], r[3]);
    }
  }
  bool have[16];
  for (int k = 0; k < 16; k++) {
    have[k] = idx[k] >= 0;
    if (have[k]) {
      std::memcpy(&G[k * 3], &L.P[size_t(idx[k]) * 3], sizeof(float) * 3);
    }
  }
  auto mirror = [&](int dst, int a, int bb) {
    for (int cc = 0; cc < 3; cc++) {
      G[dst * 3 + cc] = 2.0f * G[a * 3 + cc] - G[bb * 3 + cc];
    }
    have[dst] = true;
  };
  // rows j = 0 / 3 and columns i = 0 / 3 (skip corners first)
  for (int i = 1; i <= 2; i++) {
    if (!have[i]) mirror(i, 4 + i, 8 + i);
    if (!have[12 + i]) mirror(12 + i, 8 + i, 4 + i);
  }
  for (int j = 1; j <= 2; j++) {
    if (!have[4 * j]) mirror(4 * j, 4 * j + 1, 4 * j + 2);
    if (!have[4 * j + 3]) mirror(4 * j + 3, 4 * j + 2, 4 * j + 1);
  }
  // grid corners: mirror across the boundary they lie beyond (row j=0 is
  // beyond e0, col i=3 beyond e1, row j=3 beyond e2, col i=0 beyond e3);
  // at a corner both reflections agree.
  const Topology &t = L.topo;
  bool be[4];
  for (int m = 0; m < 4; m++) {
    be[m] = IsHardEdge(L, t.face_edges[b + uint32_t(m)]);
  }
  if (!have[0]) {
    if (be[0]) mirror(0, 4, 8); else mirror(0, 1, 2);
  }
  if (!have[3]) {
    if (be[0]) mirror(3, 7, 11); else mirror(3, 2, 1);
  }
  if (!have[12]) {
    if (be[2]) mirror(12, 8, 4); else mirror(12, 13, 14);
  }
  if (!have[15]) {
    if (be[2]) mirror(15, 11, 7); else mirror(15, 14, 13);
  }
}

// ---- end-cap fit -------------------------------------------------------------

// Edge fit: endpoints p0, p3 and limit samples at 1/4, 1/2, 3/4; least
// squares for b1 (and, mirrored, b2). Symmetric under reversal (the shared
// edge of two end caps is computed identically from either side).
inline void FitEdge(const float *p0, const float *s1, const float *s2,
                    const float *s3, const float *p3, float *b1, float *b2) {
  for (int c = 0; c < 3; c++) {
    const float rn = s1[c] - (p3[c] * (1.0f / 64.0f) + p0[c] * (27.0f / 64.0f));
    const float rm = s2[c] - (p0[c] + p3[c]) * (8.0f / 64.0f);
    const float rf = s3[c] - (p0[c] * (1.0f / 64.0f) + p3[c] * (27.0f / 64.0f));
    b1[c] = ((344.0f * rn + 96.0f * rm) - 200.0f * rf) * (1.0f / 153.0f);
    b2[c] = ((344.0f * rf + 96.0f * rm) - 200.0f * rn) * (1.0f / 153.0f);
  }
}

// S: 5x5 samples (i,j) at S[(5j+i)*3] of the limit surface at (i/4, j/4).
void FitEndCap(const float *S, float *B) {
  auto s = [&](int i, int j) { return &S[(5 * j + i) * 3]; };
  auto bp = [&](int i, int j) { return &B[(4 * j + i) * 3]; };
  std::memcpy(bp(0, 0), s(0, 0), 12);
  std::memcpy(bp(3, 0), s(4, 0), 12);
  std::memcpy(bp(0, 3), s(0, 4), 12);
  std::memcpy(bp(3, 3), s(4, 4), 12);
  FitEdge(s(0, 0), s(1, 0), s(2, 0), s(3, 0), s(4, 0), bp(1, 0), bp(2, 0));
  FitEdge(s(0, 4), s(1, 4), s(2, 4), s(3, 4), s(4, 4), bp(1, 3), bp(2, 3));
  FitEdge(s(0, 0), s(0, 1), s(0, 2), s(0, 3), s(0, 4), bp(0, 1), bp(0, 2));
  FitEdge(s(4, 0), s(4, 1), s(4, 2), s(4, 3), s(4, 4), bp(3, 1), bp(3, 2));
  // interior: R = S - boundary contribution at the 3x3 interior samples,
  // inner = Pinv R Pinv^T with Pinv = [[344,96,-200],[-200,96,344]]/153.
  static const float kB[3][4] = {{27.f / 64, 27.f / 64, 9.f / 64, 1.f / 64},
                                 {8.f / 64, 24.f / 64, 24.f / 64, 8.f / 64},
                                 {1.f / 64, 9.f / 64, 27.f / 64, 27.f / 64}};
  static const float kPinv[2][3] = {{344.f / 153, 96.f / 153, -200.f / 153},
                                    {-200.f / 153, 96.f / 153, 344.f / 153}};
  float R[3][3][3];
  for (int jj = 0; jj < 3; jj++) {
    for (int ii = 0; ii < 3; ii++) {
      for (int c = 0; c < 3; c++) {
        double acc = s(ii + 1, jj + 1)[c];
        for (int j = 0; j < 4; j++) {
          for (int i = 0; i < 4; i++) {
            if ((i == 1 || i == 2) && (j == 1 || j == 2)) {
              continue;
            }
            acc -= double(kB[ii][i]) * kB[jj][j] * bp(i, j)[c];
          }
        }
        R[jj][ii][c] = float(acc);
      }
    }
  }
  for (int j = 0; j < 2; j++) {
    for (int i = 0; i < 2; i++) {
      for (int c = 0; c < 3; c++) {
        double acc = 0.0;
        for (int jj = 0; jj < 3; jj++) {
          for (int ii = 0; ii < 3; ii++) {
            acc += double(kPinv[i][ii]) * kPinv[j][jj] * R[jj][ii][c];
          }
        }
        bp(i + 1, j + 1)[c] = float(acc);
      }
    }
  }
}

struct Emitter {
  std::vector<float> bezier;
  std::vector<PatchInfo> info;
  uint32_t max_patches = 0;
  bool overflow = false;

  void Emit(const float *B, const FaceState &st, uint8_t depth, PatchType type,
            uint8_t transition) {
    if (info.size() >= max_patches) {
      overflow = true;
      return;
    }
    bezier.insert(bezier.end(), B, B + 48);
    PatchInfo pi;
    pi.base_face = st.base_face;
    pi.subface = st.subface;
    pi.depth = depth;
    pi.type = type;
    pi.transition = transition;
    for (int c = 0; c < 2; c++) {
      pi.origin[c] = st.o[c];
      pi.du[c] = st.a[c];
      pi.dv[c] = st.b[c];
    }
    info.push_back(pi);
  }
};

// Edge m of a face -> patch boundary bit (e0: v=0, e1: u=1, e2: v=1, e3: u=0).
constexpr uint8_t kEdgeBit[4] = {kPatchEdgeV0, kPatchEdgeU1, kPatchEdgeV1,
                                 kPatchEdgeU0};

// Emits the regular faces among `cand` (active faces of L at `depth`);
// `regular` receives the per-face classification. Neighbours that are not
// emitted at the same depth make the shared edge a transition edge.
void EmitRegular(const Level &L, uint8_t depth, std::vector<uint8_t> *regular,
                 std::vector<PatchType> *types, Emitter *em) {
  const uint32_t F = L.topo.num_faces;
  regular->assign(F, 0);
  types->assign(F, PatchType::Regular);
  for (uint32_t f = 0; f < F; f++) {
    if (!L.fs[f].active) {
      continue;
    }
    PatchType t;
    if (ClassifyFace(L, f, &t)) {
      (*regular)[f] = 1;
      (*types)[f] = t;
    }
  }
  float G[48], B[48];
  for (uint32_t f = 0; f < F; f++) {
    if (!(*regular)[f] || L.hole[f]) {
      continue;
    }
    uint8_t tr = 0;
    for (uint32_t m = 0; m < 4; m++) {
      const uint32_t n = NeighborAcross(L, f, m);
      if (n == kInvalidIndex || L.hole[n]) {
        continue;
      }
      if (!(L.fs[n].active && (*regular)[n])) {
        tr |= kEdgeBit[m];
      }
    }
    GatherGrid(L, f, G);
    BsplineToBezier(G, B);
    em->Emit(B, L.fs[f], depth, (*types)[f], tr);
  }
}

// End caps for the active, irregular, non-hole faces of L (at depth).
Result EmitEndCaps(const Level &L, const std::vector<uint8_t> &regular,
                   uint8_t depth, const Options &opt, Emitter *em,
                   std::string *err) {
  const uint32_t F = L.topo.num_faces;
  std::vector<uint8_t> keep(F, 0);
  std::vector<int32_t> cap_of(F, -1);
  std::vector<uint32_t> caps;
  for (uint32_t f = 0; f < F; f++) {
    if (L.fs[f].active && !regular[f] && !L.hole[f]) {
      cap_of[f] = int32_t(caps.size());
      caps.push_back(f);
      keep[f] = 1;
    }
  }
  if (caps.empty()) {
    return Result::Success;
  }
  GrowRing(L, &keep);
  GrowRing(L, &keep);
  Level cur;
  // seed: each cap face is its own frame
  Level tmp_in = L;
  for (uint32_t f = 0; f < F; f++) {
    FaceState &s = tmp_in.fs[f];
    s.cap = cap_of[f];
    s.o[0] = 0; s.o[1] = 0;
    s.a[0] = 1; s.a[1] = 0;
    s.b[0] = 0; s.b[1] = 1;
  }
  Result r = Extract(tmp_in, keep, &cur, err);
  if (r != Result::Success) {
    return r;
  }
  for (int lvl = 0; lvl < 2; lvl++) {
    Level next;
    r = RefineOnce(cur, opt, &next, err);
    if (r != Result::Success) {
      return r;
    }
    // shrink to the caps' descendants + 2-ring
    std::vector<uint8_t> k2(next.topo.num_faces, 0);
    for (uint32_t f = 0; f < next.topo.num_faces; f++) {
      k2[f] = next.fs[f].cap >= 0;
    }
    if (lvl == 0) {
      GrowRing(next, &k2);
      GrowRing(next, &k2);
      r = Extract(next, k2, &cur, err);
      if (r != Result::Success) {
        return r;
      }
    } else {
      cur = std::move(next);
    }
  }
  std::vector<float> lim(cur.P.size());
  ComputeVertexLimitPositions(cur.topo, cur.fvi.data(), cur.es, cur.vs,
                              cur.P.data(), opt, lim.data());
  std::vector<float> S(caps.size() * 25 * 3, 0.0f);
  for (uint32_t f = 0; f < cur.topo.num_faces; f++) {
    const FaceState &s = cur.fs[f];
    if (s.cap < 0) {
      continue;
    }
    const uint32_t b = cur.topo.face_offsets[f];
    for (int m = 0; m < 4; m++) {
      const float uu = s.o[0] + ((m == 1 || m == 2) ? s.a[0] : 0.0f) +
                       ((m == 2 || m == 3) ? s.b[0] : 0.0f);
      const float vv = s.o[1] + ((m == 1 || m == 2) ? s.a[1] : 0.0f) +
                       ((m == 2 || m == 3) ? s.b[1] : 0.0f);
      const int i = int(std::lround(uu * 4.0f));
      const int j = int(std::lround(vv * 4.0f));
      if (i < 0 || i > 4 || j < 0 || j > 4) {
        continue;
      }
      std::memcpy(&S[(size_t(s.cap) * 25 + size_t(5 * j + i)) * 3],
                  &lim[size_t(cur.fvi[b + m]) * 3], sizeof(float) * 3);
    }
  }
  float B[48];
  for (size_t c = 0; c < caps.size(); c++) {
    FitEndCap(&S[c * 75], B);
    em->Emit(B, L.fs[caps[c]], depth, PatchType::EndCap, 15);
  }
  return Result::Success;
}

// One block of irregular base faces.
Result ProcessBlock(const Level &base, const std::vector<uint32_t> &targets,
                    const Options &opt, int32_t iso, Emitter *em,
                    std::string *err) {
  std::vector<uint8_t> keep(base.topo.num_faces, 0);
  for (uint32_t f : targets) {
    keep[f] = 1;
  }
  GrowRing(base, &keep);
  GrowRing(base, &keep);
  Level seed = base;
  for (uint32_t f = 0; f < base.topo.num_faces; f++) {
    seed.fs[f].target = 0;
    seed.fs[f].active = 0;
  }
  for (uint32_t f : targets) {
    seed.fs[f].target = 1;
    seed.fs[f].active = 1;
  }
  Level cur;
  Result r = Extract(seed, keep, &cur, err);
  if (r != Result::Success) {
    return r;
  }
  std::vector<uint8_t> regular;
  std::vector<PatchType> types;
  for (int32_t lvl = 1; lvl <= iso; lvl++) {
    Level next;
    r = RefineOnce(cur, opt, &next, err);
    if (r != Result::Success) {
      return r;
    }
    EmitRegular(next, uint8_t(lvl), &regular, &types, em);
    if (em->overflow) {
      return Fail(Result::LimitExceeded, err, "patch table exceeds max_patches.");
    }
    if (lvl == iso) {
      r = EmitEndCaps(next, regular, uint8_t(lvl), opt, em, err);
      if (r == Result::Success && em->overflow) {
        return Fail(Result::LimitExceeded, err, "patch table exceeds max_patches.");
      }
      return r;
    }
    // still-active faces: active and irregular; keep them + 2-ring
    std::vector<uint8_t> k2(next.topo.num_faces, 0);
    bool any = false;
    for (uint32_t f = 0; f < next.topo.num_faces; f++) {
      if (next.fs[f].active && regular[f]) {
        next.fs[f].active = 0;
      }
      if (next.fs[f].active && !next.hole[f]) {
        k2[f] = 1;
        any = true;
      } else if (next.fs[f].active) {
        next.fs[f].active = 0;  // holes are never emitted
      }
    }
    if (!any) {
      return Result::Success;
    }
    GrowRing(next, &k2);
    GrowRing(next, &k2);
    r = Extract(next, k2, &cur, err);
    if (r != Result::Success) {
      return r;
    }
  }
  return Result::Success;
}

}  // namespace

void BsplineToBezier(const float *G, float *B) {
  // Each Bezier point is written in a form whose evaluation tree is invariant
  // (up to commutation) under the dihedral relabelings that map it onto the
  // same point of a neighbouring patch, so shared corner/edge points are
  // bitwise identical between adjacent regular patches.
  for (int j = 0; j < 4; j++) {
    for (int i = 0; i < 4; i++) {
      const bool fi = i >= 2, fj = j >= 2;
      const int ri = fi ? 3 - i : i, rj = fj ? 3 - j : j;
      auto H = [&](int a, int b, int c) {  // column a, row b (reflected)
        const int ga = fi ? 3 - a : a;
        const int gb = fj ? 3 - b : b;
        return G[(4 * gb + ga) * 3 + c];
      };
      float *o = &B[(4 * j + i) * 3];
      for (int c = 0; c < 3; c++) {
        float v;
        if (ri == 0 && rj == 0) {
          v = (((H(0, 0, c) + H(2, 2, c)) + (H(2, 0, c) + H(0, 2, c))) +
               4.0f * ((H(1, 0, c) + H(1, 2, c)) + (H(0, 1, c) + H(2, 1, c)))) +
              16.0f * H(1, 1, c);
        } else if (ri == 1 && rj == 0) {
          v = (4.0f * (H(1, 0, c) + H(1, 2, c)) + 2.0f * (H(2, 0, c) + H(2, 2, c))) +
              4.0f * (4.0f * H(1, 1, c) + 2.0f * H(2, 1, c));
        } else if (ri == 0 && rj == 1) {
          v = (4.0f * (H(0, 1, c) + H(2, 1, c)) + 2.0f * (H(0, 2, c) + H(2, 2, c))) +
              4.0f * (4.0f * H(1, 1, c) + 2.0f * H(1, 2, c));
        } else {
          v = 4.0f * (4.0f * H(1, 1, c) + 2.0f * H(2, 1, c)) +
              2.0f * (4.0f * H(1, 2, c) + 2.0f * H(2, 2, c));
        }
        o[c] = v * (1.0f / 36.0f);
      }
    }
  }
}

void EvaluateBezierPatch(const float *cp, float u, float v, float *P,
                         float *dPdu, float *dPdv) {
  float bu[4], du[4], bv[4], dv[4];
  auto basis = [](float t, float *b, float *d) {
    const float s = 1.0f - t;
    b[0] = s * s * s;
    b[1] = 3.0f * t * s * s;
    b[2] = 3.0f * t * t * s;
    b[3] = t * t * t;
    d[0] = -3.0f * s * s;
    d[1] = 3.0f * s * s - 6.0f * t * s;
    d[2] = 6.0f * t * s - 3.0f * t * t;
    d[3] = 3.0f * t * t;
  };
  basis(u, bu, du);
  basis(v, bv, dv);
  float p[3] = {0, 0, 0}, pu[3] = {0, 0, 0}, pv[3] = {0, 0, 0};
  for (int j = 0; j < 4; j++) {
    for (int i = 0; i < 4; i++) {
      const float *q = &cp[(4 * j + i) * 3];
      const float w = bu[i] * bv[j], wu = du[i] * bv[j], wv = bu[i] * dv[j];
      for (int c = 0; c < 3; c++) {
        p[c] += w * q[c];
        pu[c] += wu * q[c];
        pv[c] += wv * q[c];
      }
    }
  }
  for (int c = 0; c < 3; c++) {
    if (P) P[c] = p[c];
    if (dPdu) dPdu[c] = pu[c];
    if (dPdv) dPdv[c] = pv[c];
  }
}

Result BuildPatchTable(const MeshView &mesh, const Options &options,
                       const PatchTableOptions &patch_options, PatchTable *out,
                       std::string *err) {
  if (!out) {
    return Fail(Result::InvalidArgument, err, "output PatchTable is null.");
  }
  *out = PatchTable();
  if (options.scheme != Scheme::CatmullClark) {
    return Fail(Result::UnsupportedScheme, err,
                "BuildPatchTable supports catmullClark only.");
  }
  if (patch_options.isolation_level < 1 || patch_options.isolation_level > 8 ||
      patch_options.crease_isolation_level < 0 ||
      patch_options.crease_isolation_level > 8) {
    return Fail(Result::InvalidArgument, err,
                "isolation_level must be in [1, 8].");
  }
  Result r = ValidateInput(mesh, nullptr, 0, nullptr, 0, options, err);
  if (r != Result::Success) {
    return r;
  }
  CreaseEdges creases;
  r = CanonicalizeCreases(mesh, &creases, err);
  if (r != Result::Success) {
    return r;
  }
  Level base;
  base.fvc.assign(mesh.face_vertex_counts, mesh.face_vertex_counts + mesh.num_faces);
  base.fvi.assign(mesh.face_vertex_indices,
                  mesh.face_vertex_indices + mesh.num_face_vertex_indices);
  base.P.assign(mesh.points, mesh.points + size_t(mesh.num_points) * 3);
  r = BuildTopology(base.fvc.data(), mesh.num_faces, base.fvi.data(),
                    mesh.num_face_vertex_indices, mesh.num_points, &base.topo, err);
  if (r != Result::Success) {
    return r;
  }
  base.hole.assign(mesh.num_faces, 0);
  for (uint32_t i = 0; i < mesh.num_holes; i++) {
    base.hole[uint32_t(mesh.hole_indices[i])] = 1;
  }
  bool any_hole = false;
  BakeLevel0Sharpness(mesh, options, base.topo, creases, &base.es, &base.vs,
                      &base.hole, &any_hole);
  base.fs.resize(mesh.num_faces);
  for (uint32_t f = 0; f < mesh.num_faces; f++) {
    base.fs[f].base_face = f;
    base.fs[f].active = 1;
    base.fs[f].target = 1;
  }

  // Serial value kernels inside blocks; blocks themselves may run in parallel.
  Options inner = options;
  inner.parallel_for = nullptr;
  inner.parallel_for_user = nullptr;

  Emitter level0;
  level0.max_patches = patch_options.max_patches;
  std::vector<uint8_t> regular;
  std::vector<PatchType> types;
  EmitRegular(base, 0, &regular, &types, &level0);
  if (level0.overflow) {
    return Fail(Result::LimitExceeded, err, "patch table exceeds max_patches.");
  }

  std::vector<uint32_t> irregular;
  for (uint32_t f = 0; f < mesh.num_faces; f++) {
    if (!regular[f] && !base.hole[f]) {
      irregular.push_back(f);
    }
  }
  // Semi-sharp features become regular once their sharpness has decayed to
  // zero (uniform rule: one per level), so isolate at least that deep (capped
  // at 8) rather than approximating crease regions with end caps.
  int32_t iso = patch_options.isolation_level;
  {
    float maxs = 0.0f;
    for (float x : base.es) {
      if (!IsInfinitelySharp(x) && x > maxs) maxs = x;
    }
    for (float x : base.vs) {
      if (!IsInfinitelySharp(x) && x > maxs) maxs = x;
    }
    const int32_t cap = std::min<int32_t>(
        8, patch_options.crease_isolation_level > 0
               ? patch_options.crease_isolation_level
               : patch_options.isolation_level);
    const int32_t need = int32_t(std::ceil(double(maxs)));
    iso = std::max(iso, std::min(need, cap));
  }
  const uint32_t bs = patch_options.block_faces ? patch_options.block_faces : 1024;
  const uint32_t nblocks = uint32_t((irregular.size() + bs - 1) / bs);
  std::vector<Emitter> ems(nblocks);
  std::vector<Result> res(nblocks, Result::Success);
  std::vector<std::string> errs(nblocks);
  struct Job {
    const Level *base;
    const std::vector<uint32_t> *irregular;
    uint32_t bs;
    const Options *opt;
    int32_t iso;
    uint32_t max_patches;
    std::vector<Emitter> *ems;
    std::vector<Result> *res;
    std::vector<std::string> *errs;
  } job{&base, &irregular, bs, &inner, iso,
        patch_options.max_patches, &ems, &res, &errs};
  auto run = [](void *user, uint32_t b) {
    Job *j = static_cast<Job *>(user);
    const size_t lo = size_t(b) * j->bs;
    const size_t hi = std::min(j->irregular->size(), lo + j->bs);
    std::vector<uint32_t> targets(j->irregular->begin() + std::ptrdiff_t(lo),
                                  j->irregular->begin() + std::ptrdiff_t(hi));
    (*j->ems)[b].max_patches = j->max_patches;
    (*j->res)[b] = ProcessBlock(*j->base, targets, *j->opt, j->iso, &(*j->ems)[b],
                                &(*j->errs)[b]);
  };
  if (patch_options.parallel_for && nblocks > 1) {
    patch_options.parallel_for(patch_options.parallel_for_user, nblocks, run, &job);
  } else {
    for (uint32_t b = 0; b < nblocks; b++) {
      run(&job, b);
    }
  }
  size_t total = level0.info.size();
  for (uint32_t b = 0; b < nblocks; b++) {
    if (res[b] != Result::Success) {
      if (err) {
        *err += errs[b];
      }
      return res[b];
    }
    total += ems[b].info.size();
  }
  if (total > patch_options.max_patches) {
    return Fail(Result::LimitExceeded, err, "patch table exceeds max_patches.");
  }
  out->bezier.reserve(total * 48);
  out->info.reserve(total);
  auto append = [&](Emitter &e) {
    out->bezier.insert(out->bezier.end(), e.bezier.begin(), e.bezier.end());
    out->info.insert(out->info.end(), e.info.begin(), e.info.end());
    e = Emitter();
  };
  append(level0);
  for (uint32_t b = 0; b < nblocks; b++) {
    append(ems[b]);
  }
  for (const PatchInfo &pi : out->info) {
    out->num_by_type[uint32_t(pi.type)]++;
  }
  return Result::Success;
}

}  // namespace tsd
}  // namespace lightusd
