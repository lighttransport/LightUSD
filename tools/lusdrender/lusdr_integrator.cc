// SPDX-License-Identifier: Apache-2.0
// lusdrender — the path-tracing integrator: occlusion/visibility, TLAS hit
// resolve, normal/texture sampling, the Shade() recursion, volume raymarch
// compositing, and the multi-threaded RenderImage pixel loop.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cctype>
#include <cstring>
#include <iostream>
#include <limits>
#include <map>
#include <numeric>
#include <thread>
#include <vector>

#include "image-writer.hh"
#include "lusdr_volume.hh"
#include "lusdr_subd.hh"
#include "lusdr_subd_gpu.hh"
#include "lusdr_context.hh"
#include "lusdr_thread.hh"
#include "lusdr_gsplat_cycles.hh"
#include "tydra/materialx.hh"
#include "lightrt_mtlx_bridge.hh"

extern "C" {
#include "mtlxrender/bsdf.h"
}

namespace lusdr {

int PurposeAnyHitFilter(void *user, uint32_t prim_id, float, float, float) {
  const PurposeFilter *filter = reinterpret_cast<const PurposeFilter *>(user);
  if (!filter || !filter->tris || filter->first >= filter->tris->size() ||
      size_t(prim_id) >= filter->count ||
      size_t(prim_id) >= filter->tris->size() - filter->first) {
    return 0;
  }
  // Back-face culling is a VISIBILITY property, not an occlusion one: a
  // single-sided surface still blocks light from either side (an opaque
  // occluder, like the raster backends' shadowing), so shadow rays are NOT
  // face-culled -- only the primary/bounce visibility walk is.
  return PurposeVisible((*filter->tris)[filter->first + size_t(prim_id)].purpose_bit,
                        filter->mask)
             ? 1
             : 0;
}

namespace {
std::atomic<bool> g_cull_single_sided_back_faces{true};
}  // namespace

void SetCullSingleSidedBackFaces(bool cull) {
  g_cull_single_sided_back_faces.store(cull, std::memory_order_relaxed);
}
bool CullSingleSidedBackFaces() {
  return g_cull_single_sided_back_faces.load(std::memory_order_relaxed);
}

// Among path-traced volumes, rays that bounced or scattered see both sides of
// single-sided surfaces, as shadow rays do: light must find the way out of
// glass, and a light sample and the ray it is weighted against must be stopped
// by the same surfaces.
static thread_local bool t_see_back_faces = false;
static bool CullBackFaces() {
  return g_cull_single_sided_back_faces.load(std::memory_order_relaxed) && !t_see_back_faces;
}

namespace {
// Relative depth window for coincident surfaces (usdrecord sidedness mode).
// Hits within it count as the same depth and are chosen deterministically: a
// front face (or double-sided surface) beats a single-sided back face, then a
// key from the triangle's geometry (its vertices sorted lexicographically) wins.
// The key does not depend on face order or the first vertex of a face, so a
// reordered but otherwise identical mesh renders the same image (exact
// duplicate triangles have equal keys and keep the traversal order). Without this,
// coincident layers (layered clothing) resolve by round-off: the hit flips from
// pixel to pixel and between two near-identical scenes, giving dark speckles
// and fake changes. The window covers round-off only (about 16 ulps of t):
// faces farther apart are distinct surfaces and the nearer wins, as Storm's
// depth test (a wider 1e-4 let a front face show through a thin single-sided
// back face, e.g. a folded hair card).
// Storm's Neye AOV is HdFormatUNorm8Vec4 and renderPass.glslfx writes the
// raw normal into it, so usdrecord's Neye has negative components clamped to
// 0 and is quantized to 1/255. -usdrecordLook reproduces that.
static Vec3 StormNeye(const Vec3 &n, const Options &opt) {
  if (!opt.usdrecord_look) return n;
  auto q = [](float v) {
    return std::round(std::min(1.0f, std::max(0.0f, v)) * 255.0f) / 255.0f;
  };
  return Vec3{q(n.x), q(n.y), q(n.z)};
}

constexpr float kFrontFacePreferRelEps = 2.0e-6f;

bool SingleSidedBackFace(const FlatTri &ft, const float dir[3]) {
  if (ft.double_sided) return false;
  return ft.n.x * dir[0] + ft.n.y * dir[1] + ft.n.z * dir[2] > 0.0f;
}

bool VecLess(const Vec3 &a, const Vec3 &b) {
  if (a.x != b.x) return a.x < b.x;
  if (a.y != b.y) return a.y < b.y;
  return a.z < b.z;
}

// Strict order on triangles from their geometry (sorted vertices), then their
// authored corner normals. Vertices are compared on a power-of-two grid 2^-16 of
// the larger coordinate magnitude, so two coincident faces whose points differ
// by float round-off (a round trip of the same meshes) compare equal and do not
// flip on an ulp; coincident faces of different meshes with different normals
// (a hard-edged duplicate) are then ordered by their normals, which a round
// trip preserves.
bool TriGeometryLess(const FlatTri &a, const FlatTri &b) {
  float m = 0.0f;
  for (const FlatTri *t : {&a, &b})
    for (const Vec3 &p : {t->p0, t->p1, t->p2})
      m = std::max({m, std::fabs(p.x), std::fabs(p.y), std::fabs(p.z)});
  const float g = (m > 0.0f && std::isfinite(m))
                      ? std::ldexp(1.0f, std::ilogb(m) - 16)
                      : 1.0f;
  const float ig = 1.0f / g;  // exact: g is a power of two
  auto q = [ig](const Vec3 &p) {
    return Vec3{std::nearbyint(p.x * ig), std::nearbyint(p.y * ig),
                std::nearbyint(p.z * ig)};
  };
  Vec3 va[3] = {q(a.p0), q(a.p1), q(a.p2)};
  Vec3 vb[3] = {q(b.p0), q(b.p1), q(b.p2)};
  std::sort(va, va + 3, VecLess);
  std::sort(vb, vb + 3, VecLess);
  for (int k = 0; k < 3; ++k) {
    if (VecLess(va[k], vb[k])) return true;
    if (VecLess(vb[k], va[k])) return false;
  }
  return a.shade_key < b.shade_key;
}

constexpr float kFrontFaceMinWindow = 1.0e-6f;
// lrt_tri_intersect_n_window computes the same limit (t + window) in float.
float FrontFaceWindow(float t) {
  return std::max(std::fabs(t) * kFrontFacePreferRelEps, kFrontFaceMinWindow);
}
}  // namespace

bool IntersectVisibleTriangles(lrt_tri_scene *scene,
                               const std::vector<FlatTri> &tris,
                               const lrt_ray &ray, uint32_t purpose_mask,
                               lrt_hit *hit, size_t tri_first,
                               size_t tri_count) {
  if (!scene || !hit) return false;
  if (tri_first >= tris.size()) return false;
  tri_count = std::min(tri_count, tris.size() - tri_first);
  static constexpr size_t kMaxHits = 64;
  lrt_ray query = ray;
  const bool cull_back_faces = CullBackFaces();
  // Usually the closest hit is visible and wins (up to coincident hits in its
  // window). Ask for exactly that span first: the same sorted list as the full
  // query, cut at the window, so the traversal prunes early. If the closest hit
  // is not visible, fall through to the full walk below.
  {
    lrt_hit hits[kMaxHits];
    const size_t n = lrt_tri_intersect_n_window(
        scene, &query, hits, kMaxHits, cull_back_faces ? 0.0f : kFrontFacePreferRelEps,
        cull_back_faces ? 0.0f : kFrontFaceMinWindow);
    if (n == 0) return false;
    const uint32_t prim_id = hits[0].prim_id;
    if (prim_id != LRT_TRI_NO_HIT && size_t(prim_id) < tri_count) {
      const FlatTri &ft = tris[tri_first + size_t(prim_id)];
      const bool culled = cull_back_faces && !ft.double_sided &&
                          ft.n.x * query.dir[0] + ft.n.y * query.dir[1] +
                                  ft.n.z * query.dir[2] > 0.0f;
      if (PurposeVisible(ft.purpose_bit, purpose_mask) && !culled) {
        *hit = hits[0];
        if (!cull_back_faces) {
          bool best_back = SingleSidedBackFace(ft, query.dir);
          const float limit = hits[0].t + FrontFaceWindow(hits[0].t);
          for (size_t j = 1; j < n && hits[j].t <= limit; ++j) {
            const uint32_t other = hits[j].prim_id;
            if (other == LRT_TRI_NO_HIT || size_t(other) >= tri_count) continue;
            const FlatTri &oft = tris[tri_first + size_t(other)];
            if (!PurposeVisible(oft.purpose_bit, purpose_mask)) continue;
            const bool back = SingleSidedBackFace(oft, query.dir);
            if ((back ? 1 : 0) < (best_back ? 1 : 0) ||
                (back == best_back &&
                 TriGeometryLess(oft, tris[tri_first + size_t(hit->prim_id)]))) {
              *hit = hits[j];
              best_back = back;
            }
          }
        }
        return true;
      }
    }
  }
  for (int iter = 0; iter < 8; ++iter) {
    lrt_hit hits[kMaxHits];
    const size_t n = lrt_tri_intersect_n(scene, &query, hits, kMaxHits);
    if (n == 0) return false;
    for (size_t i = 0; i < n; ++i) {
      const uint32_t prim_id = hits[i].prim_id;
      if (prim_id == LRT_TRI_NO_HIT || size_t(prim_id) >= tri_count) {
        continue;
      }
      const FlatTri &ft = tris[tri_first + size_t(prim_id)];
      if (!PurposeVisible(ft.purpose_bit, purpose_mask)) continue;
      // Back-face cull a single-sided triangle: the ray sees through it to
      // whatever lies behind (USD doubleSided=false, matching the raster
      // backends). The geometric normal points out of the front face, so a ray
      // travelling with it (dot > 0) struck the back. Skip and keep walking the
      // hit list rather than stopping here.
      if (cull_back_faces && !ft.double_sided) {
        const float d = ft.n.x * query.dir[0] + ft.n.y * query.dir[1] +
                        ft.n.z * query.dir[2];
        if (d > 0.0f) continue;
      }
      *hit = hits[i];
      if (!cull_back_faces) {
        // Coincident hits (sorted by t): front face first, then the geometry key.
        bool best_back = SingleSidedBackFace(ft, query.dir);
        const float limit = hits[i].t + FrontFaceWindow(hits[i].t);
        for (size_t j = i + 1; j < n && hits[j].t <= limit; ++j) {
          const uint32_t other = hits[j].prim_id;
          if (other == LRT_TRI_NO_HIT || size_t(other) >= tri_count) continue;
          const FlatTri &oft = tris[tri_first + size_t(other)];
          if (!PurposeVisible(oft.purpose_bit, purpose_mask)) continue;
          const bool back = SingleSidedBackFace(oft, query.dir);
          if ((back ? 1 : 0) < (best_back ? 1 : 0) ||
              (back == best_back &&
               TriGeometryLess(oft, tris[tri_first + size_t(hit->prim_id)]))) {
            *hit = hits[j];
            best_back = back;
          }
        }
      }
      return true;
    }
    query.tmin = std::nextafter(hits[n - 1].t, query.tmax);
    if (!(query.tmin < query.tmax)) return false;
  }
  return false;
}

bool IntersectVisibleTriangleChunks(
    const std::vector<TriangleSceneChunk> &chunks,
    const std::vector<FlatTri> &tris, const lrt_ray &ray,
    uint32_t purpose_mask, lrt_hit *hit) {
  if (!hit) return false;
  bool found = false;
  bool best_back = false;
  float best_t = ray.tmax;
  const bool prefer_front =
      !CullBackFaces();
  for (const TriangleSceneChunk &chunk : chunks) {
    if (!chunk.scene || chunk.first >= tris.size() || chunk.count == 0) continue;
    lrt_ray query = ray;
    // A front face just behind the best back face may still win.
    query.tmax = found && prefer_front
                     ? std::min(ray.tmax, best_t + FrontFaceWindow(best_t))
                     : best_t;
    lrt_hit local;
    if (!IntersectVisibleTriangles(chunk.scene.get(), tris, query,
                                    purpose_mask, &local, chunk.first,
                                    chunk.count))
      continue;
    const uint32_t global = static_cast<uint32_t>(chunk.first + local.prim_id);
    const bool local_back = prefer_front && SingleSidedBackFace(tris[global], ray.dir);
    bool take = !found || local.t < best_t;
    if (found && prefer_front) {
      const float near_t = std::min(local.t, best_t);
      if (std::fabs(local.t - best_t) <= FrontFaceWindow(near_t)) {
        // Coincident: front face first, then the geometry key.
        take = local_back != best_back
                   ? !local_back
                   : TriGeometryLess(tris[global], tris[hit->prim_id]);
      }
    }
    if (take) {
      best_t = local.t;
      best_back = local_back;
      *hit = local;
      hit->prim_id = global;
      found = true;
    }
  }
  return found;
}

namespace {
// Any-hit filter for primary visibility: purpose, and (when culling) the
// single-sided back-face test of IntersectVisibleTriangles.
struct VisibleFilter {
  PurposeFilter purpose;
  float dir[3];
  bool cull_back_faces;
  uint32_t accepted{0xffffffffu};  // local prim id of the accepted hit
};

bool VisibleForRay(const FlatTri &ft, uint32_t purpose_mask, const float dir[3], bool cull) {
  if (!PurposeVisible(ft.purpose_bit, purpose_mask)) return false;
  if (!cull || ft.double_sided) return true;
  return !(ft.n.x * dir[0] + ft.n.y * dir[1] + ft.n.z * dir[2] > 0.0f);
}

// Whether the ray clearly passes through the triangle's interior within
// (tmin, tmax): double precision with margins on the barycentrics and on t, so
// a true here is a hit for any watertight intersector. Edge cases return false
// (the caller then asks the BVH).
bool ClearlyHits(const FlatTri &ft, const lrt_ray &ray) {
  const double o[3] = {ray.org[0], ray.org[1], ray.org[2]};
  const double d[3] = {ray.dir[0], ray.dir[1], ray.dir[2]};
  const double e1[3] = {double(ft.p1.x) - ft.p0.x, double(ft.p1.y) - ft.p0.y, double(ft.p1.z) - ft.p0.z};
  const double e2[3] = {double(ft.p2.x) - ft.p0.x, double(ft.p2.y) - ft.p0.y, double(ft.p2.z) - ft.p0.z};
  const double pv[3] = {d[1] * e2[2] - d[2] * e2[1], d[2] * e2[0] - d[0] * e2[2], d[0] * e2[1] - d[1] * e2[0]};
  const double det = e1[0] * pv[0] + e1[1] * pv[1] + e1[2] * pv[2];
  const double scale = std::sqrt((e1[0] * e1[0] + e1[1] * e1[1] + e1[2] * e1[2]) *
                                 (e2[0] * e2[0] + e2[1] * e2[1] + e2[2] * e2[2]) *
                                 (d[0] * d[0] + d[1] * d[1] + d[2] * d[2]));
  if (!(std::fabs(det) > 1.0e-6 * scale)) return false;  // grazing or degenerate
  const double inv = 1.0 / det;
  const double tv[3] = {o[0] - ft.p0.x, o[1] - ft.p0.y, o[2] - ft.p0.z};
  const double u = (tv[0] * pv[0] + tv[1] * pv[1] + tv[2] * pv[2]) * inv;
  const double qv[3] = {tv[1] * e1[2] - tv[2] * e1[1], tv[2] * e1[0] - tv[0] * e1[2], tv[0] * e1[1] - tv[1] * e1[0]};
  const double v = (d[0] * qv[0] + d[1] * qv[1] + d[2] * qv[2]) * inv;
  const double t = (e2[0] * qv[0] + e2[1] * qv[1] + e2[2] * qv[2]) * inv;
  constexpr double kBary = 1.0e-3;
  if (!(u > kBary && v > kBary && u + v < 1.0 - kBary)) return false;
  const double tmin = ray.tmin, tmax = ray.tmax;
  const double margin = 1.0e-4 * std::max(std::fabs(t), 1.0e-6);
  return t - margin > tmin && t + margin < tmax;
}

// The triangle (global index into `tris`) the last coverage query of this
// thread accepted; neighbouring samples usually hit it too.
thread_local const std::vector<FlatTri> *t_cover_tris = nullptr;
thread_local size_t t_cover_tri = 0;

int VisibleAnyHitFilter(void *user, uint32_t prim_id, float t, float u, float v) {
  VisibleFilter *filter = reinterpret_cast<VisibleFilter *>(user);
  if (!PurposeAnyHitFilter(&filter->purpose, prim_id, t, u, v)) return 0;
  const FlatTri &ft = (*filter->purpose.tris)[filter->purpose.first + size_t(prim_id)];
  if (!VisibleForRay(ft, filter->purpose.mask, filter->dir, filter->cull_back_faces)) return 0;
  filter->accepted = prim_id;
  return 1;
}
}  // namespace

// Relative depth window within which two surfaces count as one layer for
// -msaa per-surface shading (SurfaceHitNear). It is far wider than the
// front-face window (kFrontFacePreferRelEps): that one decides which
// coincident face a ray sees, this one only which shade a pixel's samples
// take, so it can be wider. Layers
// farther apart than 0.1% of the depth stay separate surfaces and blend on an
// edge. Measured on round-trip pairs, 1e-2 changes almost nothing over 1e-3.
// check_usdrecord_look.py ("coincident layers cross") pins the behaviour.
constexpr float kSameLayerRelEps = 1.0e-3f;

namespace {
bool SurfaceHitNearIn(lrt_tri_scene *scene, const std::vector<FlatTri> &tris,
                      size_t first, size_t count, const lrt_ray &ray, float t0,
                      float t1, uint32_t mat_id) {
  if (!scene || first >= tris.size()) return false;
  count = std::min(count, tris.size() - first);
  lrt_ray query = ray;
  query.tmin = std::max(ray.tmin, t0);
  query.tmax = std::min(ray.tmax, t1);
  if (!(query.tmin <= query.tmax)) return false;
  static constexpr size_t kMaxHits = 32;
  lrt_hit hits[kMaxHits];
  const size_t n = lrt_tri_intersect_n(scene, &query, hits, kMaxHits);
  for (size_t i = 0; i < n; ++i) {
    const uint32_t p = hits[i].prim_id;
    if (p != LRT_TRI_NO_HIT && size_t(p) < count && tris[first + p].mat_id == mat_id)
      return true;
  }
  return false;
}
}  // namespace

// Whether the ray also meets a triangle of surface `mat_id` (a mesh job) at
// nearly depth `t`: a second layer coincident with the hit there (skin under a
// decal or blend layer). Which of two such layers is in front of a sample can
// flip on round-off between two near-identical scenes, so per-surface shading
// treats them as one surface.
bool SurfaceHitNear(lrt_tri_scene *scene,
                    const std::vector<TriangleSceneChunk> *chunks,
                    const std::vector<FlatTri> &tris, const lrt_ray &ray,
                    float t, uint32_t mat_id) {
  const float w = std::max(std::fabs(t) * kSameLayerRelEps, kFrontFaceMinWindow);
  if (chunks && !chunks->empty()) {
    for (const TriangleSceneChunk &c : *chunks)
      if (SurfaceHitNearIn(c.scene.get(), tris, c.first, c.count, ray, t - w, t + w, mat_id))
        return true;
    return false;
  }
  return SurfaceHitNearIn(scene, tris, 0, tris.size(), ray, t - w, t + w, mat_id);
}

// Whether any visible triangle lies on the ray: the existence test of
// IntersectVisibleTriangle(Chunk)s without finding the closest hit, for
// coverage-only samples.
bool AnyVisibleTriangle(lrt_tri_scene *scene, const std::vector<FlatTri> &tris,
                        const lrt_ray &ray, uint32_t purpose_mask,
                        const std::vector<TriangleSceneChunk> *chunks) {
  const bool cull = g_cull_single_sided_back_faces.load(std::memory_order_relaxed);
  if (t_cover_tris == &tris && t_cover_tri < tris.size()) {
    const FlatTri &ft = tris[t_cover_tri];
    if (VisibleForRay(ft, purpose_mask, ray.dir, cull) && ClearlyHits(ft, ray)) return true;
  }
  auto test = [&](const lrt_tri_scene *sc, size_t first, size_t count) {
    VisibleFilter filter{{&tris, purpose_mask, first, count},
                         {ray.dir[0], ray.dir[1], ray.dir[2]}, cull};
    if (lrt_tri_occluded1_filtered(sc, &ray, VisibleAnyHitFilter, &filter) == 0) return false;
    if (filter.accepted != 0xffffffffu) {
      t_cover_tris = &tris;
      t_cover_tri = first + filter.accepted;
    }
    return true;
  };
  if (chunks && !chunks->empty()) {
    for (const TriangleSceneChunk &chunk : *chunks) {
      if (!chunk.scene || chunk.first >= tris.size() || chunk.count == 0) continue;
      if (test(chunk.scene.get(), chunk.first, std::min(chunk.count, tris.size() - chunk.first)))
        return true;
    }
    return g_subd_direct_scene && SubdDirectOccluded(tris, ray, purpose_mask);
  }
  if (scene && test(scene, 0, tris.size())) return true;
  return g_subd_direct_scene && SubdDirectOccluded(tris, ray, purpose_mask);
}

bool Occluded(lrt_tri_scene *scene, const std::vector<FlatTri> &tris,
              const Vec3 &p, const Vec3 &n, const Vec3 &l, float max_t,
              const DirectScene *direct, uint32_t purpose_mask,
              const std::vector<TriangleSceneChunk> *chunks) {
  // Self-intersection offset must scale with the surface point's magnitude: at
  // large world coordinates a fixed 1e-4 offset is below a float32 ULP (e.g.
  // ULP(40000) ~ 0.005), so `p + n*1e-4 == p` and the shadow ray would start
  // exactly on the surface -> self-shadowing (shadow acne). Use a relative
  // epsilon (~25 ULPs) so the origin clears the surface at any scale.
  const float mag = std::max(std::max(std::fabs(p.x), std::fabs(p.y)),
                             std::fabs(p.z));
  const float eps = std::max(1.0e-4f, mag * 3.0e-6f);
  Vec3 o = Add(p, Mul(n, eps));
  lrt_ray ray;
  ray.org[0] = o.x;
  ray.org[1] = o.y;
  ray.org[2] = o.z;
  ray.tmin = eps;
  ray.dir[0] = l.x;
  ray.dir[1] = l.y;
  ray.dir[2] = l.z;
  ray.tmax = max_t;
  if (scene) {
    PurposeFilter filter{&tris, purpose_mask, 0, tris.size()};
    if (lrt_tri_occluded1_filtered(scene, &ray, PurposeAnyHitFilter, &filter)) {
      return true;
    }
  }
  if (chunks) {
    for (const TriangleSceneChunk &chunk : *chunks) {
      if (!chunk.scene || chunk.first >= tris.size() || chunk.count == 0) continue;
      PurposeFilter filter{&tris, purpose_mask, chunk.first,
                           std::min(chunk.count, tris.size() - chunk.first)};
      if (lrt_tri_occluded1_filtered(chunk.scene.get(), &ray,
                                     PurposeAnyHitFilter, &filter))
        return true;
    }
  }
  if (g_subd_direct_scene && SubdDirectOccluded(tris, ray, purpose_mask)) return true;
  if (direct) {
    if (direct->spheres && lrt_tri_occluded1(direct->spheres.get(), &ray)) return true;
    if (direct->curve_tlas &&
        lrt_tlas_occluded1(direct->curve_tlas.get(), &ray, 0xffffffffu)) return true;
    if (direct->has_round_curves()) {
      if (direct->round_curves &&
          lrt_tri_occluded1(direct->round_curves.get(), &ray)) return true;
      if (!direct->curve_tlas) for (const CurveSceneChunk &chunk : direct->round_curve_chunks)
        if (lrt_tri_occluded1(chunk.scene.get(), &ray)) return true;
    }
    if (direct->has_flat_curves()) {
      if (direct->flat_curves &&
          lrt_tri_occluded1(direct->flat_curves.get(), &ray)) return true;
      if (!direct->curve_tlas) for (const CurveSceneChunk &chunk : direct->flat_curve_chunks)
        if (lrt_tri_occluded1(chunk.scene.get(), &ray)) return true;
    }
    if (!direct->curve_tlas) for (const CurveSceneChunk &chunk : direct->ribbon_chunks)
      if (chunk.scene && lrt_tri_occluded1(chunk.scene.get(), &ray)) return true;
    if (!direct->curve_tlas) for (const CurveSceneChunk &chunk : direct->rfribbon_chunks)
      if (chunk.scene && lrt_tri_occluded1(chunk.scene.get(), &ray)) return true;
    if (direct->points && lrt_tri_occluded1(direct->points.get(), &ray)) return true;
    if (direct->bez_curves &&
        lrt_tri_occluded1(direct->bez_curves.get(), &ray)) return true;
    if (direct->tets && lrt_tri_occluded1(direct->tets.get(), &ray)) return true;
    for (const DirectShape &shape : direct->shapes) {
      DirectHit dh;
      if (IntersectDirectShape(shape, o, l, ray.tmin, ray.tmax, &dh)) return true;
    }
  }
  return false;
}

// Shadow-ray occlusion against a TLAS (two-level/instanced path). The same
// magnitude-scaled self-intersection epsilon as Occluded() is used. No purpose
// filter: purpose-invisible triangles are already culled from the BLAS at build.
bool OccludedTLAS(const lrt_tlas *tlas, const Vec3 &p, const Vec3 &n,
                  const Vec3 &l, float max_t) {
  if (!tlas) return false;
  const float mag = std::max(std::max(std::fabs(p.x), std::fabs(p.y)),
                             std::fabs(p.z));
  const float eps = std::max(1.0e-4f, mag * 3.0e-6f);
  Vec3 o = Add(p, Mul(n, eps));
  lrt_ray ray;
  ray.org[0] = o.x;
  ray.org[1] = o.y;
  ray.org[2] = o.z;
  ray.tmin = eps;
  ray.dir[0] = l.x;
  ray.dir[1] = l.y;
  ray.dir[2] = l.z;
  ray.tmax = max_t;
  return lrt_tlas_occluded1(tlas, &ray, 0xffffffffu) != 0;
}

v3 ToMtlxV3(const Vec3 &v) {
  return v3_make(v.x, v.y, v.z);
}

Vec3 FromMtlxV3(v3 v) {
  return Vec3{v.x, v.y, v.z};
}

OpenPBRParams OpenPBRParamsFromTri(const TriInfo &tri, const Vec3 &normal) {
  OpenPBRParams p{};
  p.base_weight = 1.0f;
  p.base_color = ToMtlxV3(tri.base_color);
  p.diffuse_roughness = 0.0f;
  p.metalness = tri.metallic;
  p.specular_weight = 1.0f;
  p.specular_color = tri.use_specular_workflow
                         ? ToMtlxV3(tri.specular_color)
                         : v3_splat(1.0f);
  p.specular_roughness = tri.roughness;
  p.specular_ior = tri.ior > 0.0f ? tri.ior : 1.5f;
  p.transmission_color = v3_splat(1.0f);
  p.subsurface_color = v3_splat(0.8f);
  p.subsurface_radius = v3_splat(1.0f);
  p.subsurface_scale = 1.0f;
  p.coat_weight = tri.clearcoat;
  p.coat_color = v3_splat(1.0f);
  p.coat_roughness = tri.clearcoat_roughness;
  p.coat_ior = 1.5f;
  p.sheen_color = v3_splat(1.0f);
  p.sheen_roughness = 0.3f;
  p.thin_film_ior = 1.5f;
  p.emission_color = ToMtlxV3(tri.emission);
  p.emission = (tri.emission.x > 0.0f || tri.emission.y > 0.0f ||
                tri.emission.z > 0.0f)
                   ? 1.0f
                   : 0.0f;
  p.normal = ToMtlxV3(normal);
  p.opacity = tri.opacity;
  return p;
}

OpenPBRParams OpenPBRParamsFromLightRt(
    const lightusd::tydra::LightRtOpenPBRParams &src, const Vec3 &normal) {
  OpenPBRParams p{};
  p.base_weight = src.baseWeight;
  p.base_color = v3_make(src.baseColor[0], src.baseColor[1], src.baseColor[2]);
  p.diffuse_roughness = src.diffuseRoughness;
  p.diffuse_model = src.diffuseModel;
  static_assert(lightusd::tydra::kMaxRealtimeDiffuseLobes == MTLX_MAX_DIFFUSE_LOBES,
                "Diffuse lobe limits must match");
  p.diffuse_lobe_count = std::clamp(src.diffuseLobeCount, 0, MTLX_MAX_DIFFUSE_LOBES);
  for (int i = 0; i < p.diffuse_lobe_count; ++i) {
    const auto &lobe = src.diffuseLobes[i];
    p.diffuse_lobes[i].color = v3_make(lobe.color[0], lobe.color[1], lobe.color[2]);
    p.diffuse_lobes[i].weight = lobe.weight;
    p.diffuse_lobes[i].weight_color = v3_make(lobe.weightColor[0], lobe.weightColor[1], lobe.weightColor[2]);
    p.diffuse_lobes[i].roughness = lobe.roughness;
    p.diffuse_lobes[i].model = lobe.model;
  }
  p.metalness = src.metalness;
  static_assert(lightusd::tydra::kMaxRealtimeConductorLobes == MTLX_MAX_CONDUCTOR_LOBES,
                "Conductor lobe limits must match");
  p.conductor_lobe_count = std::clamp(src.conductorLobeCount, 0, MTLX_MAX_CONDUCTOR_LOBES);
  for (int i = 0; i < p.conductor_lobe_count; ++i) {
    const auto &lobe = src.conductorLobes[i];
    p.conductor_lobes[i].ior = v3_make(lobe.ior[0], lobe.ior[1], lobe.ior[2]);
    p.conductor_lobes[i].extinction = v3_make(lobe.extinction[0], lobe.extinction[1], lobe.extinction[2]);
    p.conductor_lobes[i].weight = lobe.weight;
    p.conductor_lobes[i].weight_color = v3_make(lobe.weightColor[0], lobe.weightColor[1], lobe.weightColor[2]);
    p.conductor_lobes[i].roughness = lobe.roughness;
    p.conductor_lobes[i].roughness_y = lobe.roughnessY;
    p.conductor_lobes[i].tangent = v3_make(lobe.tangent[0], lobe.tangent[1], lobe.tangent[2]);
    p.conductor_lobes[i].normal = v3_make(lobe.normal[0], lobe.normal[1], lobe.normal[2]);
    p.conductor_lobes[i].retroreflective = lobe.retroreflective;
    p.conductor_lobes[i].thinfilm_thickness = lobe.thinfilmThickness;
    p.conductor_lobes[i].thinfilm_ior = lobe.thinfilmIor;
  }
  static_assert(lightusd::tydra::kMaxRealtimeSpecularLobes == MTLX_MAX_SPECULAR_LOBES,
                "Specular lobe limits must match");
  p.specular_lobe_count = std::clamp(src.specularLobeCount, 0, MTLX_MAX_SPECULAR_LOBES);
  for (int i = 0; i < p.specular_lobe_count; ++i) {
    const auto &lobe=src.specularLobes[i];
    auto &out=p.specular_lobes[i];
    out.frame.ior=v3_make(lobe.frame.ior[0],lobe.frame.ior[1],lobe.frame.ior[2]);
    out.frame.extinction=v3_make(lobe.frame.extinction[0],lobe.frame.extinction[1],lobe.frame.extinction[2]);
    out.frame.weight=lobe.frame.weight;
    out.frame.weight_color=v3_make(lobe.frame.weightColor[0],lobe.frame.weightColor[1],lobe.frame.weightColor[2]);
    out.frame.roughness=lobe.frame.roughness;
    out.frame.roughness_y=lobe.frame.roughnessY;
    out.frame.tangent=v3_make(lobe.frame.tangent[0],lobe.frame.tangent[1],lobe.frame.tangent[2]);
    out.frame.normal=v3_make(lobe.frame.normal[0],lobe.frame.normal[1],lobe.frame.normal[2]);
    out.frame.retroreflective=lobe.frame.retroreflective;
    out.frame.thinfilm_thickness=lobe.frame.thinfilmThickness;
    out.frame.thinfilm_ior=lobe.frame.thinfilmIor;
    out.model=lobe.model;
    out.tint=v3_make(lobe.tint[0],lobe.tint[1],lobe.tint[2]);
    out.color0=v3_make(lobe.color0[0],lobe.color0[1],lobe.color0[2]);
    out.color82=v3_make(lobe.color82[0],lobe.color82[1],lobe.color82[2]);
    out.color90=v3_make(lobe.color90[0],lobe.color90[1],lobe.color90[2]);
    out.exponent=lobe.exponent;
  }
  p.specular_weight = src.specularWeight;
  p.specular_color =
      v3_make(src.specularColor[0], src.specularColor[1], src.specularColor[2]);
  p.specular_roughness = src.specularRoughness;
  p.specular_ior = src.specularIor;
  p.transmission = src.transmission;
  p.transmission_color = v3_make(src.transmissionColor[0],
                                 src.transmissionColor[1],
                                 src.transmissionColor[2]);
  p.transmission_depth = src.transmissionDepth;
  p.transmission_scatter = v3_make(src.transmissionScatter[0],
                                   src.transmissionScatter[1],
                                   src.transmissionScatter[2]);
  p.transmission_scatter_anisotropy = src.transmissionScatterAnisotropy;
  p.subsurface = src.subsurface;
  p.subsurface_color =
      v3_make(src.subsurfaceColor[0], src.subsurfaceColor[1],
              src.subsurfaceColor[2]);
  p.subsurface_radius =
      v3_make(src.subsurfaceRadius[0], src.subsurfaceRadius[1],
              src.subsurfaceRadius[2]);
  p.subsurface_scale = src.subsurfaceScale;
  p.coat_weight = src.coatWeight;
  p.coat_color = v3_make(src.coatColor[0], src.coatColor[1], src.coatColor[2]);
  p.coat_roughness = src.coatRoughness;
  p.coat_ior = src.coatIor;
  p.coat_darkening = src.coatDarkening;
  p.openpbr_coat_remap = src.openPbrCoatRemap;
  p.standard_surface = src.standardSurface;
  p.sheen_weight = src.sheenWeight;
  p.sheen_color =
      v3_make(src.sheenColor[0], src.sheenColor[1], src.sheenColor[2]);
  p.sheen_roughness = src.sheenRoughness;
  static_assert(lightusd::tydra::kMaxRealtimeSheenLobes == MTLX_MAX_SHEEN_LOBES,
                "Sheen lobe limits must match");
  p.sheen_lobe_count = std::clamp(src.sheenLobeCount, 0, MTLX_MAX_SHEEN_LOBES);
  for (int i = 0; i < p.sheen_lobe_count; ++i) {
    const auto &lobe = src.sheenLobes[i];
    p.sheen_lobes[i].color = v3_make(lobe.color[0], lobe.color[1], lobe.color[2]);
    p.sheen_lobes[i].weight = lobe.weight;
    p.sheen_lobes[i].weight_color = v3_make(lobe.weightColor[0], lobe.weightColor[1], lobe.weightColor[2]);
    p.sheen_lobes[i].roughness = lobe.roughness;
    p.sheen_lobes[i].model = lobe.model;
  }
  p.thin_film_weight = src.thinFilmWeight;
  p.thin_film_thickness = src.thinFilmThicknessNm;
  p.thin_film_ior = src.thinFilmIor;
  p.emission = src.emission;
  p.emission_color =
      v3_make(src.emissionColor[0], src.emissionColor[1], src.emissionColor[2]);
  p.normal = ToMtlxV3(normal);
  p.opacity = src.opacity;
  return p;
}

// GlfSimpleLight lightSpotAttenuation: 0 outside the cone, else
// cos^focus, with cos measured between the emission axis and -l.
static float StormSpotAttenuation(const PreviewLight &light, const Vec3 &l) {
  const float cos_light = -Dot(light.normal, l);
  if (cos_light < light.storm_spot_cos) return 0.0f;
  return light.storm_spot_focus > 0.0f
             ? std::pow(std::max(0.0f, cos_light), light.storm_spot_focus)
             : 1.0f;
}

OpenPBRParams OpenPBRParamsForMaterial(
    const TriInfo &tri, const Vec3 &normal,
    const lightusd::tydra::LightRtOpenPBRParams *openpbr) {
  if (openpbr) {
    OpenPBRParams p = OpenPBRParamsFromLightRt(*openpbr, normal);
    p.coat_color = ToMtlxV3(tri.coat_color);
    // tri.base_color carries the per-hit base-color TEXTURE sample (and any
    // per-corner displayColor); the resolver neutralizes the constant to white
    // when a texture loads, so for untextured materials this equals
    // src.baseColor. The struct's own baseColor is only the constant -- using it
    // alone shaded textured surfaces flat in lightrt-bsdf mode.
    p.base_color = v3_make(tri.base_color.x, tri.base_color.y, tri.base_color.z);
    // Diffuse lobes copied the constant base colour; a textured hit (or
    // per-corner displayColor) must tint them too, or the texture is lost.
    {
      const float *c = openpbr->baseColor;
      for (int i = 0; i < p.diffuse_lobe_count; ++i) {
        MtlxDiffuseLobe &lobe = p.diffuse_lobes[i];
        if (std::fabs(lobe.color.x - c[0]) < 1.0e-6f &&
            std::fabs(lobe.color.y - c[1]) < 1.0e-6f &&
            std::fabs(lobe.color.z - c[2]) < 1.0e-6f)
          lobe.color = p.base_color;
      }
    }
    // The PreviewSurface bridge holds constants. Use the values after
    // per-hit texture sampling for its metallic and clearcoat inputs.
    // PreviewSurface roughness maps to the specular lobe.
    if (tri.is_preview_surface) {
      p.specular_roughness = tri.roughness;
      p.metalness = tri.metallic;
      p.coat_weight = tri.clearcoat;
      p.coat_roughness = tri.clearcoat_roughness;
    }
    if (openpbr->standardSurface) {
      p.metalness = tri.metallic;
      p.specular_roughness = tri.roughness;
      p.coat_roughness = tri.clearcoat_roughness;
      const float roughness = std::clamp(tri.roughness, 0.01f, 1.0f);
      const float alpha = roughness * roughness;
      const float anisotropy = std::clamp(openpbr->specularAnisotropy,
                                          0.0f, 0.98f);
      const float aspect = std::sqrt(1.0f - anisotropy);
      const float alphaX = std::min(alpha / aspect, 1.0f);
      const float alphaY = alpha * aspect;
      for (int i = 0; i < p.specular_lobe_count; ++i) {
        MtlxSpecularLobe& lobe = p.specular_lobes[i];
        lobe.frame.weight = openpbr->specularWeight * (1.0f - p.metalness);
        lobe.frame.roughness = alphaX;
        lobe.frame.roughness_y = alphaY;
      }
      for (int i = 0; i < p.conductor_lobe_count; ++i) {
        MtlxConductorLobe& lobe = p.conductor_lobes[i];
        lobe.weight = p.metalness;
        lobe.roughness = alphaX;
        lobe.roughness_y = alphaY;
        for (int channel = 0; channel < 3; ++channel) {
          const float base_color = channel == 0 ? p.base_color.x
                                     : channel == 1 ? p.base_color.y
                                                    : p.base_color.z;
          const float reflectivity = std::clamp(
              base_color * openpbr->baseWeight, 0.0f, 0.99f);
          const float edge = openpbr->specularColor[channel] *
                             openpbr->specularWeight;
          const float root = std::sqrt(reflectivity);
          const float etaMin = (1.0f - reflectivity) / (1.0f + reflectivity);
          const float etaMax = (1.0f + root) / (1.0f - root);
          const float eta = etaMax + (etaMin - etaMax) * edge;
          const float etaPlus = eta + 1.0f;
          const float etaMinus = eta - 1.0f;
          const float k2 = std::max(
              ((etaPlus * etaPlus * reflectivity - etaMinus * etaMinus) /
               (1.0f - reflectivity)), 0.0f);
          if (channel == 0) {
            lobe.ior.x = eta;
            lobe.extinction.x = std::sqrt(k2);
          } else if (channel == 1) {
            lobe.ior.y = eta;
            lobe.extinction.y = std::sqrt(k2);
          } else {
            lobe.ior.z = eta;
            lobe.extinction.z = std::sqrt(k2);
          }
        }
      }
    }
    return p;
  }
  OpenPBRParams p = OpenPBRParamsFromTri(tri, normal);
  p.coat_color = ToMtlxV3(tri.coat_color);
  return p;
}

uint32_t FloatBits(float v) {
  uint32_t u = 0;
  std::memcpy(&u, &v, sizeof(u));
  return u;
}

uint64_t Mix64(uint64_t x) {
  x ^= x >> 30;
  x *= 0xbf58476d1ce4e5b9ULL;
  x ^= x >> 27;
  x *= 0x94d049bb133111ebULL;
  x ^= x >> 31;
  return x;
}

pcg32 MakeBsdfRng(const Vec3 &org, const Vec3 &dir, int depth) {
  uint64_t seed = 0x9e3779b97f4a7c15ULL;
  auto mix = [&](uint32_t v) {
    seed = Mix64(seed ^ uint64_t(v) ^ 0x9e3779b97f4a7c15ULL);
  };
  mix(FloatBits(org.x));
  mix(FloatBits(org.y));
  mix(FloatBits(org.z));
  mix(FloatBits(dir.x));
  mix(FloatBits(dir.y));
  mix(FloatBits(dir.z));
  mix(uint32_t(depth));
  pcg32 rng;
  pcg32_seed(&rng, seed, Mix64(seed ^ 0xd1b54a32d192ed03ULL));
  return rng;
}

bool FiniteColor(const Vec3 &v) {
  return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

Vec3 EvalMaterialDirect(const TriInfo &tri, const Vec3 &normal,
                        const Vec3 &wo, const Vec3 &wi,
                        const Vec3 &radiance, const Options &opt,
                        const lightusd::tydra::LightRtOpenPBRParams *openpbr,
                        Vec3 *diffuse_out = nullptr) {
  const float ndotl = std::max(0.0f, Dot(normal, wi));
  if (ndotl <= 0.0f) return Vec3{0.0f, 0.0f, 0.0f};
  if (opt.material_shading != Options::MaterialShading::LightRtBsdf) {
    const Vec3 full = Mul(Mul(tri.base_color, radiance), ndotl);
    if (diffuse_out) *diffuse_out = full;
    return full;
  }
  if ((opt.reference_camera_light || opt.reference_camera_light_add) &&
      tri.is_preview_surface) {
    // Evaluate the PreviewSurface direct lobes used by Storm in the
    // reference-camera comparison. The generic OpenPBR BSDF has a different
    // metallic Fresnel mix.
    const Vec3 h = Normalize(Add(wo, wi));
    const float ndotv = std::max(0.0f, Dot(normal, wo));
    const float ndoth = std::clamp(Dot(normal, h), 0.0f, 1.0f);
    const float vdoth = std::clamp(Dot(wo, h), 0.0f, 1.0f);
    const Vec3 white{1.0f, 1.0f, 1.0f};
    Vec3 f90 = white;
    Vec3 f0 = tri.specular_color;
    const float ior = std::isfinite(tri.ior) && tri.ior > 0.0f ? tri.ior : 1.5f;
    const float reflectance = (ior - 1.0f) / (ior + 1.0f);
    const float ior_f0 = reflectance * reflectance;
    float diffuse_weight = 1.0f;
    if (!tri.use_specular_workflow) {
      const float metal = std::clamp(tri.metallic, 0.0f, 1.0f);
      // `transparent` opacity attenuates only the diffuse contribution. Keep
      // the metallic Fresnel tint based on the unattenuated base color so the
      // specular response remains at full weight, as required by
      // UsdPreviewSurface's opacityMode semantics.
      const Vec3 tint = tri.base_color;
      f90 = Lerp(white, tint, metal);
      f0 = Mul(f90, ior_f0 * (1.0f - metal) + metal);
      diffuse_weight = 1.0f - metal;
    }
    const float schlick = std::pow(1.0f - vdoth, 5.0f);
    const Vec3 fresnel = Lerp(f0, f90, schlick);
    const float irradiance = ndotl * tri.occlusion / MTLX_PI;
    const Vec3 diffuse = Mul(Mul(Mul(tri.base_color, Sub(white, fresnel)),
                                 radiance), irradiance * diffuse_weight);
    const auto specular_scale = [&](float roughness) {
      constexpr float epsilon = 0.001f;
      const float r = std::max(roughness, epsilon);
      const float alpha = r * r;
      const float alpha2 = alpha * alpha;
      const float h2 = ndoth * ndoth;
      const float d = (1.0f - h2) + h2 * alpha2;
      const float k = alpha * 0.5f;
      const float g = (ndotv / (ndotv * (1.0f - k) + k)) *
                      (ndotl / (ndotl * (1.0f - k) + k));
      return ((alpha2 + epsilon) * g * irradiance) /
             (d * d * (4.0f * ndotl * ndotv + epsilon));
    };
    Vec3 specular = Mul(fresnel, specular_scale(tri.roughness));
    if (tri.clearcoat > 0.0f) {
      const float coat_f = ior_f0 + (1.0f - ior_f0) * schlick;
      specular = Add(specular, Mul(white, coat_f * tri.clearcoat *
                                           specular_scale(tri.clearcoat_roughness)));
    }
    if (diffuse_out) *diffuse_out = diffuse;
    return Add(diffuse, Mul(specular, radiance));
  }
  OpenPBRParams p = OpenPBRParamsForMaterial(tri, normal, openpbr);
  float pdf = 0.0f;
  v3 fd, fs;
  bsdf_eval_lobes(&p, ToMtlxV3(normal), ToMtlxV3(wo), ToMtlxV3(wi), &fd, &fs,
                  &pdf);
  const Vec3 diffuse = Mul(Mul(FromMtlxV3(fd), radiance), ndotl);
  const Vec3 specular = Mul(Mul(FromMtlxV3(fs), radiance), ndotl);
  if (diffuse_out) *diffuse_out = diffuse;
  return Add(diffuse, specular);
}

// ---------------------------------------------------------------------------
// Next-event estimation for SPHERE lights, with power-heuristic MIS.
//
// Every finite light used to be collapsed to a point: irradiance = I / d², with
// an ad-hoc `max(1, area)` fudge for the ones that are obviously not points.
// That is exactly right only in the far field, and increasingly wrong as a
// sphere light gets large or close -- no penumbra, and a light you are standing
// inside of divides by ~0.
//
// A sphere is the one light whose geometry is fully described by what
// PreviewLight already carries (position + radius; no tangent frame needed), so
// it is where area sampling can be added without changing the light plumbing.
// The other kinds keep the analytic path for now.
//
// Radiance vs intensity: PreviewLight::radiance holds an INTENSITY (the punctual
// path divides it by d²). A sphere of radius r emitting uniform radiance L
// presents projected area pi*r², so L = I / (pi*r²) reproduces the same far-field
// irradiance -- i.e. this is energy-preserving against the old look, and only
// differs where the punctual approximation was wrong to begin with.
struct LightSample {
  Vec3 wi{0.0f, 0.0f, 0.0f};
  float dist{0.0f};
  float pdf{0.0f};        // solid angle
  Vec3 radiance{0.0f, 0.0f, 0.0f};
};

void OrthoBasis(const Vec3 &w, Vec3 *u, Vec3 *v) {
  const Vec3 a = (std::fabs(w.x) > 0.9f) ? Vec3{0.0f, 1.0f, 0.0f}
                                         : Vec3{1.0f, 0.0f, 0.0f};
  *u = Normalize(Cross(a, w));
  *v = Cross(w, *u);
}

Vec3 SphereLightRadiance(const PreviewLight &light) {
  // PreviewLight.radiance IS the sphere's emitted radiance: color * intensity *
  // 2^exposure, divided by the surface area when inputs:normalize is authored
  // (UsdLux semantics, applied at collection). The old convention here divided
  // by pi*r^2 unconditionally -- an implicit, always-on normalize that ignored
  // the authored flag and disagreed with lusdview and the other shapes.
  return light.radiance;
}

// Uniform cone sampling of the sphere's visible solid angle.
bool SampleSphereLight(const PreviewLight &light, const Vec3 &p, float u1,
                       float u2, LightSample *out) {
  const Vec3 d = Sub(light.position, p);
  const float dist = Length(d);
  const float r = light.radius;
  // Degenerate, or the shading point is inside the sphere: the cone is not
  // defined. Fall back to the punctual path rather than producing nonsense.
  if (r <= 1.0e-5f || dist <= r + 1.0e-5f) return false;

  const Vec3 w = Mul(d, 1.0f / dist);
  Vec3 su, sv;
  OrthoBasis(w, &su, &sv);

  const float sin_max_sq = (r * r) / (dist * dist);
  const float cos_max = std::sqrt(std::max(0.0f, 1.0f - sin_max_sq));
  const float cos_theta = 1.0f - u1 * (1.0f - cos_max);
  const float sin_theta = std::sqrt(std::max(0.0f, 1.0f - cos_theta * cos_theta));
  const float phi = 2.0f * MTLX_PI * u2;

  out->wi = Normalize(Add(Add(Mul(su, std::cos(phi) * sin_theta),
                              Mul(sv, std::sin(phi) * sin_theta)),
                          Mul(w, cos_theta)));
  // Distance to the sphere along wi (for the shadow ray); the cone always hits.
  const float b = Dot(out->wi, d);
  const float disc = std::max(0.0f, b * b - (dist * dist - r * r));
  out->dist = std::max(0.0f, b - std::sqrt(disc));
  const float solid_angle = 2.0f * MTLX_PI * (1.0f - cos_max);
  out->pdf = (solid_angle > 1.0e-8f) ? (1.0f / solid_angle) : 0.0f;
  out->radiance = SphereLightRadiance(light);
  return out->pdf > 0.0f;
}

// The solid-angle pdf SampleSphereLight would have had for direction `wi` --
// zero if the direction misses the sphere. This is the light-side pdf that the
// BSDF-sampled branch needs for its MIS weight.
float SphereLightPdf(const PreviewLight &light, const Vec3 &p, const Vec3 &wi) {
  const Vec3 d = Sub(light.position, p);
  const float dist = Length(d);
  const float r = light.radius;
  if (r <= 1.0e-5f || dist <= r + 1.0e-5f) return 0.0f;
  const float b = Dot(wi, d);
  if (b <= 0.0f) return 0.0f;  // behind us
  if ((dist * dist - b * b) > r * r) return 0.0f;  // ray misses the sphere
  const float cos_max =
      std::sqrt(std::max(0.0f, 1.0f - (r * r) / (dist * dist)));
  const float solid_angle = 2.0f * MTLX_PI * (1.0f - cos_max);
  return (solid_angle > 1.0e-8f) ? (1.0f / solid_angle) : 0.0f;
}

// --- Shaped area lights: Rect / Disk / Cylinder ------------------------------
//
// These were punctual: collapsed to their center, so a 10-unit rect cast exactly
// the same razor-sharp shadow as a bare point. They are now sampled over their
// SURFACE, with the same NEE + power-heuristic MIS the sphere gets.
//
// Radiance: the punctual path computed irradiance as
//   E = radiance * cos_emit * max(1, area) / d^2,
// and the area estimator integrates L * cos_emit * cos_theta / d^2 over the
// surface, which for a distant light is L * area * cos_emit / d^2. So the surface
// radiance L IS PreviewLight::radiance, and the far field is preserved -- except
// for the max(1, area) clamp, which the area estimator drops. A light SMALLER than
// one square unit therefore gets dimmer (correctly: the clamp was inventing energy
// for it), while every light at or above unit area is unchanged at distance.

// Does `wi` from `p` hit the light's surface? Fills the distance and the surface
// normal at the hit, which the pdf and the shadow ray both need.
bool IntersectAreaLight(const PreviewLight &light, const Vec3 &p, const Vec3 &wi,
                        float *out_t, Vec3 *out_n) {
  const Vec3 c = light.position;
  if (light.kind == PreviewLight::Kind::Rect ||
      light.kind == PreviewLight::Kind::Disk) {
    const Vec3 nl = light.normal;
    const float denom = Dot(wi, nl);
    if (std::fabs(denom) < 1.0e-8f) return false;  // parallel to the plane
    const float t = Dot(Sub(c, p), nl) / denom;
    if (t <= 1.0e-5f) return false;
    const Vec3 q = Sub(Add(p, Mul(wi, t)), c);
    const float du = Dot(q, light.axis_u);
    const float dv = Dot(q, light.axis_v);
    if (light.kind == PreviewLight::Kind::Rect) {
      if (std::fabs(du) > 0.5f * light.width ||
          std::fabs(dv) > 0.5f * light.height) {
        return false;
      }
    } else if (du * du + dv * dv > light.radius * light.radius) {
      return false;
    }
    *out_t = t;
    *out_n = nl;
    return true;
  }
  if (light.kind == PreviewLight::Kind::Cylinder) {
    // Lateral surface of a finite cylinder about axis_u, radius r, length L.
    const Vec3 a = light.axis_u;
    const float r = light.radius;
    if (r <= 1.0e-5f) return false;
    const Vec3 oc = Sub(p, c);
    const Vec3 d_perp = Sub(wi, Mul(a, Dot(wi, a)));
    const Vec3 o_perp = Sub(oc, Mul(a, Dot(oc, a)));
    const float A = Dot(d_perp, d_perp);
    if (A < 1.0e-12f) return false;  // travelling along the axis
    const float B = 2.0f * Dot(o_perp, d_perp);
    const float C = Dot(o_perp, o_perp) - r * r;
    const float disc = B * B - 4.0f * A * C;
    if (disc < 0.0f) return false;
    const float sq = std::sqrt(disc);
    for (const float t : {(-B - sq) / (2.0f * A), (-B + sq) / (2.0f * A)}) {
      if (t <= 1.0e-5f) continue;
      const Vec3 q = Sub(Add(p, Mul(wi, t)), c);
      if (std::fabs(Dot(q, a)) > 0.5f * light.length) continue;  // past an end cap
      const Vec3 radial = Sub(q, Mul(a, Dot(q, a)));
      if (Length(radial) < 1.0e-8f) continue;
      *out_t = t;
      *out_n = Normalize(radial);
      return true;
    }
    return false;
  }
  return false;
}

// Uniform-area sampling of the light's surface, converted to a solid-angle pdf
// (pdf_A * d^2 / cos_emit) so it is directly comparable with the BSDF's pdf.
bool SampleAreaLight(const PreviewLight &light, const Vec3 &p, float u1, float u2,
                     LightSample *out) {
  if (!(light.area > 1.0e-8f)) return false;
  Vec3 q, nl;
  if (light.kind == PreviewLight::Kind::Rect) {
    q = Add(light.position,
            Add(Mul(light.axis_u, (u1 - 0.5f) * light.width),
                Mul(light.axis_v, (u2 - 0.5f) * light.height)));
    nl = light.normal;
  } else if (light.kind == PreviewLight::Kind::Disk) {
    const float rr = light.radius * std::sqrt(std::max(0.0f, u1));
    const float phi = 2.0f * MTLX_PI * u2;
    q = Add(light.position,
            Add(Mul(light.axis_u, rr * std::cos(phi)),
                Mul(light.axis_v, rr * std::sin(phi))));
    nl = light.normal;
  } else if (light.kind == PreviewLight::Kind::Mesh) {
    const float root = std::sqrt(std::max(0.0f, u1));
    const Vec3 p0 = Sub(light.position, Mul(Add(light.axis_u, light.axis_v), 1.0f / 3.0f));
    q = Add(p0, Add(Mul(light.axis_u, root * (1.0f - u2)),
                    Mul(light.axis_v, root * u2)));
    nl = light.normal;
  } else if (light.kind == PreviewLight::Kind::Cylinder) {
    Vec3 b1, b2;
    OrthonormalBasis(light.axis_u, &b1, &b2);
    const float phi = 2.0f * MTLX_PI * u2;
    const Vec3 radial = Add(Mul(b1, std::cos(phi)), Mul(b2, std::sin(phi)));
    q = Add(light.position, Add(Mul(light.axis_u, (u1 - 0.5f) * light.length),
                                Mul(radial, light.radius)));
    nl = radial;  // emits radially outward
  } else {
    return false;
  }

  const Vec3 d = Sub(q, p);
  const float dist = Length(d);
  if (dist <= 1.0e-5f) return false;
  out->wi = Mul(d, 1.0f / dist);
  const float cos_emit = Dot(nl, Mul(out->wi, -1.0f));
  if (cos_emit <= 1.0e-6f) return false;  // shading point is behind the emitter
  out->dist = dist;
  out->pdf = (dist * dist) / (cos_emit * light.area);
  out->radiance = light.radiance;
  return out->pdf > 0.0f && std::isfinite(out->pdf);
}

// The solid-angle pdf SampleAreaLight would have had for `wi`; 0 if it misses.
float AreaLightPdf(const PreviewLight &light, const Vec3 &p, const Vec3 &wi) {
  if (!(light.area > 1.0e-8f)) return 0.0f;
  float t = 0.0f;
  Vec3 nl;
  if (!IntersectAreaLight(light, p, wi, &t, &nl)) return 0.0f;
  const float cos_emit = Dot(nl, Mul(wi, -1.0f));
  if (cos_emit <= 1.0e-6f) return 0.0f;
  const float pdf = (t * t) / (cos_emit * light.area);
  return std::isfinite(pdf) ? pdf : 0.0f;
}

// Power heuristic (beta = 2). Both pdfs are in solid angle, so they are directly
// comparable; a delta lobe (pdf_b reported as 1.0 with `specular`) must never
// reach this -- the caller skips MIS entirely there.
float PowerHeuristic(float pdf_a, float pdf_b) {
  const float a = pdf_a * pdf_a;
  const float b = pdf_b * pdf_b;
  const float sum = a + b;
  return (sum > 1.0e-12f) ? (a / sum) : 0.0f;
}

Vec3 EvalMaterialIblDiffuse(
    const TriInfo &tri, const Vec3 &normal, const Vec3 &wo,
    const Vec3 &diffuse_irradiance, const Options &opt,
    const lightusd::tydra::LightRtOpenPBRParams *openpbr) {
  if (opt.material_shading != Options::MaterialShading::LightRtBsdf) {
    return Vec3{0.0f, 0.0f, 0.0f};
  }
  OpenPBRParams p = OpenPBRParamsForMaterial(tri, normal, openpbr);
  float pdf = 0.0f;
  v3 fd, fs;
  // ONLY the diffuse lobe belongs against the irradiance map. Using the full BSDF
  // here (and again against the prefiltered reflection map below) counted both
  // lobes twice over: a white Lambert surface in a uniform furnace came out at
  // 1.32x the radiance of the dome lighting it, where it must come out at 1.0x.
  bsdf_eval_lobes(&p, ToMtlxV3(normal), ToMtlxV3(wo), ToMtlxV3(normal), &fd, &fs,
                  &pdf);
  Vec3 brdf = FromMtlxV3(fd);
  const float scale = MTLX_PI * tri.occlusion;
  return Vec3{brdf.x * diffuse_irradiance.x * scale,
              brdf.y * diffuse_irradiance.y * scale,
              brdf.z * diffuse_irradiance.z * scale};
}

// MaterialX's Conty–Kulla directional-albedo fit, used for environment
// illumination. The diffuse irradiance map stores the cosine-weighted
// environment average, so this yields the reference white-environment limit.
float MaterialXSheenDirectionalAlbedo(float cos_view, float roughness) {
  const float n = std::clamp(cos_view, 0.0f, 1.0f);
  const float r = std::clamp(roughness, 0.0f, 1.0f);
  const float numerator = 13.67300f - 68.78018f * n + 799.08825f * r -
      905.00061f * n * r + 60.28956f * n * n + 1086.96473f * r * r;
  const float denominator = 1.0f + 61.57746f * n + 442.78211f * r +
      2597.49308f * n * r + 121.81241f * n * n + 3045.55075f * r * r;
  return std::clamp(numerator / denominator, 0.0f, 1.0f);
}

Vec3 EvalMaterialIblSheen(const TriInfo &tri, const Vec3 &normal,
                          const Vec3 &wo, const Vec3 &irradiance,
                          const lightusd::tydra::LightRtOpenPBRParams *openpbr) {
  if (!openpbr) return Vec3{0.0f, 0.0f, 0.0f};
  const OpenPBRParams p = OpenPBRParamsForMaterial(tri, normal, openpbr);
  if (p.sheen_lobe_count == 0 && p.sheen_weight <= 0.0f)
    return Vec3{0.0f, 0.0f, 0.0f};
  const float ndotv = std::clamp(Dot(normal, wo), 0.0f, 1.0f);
  Vec3 response{0.0f, 0.0f, 0.0f};
  if (p.sheen_lobe_count > 0) {
    for (int i = 0; i < p.sheen_lobe_count; ++i) {
      const MtlxSheenLobe &lobe = p.sheen_lobes[i];
      const float albedo = lobe.model == MTLX_SHEEN_ZELTNER
          ? bsdf_zeltner_sheen_albedo(ndotv, lobe.roughness)
          : MaterialXSheenDirectionalAlbedo(ndotv, lobe.roughness);
      const float weight = lobe.weight * albedo;
      response.x += lobe.color.x * lobe.weight_color.x * weight;
      response.y += lobe.color.y * lobe.weight_color.y * weight;
      response.z += lobe.color.z * lobe.weight_color.z * weight;
    }
  } else if (p.sheen_weight > 0.0f) {
    const float weight = p.sheen_weight * MaterialXSheenDirectionalAlbedo(ndotv, p.sheen_roughness);
    response = Vec3{p.sheen_color.x * weight, p.sheen_color.y * weight, p.sheen_color.z * weight};
  }
  const float coat_weight = std::clamp(p.coat_weight, 0.0f, 1.0f);
  const float coat_ior = p.coat_ior;
  const float f = (coat_ior - 1.0f) / (coat_ior + 1.0f);
  const float m = 1.0f - ndotv;
  const float reflectance = f * f + (1.0f - f * f) * m * m * m * m * m;
  const float coat_transmission = 1.0f - coat_weight * reflectance;
  response.x *= (1.0f - coat_weight + coat_weight * p.coat_color.x) * coat_transmission;
  response.y *= (1.0f - coat_weight + coat_weight * p.coat_color.y) * coat_transmission;
  response.z *= (1.0f - coat_weight + coat_weight * p.coat_color.z) * coat_transmission;
  return Vec3{response.x * irradiance.x * tri.occlusion,
              response.y * irradiance.y * tri.occlusion,
              response.z * irradiance.z * tri.occlusion};
}

// Environment specular for a prefiltered radiance, via the bounded split-sum
// approximation: spec_env * (F0*A + B), where (A,B) come from the environment
// BRDF LUT. This is used for BOTH shading modes. The old lightrt-bsdf path
// instead evaluated the analytic microfacet BRDF at the exact mirror direction
// and multiplied it by the prefiltered radiance -- but the prefilter already
// integrated the NDF, so at the mirror direction D = 1/(pi*alpha) blew the term
// up without bound as roughness -> 0 (a ~280x-too-bright highlight at
// roughness 0.05). f0 already carries the material's reflectance (OpenPBR
// metalness/specularColor/ior in bsdf mode), so the split-sum stays material-
// correct while remaining bounded.
Vec3 EvalIblSpecularSplitSum(const Vec3 &spec_env, const Vec3 &f0, float brdf_a,
                             float brdf_b) {
  return Mul(spec_env, Add(Mul(f0, brdf_a), Vec3{brdf_b, brdf_b, brdf_b}));
}

// Shutter time in [0,1] of the camera sample being shaded on this thread.
// Motion-blurred splats are traced at it on the camera ray and on every
// shadow/bounce ray it spawns (Cycles keeps ray time along a path).
static thread_local float g_gsplat_ray_time = 0.5f;
// -msaa per-surface shading: Storm evaluates a primitive's fragment at the
// pixel centre even when only some samples lie on it (attributes extrapolated).
// When set, a primary triangle hit takes its barycentrics from this ray (the
// pixel centre's) instead of the sample's.
static thread_local bool g_centre_attr = false;
static thread_local Vec3 g_centre_org, g_centre_dir;

// Stochastic-hit seed for a ray (Cycles relies on per-sample ray jitter; the
// hit-position hash then decorrelates). Mixes the ray's bits.
static uint32_t GsplatRaySeed(const lrt_ray &ray) {
  uint32_t h = 0x811c9dc5u;
  const float v[6] = {ray.org[0], ray.org[1], ray.org[2],
                      ray.dir[0], ray.dir[1], ray.dir[2]};
  for (float f : v) {
    uint32_t b;
    std::memcpy(&b, &f, 4);
    h = (h ^ b) * 0x01000193u;
    h ^= h >> 15;
  }
  return h;
}

// Shadow/visibility test against the Cycles splats: any accepted splat in
// (tmin, tmax) blocks (opaque stochastic hit, as Cycles' shadow_all).
static bool OccludedGsplat(const DirectScene *direct, const Vec3 &p,
                           const Vec3 &n, const Vec3 &l, float max_t) {
  if (!direct || !direct->gsplat_scene) return false;
  const float mag = std::max(std::max(std::fabs(p.x), std::fabs(p.y)),
                             std::fabs(p.z));
  const float eps = std::max(1.0e-4f, mag * 3.0e-6f);
  const Vec3 o = Add(p, Mul(n, eps));
  lrt_ray ray;
  ray.org[0] = o.x; ray.org[1] = o.y; ray.org[2] = o.z;
  ray.tmin = eps;
  ray.dir[0] = l.x; ray.dir[1] = l.y; ray.dir[2] = l.z;
  ray.tmax = max_t;
  lrt_hit h;
  return lrt_gsplat_intersect1_time(direct->gsplat_scene.get(), &ray,
                                    g_gsplat_ray_time, GsplatRaySeed(ray),
                                    &h) != 0;
}

// -curveFilter: what the next IntersectDirectScene of this thread does with
// the round curves. That call resets it, so only the primary ray is affected
// (shadow rays do not come here).
struct CurveLayer {
  enum class Mode { All, Without, Only };
  Mode mode{Mode::All};
  const CurveSceneChunk *chunk{nullptr};  // Only: this hit and nothing else
  lrt_hit hit{};
};
static thread_local CurveLayer g_curve_layer;

bool IntersectDirectScene(const DirectScene *direct, const Vec3 &ray_org,
                          const Vec3 &ray_dir, float tmin, float tmax,
                          DirectHit *best) {
  if (!direct || !best) return false;
  const CurveLayer layer = g_curve_layer;
  g_curve_layer = CurveLayer{};
  const bool only = layer.mode == CurveLayer::Mode::Only;
  const bool curve_tlas = direct->curve_tlas && layer.mode == CurveLayer::Mode::All;
  lrt_ray ray;
  ray.org[0] = ray_org.x;
  ray.org[1] = ray_org.y;
  ray.org[2] = ray_org.z;
  ray.tmin = tmin;
  ray.dir[0] = ray_dir.x;
  ray.dir[1] = ray_dir.y;
  ray.dir[2] = ray_dir.z;
  ray.tmax = tmax;
  if (!only && direct->gsplat_scene && direct->gsplat_tracer) {
    lrt_ray gr = ray;
    gr.tmax = std::min(tmax, best->t);
    lrt_hit h;
    if (lrt_gsplat_intersect1_time(direct->gsplat_scene.get(), &gr,
                                   g_gsplat_ray_time, GsplatRaySeed(gr), &h) &&
        h.t < best->t) {
      // Cycles' default splat shader: pure emission, no lighting response.
      lightusd::gsplat::GSplatTracer::Hit th;
      th.t = h.t;
      th.index = h.prim_id;
      const auto cs = direct->gsplat_srgb ? lightusd::gsplat::GSplatColorSpace::SRGB
                                          : lightusd::gsplat::GSplatColorSpace::Linear;
      lightusd::gsplat::Vec3 c;
      if (direct->gsplat_dc) {
        float dcv[3];
        GSplatDcAt(*direct->gsplat_dc, direct->gsplat_nkeys,
                   direct->gsplat_tracer->size(), h.prim_id, g_gsplat_ray_time, dcv);
        c = direct->gsplat_tracer->Radiance(th, {ray_dir.x, ray_dir.y, ray_dir.z},
                                            cs, dcv);
      } else {
        c = direct->gsplat_tracer->Radiance(th, {ray_dir.x, ray_dir.y, ray_dir.z}, cs);
      }
      best->t = h.t;
      best->n = Normalize(Mul(ray_dir, -1.0f));
      best->base_color = Vec3{0.0f, 0.0f, 0.0f};
      best->emission = Vec3{c.x, c.y, c.z};
      best->hit = true;
      best->unlit = true;
    }
  }
  auto shade_hit = [&](const TriInfo &ti, float t_hit, bool sphere,
                       bool face_viewer) {
    Vec3 p = Add(ray_org, Mul(ray_dir, t_hit));
    best->t = t_hit;
    if (sphere) {
      Vec3 c = ti.p0;
      best->n = Normalize(Sub(p, c));
    } else {
      best->n = Normalize(Cross(Sub(ti.p1, ti.p0), Sub(ti.p2, ti.p0)));
      if (Length(best->n) < 1.0e-6f) {
        best->n = Normalize(Sub(ray_org, p));
      }
    }
    // Ray-facing discs and Storm's camera-facing curve ribbons. A ribbon
    // spans the tangent and T x view, so its face normal (Storm's Hair
    // normal, cross(dFdx(P), dFdy(P))) tilts with the tangent's depth.
    if (face_viewer) {
      const Vec3 v = Normalize(Mul(ray_dir, -1.0f));
      best->n = v;
      if (!sphere) {
        const Vec3 t = Sub(ti.p1, ti.p0);
        const Vec3 n = Cross(Cross(t, v), t);
        if (Length(n) > 1.0e-12f) {
          best->n = Normalize(n);
          if (Dot(best->n, v) < 0.0f) best->n = Mul(best->n, -1.0f);
        }
      }
    }
    best->base_color = ti.base_color;
    best->emission = ti.emission;
    best->hit = true;
    best->unlit = false;
    best->capture_prim_id = ti.capture_prim_id;
    best->capture_material_id = ti.capture_material_id;
  };
  auto test_scene = [&](lrt_tri_scene *scene, const std::vector<TriInfo> &info,
                        size_t first, size_t count, bool sphere,
                        bool face_viewer = false) {
    if (!scene || only) return;
    lrt_hit h;
    if (!lrt_tri_intersect1(scene, &ray, &h) || h.prim_id == LRT_TRI_NO_HIT ||
        size_t(h.prim_id) >= count || h.t >= best->t) {
      return;
    }
    shade_hit(info[first + size_t(h.prim_id)], h.t, sphere, face_viewer);
  };
  test_scene(direct->spheres.get(), direct->sphere_info, 0,
             direct->sphere_info.size(), true);
  const bool ribbons = direct->curves_face_viewer;
  auto shade_curve_chunk = [&](const CurveSceneChunk &chunk, const lrt_hit &h) {
      float a[3], b[3];
      const CurveRun *run = chunk.runs.Find(size_t(h.prim_id));
      if (!run || lrt_tri_curve_segment(chunk.scene.get(), h.prim_id, a, b,
                                        nullptr, nullptr) != LRT_RESULT_OK)
        return;
      TriInfo ti;
      ti.p0 = Vec3{a[0], a[1], a[2]};
      ti.p1 = Vec3{b[0], b[1], b[2]};
      ti.p2 = Add(ti.p0, Vec3{0.0f, 1.0f, 0.0f});
      ti.base_color = run->base_color;
      ti.capture_prim_id = run->capture_prim_id;
      ti.capture_material_id = run->capture_material_id;
      shade_hit(ti, h.t, false, ribbons);
  };
  if (only) {
    shade_curve_chunk(*layer.chunk, layer.hit);
    return best->hit;
  }
  auto test_curve_chunks = [&](const std::vector<CurveSceneChunk> &chunks) {
    if (curve_tlas) return;
    for (const CurveSceneChunk &chunk : chunks) {
      lrt_hit h;
      if (chunk.scene && lrt_tri_intersect1(chunk.scene.get(), &ray, &h) &&
          h.prim_id != LRT_TRI_NO_HIT && h.t < best->t)
        shade_curve_chunk(chunk, h);
    }
  };
  test_scene(direct->round_curves.get(), direct->round_curve_info, 0,
             direct->round_curve_info.size(), false, ribbons);
  if (layer.mode == CurveLayer::Mode::All) test_curve_chunks(direct->round_curve_chunks);
  test_scene(direct->flat_curves.get(), direct->flat_curve_info, 0,
             direct->flat_curve_info.size(), false, ribbons);
  test_curve_chunks(direct->flat_curve_chunks);
  // Analytic ruled ribbons: the hit reports (u,v) on the ribbon, so the
  // shading frame comes from the ribbon surface rather than the chord quad.
  auto shade_ribbon_chunk = [&](const CurveSceneChunk &chunk, const lrt_hit &h,
                                bool ray_facing) {
      if (size_t(h.prim_id) >= chunk.runs.count) return;
      float P[3], Ng[3], dPdu[3], dPdv[3];
      if (lrt_tri_ribbon_frame(chunk.scene.get(), h.prim_id, h.u, h.v, P, Ng,
                              dPdu, dPdv) != LRT_RESULT_OK)
        return;
      const CurveRun &run = *chunk.runs.Find(size_t(h.prim_id));
      const Vec3 v = Normalize(Mul(ray_dir, -1.0f));
      Vec3 n{Ng[0], Ng[1], Ng[2]};
      if (ray_facing) {
        const Vec3 T{dPdu[0], dPdu[1], dPdu[2]};
        const Vec3 nn = Cross(Cross(T, v), T);
        n = Length(nn) > 1.0e-12f ? Normalize(nn) : v;
      }
      if (Length(n) < 1.0e-12f) n = v;
      if (Dot(n, v) < 0.0f) n = Mul(n, -1.0f);
      best->t = h.t;
      best->n = n;
      best->base_color = run.base_color;
      best->emission = Vec3{0.0f, 0.0f, 0.0f};
      best->hit = true;
      best->unlit = false;
      best->capture_prim_id = run.capture_prim_id;
      best->capture_material_id = run.capture_material_id;
  };
  auto test_ribbon_chunks = [&](const std::vector<CurveSceneChunk> &chunks,
                                bool ray_facing) {
    if (curve_tlas) return;
    for (const CurveSceneChunk &chunk : chunks) {
      lrt_hit h;
      if (chunk.scene && lrt_tri_intersect1(chunk.scene.get(), &ray, &h) &&
          h.prim_id != LRT_TRI_NO_HIT && h.t < best->t)
        shade_ribbon_chunk(chunk, h, ray_facing);
    }
  };
  if (curve_tlas) {
    lrt_ray cr = ray;
    cr.tmax = std::min(tmax, best->t);
    lrt_tlas_hit th;
    if (lrt_tlas_intersect1(direct->curve_tlas.get(), &cr, 0xffffffffu, &th) &&
        th.prim_id != LRT_TRI_NO_HIT &&
        size_t(th.inst_id) < direct->curve_chunk_refs.size() && th.t < best->t) {
      const DirectScene::CurveChunkRef &ref = direct->curve_chunk_refs[th.inst_id];
      lrt_hit h;
      h.t = th.t; h.u = th.u; h.v = th.v; h.prim_id = th.prim_id;
      if (ref.kind == DirectScene::CurveChunkKind::Segments)
        shade_curve_chunk(*ref.chunk, h);
      else
        shade_ribbon_chunk(*ref.chunk, h,
                           ref.kind == DirectScene::CurveChunkKind::RayFacingRibbon);
    }
  }
  test_ribbon_chunks(direct->ribbon_chunks, false);
  test_ribbon_chunks(direct->rfribbon_chunks, true);
  test_scene(direct->points.get(), direct->point_info, 0,
             direct->point_info.size(), true, direct->points_as_discs);
  auto test_ellipses = [&](const EllipseSceneChunk &chunk) {
    lrt_tri_scene *scene = chunk.scene.get();
    if (!scene) return;
    lrt_hit h;
    if (!lrt_tri_intersect1(scene, &ray, &h) || h.prim_id == LRT_TRI_NO_HIT ||
        size_t(h.prim_id) >= chunk.info.size() || h.t >= best->t) return;
    const TriInfo &ti = chunk.info[size_t(h.prim_id)];
    best->t = h.t;
    best->n = Normalize(ti.p1);
    if (Length(best->n) < 1.0e-6f) best->n = Normalize(Sub(ray_org, Add(ray_org, Mul(ray_dir, h.t))));
    best->base_color = ti.base_color;
    best->emission = ti.emission;
    best->hit = true;
    best->unlit = false;
  };
  if (!direct->ellipse_chunks.empty()) {
    for (const EllipseSceneChunk &chunk : direct->ellipse_chunks)
      test_ellipses(chunk);
  }
  test_scene(direct->bez_curves.get(), direct->bez_curve_info, 0,
             direct->bez_curve_info.size(), false);
  if (direct->tets) {
    lrt_hit h;
    if (lrt_tri_intersect1(direct->tets.get(), &ray, &h) &&
        h.prim_id != LRT_TRI_NO_HIT &&
        size_t(h.prim_id) < direct->tet_prims.size() && h.t < best->t) {
      const TetPrim &tet = direct->tet_prims[size_t(h.prim_id)];
      float t = h.t;
      Vec3 n;
      if (IntersectTetPrim(tet, ray_org, ray_dir, tmin, best->t, &t, &n)) {
        best->t = t;
        best->n = n;
        best->base_color = tet.base_color;
        best->emission = tet.emission;
        best->hit = true;
        best->unlit = false;
      }
    }
  }
  for (const DirectShape &shape : direct->shapes) {
    DirectHit h;
    if (IntersectDirectShape(shape, ray_org, ray_dir, tmin, best->t, &h) &&
        h.t < best->t) {
      *best = h;
    }
  }
  return best->hit;
}

// A bottom-level acceleration structure (BLAS): one prototype's (or the base
// scene's) geometry in its OWN local space, with the parallel per-triangle
// attributes. Instanced via a TLAS; the prototype geometry is stored once
// regardless of how many times it is placed.

// 3x4 row-major object->world for LightRT (p' = L*p + t), derived from a
// row-vector matrix4d so it matches TransformPoint(m, p) exactly.
Vec3 PerturbNormalStorm(const Vec3 &p0, const Vec3 &p1, const Vec3 &p2,
                        const Vec3 &N, float u0, float v0, float u1, float v1,
                        float u2, float v2, const Vec3 &Nt) {
  const Vec3 dP1 = Sub(p1, p0), dP2 = Sub(p2, p0);
  const float du1 = u1 - u0, dv1 = v1 - v0, du2 = u2 - u0, dv2 = v2 - v0;
  const float det = du1 * dv2 - dv1 * du2;
  if (std::fabs(det) <= 1.0e-12f) return N;
  const float inv_det = 1.0f / det;
  Vec3 dPdu = Mul(Sub(Mul(dP1, dv2), Mul(dP2, dv1)), inv_det);
  Vec3 dPdv = Mul(Sub(Mul(dP2, du1), Mul(dP1, du2)), inv_det);
  Vec3 T = Sub(dPdu, Mul(N, Dot(N, dPdu)));
  if (Length(T) < 1.0e-12f) return N;
  T = Normalize(T);
  Vec3 B = Cross(N, T);
  if (Dot(B, dPdv) < 0.0f) B = Mul(B, -1.0f);
  Vec3 pert = Add(Add(Mul(T, Nt.x), Mul(B, Nt.y)), Mul(N, Nt.z));
  float l = Length(pert);
  return l > 1.0e-12f ? Mul(pert, 1.0f / l) : N;
}

// Sample a normal map at (u,v,lod) and unpack to a tangent-space normal via the
// texture's scale/bias (UsdUVTexture convention).
Vec3 SampleTangentNormal(const Texture &nm, float u, float v, float lod) {
  Vec3 s = nm.sample(u, v, lod);  // raw [0,1] (normal maps are sourceColorSpace=raw)
  return Vec3{s.x * nm.scale.x + nm.bias.x, s.y * nm.scale.y + nm.bias.y,
              s.z * nm.scale.z + nm.bias.z};
}

inline float ChannelOf(const Vec3 &c, uint8_t ch) {
  return ch == 1 ? c.y : ch == 2 ? c.z : c.x;  // r/g/b (a not sampled -> r)
}

// Map a world-space direction into the DomeLight's local frame before the
// lat-long lookup, so an authored dome rotation orients the environment. A no-op
// (identity passthrough) when the dome carries no non-identity rotation.
inline Vec3 EnvDir(const IblCache &ibl, const Vec3 &d) {
  if (!ibl.rotated) return d;
  return Vec3{Dot(d, ibl.rx), Dot(d, ibl.ry), Dot(d, ibl.rz)};
}

// Sample a scalar (roughness/metallic/opacity) texture's channel into [0,1].
// Reads the channel directly (incl. alpha, ch=3), so an opacity/scalar input
// connected to a UsdUVTexture's outputs:a reads alpha rather than red.
inline float SampleScalarTex(const std::vector<Texture> &textures, int32_t id,
                             uint8_t ch, float u, float v, float lod,
                             float scale = 1.0f, float bias = 0.0f) {
  if (id < 0 || size_t(id) >= textures.size())
    return std::numeric_limits<float>::quiet_NaN();
  return textures[size_t(id)].sample_channel(u, v, lod, int(ch)) * scale + bias;
}

// Anisotropic scalar sample: when a ray-differential footprint is available, the
// channel is read from the same parallelogram-footprint filter the color textures
// use (so a grazing roughness/metallic/occlusion/opacity map is anti-aliased along
// its major axis instead of over-blurred by isotropic trilinear). Falls back to a
// full-res lookup when no footprint (lod 0), matching the prior result there.
inline float SampleScalarTexAniso(const std::vector<Texture> &textures,
                                  int32_t id, uint8_t ch, float u, float v,
                                  bool have_fp, float dudx, float dvdx,
                                  float dudy, float dvdy, int max_aniso,
                                  float scale = 1.0f, float bias = 0.0f) {
  if (id < 0 || size_t(id) >= textures.size())
    return std::numeric_limits<float>::quiet_NaN();
  const Texture &tx = textures[size_t(id)];
  const float raw = have_fp ? tx.sample_channel_aniso(u, v, dudx, dvdx, dudy,
                                                      dvdy, max_aniso, int(ch))
                            : tx.sample_channel(u, v, 0.0f, int(ch));
  return raw * scale + bias;
}

// Anisotropic tangent-space normal sample (footprint-filtered raw RGB, then the
// UsdPreviewSurface scale/bias unpack). Falls back to a full-res lookup with no
// footprint.
Vec3 SampleTangentNormalAniso(const Texture &nm, float u, float v, bool have_fp,
                              float dudx, float dvdx, float dudy, float dvdy,
                              int max_aniso) {
  Vec3 s = have_fp ? nm.sample_aniso(u, v, dudx, dvdx, dudy, dvdy, max_aniso)
                   : nm.sample(u, v, 0.0f);
  return Vec3{s.x * nm.scale.x + nm.bias.x, s.y * nm.scale.y + nm.bias.y,
              s.z * nm.scale.z + nm.bias.z};
}

// Per-pixel ray differential: the camera rays for the +1 pixel neighbors in
// screen x and y (origin + direction each, to cover both pinhole and ortho).

// Barycentric (e1,e2 coords) of point Q on triangle p0,p1,p2 -> interpolated UV.
inline void TriPointUV(const Vec3 &Q, const Vec3 &p0, const Vec3 &e1,
                       const Vec3 &e2, float d00, float d01, float d11,
                       float invden, float u0, float v0, float du1, float dv1,
                       float du2, float dv2, float *u, float *v) {
  Vec3 q = Sub(Q, p0);
  float d20 = Dot(q, e1), d21 = Dot(q, e2);
  float a = (d11 * d20 - d01 * d21) * invden;
  float b = (d00 * d21 - d01 * d20) * invden;
  *u = u0 + a * du1 + b * du2;
  *v = v0 + a * dv1 + b * dv2;
}

// Mip LOD from the UV footprint (OpenGL isotropic formula): the larger of the
// two screen-axis texel spans. Returns 0 (full res) when textures aren't
// minified or differentials are unavailable.
float TextureLod(float dudx, float dvdx, float dudy, float dvdy, int w, int h) {
  float px = dudx * float(w), py = dvdx * float(h);
  float qx = dudy * float(w), qy = dvdy * float(h);
  float rho2 = std::max(px * px + py * py, qx * qx + qy * qy);
  if (!(rho2 > 1.0e-20f)) return 0.0f;
  return 0.5f * std::log2(rho2);
}

// Per-hit UV footprint via ray differentials: intersect the primary + neighbor
// rays with the hit triangle's plane and difference their UVs. Outputs the UV
// gradients per screen pixel. Returns false if the parameterization/plane is
// degenerate (caller then uses lod 0).
bool ComputeUVFootprint(const Vec3 &org, const Vec3 &dir, const RayDiff &rd,
                        const Vec3 &p0, const Vec3 &p1, const Vec3 &p2,
                        const Vec3 &N, float u0, float v0, float u1, float v1,
                        float u2, float v2, float *dudx, float *dvdx,
                        float *dudy, float *dvdy) {
  if (!rd.valid) return false;
  Vec3 e1 = Sub(p1, p0), e2 = Sub(p2, p0);
  float d00 = Dot(e1, e1), d01 = Dot(e1, e2), d11 = Dot(e2, e2);
  float den = d00 * d11 - d01 * d01;
  if (std::fabs(den) < 1.0e-20f) return false;
  float invden = 1.0f / den;
  float du1 = u1 - u0, dv1 = v1 - v0, du2 = u2 - u0, dv2 = v2 - v0;
  float pd = Dot(p0, N);
  auto hit_uv = [&](const Vec3 &o, const Vec3 &d, float *u, float *v) -> bool {
    float denom = Dot(d, N);
    if (std::fabs(denom) < 1.0e-12f) return false;
    float t = (pd - Dot(o, N)) / denom;
    if (t <= 0.0f) return false;
    TriPointUV(Add(o, Mul(d, t)), p0, e1, e2, d00, d01, d11, invden, u0, v0, du1,
               dv1, du2, dv2, u, v);
    return true;
  };
  float u, v, ux, vx, uy, vy;
  if (!hit_uv(org, dir, &u, &v) || !hit_uv(rd.ox, rd.dx, &ux, &vx) ||
      !hit_uv(rd.oy, rd.dy, &uy, &vy)) {
    return false;
  }
  *dudx = ux - u;
  *dvdx = vx - v;
  *dudy = uy - u;
  *dvdy = vy - v;
  return true;
}

bool MakeMaterialXHitContext(const Vec3 &ray_org, const Vec3 &ray_dir,
                             const RayDiff &rd, const Vec3 &p0,
                             const Vec3 &p1, const Vec3 &p2,
                             const float *uv, const float *uv1,
                             float b1, float b2, MaterialXHitContext *out) {
  if (!uv || !out) return false;
  const float b0 = 1.0f - b1 - b2;
  out->has_uv = true;
  out->uv[0] = b0 * uv[0] + b1 * uv[2] + b2 * uv[4];
  out->uv[1] = b0 * uv[1] + b1 * uv[3] + b2 * uv[5];

  const Vec3 e1 = Sub(p1, p0);
  const Vec3 e2 = Sub(p2, p0);
  const float du1 = uv[2] - uv[0];
  const float dv1 = uv[3] - uv[1];
  const float du2 = uv[4] - uv[0];
  const float dv2 = uv[5] - uv[1];
  const float det = du1 * dv2 - du2 * dv1;
  if (std::fabs(det) > 1.0e-12f) {
    const float invdet = 1.0f / det;
    out->dpdu = Mul(Sub(Mul(e1, dv2), Mul(e2, dv1)), invdet);
    out->dpdv = Mul(Sub(Mul(e2, du1), Mul(e1, du2)), invdet);
  }

  const Vec3 geometric_normal = Normalize(Cross(e1, e2));
  float dudx = 0.0f, dvdx = 0.0f, dudy = 0.0f, dvdy = 0.0f;
  if (ComputeUVFootprint(ray_org, ray_dir, rd, p0, p1, p2,
                         geometric_normal, uv[0], uv[1], uv[2], uv[3],
                         uv[4], uv[5], &dudx, &dvdx, &dudy, &dvdy)) {
    out->uv_dx[0] = dudx;
    out->uv_dx[1] = dvdx;
    out->uv_dy[0] = dudy;
    out->uv_dy[1] = dvdy;
    out->has_uv_derivatives = true;
  }
  if (uv1) {
    out->has_uv1 = true;
    out->uv1[0] = b0 * uv1[0] + b1 * uv1[2] + b2 * uv1[4];
    out->uv1[1] = b0 * uv1[1] + b1 * uv1[3] + b2 * uv1[5];
    if (ComputeUVFootprint(ray_org, ray_dir, rd, p0, p1, p2,
                           geometric_normal, uv1[0], uv1[1], uv1[2], uv1[3],
                           uv1[4], uv1[5], &dudx, &dvdx, &dudy, &dvdy)) {
      out->uv1_dx[0] = dudx;
      out->uv1_dx[1] = dvdx;
      out->uv1_dy[0] = dudy;
      out->uv1_dy[1] = dvdy;
    }
  }
  return true;
}

template <class FVec>
void InterpolateMaterialXGeomProps(
    const std::vector<MtlxGeomPropRequest>* requests,
    const FVec* values, const ByteVec* valid,
    size_t triangle, float u, float v,
    std::vector<lusdview::MaterialXGeomPropValue>* out) {
  if (!out) return;
  out->clear();
  if (!requests || !values || !valid || requests->empty()) return;
  const float weights[3] = {1.0f - u - v, u, v};
  for (size_t property = 0; property < requests->size(); ++property) {
    const size_t valid_index = triangle * requests->size() + property;
    const size_t value_index = valid_index * 12;
    if (valid_index >= valid->size() || !(*valid)[valid_index] ||
        value_index > values->size() || values->size() - value_index < 12)
      continue;
    const MtlxGeomPropRequest& request = (*requests)[property];
    lusdview::MaterialXGeomPropValue sample;
    sample.name = request.name;
    sample.type = static_cast<lusdview::MaterialXGeomPropType>(request.type);
    for (size_t component = 0; component < request.components; ++component) {
      sample.value[component] =
          weights[0] * (*values)[value_index + component] +
          weights[1] * (*values)[value_index + 4 + component] +
          weights[2] * (*values)[value_index + 8 + component];
    }
    out->push_back(std::move(sample));
  }
}

namespace {
// Whether the instance's transform reverses the winding.
bool Mirrors(const InstanceRT &inst) {
  const float *m = inst.o2w;
  return double(m[0]) * (double(m[5]) * m[10] - double(m[6]) * m[9]) -
             double(m[1]) * (double(m[4]) * m[10] - double(m[6]) * m[8]) +
             double(m[2]) * (double(m[4]) * m[9] - double(m[5]) * m[8]) < 0.0;
}
}  // namespace

bool ResolveTLASHit(const lrt_tlas_hit &th, const std::vector<Blas> &blas,
                    const std::vector<InstanceRT> &instances,
                    const std::vector<Texture> *textures, const Vec3 &ray_org,
                    const Vec3 &ray_dir, const RayDiff &rd, TriInfo *out,
                    const lightusd::tydra::LightRtOpenPBRParams **out_openpbr,
                    Vec3* geometric_normal, Vec3* shading_normal,
                    MaterialXHitContext *materialx_hit,
                    const std::vector<MtlxGeomPropRequest>* geomprop_requests,
                    std::vector<lusdview::MaterialXGeomPropValue>* geomprop_values) {
  if (out_openpbr) *out_openpbr = nullptr;
  if (materialx_hit) *materialx_hit = MaterialXHitContext{};
  if (size_t(th.inst_id) >= instances.size()) return false;
  const InstanceRT &inst = instances[size_t(th.inst_id)];
  if (size_t(inst.blas_id) >= blas.size()) return false;
  const Blas &b = blas[size_t(inst.blas_id)];
  // Curve BLAS: resolve the segment's local TriInfo, transform endpoints to world
  // (no UVs/textures for curves — matches the DirectScene curve path).
  if (b.is_curve) {
    float a0[3], a1[3];
    if (lrt_tri_curve_segment(b.scene, th.prim_id, a0, a1, nullptr, nullptr) !=
        LRT_RESULT_OK)
      return false;
    const Vec3 p0{a0[0], a0[1], a0[2]};
    const Vec3 p1{a1[0], a1[1], a1[2]};
    // p2 is the synthetic normal helper AppendLinearCurveStrands used (p0 + +Y);
    // recomputed here instead of stored, so the hit normal is byte-identical.
    const Vec3 p2 = Add(p0, Vec3{0.0f, 1.0f, 0.0f});
    Vec3 wp0 = TransformPointO2W(inst.o2w, p0);
    Vec3 wp1 = TransformPointO2W(inst.o2w, p1);
    Vec3 wp2 = TransformPointO2W(inst.o2w, p2);
    const uint32_t mid = 0;
    *out = CombineTriMat(mid < b.mat_table.size() ? b.mat_table[mid] : TriMat{});
    if (out_openpbr && mid < b.mat_table.size()) {
      const TriMat &mat = b.mat_table[mid];
      if (mat.openpbr_id < b.openpbr_table.size()) {
        *out_openpbr = &b.openpbr_table[mat.openpbr_id];
      }
    }
    out->p0 = wp0;
    out->p1 = wp1;
    out->p2 = wp2;
    out->n = Normalize(Cross(Sub(wp1, wp0), Sub(wp2, wp0)));
    if (geometric_normal) *geometric_normal = out->n;
    if (shading_normal) *shading_normal = out->n;
    return true;
  }
  if (size_t(th.prim_id) >= b.tris.size()) return false;
  InterpolateMaterialXGeomProps(geomprop_requests, &b.tri_geomprops,
                                &b.tri_geomprops_valid, size_t(th.prim_id),
                                th.u, th.v, geomprop_values);
  const TriStore &ts = b.tris[size_t(th.prim_id)];
  TriInfo lt;
  // Per-corner displayColor/displayOpacity (RGBA), barycentrically interpolated.
  // Phase 5: when colors were reordered into leaf-slot order (-coherentColors), the
  // hit indexes by the leaf slot (cache-coherent) instead of prim_id; otherwise
  // the prim_id-ordered array is used. Same 12 bytes either way.
  const uint8_t *cc = nullptr;
  uint32_t cv[3], packed_cc[3];
  const bool packed = !b.corner_index.empty();
  if (packed) b.CornerIndices(size_t(th.prim_id), cv);
  if (packed && !b.corner_colors.empty()) {
    for (int k = 0; k < 3; ++k) packed_cc[k] = b.corner_colors[cv[k]];
    cc = reinterpret_cast<const uint8_t *>(packed_cc);
  } else if (!b.tri_colors_slot.empty()) {
    const uint32_t slot = lrt_tri_get_slot(b.scene, th.prim_id);
    if (slot != LRT_TRI_NO_HIT && size_t(slot) * 12 + 11 < b.tri_colors_slot.size())
      cc = &b.tri_colors_slot[size_t(slot) * 12];
  } else if (size_t(th.prim_id) * 12 + 11 < b.tri_colors.size()) {
    cc = &b.tri_colors[size_t(th.prim_id) * 12];
  }
  // Local-space triangle positions: from the vertex soup when present, else
  // recovered from the BVH leaves (the soup was freed post-build to save
  // 36 B/tri). lrt_tri_get_verts is byte-exact with the soup for mesh coords.
  float lv[9];
  if (!b.vertices.empty()) {
    if (size_t(th.prim_id) * 9 + 8 >= b.vertices.size()) return false;
    std::memcpy(lv, &b.vertices[size_t(th.prim_id) * 9], sizeof(lv));
  } else if (!lrt_tri_get_verts(b.scene, th.prim_id, &lv[0], &lv[3], &lv[6])) {
    return false;
  }
  Vec3 wp0 = TransformPointO2W(inst.o2w, Vec3{lv[0], lv[1], lv[2]});
  Vec3 wp1 = TransformPointO2W(inst.o2w, Vec3{lv[3], lv[4], lv[5]});
  Vec3 wp2 = TransformPointO2W(inst.o2w, Vec3{lv[6], lv[7], lv[8]});
  uint32_t mid = ts.mat_id;
  if (size_t(mid) < b.mat_table.size() &&
      Dot(Cross(Sub(wp1, wp0), Sub(wp2, wp0)), ray_dir) * (Mirrors(inst) ? -1.0f : 1.0f) > 0.0f) {
    const uint32_t back = b.mat_table[mid].backface_id;
    if (size_t(back) < b.mat_table.size()) mid = back;
  }
  lt = CombineTriMat(size_t(mid) < b.mat_table.size()
                         ? b.mat_table[size_t(mid)]
                         : TriMat{});
  if (out_openpbr && size_t(mid) < b.mat_table.size()) {
    const TriMat &mat = b.mat_table[size_t(mid)];
    if (mat.openpbr_id < b.openpbr_table.size()) {
      *out_openpbr = &b.openpbr_table[mat.openpbr_id];
    }
  }
  if (cc) {
    const float w1 = th.u, w2 = th.v, w0 = 1.0f - w1 - w2;
    const float s = 1.0f / 255.0f;
    lt.base_color = Vec3{(w0 * cc[0] + w1 * cc[4] + w2 * cc[8]) * s,
                         (w0 * cc[1] + w1 * cc[5] + w2 * cc[9]) * s,
                         (w0 * cc[2] + w1 * cc[6] + w2 * cc[10]) * s};
    lt.opacity = (w0 * cc[3] + w1 * cc[7] + w2 * cc[11]) * s;
  }
  *out = lt;
  out->p0 = wp0;
  out->p1 = wp1;
  out->p2 = wp2;
  out->n = Normalize(Cross(Sub(wp1, wp0), Sub(wp2, wp0)));
  if (geometric_normal) *geometric_normal = out->n;
  // Smooth shading: interpolate per-corner authored normals (local) and transform
  // by the instance, falling back to the geometric normal above.
  if (packed || size_t(th.prim_id) * 9 + 8 < b.tri_normals.size()) {
    float packed_nn[9];
    const float *nn = packed_nn;
    if (packed)
      for (int k = 0; k < 3; ++k)
        std::memcpy(packed_nn + 3 * k, &b.corner_normals[size_t(cv[k]) * 3], 3 * sizeof(float));
    else
      nn = &b.tri_normals[size_t(th.prim_id) * 9];
    const float w1 = th.u, w2 = th.v, w0 = 1.0f - w1 - w2;
    Vec3 ln{w0 * nn[0] + w1 * nn[3] + w2 * nn[6],
            w0 * nn[1] + w1 * nn[4] + w2 * nn[7],
            w0 * nn[2] + w1 * nn[5] + w2 * nn[8]};
    Vec3 wn = TransformNormalO2W(inst.o2w, ln);
    if (Length(wn) > 1.0e-12f) out->n = Normalize(wn);
  }
  if (shading_normal) *shading_normal = out->n;
  if (materialx_hit && !b.tri_uvs.empty()) {
    const size_t base = size_t(th.prim_id) * 6;
    if (base + 5 < b.tri_uvs.size()) {
      const float* uv1 = base + 5 < b.tri_uvs1.size()
                             ? &b.tri_uvs1[base]
                             : nullptr;
      MakeMaterialXHitContext(ray_org, ray_dir, rd, wp0, wp1, wp2,
                              &b.tri_uvs[base], uv1, th.u, th.v, materialx_hit);
    }
  }
  const bool has_tex = (lt.tex_id >= 0 || lt.normal_tex_id >= 0 ||
                        lt.rough_tex_id >= 0 || lt.metal_tex_id >= 0 ||
                        lt.emission_tex_id >= 0 || lt.occ_tex_id >= 0 ||
                        lt.opacity_tex_id >= 0 || lt.clearcoat_tex_id >= 0 ||
                        lt.clearcoat_rough_tex_id >= 0 ||
                        lt.specular_tex_id >= 0);
  if (has_tex && textures && !b.tri_uvs.empty()) {
    const size_t base = size_t(th.prim_id) * 6;
    if (base + 5 < b.tri_uvs.size()) {
      const float w1 = th.u, w2 = th.v, w0 = 1.0f - w1 - w2;
      const float *uv = &b.tri_uvs[base];
      float u = w0 * uv[0] + w1 * uv[2] + w2 * uv[4];
      float v = w0 * uv[1] + w1 * uv[3] + w2 * uv[5];
      // Ray-differential UV footprint (shared by all texture samples).
      float dudx = 0, dvdx = 0, dudy = 0, dvdy = 0;
      const bool have_fp =
          ComputeUVFootprint(ray_org, ray_dir, rd, wp0, wp1, wp2, out->n, uv[0],
                             uv[1], uv[2], uv[3], uv[4], uv[5], &dudx, &dvdx,
                             &dudy, &dvdy);
      if (lt.tex_id >= 0 && size_t(lt.tex_id) < textures->size()) {
        const Texture &dt = (*textures)[size_t(lt.tex_id)];
        Vec3 t = have_fp ? dt.sample_aniso(u, v, dudx, dvdx, dudy, dvdy, kMaxAniso)
                         : dt.sample(u, v, 0.0f);
        t = Vec3{t.x * dt.scale.x + dt.bias.x, t.y * dt.scale.y + dt.bias.y,
                 t.z * dt.scale.z + dt.bias.z};
        if (lt.tex_id_is_coat_color_fallback) {
          out->coat_color = Vec3{lt.coat_color.x * t.x,
                                 lt.coat_color.y * t.y,
                                 lt.coat_color.z * t.z};
        } else {
          out->base_color = Vec3{lt.base_color.x * t.x,
                                 lt.base_color.y * t.y,
                                 lt.base_color.z * t.z};
        }
      }
      if (lt.rough_tex_id >= 0) {
        float r = SampleScalarTexAniso(*textures, lt.rough_tex_id, lt.rough_ch, u,
                                       v, have_fp, dudx, dvdx, dudy, dvdy,
                                       kMaxAniso, lt.rough_tex_scale,
                                       lt.rough_tex_bias);
        if (std::isfinite(r)) out->roughness = ClampFloat(r, 0.0f, 1.0f);
      }
      if (lt.metal_tex_id >= 0) {
        float m = SampleScalarTexAniso(*textures, lt.metal_tex_id, lt.metal_ch, u,
                                       v, have_fp, dudx, dvdx, dudy, dvdy,
                                       kMaxAniso, lt.metal_tex_scale,
                                       lt.metal_tex_bias);
        if (std::isfinite(m)) out->metallic = ClampFloat(m, 0.0f, 1.0f);
      }
      if (lt.emission_tex_id >= 0 &&
          size_t(lt.emission_tex_id) < textures->size()) {
        const Texture &et = (*textures)[size_t(lt.emission_tex_id)];
        Vec3 e = have_fp ? et.sample_aniso(u, v, dudx, dvdx, dudy, dvdy, kMaxAniso)
                         : et.sample(u, v, 0.0f);
        e=et.apply_value_transform(e);
        out->emission = Vec3{lt.emission.x * e.x, lt.emission.y * e.y,
                             lt.emission.z * e.z};
      }
      if (lt.specular_tex_id >= 0 &&
          size_t(lt.specular_tex_id) < textures->size()) {
        const Texture &st = (*textures)[size_t(lt.specular_tex_id)];
        Vec3 s = have_fp ? st.sample_aniso(u, v, dudx, dvdx, dudy, dvdy, kMaxAniso)
                         : st.sample(u, v, 0.0f);
        s=st.apply_value_transform(s);
        out->specular_color = Vec3{lt.specular_color.x * s.x,
                                   lt.specular_color.y * s.y,
                                   lt.specular_color.z * s.z};
      }
      if (lt.occ_tex_id >= 0) {
        float o = SampleScalarTexAniso(*textures, lt.occ_tex_id, lt.occ_ch, u, v,
                                       have_fp, dudx, dvdx, dudy, dvdy,
                                       kMaxAniso, lt.occ_tex_scale,
                                       lt.occ_tex_bias);
        if (std::isfinite(o)) out->occlusion = ClampFloat(o, 0.0f, 1.0f);
      }
      if (lt.opacity_tex_id >= 0) {
        float a = SampleScalarTexAniso(*textures, lt.opacity_tex_id,
                                       lt.opacity_ch, u, v, have_fp, dudx, dvdx,
                                       dudy, dvdy, kMaxAniso,
                                       lt.opacity_tex_scale,
                                       lt.opacity_tex_bias);
        if (std::isfinite(a)) out->opacity *= ClampFloat(a, 0.0f, 1.0f);
      }
      if (lt.clearcoat_tex_id >= 0) {
        float clearcoat_val = SampleScalarTexAniso(*textures, lt.clearcoat_tex_id,
                                         lt.clearcoat_ch, u, v, have_fp, dudx, dvdx,
                                         dudy, dvdy, kMaxAniso,
                                         lt.clearcoat_tex_scale,
                                         lt.clearcoat_tex_bias);
        if (std::isfinite(clearcoat_val)) out->clearcoat = ClampFloat(clearcoat_val, 0.0f, 1.0f);
      }
      if (lt.clearcoat_rough_tex_id >= 0) {
        float cr = SampleScalarTexAniso(*textures, lt.clearcoat_rough_tex_id,
                                        lt.clearcoat_rough_ch, u, v, have_fp,
                                        dudx, dvdx, dudy, dvdy, kMaxAniso,
                                        lt.clearcoat_rough_tex_scale,
                                        lt.clearcoat_rough_tex_bias);
        if (std::isfinite(cr)) out->clearcoat_roughness = ClampFloat(cr, 0.0f, 1.0f);
      }
      if (lt.normal_tex_id >= 0 &&
          size_t(lt.normal_tex_id) < textures->size()) {
        const Texture &nt = (*textures)[size_t(lt.normal_tex_id)];
        Vec3 Nt = SampleTangentNormalAniso(nt, u, v, have_fp, dudx, dvdx, dudy,
                                           dvdy, kMaxAniso);
        out->n = PerturbNormalStorm(wp0, wp1, wp2, out->n, uv[0], uv[1], uv[2],
                                    uv[3], uv[4], uv[5], Nt);
      }
    }
  }
  // inputs:opacityThreshold > 0: alpha cutout. The (textured) opacity becomes a
  // binary mask -- below threshold is fully transparent, at/above fully opaque --
  // rather than translucent blending.
  if (out->opacity_threshold > 0.0f)
    out->opacity = (out->opacity < out->opacity_threshold) ? 0.0f : 1.0f;
  if (shading_normal) *shading_normal = out->n;
  return true;
}

using SubsurfaceBoundary =
    std::unique_ptr<lrt_tri_scene, decltype(&lrt_tri_scene_free)>;

struct SubsurfaceBoundaries {
  std::map<std::pair<uint32_t, uint32_t>, SubsurfaceBoundary> meshes;
  mutable std::atomic<bool> warned{false};
};

bool SupportsSubsurfaceWalk(const lightusd::tydra::LightRtOpenPBRParams &p) {
  return p.openPbrCoatRemap && p.subsurface > 0.0f &&
         !p.hasTextureInputs && !p.geometryThinWalled && p.opacity == 1.0f &&
         (p.specularWeight == 0.0f || p.specularIor == 1.0f) &&
         p.specularLobeCount == 0 && p.conductorLobeCount == 0 &&
         p.metalness == 0.0f && p.transmission == 0.0f && p.coatWeight == 0.0f &&
         p.sheenWeight == 0.0f && p.sheenLobeCount == 0 && p.thinFilmWeight == 0.0f &&
         p.emission == 0.0f;
}

SubsurfaceBoundary BuildSubsurfaceBoundary(const std::vector<float> &vertices) {
  // Check that welded triangles form one consistently oriented closed shell.
  using Point = std::array<float, 3>;
  struct Edge { size_t face; bool forward; bool paired = false; };
  std::map<std::pair<Point, Point>, Edge> edges;
  const size_t count = vertices.size() / 9;
  std::vector<size_t> components(count);
  std::iota(components.begin(), components.end(), size_t{0});
  auto root = [&](size_t face) {
    while (components[face] != face) {
      components[face] = components[components[face]];
      face = components[face];
    }
    return face;
  };
  for (size_t face = 0; face < count; ++face) {
    const float *v = vertices.data() + 9 * face;
    for (size_t i = 0; i < 3; ++i) {
      const float *a = v + i * 3;
      const float *b = v + ((i + 1) % 3) * 3;
      Point p{a[0], a[1], a[2]}, q{b[0], b[1], b[2]};
      if (!FiniteColor({a[0], a[1], a[2]}) || !FiniteColor({b[0], b[1], b[2]}) ||
          p == q) return {nullptr, lrt_tri_scene_free};
      const bool forward = p < q;
      if (!forward) std::swap(p, q);
      auto [edge, inserted] = edges.try_emplace({p, q}, Edge{face, forward});
      if (inserted) continue;
      if (edge->second.paired || edge->second.forward == forward)
        return {nullptr, lrt_tri_scene_free};
      edge->second.paired = true;
      components[root(face)] = root(edge->second.face);
    }
  }
  if (count < 4 || std::any_of(edges.begin(), edges.end(),
                               [](const auto &edge) { return !edge.second.paired; }))
    return {nullptr, lrt_tri_scene_free};
  for (size_t face = 1; face < count; ++face)
    if (root(face) != root(0)) return {nullptr, lrt_tri_scene_free};
  return {lrt_tri_scene_build(vertices.data(), count, nullptr, nullptr),
          lrt_tri_scene_free};
}

template <class OccludedFn>
Vec3 WalkSubsurface(const lrt_tri_scene *boundary,
                    const lightusd::tydra::LightRtOpenPBRParams &material,
                    const LightCache &lights, const IblCache *ibl,
                    const Vec3 &entry, Vec3 dir, uint64_t seed,
                    bool shadows, const OccludedFn &occluded) {
  constexpr float pi = 3.14159265358979323846f;
  pcg32 rng;
  pcg32_seed(&rng, seed, Mix64(seed ^ 0x6ae8ddca3cbe14d1ULL));
  const int channel = std::min(2, int(3.0f * pcg32_f(&rng)));
  const float radius = material.subsurfaceScale * material.subsurfaceRadius[channel];
  if (!(radius > 0.0f) || !std::isfinite(radius)) return {};
  const float sigma = 1.0f / std::max(1.0e-6f, radius);
  const float color = std::clamp(material.subsurfaceColor[channel], 0.0f, 1.0f);
  const float g = std::clamp(material.subsurfaceScatterAnisotropy, -0.95f, 0.95f);
  const float s = 4.09712f + 4.20863f * color -
                  std::sqrt(9.59217f + 41.6808f * color + 17.7126f * color * color);
  const float albedo = std::clamp((1.0f - s * s) / (1.0f - g * s * s), 0.0f, 1.0f);
  auto lane = [channel](const Vec3 &rgb) {
    return channel == 0 ? rgb.x : channel == 1 ? rgb.y : rgb.z;
  };
  auto boundary_distance = [&](const Vec3 &origin, const Vec3 &direction,
                               float t_min) {
    lrt_ray ray{{origin.x, origin.y, origin.z}, t_min,
                {direction.x, direction.y, direction.z}, 1.0e30f};
    lrt_hit hit;
    return lrt_tri_intersect1(boundary, &ray, &hit) ? hit.t : 0.0f;
  };
  // The camera and boundary BVHs can round coplanar triangle hits differently.
  const float magnitude = std::max({std::fabs(entry.x), std::fabs(entry.y),
                                    std::fabs(entry.z)});
  const float entry_near = std::max(
      1.0e-4f, 32.0f * std::numeric_limits<float>::epsilon() * magnitude);
  Vec3 p = entry;
  float beta = 1.0f, result = 0.0f;
  for (int event = 0; event < 64; ++event) {
    const float exit = boundary_distance(p, dir, event == 0 ? entry_near : 0.0f);
    if (exit <= 0.0f) break;
    const float flight = -std::log1p(-std::min(pcg32_f(&rng), 0.99999994f)) / sigma;
    if (flight >= exit) {
      const Vec3 q = Add(p, Mul(dir, exit));
      if (event > 0 && ((ibl && ibl->valid) || lights.has_dome) &&
          !occluded(q, dir, dir, 1.0e30f)) {
        const Vec3 env = ibl && ibl->valid
            ? SampleEnv(ibl->env, EnvDir(*ibl, dir)) : lights.env_color;
        result += beta * lane(env);
      }
      break;
    }
    p = Add(p, Mul(dir, flight));
    beta *= albedo;
    for (const PreviewLight &light : lights.finite) {
      if (light.kind != PreviewLight::Kind::Distant) continue;
      const Vec3 wi = Normalize(Mul(light.direction, -1.0f));
      const float distance = boundary_distance(p, wi, 0.0f);
      if (distance <= 0.0f) continue;
      const Vec3 q = Add(p, Mul(wi, distance));
      if (shadows && light.shadow_enable && occluded(q, wi, wi, 1.0e30f)) continue;
      const float h = 1.0f + g * g - 2.0f * g * Dot(dir, wi);
      const float phase = (1.0f - g * g) / (4.0f * pi * h * std::sqrt(h));
      result += beta * std::exp(-sigma * distance) * phase * lane(light.radiance);
    }
    if (event >= 7) {
      const float survive = std::clamp(beta, 0.05f, 0.95f);
      if (pcg32_f(&rng) >= survive) break;
      beta /= survive;
    }
    const float u = pcg32_f(&rng), phi = 2.0f * pi * pcg32_f(&rng);
    const float ratio = (1.0f - g * g) / (1.0f - g + 2.0f * g * u);
    const float cos_theta = std::fabs(g) < 1.0e-3f ? 2.0f * u - 1.0f
        : std::clamp((1.0f + g * g - ratio * ratio) / (2.0f * g), -1.0f, 1.0f);
    const float sin_theta = std::sqrt(std::max(0.0f, 1.0f - cos_theta * cos_theta));
    const Vec3 axis = std::fabs(dir.z) < 0.9f ? Vec3{0, 0, 1} : Vec3{0, 1, 0};
    const Vec3 tangent = Normalize(Cross(axis, dir));
    const Vec3 bitangent = Cross(dir, tangent);
    dir = Normalize(Add(Mul(dir, cos_theta),
        Mul(Add(Mul(tangent, std::cos(phi)), Mul(bitangent, std::sin(phi))), sin_theta)));
  }
  result *= 3.0f * material.subsurface;
  return {channel == 0 ? result : 0.0f, channel == 1 ? result : 0.0f,
          channel == 2 ? result : 0.0f};
}

namespace {
// Corners of a prototype's triangle, in its own space.
bool BlasTriangle(const Blas &b, uint32_t prim, Vec3 p[3]) {
  float v[9];
  if (!b.vertices.empty()) {
    if (size_t(prim) * 9 + 8 >= b.vertices.size()) return false;
    std::memcpy(v, &b.vertices[size_t(prim) * 9], sizeof(v));
  } else if (!lrt_tri_get_verts(b.scene, prim, &v[0], &v[3], &v[6])) {
    return false;
  }
  for (int i = 0; i < 3; ++i) p[i] = Vec3{v[i * 3], v[i * 3 + 1], v[i * 3 + 2]};
  return true;
}

bool SingleSidedTriangle(const Blas &b, uint32_t prim) {
  if (b.is_curve || size_t(prim) >= b.tris.size()) return false;
  const size_t mid = b.tris[prim].mat_id;
  return mid < b.mat_table.size() && !b.mat_table[mid].double_sided;
}

// Closest hit in one instance that is not on the back of a single-sided mesh.
// The ray and the winding are both in the prototype's space, so a mirroring
// instance keeps the authored front.
int VisibleInstanceHit(void *user, uint32_t, uint32_t blas_id, const lrt_tri_scene *scene,
                       const lrt_ray *ray, lrt_hit *hit) {
  const std::vector<Blas> &blas = *reinterpret_cast<const std::vector<Blas> *>(user);
  if (size_t(blas_id) >= blas.size() || blas[blas_id].is_curve)
    return lrt_tri_intersect1(scene, ray, hit);
  const Blas &b = blas[blas_id];
  const Vec3 dir{ray->dir[0], ray->dir[1], ray->dir[2]};
  static constexpr size_t kMaxHits = 64;
  lrt_hit hits[kMaxHits];
  lrt_ray query = *ray;
  while (query.tmin < query.tmax) {
    const size_t n = lrt_tri_intersect_n(scene, &query, hits, kMaxHits);
    for (size_t i = 0; i < n; ++i) {
      Vec3 p[3];
      if (SingleSidedTriangle(b, hits[i].prim_id) && BlasTriangle(b, hits[i].prim_id, p) &&
          Dot(Cross(Sub(p[1], p[0]), Sub(p[2], p[0])), dir) > 0.0f)
        continue;
      *hit = hits[i];
      return 1;
    }
    if (n < kMaxHits) return 0;
    query.tmin = std::nextafter(hits[n - 1].t, query.tmax);
  }
  return 0;
}

// Closest hit in an instanced scene; as in the flat path, a camera ray looks
// through the back faces of single-sided meshes. Most rays meet a front face
// first, so the slower query that tests every triangle runs only behind a back.
bool IntersectVisibleTLAS(const lrt_tlas *tlas, const std::vector<Blas> *blas,
                          const std::vector<InstanceRT> *instances, const lrt_ray &ray,
                          lrt_tlas_hit *hit) {
  if (!lrt_tlas_intersect1(tlas, &ray, 0xffffffffu, hit)) return false;
  if (!blas || !instances || !CullBackFaces() || size_t(hit->inst_id) >= instances->size())
    return true;
  const InstanceRT &inst = (*instances)[hit->inst_id];
  Vec3 p[3];
  if (size_t(inst.blas_id) >= blas->size() ||
      !SingleSidedTriangle((*blas)[inst.blas_id], hit->prim_id) ||
      !BlasTriangle((*blas)[inst.blas_id], hit->prim_id, p))
    return true;
  for (Vec3 &v : p) v = TransformPointO2W(inst.o2w, v);
  const float side = Dot(Cross(Sub(p[1], p[0]), Sub(p[2], p[0])),
                         Vec3{ray.dir[0], ray.dir[1], ray.dir[2]});
  if (!(Mirrors(inst) ? side < 0.0f : side > 0.0f)) return true;
  return lrt_tlas_intersect1_with(tlas, &ray, 0xffffffffu, VisibleInstanceHit,
                                  const_cast<std::vector<Blas> *>(blas), hit) != 0;
}
}  // namespace

// Whether Shade's primary ray would hit a surface (the same tests: TLAS hit it
// can resolve, visible flat triangle, direct/analytic scene), without shading.
// -msaa uses it for coverage samples whose shade is not used.
static bool PrimaryCovered(lrt_tri_scene *scene, const DirectScene *direct,
                           const std::vector<FlatTri> &tris,
                           const CameraFrame &camera, const Options &opt,
                           const Vec3 &ray_org, const Vec3 &ray_dir,
                           const std::vector<Texture> *textures,
                           const lrt_tlas *tlas, const std::vector<Blas> *blas,
                           const std::vector<InstanceRT> *instances,
                           const RayDiff &rd,
                           const std::vector<TriangleSceneChunk> *triangle_chunks,
                           const std::vector<MtlxGeomPropRequest>* geomprop_requests) {
  lrt_ray ray;
  ray.org[0] = ray_org.x; ray.org[1] = ray_org.y; ray.org[2] = ray_org.z;
  ray.dir[0] = ray_dir.x; ray.dir[1] = ray_dir.y; ray.dir[2] = ray_dir.z;
  ray.tmin = camera.znear;
  ray.tmax = camera.zfar;
  float best_t = camera.zfar;
  if (tlas) {
    lrt_tlas_hit th;
    TriInfo info;
    const lightusd::tydra::LightRtOpenPBRParams *openpbr = nullptr;
    Vec3 gn{0, 0, 0}, sn{0, 0, 0};
    MaterialXHitContext materialx_hit;
    std::vector<lusdview::MaterialXGeomPropValue> values;
    if (IntersectVisibleTLAS(tlas, blas, instances, ray, &th) && blas && instances &&
        ResolveTLASHit(th, *blas, *instances, textures, ray_org, ray_dir, rd, &info,
                       &openpbr, &gn, &sn, &materialx_hit, geomprop_requests, &values))
      best_t = th.t;
  } else {
    // Coverage needs only whether some visible triangle is on the ray, not
    // which one is closest: an any-hit query stops at the first.
    if (AnyVisibleTriangle(scene, tris, ray, opt.purpose_mask, triangle_chunks)) return true;
  }
  if (best_t < camera.zfar) return true;
  DirectHit direct_hit;
  IntersectDirectScene(direct, ray_org, ray_dir, camera.znear, best_t, &direct_hit);
  return direct_hit.hit;
}

#if defined(_MSC_VER)
#define LUSDR_NOINLINE __declspec(noinline)
#else
#define LUSDR_NOINLINE __attribute__((noinline))
#endif

// One continuation ray requested by a Shade level (see Shade below): the ray
// to trace next, and how to turn its result (colour, and the hit distance it
// reported when want_hit) into this level's result.
struct ShadeChildRequest {
  bool pending = false;
  CameraFrame camera;
  Vec3 org{0.0f, 0.0f, 0.0f};
  Vec3 dir{0.0f, 0.0f, 0.0f};
  RayDiff rd;
  int depth = 0;
  bool indirect = false;
  bool inside = false;  // in glass
  uint64_t path_seed = 0;
  bool want_hit = false;
  float hit_init = 0.0f;
  std::function<Vec3(const Vec3 &child, float child_hit)> finish;
};

static Vec3 Shade(lrt_tri_scene *scene, const DirectScene *direct,
           const std::vector<FlatTri> &tris, const std::vector<TriMat> &mats,
           const LightCache &lights, const IblCache *ibl,
           const CameraFrame &camera,
           const Options &opt, const Vec3 &ray_org, const Vec3 &ray_dir,
           const std::vector<Texture> *textures,
           const std::vector<float> *tri_uvs,
           const std::vector<float> *tri_uvs1,
           const lrt_tlas *tlas,
           const std::vector<Blas> *blas,
           const std::vector<InstanceRT> *instances,
           const RayDiff &rd, int depth,
           const ByteVec *tri_colors,
           const std::vector<float> *tri_normals,
           const std::vector<lightusd::tydra::LightRtOpenPBRParams>
               *openpbr_mats,
           bool indirect,
           const std::vector<TriangleSceneChunk> *triangle_chunks,
           float *primary_hit_t, std::atomic<bool>* diagnostic_exhausted,
           uint64_t path_seed, std::atomic<bool>* materialx_error,
           const std::vector<MtlxGeomPropRequest>* geomprop_requests,
           const std::vector<float>* tri_geomprops,
           const ByteVec* tri_geomprops_valid,
           const SubsurfaceBoundaries *subsurface_boundaries);

// The dome's texture as a light: a cell in proportion to its luminance and
// solid angle, and a uniform point in it. Empty without a textured dome; then
// only rays that miss everything find the dome.
struct DomeSampler {
  const IblCache *ibl = nullptr;
  int w = 0, h = 0;
  std::vector<float> cdf;  // w * h

  explicit DomeSampler(const IblCache *cache) {
    if (!cache || !cache->valid || !cache->textured) return;
    const EnvImage &e = cache->env;
    if (e.width <= 0 || e.height <= 0 || e.pixels.size() < size_t(e.width) * size_t(e.height)) return;
    w = std::min(e.width, 1024);
    h = std::min(e.height, 512);
    std::vector<double> sum(size_t(w) * size_t(h), 0.0);
    for (int y = 0; y < e.height; ++y) {
      const int cy = int(int64_t(y) * h / e.height);
      const double area = std::sin((y + 0.5) * 3.14159265358979 / e.height);
      for (int x = 0; x < e.width; ++x) {
        const Vec3 &c = e.pixels[size_t(y) * size_t(e.width) + size_t(x)];
        const double l = 0.2126 * c.x + 0.7152 * c.y + 0.0722 * c.z;
        if (l > 0.0 && std::isfinite(l)) sum[size_t(cy) * size_t(w) + size_t(int64_t(x) * w / e.width)] += l * area;
      }
    }
    double total = 0.0, at = 0.0;
    for (double v : sum) total += v;
    if (!(total > 0.0)) return;
    // In steps of the random numbers, so that the density is exact.
    cdf.resize(sum.size());
    for (size_t i = 0; i < sum.size(); ++i) {
      at += sum[i];
      cdf[i] = i + 1 < sum.size() ? float(std::rint(at / total * 16777216.0) / 16777216.0) : 1.0f;
    }
    ibl = cache;
  }
  explicit operator bool() const { return ibl != nullptr; }
  float CellPdf(size_t i, float v) const {  // per solid angle
    constexpr float kPi = 3.14159265358979323846f;
    const float sine = std::sin(v * kPi);
    return sine > 0.0f ? (cdf[i] - (i ? cdf[i - 1] : 0.0f)) * float(w) * float(h) / (2.0f * kPi * kPi * sine) : 0.0f;
  }
  float Pdf(const Vec3 &dir) const {
    constexpr float kPi = 3.14159265358979323846f;
    const Vec3 d = Normalize(EnvDir(*ibl, dir));
    const float u = 0.5f - std::atan2(d.x, d.z) / (2.0f * kPi), v = std::acos(std::clamp(d.y, -1.0f, 1.0f)) / kPi;
    const int x = std::clamp(int(u * float(w)), 0, w - 1), y = std::clamp(int(v * float(h)), 0, h - 1);
    return CellPdf(size_t(y) * size_t(w) + size_t(x), v);
  }
  bool Sample(LvRng *rng, Vec3 *dir, Vec3 *radiance, float *pdf) const {
    constexpr float kPi = 3.14159265358979323846f;
    const float u0 = lv_rnd(rng), u1 = lv_rnd(rng), u2 = lv_rnd(rng);
    const size_t i = std::min(size_t(std::upper_bound(cdf.begin(), cdf.end(), u0) - cdf.begin()), cdf.size() - 1);
    const float u = (float(i % size_t(w)) + u1) / float(w), v = (float(i / size_t(w)) + u2) / float(h);
    *pdf = CellPdf(i, v);
    if (!(*pdf > 0.0f)) return false;
    const float phi = (0.5f - u) * 2.0f * kPi, sine = std::sin(v * kPi);
    const Vec3 d{sine * std::sin(phi), std::cos(v * kPi), sine * std::cos(phi)};
    *radiance = SampleEnv(ibl->env, d);
    *dir = ibl->rotated ? Add(Add(Mul(ibl->rx, d.x), Mul(ibl->ry, d.y)), Mul(ibl->rz, d.z)) : d;
    return true;
  }
};

// A ray that goes on from a surface, or from the camera, through the volumes.
struct VolumeRay {
  Vec3 org, dir;
  CameraFrame camera;
  RayDiff rd;
  int depth = 0;
  bool indirect = false;
  uint64_t seed = 0;
  bool inside = false;  // in glass, where no volume reaches
  float pdf = 0.0f;     // of dir, if flames and the dome were sampled at org too; else 0
};

// While an image with path-traced volumes is shaded, every ray that leaves a
// surface goes through them: `radiance` returns what arrives along a ray and
// how far it got. Null otherwise, and then nothing here has any effect.
struct VolumeTrace {
  const TracedVolumes *volumes = nullptr;
  const DomeSampler *dome = nullptr;
  LvRng *rng = nullptr;  // light samples of surfaces and what they pass through
  std::function<Vec3(const VolumeRay &, float *)> radiance;
  float surface_t = 0.0f;  // distance to the surface that Shade shaded last, see-through or not
};
static thread_local VolumeTrace *g_volume_trace = nullptr;
struct VolumeTraceScope {
  explicit VolumeTraceScope(VolumeTrace *t) { g_volume_trace = t; }
  ~VolumeTraceScope() { g_volume_trace = nullptr; }
};
// What the volumes let through on the way to a light.
static Vec3 VolumeTint(const Vec3 &p, const Vec3 &l, float max_t) {
  const VolumeTrace *v = g_volume_trace;
  if (!v) return Vec3{1.0f, 1.0f, 1.0f};
  const float o[3] = {p.x, p.y, p.z}, d[3] = {l.x, l.y, l.z};
  float T[3];
  lv_transmittance(&v->volumes->volumes.lv, v->volumes->lanes, o, d, max_t, T, v->rng);
  return Vec3{T[0], T[1], T[2]};
}
// The same for the subsurface walk, which follows one colour channel: the
// light is blocked with the probability that the volume stops it.
static bool VolumeBlocks(const Vec3 &p, const Vec3 &l, float max_t) {
  if (!g_volume_trace) return false;
  const Vec3 T = VolumeTint(p, l, max_t);
  return lv_rnd(g_volume_trace->rng) * 3.0f >= T.x + T.y + T.z;
}
static bool SampleFlame(const TracedVolumes &v, const Vec3 &p, LvRng *rng, Vec3 *wi, float *dist, Vec3 *e, float *pdf) {
  const float o[3] = {p.x, p.y, p.z}, nm[3] = {0.0f, 0.0f, 0.0f};
  const float u0 = lv_rnd(rng), u1 = lv_rnd(rng), u2 = lv_rnd(rng), u3 = lv_rnd(rng), u[4] = {u0, u1, u2, u3};
  float w[3], c[3];
  if (!lv_flame_sample(&v.volumes.lv, v.lanes, nm, o, u, w, dist, c, pdf)) return false;
  *wi = Vec3{w[0], w[1], w[2]};
  *e = Vec3{c[0], c[1], c[2]};
  return true;
}

// Lobe-weight AOVs; out of line so ShadeLevel's frame does not carry an
// OpenPBRParams (~10 KB) for every hit.
static LUSDR_NOINLINE Vec3 MaterialXLobeWeightAov(
    const TriInfo &tri, const lightusd::tydra::LightRtOpenPBRParams *tri_openpbr,
    CaptureAov aov) {
  const OpenPBRParams params = OpenPBRParamsForMaterial(tri, tri.n, tri_openpbr);
  const BsdfLobeWeights weights = bsdf_lobe_weights(&params);
  float weight = 0.0f;
  switch (aov) {
    case CaptureAov::MaterialXDiffuseWeight: weight = weights.diffuse; break;
    case CaptureAov::MaterialXSpecularWeight: weight = weights.specular; break;
    case CaptureAov::MaterialXCoatWeight: weight = weights.coat; break;
    case CaptureAov::MaterialXTransmissionWeight:
      weight = weights.transmission;
      break;
    default: break;
  }
  return Vec3{weight, weight, weight};
}

// One path vertex of the CPU MaterialX path tracer: sample the BSDF and, for a
// crossing transmission, the interior medium the continuation ray travels
// through. Out of line for the same reason as above.
static LUSDR_NOINLINE bool SampleMaterialXVertex(
    const TriInfo &tri, const lightusd::tydra::LightRtOpenPBRParams *tri_openpbr,
    const Vec3 &view, pcg32 *rng, BsdfSample *sample, VolumeMedium *medium) {
  OpenPBRParams params = OpenPBRParamsForMaterial(tri, tri.n, tri_openpbr);
  if (!bsdf_sample(&params, ToMtlxV3(tri.n), ToMtlxV3(view), rng, sample) ||
      sample->pdf <= 0.0f || !v3_is_finite(sample->throughput) ||
      !v3_is_finite(sample->wi))
    return false;
  if (sample->transmission && sample->crossed)
    *medium = transmission_medium(&params);
  return true;
}

// bsdf_sample for this hit's material, out of line; also the interior medium
// when the sample crosses into a transmissive material (it is needed after
// the continuation ray, when the parameters would otherwise still be live).
static LUSDR_NOINLINE bool SampleBsdfForMaterial(
    const TriInfo &tri, const Vec3 &n,
    const lightusd::tydra::LightRtOpenPBRParams *tri_openpbr, const Vec3 &view,
    pcg32 *rng, BsdfSample *sample, VolumeMedium *medium) {
  OpenPBRParams params = OpenPBRParamsForMaterial(tri, n, tri_openpbr);
  if (!bsdf_sample(&params, ToMtlxV3(n), ToMtlxV3(view), rng, sample))
    return false;
  if (sample->transmission && sample->crossed)
    *medium = transmission_medium(&params);
  return true;
}

// bsdf_eval_lobes for this hit's material, out of line (OpenPBRParams is
// ~10 KB and nee_light is inlined into ShadeLevel).
static LUSDR_NOINLINE void EvalBsdfLobesForMaterial(
    const TriInfo &tri, const Vec3 &n,
    const lightusd::tydra::LightRtOpenPBRParams *tri_openpbr, const Vec3 &view,
    const Vec3 &wi, v3 *fd, v3 *fs, float *pdf_b) {
  OpenPBRParams params = OpenPBRParamsForMaterial(tri, n, tri_openpbr);
  bsdf_eval_lobes(&params, ToMtlxV3(n), ToMtlxV3(view), ToMtlxV3(wi), fd, fs,
                  pdf_b);
}

// Fill `out` out of line, so the ~10 KB temporary lives in this frame only.
static LUSDR_NOINLINE void FillOpenPBRParams(
    OpenPBRParams *out, const TriInfo &tri, const Vec3 &n,
    const lightusd::tydra::LightRtOpenPBRParams *tri_openpbr) {
  *out = OpenPBRParamsForMaterial(tri, n, tri_openpbr);
}

// Per-thread OpenPBRParams for ShadeLevel's split-sum IBL block. Nothing in
// that block shades another hit, so one slot per thread is never shared by
// two live uses.
static OpenPBRParams &IblScratchParams() {
  thread_local OpenPBRParams params;
  return params;
}

// Shade one hit. Instead of recursing for a continuation ray (see-through
// opacity, a data AOV passing through a translucent surface, the next
// MaterialX path vertex), it fills *req and returns; Shade traces the chain.
static Vec3 ShadeLevel(lrt_tri_scene *scene, const DirectScene *direct,
           const std::vector<FlatTri> &tris, const std::vector<TriMat> &mats,
           const LightCache &lights, const IblCache *ibl,
           const CameraFrame &camera,
           const Options &opt, const Vec3 &ray_org, const Vec3 &ray_dir,
           const std::vector<Texture> *textures,
           const std::vector<float> *tri_uvs,
           const std::vector<float> *tri_uvs1,
           const lrt_tlas *tlas,
           const std::vector<Blas> *blas,
           const std::vector<InstanceRT> *instances,
           const RayDiff &rd, int depth,
           const ByteVec *tri_colors,
           const std::vector<float> *tri_normals,
           const std::vector<lightusd::tydra::LightRtOpenPBRParams>
               *openpbr_mats,
           bool indirect,
           const std::vector<TriangleSceneChunk> *triangle_chunks,
           float *primary_hit_t, std::atomic<bool>* diagnostic_exhausted,
           uint64_t path_seed, std::atomic<bool>* materialx_error,
           const std::vector<MtlxGeomPropRequest>* geomprop_requests,
           const std::vector<float>* tri_geomprops,
           const ByteVec* tri_geomprops_valid,
           const SubsurfaceBoundaries *subsurface_boundaries,
           ShadeChildRequest *req) {
  // OpenPBRParams of this hit for the IBL block, built once on first use.
  const OpenPBRParams *ibl_params_ptr = nullptr;
  lrt_ray ray;
  ray.org[0] = ray_org.x;
  ray.org[1] = ray_org.y;
  ray.org[2] = ray_org.z;
  ray.tmin = camera.znear;
  ray.dir[0] = ray_dir.x;
  ray.dir[1] = ray_dir.y;
  ray.dir[2] = ray_dir.z;
  ray.tmax = camera.zfar;
  // Primary triangle hit. Two-level (TLAS/instanced) path resolves the hit into
  // a world-space TriInfo; the flat path indexes the shared tris[] directly.
  bool tri_hit = false;
  std::pair<uint32_t, uint32_t> boundary_key{UINT32_MAX, UINT32_MAX};
  float tri_t = camera.zfar;
  TriInfo hit_tri;
  MaterialXHitContext materialx_hit;
  std::vector<lusdview::MaterialXGeomPropValue> materialx_geomprop_values;
  Vec3 hit_geometric_normal{0, 0, 0}, hit_shading_normal{0, 0, 0};
  const lightusd::tydra::LightRtOpenPBRParams *hit_openpbr = nullptr;
  if (g_curve_layer.mode == CurveLayer::Mode::Only) {
    // -curveFilter: the hit is known, see IntersectDirectScene.
  } else if (tlas) {
    lrt_tlas_hit th;
    if (IntersectVisibleTLAS(tlas, blas, instances, ray, &th) && blas && instances &&
        ResolveTLASHit(th, *blas, *instances, textures, ray_org, ray_dir, rd,
                       &hit_tri, &hit_openpbr, &hit_geometric_normal,
                       &hit_shading_normal, &materialx_hit,
                       geomprop_requests, &materialx_geomprop_values)) {
      const Blas &hit_blas = (*blas)[(*instances)[th.inst_id].blas_id];
      if (!hit_blas.is_curve && th.prim_id < hit_blas.tris.size())
        boundary_key = {th.inst_id, hit_blas.tris[th.prim_id].mat_id};
      tri_t = th.t;
      tri_hit = true;
    }
  } else {
    lrt_hit hit;
    const bool visible = triangle_chunks && !triangle_chunks->empty()
                             ? IntersectVisibleTriangleChunks(
                                   *triangle_chunks, tris, ray,
                                   opt.purpose_mask, &hit)
                             : IntersectVisibleTriangles(
                                   scene, tris, ray, opt.purpose_mask, &hit);
    // -subd direct: a closer limit-surface patch replaces the triangle hit.
    const bool visible_subd =
        SubdDirectClosest(tris, ray, opt.purpose_mask,
                          visible && hit.prim_id != LRT_TRI_NO_HIT, &hit);
    Vec3 subd_normal{0, 0, 0};
    const bool subd_hit = visible_subd && SubdDirectHitNormal(hit.prim_id, hit.t, &subd_normal);
    if ((visible || visible_subd) &&
        hit.prim_id != LRT_TRI_NO_HIT && size_t(hit.prim_id) < tris.size()) {
      // Rebuild the full TriInfo from the slim FlatTri (geometry + purpose) and
      // its material table entry, exactly the record the flat path stored inline
      // before the material was hoisted into flat_mats.
      const FlatTri &ft = tris[size_t(hit.prim_id)];
      if (depth == 0 && g_centre_attr && !subd_hit) {
        // Barycentrics of the pixel-centre ray on this triangle's plane
        // (Moller-Trumbore without the inside test).
        const Vec3 e1 = Sub(ft.p1, ft.p0), e2 = Sub(ft.p2, ft.p0);
        const Vec3 pv = Cross(g_centre_dir, e2);
        const float det = Dot(e1, pv);
        if (std::fabs(det) > 1.0e-20f) {
          const float inv = 1.0f / det;
          const Vec3 tv = Sub(g_centre_org, ft.p0);
          const float u = Dot(tv, pv) * inv;
          const Vec3 qv = Cross(tv, e1);
          const float v = Dot(g_centre_dir, qv) * inv;
          if (std::isfinite(u) && std::isfinite(v)) { hit.u = u; hit.v = v; }
        }
      }
      boundary_key.second = ft.mat_id;
      uint32_t mid = ft.mat_id;
      if (size_t(mid) < mats.size() &&
          Dot(subd_hit ? subd_normal : ft.n, ray_dir) > 0.0f) {
        const uint32_t back = mats[mid].backface_id;
        if (size_t(back) < mats.size()) mid = back;
      }
      if (size_t(mid) < mats.size()) {
        const TriMat &mat = mats[mid];
        hit_tri = CombineTriMat(mat);
        if (openpbr_mats && mat.openpbr_id < openpbr_mats->size()) {
          hit_openpbr = &(*openpbr_mats)[mat.openpbr_id];
        }
      } else {
        hit_tri = TriInfo{};
      }
      hit_tri.p0 = ft.p0;
      hit_tri.p1 = ft.p1;
      hit_tri.p2 = ft.p2;
      hit_tri.n = ft.n;
      hit_geometric_normal = ft.n;
      hit_tri.purpose_bit = ft.purpose_bit;
      // Per-corner displayColor/displayOpacity (RGBA), barycentric-interpolated.
      if (tri_colors && size_t(hit.prim_id) * 12 + 11 < tri_colors->size()) {
        const uint8_t *cc = &(*tri_colors)[size_t(hit.prim_id) * 12];
        const float w1 = hit.u, w2 = hit.v, w0 = 1.0f - w1 - w2;
        const float s = 1.0f / 255.0f;
        hit_tri.base_color = Vec3{(w0 * cc[0] + w1 * cc[4] + w2 * cc[8]) * s,
                                  (w0 * cc[1] + w1 * cc[5] + w2 * cc[9]) * s,
                                  (w0 * cc[2] + w1 * cc[6] + w2 * cc[10]) * s};
        hit_tri.opacity = (w0 * cc[3] + w1 * cc[7] + w2 * cc[11]) * s;
      }
      // Smooth shading: interpolate per-corner authored normals (world-space in
      // the flat path), falling back to the stored geometric normal.
      if (tri_normals && size_t(hit.prim_id) * 9 + 8 < tri_normals->size()) {
        const float *nn = &(*tri_normals)[size_t(hit.prim_id) * 9];
        const float w1 = hit.u, w2 = hit.v, w0 = 1.0f - w1 - w2;
        Vec3 sn{w0 * nn[0] + w1 * nn[3] + w2 * nn[6],
                w0 * nn[1] + w1 * nn[4] + w2 * nn[7],
                w0 * nn[2] + w1 * nn[5] + w2 * nn[8]};
        if (Length(sn) > 1.0e-12f) hit_tri.n = Normalize(sn);
      }
      hit_shading_normal = hit_tri.n;
      if (subd_hit) {
        // Limit-surface normal (authored normals do not apply to a
        // subdivision surface).
        hit_tri.n = subd_normal;
        hit_geometric_normal = subd_normal;
        hit_shading_normal = subd_normal;
      }
      if (tri_uvs) {
        const size_t uv_base = size_t(hit.prim_id) * 6;
        if (uv_base + 5 < tri_uvs->size()) {
          const float* uv1 = tri_uvs1 && uv_base + 5 < tri_uvs1->size()
                                 ? &(*tri_uvs1)[uv_base]
                                 : nullptr;
          MakeMaterialXHitContext(ray_org, ray_dir, rd, hit_tri.p0, hit_tri.p1,
                                  hit_tri.p2, &(*tri_uvs)[uv_base], uv1,
                                  hit.u, hit.v, &materialx_hit);
        }
      }
      // Diffuse/normal textures: interpolate per-vertex UV with the barycentric
      // hit weights (Moller-Trumbore: w0=1-u-v for p0, u for p1, v for p2).
      if ((hit_tri.tex_id >= 0 || hit_tri.normal_tex_id >= 0 ||
           hit_tri.rough_tex_id >= 0 || hit_tri.metal_tex_id >= 0 ||
           hit_tri.emission_tex_id >= 0 || hit_tri.occ_tex_id >= 0 ||
           hit_tri.opacity_tex_id >= 0 || hit_tri.clearcoat_tex_id >= 0 ||
           hit_tri.clearcoat_rough_tex_id >= 0) &&
          textures && tri_uvs) {
        const size_t base = size_t(hit.prim_id) * 6;
        if (base + 5 < tri_uvs->size()) {
          const float w1 = hit.u, w2 = hit.v, w0 = 1.0f - w1 - w2;
          // One interpolated UV sample per stream, each with its own ray
          // differential footprint. A lane selects stream 0 or 1 through
          // TriMat::uv_lane_slot, so two textures can read two UV sets.
          struct UvSample {
            float u{0.0f}, v{0.0f};
            float dudx{0.0f}, dvdx{0.0f}, dudy{0.0f}, dvdy{0.0f};
            bool have_fp{false};
            bool has_corners{false};
            std::array<float, 6> corners{};
          };
          auto sample_stream = [&](const std::vector<float> *stream,
                                   uint32_t transform_lane) {
            UvSample out;
            if (!stream || base + 5 >= stream->size()) return out;
            float transformed[6];
            const float *source = &(*stream)[base];
            const UvXform &xform = hit_tri.uv_xforms[transform_lane];
            for (size_t corner = 0; corner < 3; ++corner) {
              transformed[corner * 2] = source[corner * 2];
              transformed[corner * 2 + 1] = source[corner * 2 + 1];
              xform.apply(&transformed[corner * 2], &transformed[corner * 2 + 1]);
            }
            const float *uv = transformed;
            std::copy(uv, uv + 6, out.corners.begin());
            out.has_corners = true;
            out.u = w0 * uv[0] + w1 * uv[2] + w2 * uv[4];
            out.v = w0 * uv[1] + w1 * uv[3] + w2 * uv[5];
            out.have_fp = ComputeUVFootprint(
                ray_org, ray_dir, rd, hit_tri.p0, hit_tri.p1, hit_tri.p2,
                hit_tri.n, uv[0], uv[1], uv[2], uv[3], uv[4], uv[5], &out.dudx,
                &out.dvdx, &out.dudy, &out.dvdy);
            return out;
          };
          auto lane = [&](uint32_t id, uint32_t transform_lane) -> UvSample {
            return sample_stream(
                UvLaneSlot(hit_tri.uv_lane_slot, id) == 1 ? tri_uvs1 : tri_uvs,
                transform_lane);
          };
          {
            const UvSample s = lane(kUvLaneDiffuse, kRtTexUvBase);
            if (hit_tri.tex_id >= 0 && size_t(hit_tri.tex_id) < textures->size()) {
              const Texture &dt = (*textures)[size_t(hit_tri.tex_id)];
              Vec3 t = s.have_fp ? dt.sample_aniso(s.u, s.v, s.dudx, s.dvdx,
                                                   s.dudy, s.dvdy, kMaxAniso)
                                 : dt.sample(s.u, s.v, 0.0f);
              t = Vec3{t.x * dt.scale.x + dt.bias.x,
                       t.y * dt.scale.y + dt.bias.y,
                       t.z * dt.scale.z + dt.bias.z};
              if (hit_tri.tex_id_is_coat_color_fallback) {
                hit_tri.coat_color = Vec3{hit_tri.coat_color.x * t.x,
                                          hit_tri.coat_color.y * t.y,
                                          hit_tri.coat_color.z * t.z};
              } else {
                hit_tri.base_color = Vec3{hit_tri.base_color.x * t.x,
                                          hit_tri.base_color.y * t.y,
                                          hit_tri.base_color.z * t.z};
              }
            }
          }
          {
            const UvSample s = lane(kUvLaneRough, kRtTexUvRoughness);
            if (hit_tri.rough_tex_id >= 0) {
              float r = SampleScalarTexAniso(
                  *textures, hit_tri.rough_tex_id, hit_tri.rough_ch, s.u, s.v,
                  s.have_fp, s.dudx, s.dvdx, s.dudy, s.dvdy, kMaxAniso,
                  hit_tri.rough_tex_scale, hit_tri.rough_tex_bias);
              if (std::isfinite(r)) hit_tri.roughness = ClampFloat(r, 0.0f, 1.0f);
            }
          }
          {
            const UvSample s = lane(kUvLaneMetal, kRtTexUvMetallic);
            if (hit_tri.metal_tex_id >= 0) {
              float m = SampleScalarTexAniso(
                  *textures, hit_tri.metal_tex_id, hit_tri.metal_ch, s.u, s.v,
                  s.have_fp, s.dudx, s.dvdx, s.dudy, s.dvdy, kMaxAniso,
                  hit_tri.metal_tex_scale, hit_tri.metal_tex_bias);
              if (std::isfinite(m)) hit_tri.metallic = ClampFloat(m, 0.0f, 1.0f);
            }
          }
          {
            const UvSample s = lane(kUvLaneEmissive, kRtTexUvEmissive);
            if (hit_tri.emission_tex_id >= 0 &&
                size_t(hit_tri.emission_tex_id) < textures->size()) {
              const Texture &et = (*textures)[size_t(hit_tri.emission_tex_id)];
              Vec3 e = s.have_fp ? et.sample_aniso(s.u, s.v, s.dudx, s.dvdx,
                                                   s.dudy, s.dvdy, kMaxAniso)
                                 : et.sample(s.u, s.v, 0.0f);
              e = et.apply_value_transform(e);
              hit_tri.emission = Vec3{hit_tri.emission.x * e.x,
                                      hit_tri.emission.y * e.y,
                                      hit_tri.emission.z * e.z};
            }
          }
          {
            const UvSample s = lane(kUvLaneSpecular, kRtTexUvSpecular);
            if (hit_tri.specular_tex_id >= 0 &&
                size_t(hit_tri.specular_tex_id) < textures->size()) {
              const Texture &st = (*textures)[size_t(hit_tri.specular_tex_id)];
              Vec3 v = s.have_fp ? st.sample_aniso(s.u, s.v, s.dudx, s.dvdx,
                                                   s.dudy, s.dvdy, kMaxAniso)
                                 : st.sample(s.u, s.v, 0.0f);
              v = st.apply_value_transform(v);
              hit_tri.specular_color = Vec3{hit_tri.specular_color.x * v.x,
                                            hit_tri.specular_color.y * v.y,
                                            hit_tri.specular_color.z * v.z};
            }
          }
          {
            const UvSample s = lane(kUvLaneOcc, kRtTexUvOcclusion);
            if (hit_tri.occ_tex_id >= 0) {
              float o = SampleScalarTexAniso(
                  *textures, hit_tri.occ_tex_id, hit_tri.occ_ch, s.u, s.v,
                  s.have_fp, s.dudx, s.dvdx, s.dudy, s.dvdy, kMaxAniso,
                  hit_tri.occ_tex_scale, hit_tri.occ_tex_bias);
              if (std::isfinite(o)) hit_tri.occlusion = ClampFloat(o, 0.0f, 1.0f);
            }
          }
          {
            const UvSample s = lane(kUvLaneOpacity, kRtTexUvOpacity);
            if (hit_tri.opacity_tex_id >= 0) {
              float a = SampleScalarTexAniso(
                  *textures, hit_tri.opacity_tex_id, hit_tri.opacity_ch, s.u,
                  s.v, s.have_fp, s.dudx, s.dvdx, s.dudy, s.dvdy, kMaxAniso,
                  hit_tri.opacity_tex_scale, hit_tri.opacity_tex_bias);
              if (std::isfinite(a)) hit_tri.opacity *= ClampFloat(a, 0.0f, 1.0f);
            }
          }
          {
            const UvSample s = lane(kUvLaneClearcoat, kRtTexUvCoatWeight);
            if (hit_tri.clearcoat_tex_id >= 0) {
              float cc = SampleScalarTexAniso(
                  *textures, hit_tri.clearcoat_tex_id, hit_tri.clearcoat_ch, s.u,
                  s.v, s.have_fp, s.dudx, s.dvdx, s.dudy, s.dvdy, kMaxAniso,
                  hit_tri.clearcoat_tex_scale, hit_tri.clearcoat_tex_bias);
              if (std::isfinite(cc))
                hit_tri.clearcoat = ClampFloat(cc, 0.0f, 1.0f);
            }
          }
          {
            const UvSample s = lane(kUvLaneClearcoatRough, kRtTexUvCoatRoughness);
            if (hit_tri.clearcoat_rough_tex_id >= 0) {
              float cr = SampleScalarTexAniso(
                  *textures, hit_tri.clearcoat_rough_tex_id,
                  hit_tri.clearcoat_rough_ch, s.u, s.v, s.have_fp, s.dudx,
                  s.dvdx, s.dudy, s.dvdy, kMaxAniso,
                  hit_tri.clearcoat_rough_tex_scale,
                  hit_tri.clearcoat_rough_tex_bias);
              if (std::isfinite(cr))
                hit_tri.clearcoat_roughness = ClampFloat(cr, 0.0f, 1.0f);
            }
          }
          {
            const UvSample s = lane(kUvLaneNormal, kRtTexUvNormal);
            // Storm's Neye AOV is the interpolated normal, before normal maps.
            if (hit_tri.normal_tex_id >= 0 &&
                !(opt.usdrecord_look && opt.aov == CaptureAov::EyeNormal) &&
                size_t(hit_tri.normal_tex_id) < textures->size()) {
              const Texture &nt = (*textures)[size_t(hit_tri.normal_tex_id)];
              Vec3 Nt = SampleTangentNormalAniso(nt, s.u, s.v, s.have_fp, s.dudx,
                                                 s.dvdx, s.dudy, s.dvdy,
                                                 kMaxAniso);
              hit_tri.n = PerturbNormalStorm(
                  hit_tri.p0, hit_tri.p1, hit_tri.p2, hit_tri.n, s.corners[0],
                  s.corners[1], s.corners[2], s.corners[3], s.corners[4],
                  s.corners[5], Nt);
            }
          }
        }
      }
      // inputs:opacityThreshold > 0: alpha cutout (binary mask, not blending).
      if (hit_tri.opacity_threshold > 0.0f)
        hit_tri.opacity =
            (hit_tri.opacity < hit_tri.opacity_threshold) ? 0.0f : 1.0f;
      InterpolateMaterialXGeomProps(geomprop_requests, tri_geomprops,
                                    tri_geomprops_valid, size_t(hit.prim_id),
                                    hit.u, hit.v,
                                    &materialx_geomprop_values);
      // Report the same normal-map-perturbed normal used for lighting.
      hit_shading_normal = hit_tri.n;
      tri_t = hit.t;
      tri_hit = true;
    }
  }
  if (tri_hit && hit_tri.tex_id_is_coat_color_fallback &&
      opt.material_shading != Options::MaterialShading::LightRtBsdf) {
    // Keep the legacy non-BSDF preview's historical coat-image fallback. The
    // BSDF path keeps the authored coat texture in its proper OpenPBR lobe.
    hit_tri.base_color = hit_tri.coat_color;
  }
  float best_t = tri_hit ? tri_t : camera.zfar;
  DirectHit direct_hit;
  IntersectDirectScene(direct, ray_org, ray_dir, camera.znear, best_t, &direct_hit);
  const bool cpu_materialx_path = opt.path_trace && opt.mtlx_runtime;
  const bool gathered_directly = indirect && !opt.light_double_count && !cpu_materialx_path;
  if (!tri_hit && !direct_hit.hit) {
    if (primary_hit_t) *primary_hit_t = camera.zfar;
    if (opt.aov == CaptureAov::Depth &&
        opt.aov_depth_mode == Options::AovDepthMode::Window)
      return Vec3{1, 1, 1};  // cleared window depth
    if (opt.aov != CaptureAov::Color) return Vec3{0, 0, 0};
    // UsdAppUtilsFrameRecorder (usdrecord) lets the DomeLight light the scene
    // but renders the camera background without it. -hideDome reproduces that
    // for the CPU/RT paths; indirect rays still see the environment so
    // reflections keep the dome radiance.
    if (!indirect && opt.hide_dome) return opt.bg;
    // An escaping BSDF bounce must not bring the ENVIRONMENT back with it: the
    // surface that spawned it already integrated the dome over this very lobe
    // (the split-sum IBL term, or the flat dome term), so returning it here
    // counts the dome twice. The background is a different thing -- a flat
    // backdrop that no IBL term accounts for -- so an indirect ray still returns
    // it, and a reflective surface still picks up the backdrop's tint.
    if (gathered_directly) return opt.bg;
    if (ibl && ibl->valid) {
      return Add(opt.bg, SampleEnv(ibl->env, EnvDir(*ibl, ray_dir)));
    }
    return lights.has_dome ? Add(opt.bg, lights.env_color) : opt.bg;
  }
  TriInfo tri;
  const lightusd::tydra::LightRtOpenPBRParams *tri_openpbr = nullptr;
  float hit_t = best_t;
  if (direct_hit.hit) {
    hit_t = direct_hit.t;
    tri.n = direct_hit.n;
    hit_geometric_normal = hit_shading_normal = direct_hit.n;
    tri.base_color = direct_hit.base_color;
    tri.emission = direct_hit.emission;
    tri.capture_prim_id = direct_hit.capture_prim_id;
    tri.capture_material_id = direct_hit.capture_material_id;
  } else {
    tri = hit_tri;
    tri_openpbr = hit_openpbr;
  }
  if (primary_hit_t) *primary_hit_t = hit_t;
  if (direct_hit.hit && direct_hit.unlit && opt.aov == CaptureAov::Color)
    return direct_hit.emission;  // Cycles splat: emission shader only
  // Storm data AOVs: a cut-out hole and a translucent UsdPreviewSurface
  // (opacity < 1, no opacityThreshold; drawn in the translucent pass) write
  // no depth, Neye or primId, so the AOV is whatever lies behind them.
  if (opt.usdrecord_look && tri_hit && !direct_hit.hit && depth < 8 &&
      (opt.aov == CaptureAov::Depth || opt.aov == CaptureAov::EyeNormal ||
       opt.aov == CaptureAov::PrimId || opt.aov == CaptureAov::MaterialId) &&
      (tri.opacity <= 0.0f ||
       (tri.is_preview_surface && tri.opacity < 0.999f &&
        tri.opacity_threshold <= 0.0f))) {
    const Vec3 hp = Add(ray_org, Mul(ray_dir, hit_t));
    const float mag = std::max(std::max(std::fabs(hp.x), std::fabs(hp.y)),
                               std::fabs(hp.z));
    const float eps = std::max(1.0e-4f, mag * 3.0e-6f);
    CameraFrame behind_camera = camera;
    behind_camera.znear = eps;
    behind_camera.zfar = std::max(0.0f, camera.zfar - hit_t - eps);
    req->pending = true;
    req->camera = behind_camera;
    req->org = Add(hp, Mul(ray_dir, eps));
    req->dir = ray_dir;
    req->rd = rd;
    req->depth = depth + 1;
    req->indirect = indirect;
    req->path_seed = path_seed;
    req->want_hit = true;
    req->hit_init = behind_camera.zfar;
    req->finish = [&opt, camera, behind_camera, ray_dir, hit_t, eps,
                   primary_hit_t](const Vec3 &child, float behind_t) {
      Vec3 behind = child;
      const bool behind_hit = behind_t < behind_camera.zfar;
      if (primary_hit_t)
        *primary_hit_t = behind_hit ? hit_t + eps + behind_t : camera.zfar;
      if (opt.aov == CaptureAov::Depth && behind_hit) {
        // Re-express the window/eye depth from the original camera.
        const float t = hit_t + eps + behind_t;
        const float cosine = camera.ortho ? 1.0f : Dot(ray_dir, camera.forward);
        const float z = t * cosine;
        float d = opt.aov_depth_mode == Options::AovDepthMode::Distance ? t : z;
        if (opt.aov_depth_mode == Options::AovDepthMode::Window) {
          const float n = camera.znear * cosine, f = camera.zfar * cosine;
          d = camera.ortho ? (z - n) / (f - n)
                           : f * (z - n) / ((f - n) * std::max(z, 1.0e-30f));
        }
        behind = Vec3{d, d, d};
      }
      return behind;
    };
    return Vec3{0.0f, 0.0f, 0.0f};
  }
  if (!IsMaterialXAov(opt.aov)) {
    if (opt.aov == CaptureAov::Depth) {
      float d = hit_t;
      if (opt.aov_depth_mode != Options::AovDepthMode::Distance) {
        // Planar eye depth; ortho rays are parallel to forward already.
        const float cosine = camera.ortho ? 1.0f : Dot(ray_dir, camera.forward);
        const float z = hit_t * cosine;
        d = z;
        if (opt.aov_depth_mode == Options::AovDepthMode::Window) {
          // RenderImage divides the clip range by this ray's cosine so it
          // clips planar depth; undo that to get the camera's planes back.
          const float n = camera.znear * cosine, f = camera.zfar * cosine;
          d = camera.ortho ? (z - n) / (f - n)
                           : f * (z - n) / ((f - n) * std::max(z, 1.0e-30f));
        }
      }
      return Vec3{d, d, d};
    }
    if (opt.aov == CaptureAov::WorldNormal) return Normalize(tri.n);
    if (opt.aov == CaptureAov::GeometricNormal)
      return Normalize(hit_geometric_normal);
    if (opt.aov == CaptureAov::ShadingNormal)
      return Normalize(hit_shading_normal);
    if (opt.aov == CaptureAov::EyeNormal) {
      Vec3 n = Normalize(hit_shading_normal);
      // Storm flips a doubleSided back face toward the viewer.
      if (opt.usdrecord_sidedness && tri.double_sided && Dot(n, ray_dir) > 0.0f)
        n = Mul(n, -1.0f);
      return StormNeye(Vec3{Dot(n, camera.right), Dot(n, camera.up),
                            -Dot(n, camera.forward)}, opt);
    }
    if (opt.aov == CaptureAov::PrimId) {
      const float id = float(tri.capture_prim_id);
      return Vec3{id, id, id};
    }
    if (opt.aov == CaptureAov::MaterialId) {
      const float id = float(tri.capture_material_id);
      return Vec3{id, id, id};
    }
  }
  VolumeTrace *const volume = g_volume_trace;
  const Vec3 p = Add(ray_org, Mul(ray_dir, hit_t));
  // MaterialX-runtime material of this hit (~10 KB): on the heap, and only
  // when the runtime evaluates one, to keep ShadeLevel's frame small.
  std::unique_ptr<lightusd::tydra::LightRtOpenPBRParams> dynamic_openpbr_storage;
  if (opt.mtlx_runtime && tri_hit) {
    dynamic_openpbr_storage =
        std::make_unique<lightusd::tydra::LightRtOpenPBRParams>();
    lightusd::tydra::LightRtOpenPBRParams &dynamic_openpbr =
        *dynamic_openpbr_storage;
    lusdview::MaterialXSurfaceContext context;
    context.geomprops = &materialx_geomprop_values;
    if (materialx_hit.has_uv) {
      context.uv[0] = materialx_hit.uv[0];
      context.uv[1] = materialx_hit.uv[1];
      context.uv_dx[0] = materialx_hit.uv_dx[0];
      context.uv_dx[1] = materialx_hit.uv_dx[1];
      context.uv_dy[0] = materialx_hit.uv_dy[0];
      context.uv_dy[1] = materialx_hit.uv_dy[1];
      context.has_uv_derivatives = materialx_hit.has_uv_derivatives;
      context.has_uv1 = materialx_hit.has_uv1;
      context.uv1[0] = materialx_hit.uv1[0];
      context.uv1[1] = materialx_hit.uv1[1];
      context.uv1_dx[0] = materialx_hit.uv1_dx[0];
      context.uv1_dx[1] = materialx_hit.uv1_dx[1];
      context.uv1_dy[0] = materialx_hit.uv1_dy[0];
      context.uv1_dy[1] = materialx_hit.uv1_dy[1];
      context.dpdu[0] = materialx_hit.dpdu.x;
      context.dpdu[1] = materialx_hit.dpdu.y;
      context.dpdu[2] = materialx_hit.dpdu.z;
      context.dpdv[0] = materialx_hit.dpdv.x;
      context.dpdv[1] = materialx_hit.dpdv.y;
      context.dpdv[2] = materialx_hit.dpdv.z;
    }
    context.position[0] = p.x;
    context.position[1] = p.y;
    context.position[2] = p.z;
    const Vec3 runtime_normal = Normalize(tri.n);
    context.shading_normal[0] = runtime_normal.x;
    context.shading_normal[1] = runtime_normal.y;
    context.shading_normal[2] = runtime_normal.z;
    context.geometric_normal[0] = hit_geometric_normal.x;
    context.geometric_normal[1] = hit_geometric_normal.y;
    context.geometric_normal[2] = hit_geometric_normal.z;
    const Vec3 runtime_view = Normalize(Mul(ray_dir, -1.0f));
    context.view_direction[0] = runtime_view.x;
    context.view_direction[1] = runtime_view.y;
    context.view_direction[2] = runtime_view.z;
    std::string eval_error;
    if (opt.aov == CaptureAov::MaterialXNode) {
      lusdview::MaterialXNodeValue value;
      if (!lusdview::EvaluateMaterialXNodeRuntimeAt(
              opt.mtlx_runtime.get(), context, opt.mtlx_aov_node.c_str(),
              &value, &eval_error)) {
        static std::atomic<bool> reported{false};
        if (!reported.exchange(true, std::memory_order_relaxed))
          std::cerr << "MaterialX node AOV evaluation failed: " << eval_error
                    << "\n";
        if (materialx_error) materialx_error->store(true, std::memory_order_relaxed);
        return Vec3{0.0f, 0.0f, 0.0f};
      }
      return Vec3{value.rgb[0], value.rgb[1], value.rgb[2]};
    }
    if (lusdview::EvaluateMaterialXSurfaceRuntimeAt(
            opt.mtlx_runtime.get(), context, &dynamic_openpbr, &eval_error)) {
      tri_openpbr = &dynamic_openpbr;
      tri.base_color = Vec3{dynamic_openpbr.baseColor[0],
                            dynamic_openpbr.baseColor[1],
                            dynamic_openpbr.baseColor[2]};
      tri.coat_color = Vec3{dynamic_openpbr.coatColor[0],
                            dynamic_openpbr.coatColor[1],
                            dynamic_openpbr.coatColor[2]};
      // TriInfo::roughness feeds the specular lobe. Keep diffuse roughness in
      // the OpenPBR parameter block; copying it here discards MaterialX
      // standard_surface's specular_roughness (including its texture map).
      tri.roughness = dynamic_openpbr.specularRoughness;
      tri.metallic = dynamic_openpbr.metalness;
      tri.clearcoat = dynamic_openpbr.coatWeight;
      tri.clearcoat_roughness = dynamic_openpbr.coatRoughness;
      tri.ior = dynamic_openpbr.specularIor;
      tri.emission = Vec3{dynamic_openpbr.emissionColor[0] * dynamic_openpbr.emission,
                          dynamic_openpbr.emissionColor[1] * dynamic_openpbr.emission,
                          dynamic_openpbr.emissionColor[2] * dynamic_openpbr.emission};
      tri.opacity = dynamic_openpbr.opacity;
      const Vec3 evaluated_normal{dynamic_openpbr.normal[0],
                                  dynamic_openpbr.normal[1],
                                  dynamic_openpbr.normal[2]};
      if (Length(evaluated_normal) > 1.0e-12f) {
        tri.n = Normalize(evaluated_normal);
        hit_shading_normal = tri.n;
      }
    } else {
      static std::atomic<bool> reported{false};
      if (!reported.exchange(true, std::memory_order_relaxed)) {
        std::cerr << "MaterialX hit evaluation failed: " << eval_error << "\n";
      }
      if (materialx_error) materialx_error->store(true, std::memory_order_relaxed);
      return Vec3{0.0f,0.0f,0.0f};
    }
  }
  if (opt.aov == CaptureAov::MaterialXDiffuseWeight ||
      opt.aov == CaptureAov::MaterialXSpecularWeight ||
      opt.aov == CaptureAov::MaterialXCoatWeight ||
      opt.aov == CaptureAov::MaterialXTransmissionWeight) {
    if (!tri_openpbr) return Vec3{0.0f, 0.0f, 0.0f};
    return MaterialXLobeWeightAov(tri, tri_openpbr, opt.aov);
  }
  if (cpu_materialx_path && tri_hit && tri_openpbr) {
    // A separate deterministic PCG stream is derived for each path vertex.
    // The validation scene has a uniform environment; BSDF sampling alone is
    // unbiased there and avoids double counting the preview's split-sum IBL.
    pcg32 rng;
    pcg32_seed(&rng, path_seed, Mix64(path_seed ^ 0xd1b54a32d192ed03ULL));
    const unsigned max_depth=std::max(1u,std::min(opt.path_trace_max_depth,64u));
    const float mag=std::max(std::max(std::fabs(p.x),std::fabs(p.y)),std::fabs(p.z));
    const float eps=std::max(1.0e-4f,mag*3.0e-6f);
    const float opacity=std::clamp(tri.opacity,0.0f,1.0f);
    if (opacity<1.0f && pcg32_f(&rng)>=opacity) {
      if (static_cast<unsigned>(depth)>=max_depth) return Vec3{0.0f,0.0f,0.0f};
      CameraFrame next_camera=camera; next_camera.znear=eps;
      req->pending=true;
      req->camera=next_camera;
      req->org=Add(p,Mul(ray_dir,eps));
      req->dir=ray_dir;
      req->rd=RayDiff{};
      req->depth=depth+1;
      req->indirect=true;
      req->path_seed=Mix64(rng.state);
      req->want_hit=false;
      req->finish=[](const Vec3 &child, float) { return child; };
      return Vec3{0.0f,0.0f,0.0f};
    }
    if (static_cast<unsigned>(depth)>=max_depth) return tri.emission;
    const Vec3 view=Normalize(Mul(ray_dir,-1.0f));
    BsdfSample sample{};
    VolumeMedium medium{};
    if (!SampleMaterialXVertex(tri,tri_openpbr,view,&rng,&sample,&medium))
      return tri.emission;
    Vec3 throughput=FromMtlxV3(sample.throughput);
    if (!FiniteColor(throughput)) return tri.emission;
    const unsigned rr_depth=std::min(opt.path_trace_rr_depth,max_depth);
    if (static_cast<unsigned>(depth+1)<max_depth &&
        static_cast<unsigned>(depth+1)>=rr_depth) {
      const float survival=std::clamp(std::max({throughput.x,throughput.y,throughput.z}),0.05f,0.95f);
      if (pcg32_f(&rng)>=survival) return tri.emission;
      throughput=Mul(throughput,1.0f/survival);
    }
    Vec3 wi=Normalize(FromMtlxV3(sample.wi));
    if (!FiniteColor(wi) || Length(wi)<=0.0f) return tri.emission;
    CameraFrame next_camera=camera; next_camera.znear=eps;
    req->pending=true;
    req->camera=next_camera;
    req->org=Add(p,Mul(wi,eps));
    req->dir=wi;
    req->rd=RayDiff{};
    req->depth=depth+1;
    req->indirect=true;
    req->path_seed=Mix64(rng.state);
    req->want_hit=true;
    req->hit_init=next_camera.zfar;
    req->inside=sample.transmission && sample.crossed && Dot(hit_geometric_normal, wi)<0.0f;
    if (!sample.transmission && tri_openpbr->transmission>0.0f && !tri_openpbr->geometryThinWalled &&
        Dot(hit_geometric_normal, wi)<0.0f) req->inside=true;  // reflected inside glass
    req->finish=[emission=tri.emission, throughput, medium,
                 crossed=sample.transmission && sample.crossed && (!volume || req->inside),
                 zfar=next_camera.zfar](const Vec3 &child, float next_hit) {
      Vec3 incoming=child;
      if (crossed && next_hit<zfar) {
        incoming.x*=std::exp(-medium.sigma_t.x*next_hit);
        incoming.y*=std::exp(-medium.sigma_t.y*next_hit);
        incoming.z*=std::exp(-medium.sigma_t.z*next_hit);
      }
      return FiniteColor(incoming) ? Add(emission,Mul(throughput,incoming)) : emission;
    };
    return Vec3{0.0f,0.0f,0.0f};
  }
  // primvars:displayOpacity < 1: see-through. Blend the surface shade with what
  // lies behind it (continuation ray; bounded recursion). Opaque hits (default
  // opacity 1.0) return `col` unchanged, so opaque renders are byte-identical.
  auto apply_opacity = [&](const Vec3 &col) -> Vec3 {
    if (tri.opacity >= 0.999f) return col;
    if (depth >= (opt.diagnostic_emission ? 15 : 4)) {
      if (opt.diagnostic_emission && diagnostic_exhausted)
        diagnostic_exhausted->store(true, std::memory_order_relaxed);
      return col;
    }
    const float a = std::max(0.0f, tri.opacity);
    const float mag = std::max(std::max(std::fabs(p.x), std::fabs(p.y)),
                               std::fabs(p.z));
    const float eps = std::max(1.0e-4f, mag * 3.0e-6f);
    const Vec3 behind_org = Add(p, Mul(ray_dir, eps));
    CameraFrame behind_camera = camera;
    behind_camera.znear = eps;
    behind_camera.zfar = std::max(0.0f, camera.zfar - hit_t - eps);
    // A fully cut-out hit (opacityThreshold) is not coverage: the primary hit
    // is whatever lies behind it, so alpha and MSAA see through the hole.
    const bool cut = a <= 0.0f && primary_hit_t;
    req->pending = true;
    req->camera = behind_camera;
    req->org = behind_org;
    req->dir = ray_dir;
    req->rd = rd;
    req->depth = depth + 1;
    req->indirect = indirect;
    req->path_seed = path_seed;
    req->want_hit = cut;
    req->hit_init = behind_camera.zfar;
    req->finish = [col, a, cut, primary_hit_t, hit_t, eps,
                   behind_zfar = behind_camera.zfar,
                   camera_zfar = camera.zfar](const Vec3 &behind, float behind_t) {
      if (cut)
        *primary_hit_t = behind_t < behind_zfar ? hit_t + eps + behind_t
                                                : camera_zfar;
      return Add(Mul(col, a), Mul(behind, 1.0f - a));
    };
    return Vec3{0.0f, 0.0f, 0.0f};  // replaced by req->finish
  };
  // Apply `post` to apply_opacity's result, now or (when it requested the
  // continuation ray) once that ray's result is known.
  auto after_opacity = [&](const Vec3 &blended, auto post) -> Vec3 {
    if (!req->pending) return post(blended);
    req->finish = [inner = std::move(req->finish), post](const Vec3 &child,
                                                         float child_hit) {
      return post(inner(child, child_hit));
    };
    return Vec3{0.0f, 0.0f, 0.0f};
  };
  if (opt.diagnostic_emission) {
    Vec3 diagnostic = tri.emission;
    if (opt.diagnostic_material != MaterialDiagnostic::None) {
      const float value = opt.diagnostic_material == MaterialDiagnostic::Roughness
          ? tri.roughness : tri.metallic;
      diagnostic = Vec3{value, value, value};
    }
    // Transparent PreviewSurface retains emission at full weight. Presence
    // attenuates it, while cutout masks both modes identically.
    const bool keep_emission =
        !tri.opacity_presence && tri.opacity_threshold <= 0.0f;
    const Vec3 extra = Mul(diagnostic, 1.0f - std::clamp(tri.opacity, 0.0f, 1.0f));
    return after_opacity(apply_opacity(diagnostic),
                         [keep_emission, extra](const Vec3 &blended) {
                           return keep_emission ? Add(blended, extra) : blended;
                         });
  }
  // Converted particle previews bake surface color rather than illumination.
  // Keep their camera light independent of the original scene's light powers.
  if(opt.scene_preview_albedo && direct_hit.hit) {
    return Mul(tri.base_color,.25f+.75f*std::abs(Dot(Normalize(tri.n),Normalize(ray_dir))));
  }
  // Occlusion against whichever acceleration structure is active.
  auto occluded = [&](const Vec3 &op, const Vec3 &on, const Vec3 &ol,
                      float omax) -> bool {
    return (tlas ? OccludedTLAS(tlas, op, on, ol, omax)
                 : Occluded(scene, tris, op, on, ol, omax, direct,
                            opt.purpose_mask, triangle_chunks)) ||
           OccludedGsplat(direct, op, on, ol, omax);
  };
  float surface_share = 1.0f;
  Vec3 subsurface_light{};
  // Surface-only copy of a subsurface material (heap, subsurface hits only).
  std::unique_ptr<lightusd::tydra::LightRtOpenPBRParams> surface_only;
  if (subsurface_boundaries && tri_openpbr && tri_openpbr->subsurface > 0.0f) {
    const auto boundary = subsurface_boundaries->meshes.find(boundary_key);
    const bool entering = Dot(hit_geometric_normal, ray_dir) < 0.0f;
    const bool supported = tri.opacity == 1.0f &&
                           SupportsSubsurfaceWalk(*tri_openpbr) &&
                           boundary != subsurface_boundaries->meshes.end();
    if (entering && supported) {
      const float correction = Dot(Sub(tri.p0, p), hit_geometric_normal) /
                               Dot(ray_dir, hit_geometric_normal);
      const Vec3 entry = Add(p, Mul(ray_dir, correction));
      subsurface_light = WalkSubsurface(boundary->second.get(), *tri_openpbr,
          lights, ibl, entry, ray_dir, Mix64(path_seed ^ uint64_t(depth)),
          opt.shadows, [&](const Vec3 &op, const Vec3 &on, const Vec3 &ol, float omax) {
            return occluded(op, on, ol, omax) || VolumeBlocks(op, ol, omax);
          });
      surface_share = 1.0f - tri_openpbr->subsurface;
      surface_only =
          std::make_unique<lightusd::tydra::LightRtOpenPBRParams>(*tri_openpbr);
      surface_only->subsurface = 0.0f;
      tri_openpbr = surface_only.get();
      if (surface_share == 0.0f) return subsurface_light;
    } else if (!supported &&
               !subsurface_boundaries->warned.exchange(true, std::memory_order_relaxed)) {
      std::cerr << "CPU subsurface random walk: unsupported material or boundary; "
                   "using surface shading for affected hits.\n";
    }
  }
  Vec3 n = tri.n;
  // usdrecord/Storm turn the normal toward the viewer only on doubleSided
  // surfaces; a single-sided surface seen from behind keeps its normal.
  if (Dot(n, ray_dir) > 0.0f && (!opt.usdrecord_sidedness || tri.double_sided)) {
    n = Mul(n, -1.0f);
  }
  Vec3 view = Normalize(Mul(ray_dir, -1.0f));
  if ((opt.reference_camera_light || opt.reference_camera_light_add) &&
      tri.fallback_material != FallbackMaterial::None) {
    // FrameRecorder supplies Hydra's fallback simple material for meshes
    // without a binding. Its ambient and Blinn-Phong highlights are neutral.
    const Vec3 wi = Normalize(Sub(camera.origin, p));
    const Vec3 half_vector = Normalize(Sub(wi, camera.forward));
    const float diffuse = std::max(0.0f, Dot(n, wi));
    const float specular =
        0.1f * std::pow(std::max(0.0f, Dot(n, half_vector)), 32.0f);
    // Constant term: UsdAppUtilsFrameRecorder sets scene ambient 0.01 and the
    // camera light's ambient 0.01 against the material ambient 0.2, so Storm
    // adds 0.2 * (0.01 + 0.01) = 0.004. An explicit -ambient keeps the old scale.
    const float fill =
        specular + (opt.ambient_explicit ? 0.4f * opt.ambient : 0.004f);
    const Vec3 base = tri.fallback_material == FallbackMaterial::DefaultColor
                          ? Vec3{0.5f, 0.5f, 0.5f} : tri.base_color;
    Vec3 lit = Add(Mul(base, diffuse), Vec3{fill, fill, fill});
    if (opt.reference_camera_light_add) {
      // Authored lights through Storm's simpleLighting (integrateLightsDefault
      // + simpleLighting): Lambert and Blinn-Phong (shininess 32, material
      // specular 0.1, directional viewer) both scaled by 1/pi, unshadowed.
      const Vec3 viewer = Mul(camera.forward, -1.0f);
      // RenderImage appends the camera light last; it is modelled above.
      const size_t scene_count = lights.finite.empty() ? 0 : lights.finite.size() - 1;
      for (size_t li = 0; li < scene_count; ++li) {
        const PreviewLight &light = lights.finite[li];
        Vec3 l;
        Vec3 e = light.radiance;
        if (light.kind == PreviewLight::Kind::Distant) {
          l = Normalize(Mul(light.direction, -1.0f));
        } else {
          const Vec3 d = Sub(light.position, p);
          const float dist = Length(d);
          if (dist <= 1.0e-6f) continue;
          l = Mul(d, 1.0f / dist);
          if (!light.constant_attenuation)
            e = Mul(e, 1.0f / std::max(1.0e-4f, dist * dist));
          if (light.storm_spot) {
            const float att = StormSpotAttenuation(light, l);
            if (att <= 0.0f) continue;
            e = Mul(e, att);
          }
        }
        const float ndotl = std::max(0.0f, Dot(n, l));
        const float ndoth =
            std::max(0.0f, Dot(n, Normalize(Add(l, viewer))));
        const float spec = 0.1f * std::pow(ndoth, 32.0f);
        const Vec3 response = Add(Mul(base, ndotl), Vec3{spec, spec, spec});
        lit = Add(lit, Mul(Mul(response, e), 1.0f / MTLX_PI));
      }
      // DomeLight: irradiance (the dome radiance for a constant dome) times
      // the material diffuse, plus the dome GlfSimpleLight's default ambient
      // (0.2, never overridden for domes) times the material ambient (0.2).
      const bool dome = (ibl && ibl->valid) || lights.has_dome;
      if (ibl && ibl->valid)
        lit = Add(lit, Mul(base, SampleEnvBilinear(ibl->diffuse, EnvDir(*ibl, n))));
      else if (lights.has_dome)
        lit = Add(lit, Mul(base, lights.env_color));
      if (dome) lit = Add(lit, Vec3{0.04f, 0.04f, 0.04f});
    }
    return apply_opacity(lit);
  }
  // UsdPreviewSurface opacityMode. "transparent" (the default) reduces only the
  // diffuse/subsurface contribution and alpha-blends that part with what lies
  // behind, while the specular stays at full weight; "presence"/cutout keep the
  // whole-shade coverage blend. Track the diffuse sum separately for that split.
  const bool transparent_opacity =
      !tri.opacity_presence && tri.opacity_threshold <= 0.0f;
  Vec3 c_diffuse{0.0f, 0.0f, 0.0f};
  // Occlusion (AO) modulates the indirect/ambient response, not self-emission.
  // An indirect bounce that lands on an analytic mesh light must not pick up its
  // emission: the shading point it came from already received that light through
  // the direct-lighting term (eval_light over LightCache::mesh).
  const Vec3 emitted = (gathered_directly && tri.area_light)
                           ? Vec3{0.0f, 0.0f, 0.0f}
                           : tri.emission;
  const Vec3 ambient_diffuse =
      Mul(tri.base_color, opt.ambient * tri.occlusion);
  // Among path-traced volumes a bounce ray brings all the light that is not
  // sampled, the dome's included: the prefiltered dome below knows no volumes.
  const bool volume_bounce =
      volume && opt.material_shading == Options::MaterialShading::LightRtBsdf &&
      !(opt.reference_camera_light_add && tri.is_preview_surface) && !opt.usdrecord_look &&
      static_cast<unsigned>(depth + 1) < std::max(1u, std::min(opt.path_trace_max_depth, 64u));
  Vec3 c = Add(ambient_diffuse, emitted);
  c_diffuse = Add(c_diffuse, ambient_diffuse);
  // Storm: an untextured DomeLight lights only the fallback material.
  const bool storm_skip_dome = opt.usdrecord_look && tri.is_preview_surface &&
                               !(ibl && ibl->valid && ibl->textured);
  if (ibl && ibl->valid && !storm_skip_dome && !volume_bounce) {
    // The block below reads the same OpenPBRParams up to four times; build it
    // once, in the per-thread scratch (no shading recursion inside the block).
    auto ibl_params = [&]() -> const OpenPBRParams & {
      if (!ibl_params_ptr) {
        OpenPBRParams &scratch = IblScratchParams();
        FillOpenPBRParams(&scratch, tri, n, tri_openpbr);
        ibl_params_ptr = &scratch;
      }
      return *ibl_params_ptr;
    };
    Vec3 diffuse = SampleEnvBilinear(ibl->diffuse, EnvDir(*ibl, n));
    float ndotv = std::max(0.0f, Dot(n, view));
    // F0 (normal-incidence reflectance): specular workflow uses specularColor
    // directly; metallic workflow lerps the dielectric F0 (from IOR; ior 1.5 ->
    // 0.04) toward the base color by metalness. The specular workflow ignores
    // metallic, so its diffuse weight isn't dimmed by it.
    Vec3 f0;
    float kd_metal;
    float specular_f90 = 1.0f;
    float specular_roughness = tri.roughness;
    if (tri.use_specular_workflow && !(opt.material_shading == Options::MaterialShading::LightRtBsdf &&
        tri_openpbr && (tri_openpbr->conductorLobeCount > 0 || tri_openpbr->specularLobeCount > 0))) {
      f0 = tri.specular_color;
      kd_metal = 0.0f;
    } else if (opt.material_shading == Options::MaterialShading::LightRtBsdf &&
               tri_openpbr) {
      // The LightRT BSDF path carries the complete MaterialX/OpenPBR parameters.
      // Keep the split-sum environment specular consistent with that material:
      // the legacy TriInfo values do not include specular_weight, and its
      // roughness is diffuse roughness for MaterialX surfaces.
      const OpenPBRParams &pbr = ibl_params();
      float dielectric_f0 = (pbr.specular_ior - 1.0f) /
                            (pbr.specular_ior + 1.0f);
      dielectric_f0 = dielectric_f0 * dielectric_f0 * pbr.specular_weight;
      const Vec3 dielectric_f0_color{
          dielectric_f0 * pbr.specular_color.x,
          dielectric_f0 * pbr.specular_color.y,
          dielectric_f0 * pbr.specular_color.z};
      const Vec3 base = Mul(FromMtlxV3(pbr.base_color), pbr.base_weight);
      const float metal = pbr.conductor_lobe_count > 0 ? 0.0f : pbr.metalness;
      f0 = pbr.specular_lobe_count > 0 ? Vec3{0.0f, 0.0f, 0.0f} : Lerp(dielectric_f0_color, base, metal);
      kd_metal = 0.0f;
      specular_f90 = pbr.specular_lobe_count > 0 ? 0.0f : std::clamp(pbr.specular_weight, 0.0f, 1.0f);
      specular_roughness = pbr.specular_roughness;
    } else {
      // ior 1.5 (the default) -> exactly 0.04f, matching the prior fixed constant
      // bit-for-bit; only an authored non-default IOR takes the derived path.
      float df0 = 0.04f;
      if (tri.ior != 1.5f) {
        df0 = (tri.ior - 1.0f) / (tri.ior + 1.0f);
        df0 *= df0;
      }
      f0 = Lerp(Vec3{df0, df0, df0}, tri.base_color, tri.metallic);
      kd_metal = tri.metallic;
    }
    Vec3 refl = Reflect(Mul(view, -1.0f), n);
    Vec3 env_refl = EnvDir(*ibl, refl);  // reflection in the dome's frame
    Vec3 spec_env = SampleIblMip(ibl->prefiltered, env_refl,
                                 specular_roughness);
    float brdf_a = 1.0f;
    float brdf_b = 0.0f;
    SampleBrdfLut(*ibl, ndotv, specular_roughness, &brdf_a, &brdf_b);
    // Both modes use the bounded split-sum for environment specular (see
    // EvalIblSpecularSplitSum). f0 already reflects the OpenPBR reflectance in
    // bsdf mode, so this stays material-correct.
    Vec3 spec = EvalIblSpecularSplitSum(spec_env, f0, brdf_a, brdf_b * specular_f90);
    if (opt.material_shading == Options::MaterialShading::LightRtBsdf && tri_openpbr) {
      const OpenPBRParams &pbr = ibl_params();
      for (int i = 0; i < pbr.conductor_lobe_count; ++i) {
        const MtlxConductorLobe &lobe = pbr.conductor_lobes[i];
        const v3 one = v3_splat(1.0f), em = v3_sub(lobe.ior, one), ep = v3_add(lobe.ior, one);
        const v3 k2 = v3_mul(lobe.extinction, lobe.extinction);
        const v3 num = v3_add(v3_mul(em, em), k2), den = v3_add(v3_mul(ep, ep), k2);
        Vec3 cf0{num.x / std::max(den.x, 1.0e-6f), num.y / std::max(den.y, 1.0e-6f),
                       num.z / std::max(den.z, 1.0e-6f)};
        // Split-sum preview uses Schlick F0 and filtered environment; it is an
        // approximation to the full conductor Fresnel and compensation model.
        const float ax = std::clamp(lobe.roughness, 0.0f, 1.0f);
        const float ay = std::clamp(lobe.roughness_y, 0.0f, 1.0f);
        const float rough = std::sqrt(std::sqrt(ax * ay));
        Vec3 lobe_n = FromMtlxV3(lobe.normal);
        const float lobe_normal_length = Length(lobe_n);
        if (!std::isfinite(lobe_n.x) || !std::isfinite(lobe_n.y) ||
            !std::isfinite(lobe_n.z) || !std::isfinite(lobe_normal_length) ||
            lobe_normal_length < 1.0e-6f) lobe_n = n;
        else lobe_n = Mul(lobe_n, 1.0f / lobe_normal_length);
        if (Dot(lobe_n, view) < 0.0f) lobe_n = Mul(lobe_n, -1.0f);
        const float lobe_ndotv = std::max(0.0f, Dot(lobe_n, view));
        // Reflecting the view before the microfacet reflection sends the
        // mirror direction back towards the original view for retroreflection.
        const Vec3 lobe_refl = EnvDir(*ibl, lobe.retroreflective
            ? view : Reflect(Mul(view, -1.0f), lobe_n));
        const Vec3 env = SampleIblMip(ibl->prefiltered, lobe_refl, rough);
        float a = 1.0f, b = 0.0f;
        SampleBrdfLut(*ibl, lobe_ndotv, rough, &a, &b);
        Vec3 response = EvalIblSpecularSplitSum(env, cf0, a, b);
        if (lobe.thinfilm_thickness > 0.0f && std::isfinite(lobe.thinfilm_thickness) &&
            std::isfinite(lobe.thinfilm_ior)) {
          const v3 f0film = bsdf_materialx_conductor_film_fresnel(
              1.0f, lobe.ior, lobe.extinction, lobe.thinfilm_thickness, lobe.thinfilm_ior);
          const v3 fview = bsdf_materialx_conductor_film_fresnel(
              lobe_ndotv, lobe.ior, lobe.extinction, lobe.thinfilm_thickness, lobe.thinfilm_ior);
          // Like the reference's Airy directional-albedo approximation, blend
          // mirror Fresnel with a rough response; the environment LUT and mip
          // remain a rotationally averaged split-sum approximation.
          response = Lerp(Mul(env, FromMtlxV3(fview)),
                          EvalIblSpecularSplitSum(env, FromMtlxV3(f0film), a, b), rough);
        }
        const Vec3 tint{lobe.weight_color.x, lobe.weight_color.y, lobe.weight_color.z};
        spec = Add(spec, Mul(Mul(response, tint), lobe.weight));
      }
    }
    if (opt.material_shading == Options::MaterialShading::LightRtBsdf && tri_openpbr) {
      const OpenPBRParams &pbr = ibl_params();
      for (int i=0; i<pbr.specular_lobe_count; ++i) {
        const MtlxSpecularLobe &lobe=pbr.specular_lobes[i];
        const MtlxConductorLobe &frame=lobe.frame;
        Vec3 ln=FromMtlxV3(frame.normal);
        const float len=Length(ln);
        if (!std::isfinite(ln.x) || !std::isfinite(ln.y) || !std::isfinite(ln.z) ||
            !std::isfinite(len) || len<1.0e-6f) ln=n;
        else ln=Mul(ln,1.0f/len);
        if (Dot(ln,view)<0.0f) ln=Mul(ln,-1.0f);
        const float nv=std::max(0.0f,Dot(ln,view));
        const float ax=std::isfinite(frame.roughness) ? std::clamp(frame.roughness,0.0f,1.0f) : 1.0f;
        const float ay=std::isfinite(frame.roughness_y) ? std::clamp(frame.roughness_y,0.0f,1.0f) : 1.0f;
        const float rough=std::sqrt(std::sqrt(ax*ay));
        const Vec3 direction=EnvDir(*ibl,frame.retroreflective ? view : Reflect(Mul(view,-1.0f),ln));
        const Vec3 env=SampleIblMip(ibl->prefiltered,direction,rough);
        float a=1.0f,b=0.0f; SampleBrdfLut(*ibl,nv,rough,&a,&b);
        const Vec3 lobe_f0=FromMtlxV3(bsdf_materialx_specular_fresnel(&lobe,1.0f));
        const Vec3 fv=FromMtlxV3(bsdf_materialx_specular_fresnel(&lobe,nv));
        const Vec3 f90=(lobe.model==MTLX_SPECULAR_SCHLICK && frame.thinfilm_thickness<=0.0f)
            ? Vec3{std::max(0.0f,lobe.color90.x),std::max(0.0f,lobe.color90.y),std::max(0.0f,lobe.color90.z)}
            : Vec3{1.0f,1.0f,1.0f};
        Vec3 response=Mul(env,Add(Mul(lobe_f0,a),Mul(f90,b)));
        if (frame.thinfilm_thickness>0.0f || lobe.model==MTLX_SPECULAR_SCHLICK)
          response=Lerp(Mul(env,fv),response,rough);
        Vec3 tint=FromMtlxV3(frame.weight_color);
        if (lobe.model==MTLX_SPECULAR_DIELECTRIC)
          tint=Mul(tint,Vec3{std::max(0.0f,lobe.tint.x),std::max(0.0f,lobe.tint.y),std::max(0.0f,lobe.tint.z)});
        spec=Add(spec,Mul(Mul(response,tint),frame.weight));
      }
    }
    if (opt.material_shading == Options::MaterialShading::LightRtBsdf &&
        tri_openpbr) {
      // Filter the substrate with the coat's directional throughput, then add
      // the coat's own dielectric reflection with its own environment mip.
      // MaterialX uses coat_color to tint the substrate under a neutral coat.
      const OpenPBRParams &pbr = ibl_params();
      const float coat_weight = std::clamp(pbr.coat_weight, 0.0f, 1.0f);
      if (coat_weight > 0.0f) {
        const float coat_ior = std::isfinite(pbr.coat_ior) && pbr.coat_ior > 0.0f
                                   ? pbr.coat_ior : 1.5f;
        const float f = (coat_ior - 1.0f) / (coat_ior + 1.0f);
        const float roughness = std::isfinite(pbr.coat_roughness)
                                    ? std::clamp(pbr.coat_roughness, 0.02f, 1.0f)
                                    : 1.0f;
        float a = 1.0f, b = 0.0f;
        SampleBrdfLut(*ibl, ndotv, roughness, &a, &b);
        const float coat_reflection = coat_weight * std::clamp(f * f * a + b, 0.0f, 1.0f);
        const Vec3 coat_tint = Lerp(Vec3{1.0f, 1.0f, 1.0f}, FromMtlxV3(pbr.coat_color), coat_weight);
        const Vec3 coat_env = SampleIblMip(ibl->prefiltered, env_refl, roughness);
        spec = Add(Mul(Mul(spec, coat_tint), 1.0f - coat_reflection),
                   Mul(coat_env, coat_reflection));
      }
    }
    Vec3 kd = Mul(Vec3{1.0f - f0.x, 1.0f - f0.y, 1.0f - f0.z},
                  1.0f - kd_metal);
    // Storm's UsdPreviewSurface dome diffuse is diffuseColor * (1 - metallic)
    // * (1 - F0) * irradiance: for the dome, previewSurface.glslfx takes the
    // light at the eye, so EdotH = 1 and its Fresnel factor is 0 (no grazing
    // falloff, unlike the BSDF diffuse lobe).
    const bool storm_preview_diffuse =
        opt.usdrecord_look && tri.is_preview_surface;
    if (storm_preview_diffuse) {
      // previewSurface.glslfx evaluateIndirectLighting: metallic workflow
      // F0 = mix(R^2, diffuseColor, metallic), d *= 1 - metallic; specular
      // workflow F0 = specularColor. Then d *= 1 - F0.
      float r = (1.0f - tri.ior) / (1.0f + tri.ior);
      r *= r;
      const Vec3 sf0 = tri.use_specular_workflow
                           ? tri.specular_color
                           : Lerp(Vec3{r, r, r}, tri.base_color, tri.metallic);
      const float metal = tri.use_specular_workflow ? 0.0f : tri.metallic;
      kd = Mul(Vec3{1.0f - sf0.x, 1.0f - sf0.y, 1.0f - sf0.z}, 1.0f - metal);
    }
    Vec3 diff =
        opt.material_shading == Options::MaterialShading::LightRtBsdf &&
                !storm_preview_diffuse
            ? EvalMaterialIblDiffuse(tri, n, view, diffuse, opt, tri_openpbr)
            : Mul(Mul(Mul(tri.base_color, diffuse), kd), tri.occlusion);
    c_diffuse = Add(c_diffuse, diff);
    c = Add(c, Add(diff, spec));
    if (opt.material_shading == Options::MaterialShading::LightRtBsdf)
      c = Add(c, EvalMaterialIblSheen(tri, n, view, diffuse, tri_openpbr));
    // Clearcoat: a thin dielectric coat (F0=0.04) reflecting the environment with
    // its own (usually low) roughness, layered on top and weighted by the coat
    // amount. Skipped entirely when clearcoat==0 (byte-identical default).
    if (opt.material_shading != Options::MaterialShading::LightRtBsdf &&
        tri.clearcoat > 0.0f) {
      Vec3 cc_env =
          SampleIblMip(ibl->prefiltered, env_refl, tri.clearcoat_roughness);
      float cc_a = 1.0f, cc_b = 0.0f;
      SampleBrdfLut(*ibl, ndotv, tri.clearcoat_roughness, &cc_a, &cc_b);
      float cc_spec = 0.04f * cc_a + cc_b;
      c = Add(c, Mul(cc_env, cc_spec * tri.clearcoat));
    }
  } else if (lights.has_dome && !storm_skip_dome && !volume_bounce) {
    const Vec3 dome_diffuse = Mul(Mul(tri.base_color, lights.env_color), 0.25f);
    c_diffuse = Add(c_diffuse, dome_diffuse);
    c = Add(c, dome_diffuse);
  }
  // Is this light area-sampled (NEE + MIS) rather than treated as a point? Only
  // in lightrt-bsdf mode -- the legacy shading path has no BSDF pdf to weigh
  // against, so MIS is not even defined there, and its look must not change.
  const bool bsdf_mode =
      (opt.material_shading == Options::MaterialShading::LightRtBsdf);
  // Storm's PreviewSurface comparison uses direct analytic lights. With the
  // camera light added to an authored rig, evaluate finite lights at their
  // centers and keep the stochastic BSDF transport out of this comparison.
  const bool reference_preview = opt.reference_camera_light_add &&
                                 tri.is_preview_surface && bsdf_mode;
  auto is_area_sampled = [&](const PreviewLight &light) -> bool {
    if (!opt.light_nee || !bsdf_mode || reference_preview) return false;
    switch (light.kind) {
      case PreviewLight::Kind::Sphere:
        return light.radius > 1.0e-5f &&
               Length(Sub(light.position, p)) > light.radius + 1.0e-5f;
      case PreviewLight::Kind::Rect:
      case PreviewLight::Kind::Disk:
      case PreviewLight::Kind::Cylinder:
        return light.area > 1.0e-8f;
      default:
        return false;  // Point / Distant are genuinely delta lights
    }
  };
  // Light-side quantities for the BSDF-sampled MIS term: the pdf of having chosen
  // `wi` by light sampling, the distance to the surface it hits (for the shadow
  // ray), and the radiance there.
  auto light_pdf_along = [&](const PreviewLight &light, const Vec3 &wi,
                             float *hit_dist, Vec3 *radiance) -> float {
    if (light.kind == PreviewLight::Kind::Sphere) {
      const float pdf = SphereLightPdf(light, p, wi);
      if (pdf <= 0.0f) return 0.0f;
      const Vec3 d = Sub(light.position, p);
      const float b = Dot(wi, d);
      const float disc =
          std::max(0.0f, b * b - (Dot(d, d) - light.radius * light.radius));
      *hit_dist = std::max(0.0f, b - std::sqrt(disc));
      *radiance = SphereLightRadiance(light);
      return pdf;
    }
    float t = 0.0f;
    Vec3 nl;
    if (!IntersectAreaLight(light, p, wi, &t, &nl)) return 0.0f;
    const float cos_emit = Dot(nl, Mul(wi, -1.0f));
    if (cos_emit <= 1.0e-6f) return 0.0f;
    const float pdf = (t * t) / (cos_emit * light.area);
    if (!(pdf > 0.0f) || !std::isfinite(pdf)) return 0.0f;
    *hit_dist = t;
    *radiance = light.radiance;
    return pdf;
  };

  const Vec3 facing = Dot(hit_geometric_normal, ray_dir) > 0.0f ? Mul(hit_geometric_normal, -1.0f)
                                                                : hit_geometric_normal;
  auto sample_bsdf_bounce = [&]() -> Vec3 {
    const unsigned max_depth =
        std::max(1u, std::min(opt.path_trace_max_depth, 64u));
    // Storm (-usdrecordLook) rasterizes: no surface sees another surface.
    if (!bsdf_mode || reference_preview || opt.usdrecord_look ||
        (depth >= 2 && !volume_bounce) || static_cast<unsigned>(depth + 1) >= max_depth ||
        (tri.opacity < 0.999f && !volume_bounce)) {
      return Vec3{0.0f, 0.0f, 0.0f};
    }
    pcg32 rng = MakeBsdfRng(ray_org, ray_dir, depth);
    BsdfSample sample{};
    VolumeMedium bounce_medium{};
    // tri.n tells glass entered from glass left.
    if (!SampleBsdfForMaterial(tri, volume_bounce ? tri.n : n, tri_openpbr, view, &rng, &sample,
                               &bounce_medium) ||
        sample.pdf <= 0.0f || !v3_is_finite(sample.throughput)) {
      return Vec3{0.0f, 0.0f, 0.0f};
    }
    Vec3 wi = Normalize(FromMtlxV3(sample.wi));
    Vec3 throughput = FromMtlxV3(sample.throughput);
    if (Length(wi) <= 0.0f || !FiniteColor(throughput)) {
      return Vec3{0.0f, 0.0f, 0.0f};
    }
    const float mag = std::max(std::max(std::fabs(p.x), std::fabs(p.y)),
                               std::fabs(p.z));
    const float eps = std::max(1.0e-4f, mag * 3.0e-6f);
    const Vec3 bounce_org = Add(p, Mul(wi, eps));
    CameraFrame bounce_camera = camera;
    bounce_camera.znear = eps;
    RayDiff bounce_rd;
    bounce_rd.valid = false;
    float bounce_hit_t = bounce_camera.zfar;
    Vec3 bounce;
    bool inside = true;
    if (volume_bounce) {
      VolumeRay next;
      next.org = bounce_org;
      next.dir = wi;
      next.camera = bounce_camera;
      next.depth = depth + 1;
      next.indirect = true;
      next.seed = Mix64(path_seed + 1u);
      // Behind a surface that transmits, unless it is thin.
      inside = tri_openpbr && tri_openpbr->transmission > 0.0f && !tri_openpbr->geometryThinWalled &&
               Dot(hit_geometric_normal, wi) < 0.0f;
      next.inside = inside;
      if (!inside && !sample.specular && !sample.transmission && Dot(n, wi) > 0.0f && Dot(facing, wi) > 0.0f)
        next.pdf = sample.pdf;
      bounce = volume->radiance(next, &bounce_hit_t);
    } else {
      bounce = Shade(scene, direct, tris, mats, lights, ibl, bounce_camera,
                        opt, bounce_org, wi, textures, tri_uvs, tri_uvs1, tlas,
                        blas, instances, bounce_rd, depth + 1, tri_colors,
                        tri_normals, openpbr_mats, /*indirect=*/true,
                        triangle_chunks, &bounce_hit_t, diagnostic_exhausted,
                        path_seed, materialx_error, geomprop_requests,
                        tri_geomprops, tri_geomprops_valid, subsurface_boundaries);
    }
    // OpenPBR transmission_depth defines a homogeneous interior medium. Apply
    // Beer-Lambert extinction over the actual continuation-ray distance instead
    // of tinting only at the interface; this makes thick glass absorb more than
    // thin glass and keeps transmission_color physically meaningful.
    if (sample.transmission && sample.crossed && inside &&
        bounce_hit_t < bounce_camera.zfar) {
      const VolumeMedium &medium = bounce_medium;
      bounce.x *= std::exp(-medium.sigma_t.x * bounce_hit_t);
      bounce.y *= std::exp(-medium.sigma_t.y * bounce_hit_t);
      bounce.z *= std::exp(-medium.sigma_t.z * bounce_hit_t);
    }
    Vec3 out = FiniteColor(bounce) ? Mul(bounce, throughput)
                                   : Vec3{0.0f, 0.0f, 0.0f};

    // The other half of MIS. Analytic lights are not in the BVH, so the bounce
    // ray cannot hit them: pick them up explicitly along wi and weight by the
    // chance NEE would have found this direction instead. A delta lobe (`specular`)
    // is unreachable by light sampling, so it takes the full contribution -- this
    // is what BsdfSample::specular is for.
    for (const PreviewLight &light : lights.finite) {
      if (!is_area_sampled(light)) continue;
      float hit_dist = 0.0f;
      Vec3 L{0.0f, 0.0f, 0.0f};
      const float pdf_l = light_pdf_along(light, wi, &hit_dist, &L);
      if (pdf_l <= 0.0f) continue;
      if (opt.shadows && light.shadow_enable &&
          occluded(p, n, wi, std::max(0.0f, hit_dist - 1.0e-3f))) {
        continue;
      }
      if (opt.shadows && light.shadow_enable) L = Mul(L, VolumeTint(p, wi, hit_dist));
      const float w = sample.specular ? 1.0f : PowerHeuristic(sample.pdf, pdf_l);
      out = Add(out, Vec3{throughput.x * L.x * w, throughput.y * L.y * w,
                          throughput.z * L.z * w});
    }
    // What see-through surfaces blend is their diffuse part.
    if (volume_bounce && tri.opacity < 0.999f && !sample.specular && !sample.transmission) {
      float pdf = 0.0f;
      v3 fd, fs;
      EvalBsdfLobesForMaterial(tri, n, tri_openpbr, view, wi, &fd, &fs, &pdf);
      const auto share = [](float d, float s) { return d > 0.0f ? d / (d + std::max(s, 0.0f)) : 0.0f; };
      c_diffuse = Add(c_diffuse, Vec3{out.x * share(fd.x, fs.x), out.y * share(fd.y, fs.y),
                                      out.z * share(fd.z, fs.z)});
    }
    return out;
  };
  // Flames, and the dome if a bounce ray looks for it, seen from the surface.
  auto volume_lights = [&]() {
    if (!volume) return;
    const auto add = [&](const Vec3 &wi, float max_t, const Vec3 &radiance, float pdf) {
      const float ndotl = Dot(n, wi);
      if (!(ndotl > 0.0f) || !(Dot(facing, wi) > 0.0f) || occluded(p, n, wi, max_t)) return;
      const Vec3 e = Mul(radiance, VolumeTint(p, wi, max_t));
      if (!bsdf_mode) {
        Vec3 diffuse;
        c = Add(c, EvalMaterialDirect(tri, n, view, wi, Mul(e, 1.0f / pdf), opt, tri_openpbr, &diffuse));
        c_diffuse = Add(c_diffuse, diffuse);
        return;
      }
      float pdf_b = 0.0f;
      v3 fd, fs;
      EvalBsdfLobesForMaterial(tri, n, tri_openpbr, view, wi, &fd, &fs, &pdf_b);
      const Vec3 diffuse = FromMtlxV3(fd), f = Add(diffuse, FromMtlxV3(fs));
      if (!FiniteColor(f)) return;
      const float k = (volume_bounce ? PowerHeuristic(pdf, pdf_b) : 1.0f) * ndotl / pdf;
      c_diffuse = Add(c_diffuse, Mul(Mul(diffuse, e), k));
      c = Add(c, Mul(Mul(f, e), k));
    };
    Vec3 wi, e;
    float dist = 0.0f, pdf = 0.0f;
    if (SampleFlame(*volume->volumes, p, volume->rng, &wi, &dist, &e, &pdf)) add(wi, dist, e, pdf);
    if (volume_bounce && *volume->dome && volume->dome->Sample(volume->rng, &wi, &e, &pdf)) add(wi, 1.0e30f, e, pdf);
  };
  volume_lights();
  if (lights.finite.empty() && lights.mesh.empty() && !lights.has_dome &&
      (!ibl || !ibl->valid)) {
    Vec3 l = Normalize(Sub(camera.origin, p));
    if (Dot(n, l) > 0.0f &&
        (!opt.shadows ||
         !occluded(p, n, l,
                   std::max(0.0f, Length(Sub(camera.origin, p)) - 1.0e-3f)))) {
      Vec3 direct_diffuse;
      const Vec3 tint = opt.shadows ? VolumeTint(p, l, Length(Sub(camera.origin, p)))
                                    : Vec3{1.0f, 1.0f, 1.0f};
      c = Add(c, EvalMaterialDirect(tri, n, view, l, tint, opt, tri_openpbr, &direct_diffuse));
      c_diffuse = Add(c_diffuse, direct_diffuse);
    }
    c = Add(c, sample_bsdf_bounce());
    if (transparent_opacity)
      return after_opacity(apply_opacity(c_diffuse),
                           [spec = Sub(c, c_diffuse)](const Vec3 &blended) {
                             return Add(spec, blended);
                           });
    return apply_opacity(Add(Mul(c, surface_share), subsurface_light));
  }
  // NEE: sample a point on the light, weigh the estimate against the chance the
  // BSDF sampler would have found the same direction on its own. The power
  // heuristic is only valid when the BSDF-sampling partner actually runs;
  // sample_bsdf_bounce early-returns at depth >= 2, for non-opaque hits and in
  // the non-bsdf shading modes, and then nothing supplies the pdf_b^2 share --
  // the light was systematically under-counted (up to ~2x too dark where
  // pdf_l ~ pdf_b). Light sampling is the sole estimator there, weight 1.
  const bool bsdf_partner_runs =
      opt.material_shading == Options::MaterialShading::LightRtBsdf &&
      (volume_bounce || (depth < 2 && tri.opacity >= 0.999f));
  auto nee_light = [&](const PreviewLight &light, pcg32 *rng) {
    LightSample ls;
    const float u1 = pcg32_f(rng);
    const float u2 = pcg32_f(rng);
    const bool ok = (light.kind == PreviewLight::Kind::Sphere)
                        ? SampleSphereLight(light, p, u1, u2, &ls)
                        : SampleAreaLight(light, p, u1, u2, &ls);
    if (!ok) return;
    const float ndotl = Dot(n, ls.wi);
    if (ndotl <= 0.0f || ls.pdf <= 0.0f) return;
    if (opt.shadows && light.shadow_enable &&
        occluded(p, n, ls.wi, std::max(0.0f, ls.dist - 1.0e-3f))) {
      return;
    }
    if (opt.shadows && light.shadow_enable) ls.radiance = Mul(ls.radiance, VolumeTint(p, ls.wi, ls.dist));
    float pdf_b = 0.0f;
    v3 fd, fs;
    EvalBsdfLobesForMaterial(tri, n, tri_openpbr, view, ls.wi, &fd, &fs, &pdf_b);
    const Vec3 diffuse = FromMtlxV3(fd);
    const Vec3 brdf = Add(diffuse, FromMtlxV3(fs));
    if (!FiniteColor(brdf)) return;
    const float w = bsdf_partner_runs ? PowerHeuristic(ls.pdf, pdf_b) : 1.0f;
    const float k = w * ndotl / ls.pdf;
    c_diffuse = Add(c_diffuse, Vec3{diffuse.x * ls.radiance.x * k,
                                    diffuse.y * ls.radiance.y * k,
                                    diffuse.z * ls.radiance.z * k});
    c = Add(c, Vec3{brdf.x * ls.radiance.x * k, brdf.y * ls.radiance.y * k,
                    brdf.z * ls.radiance.z * k});
  };

  auto eval_light = [&](const PreviewLight &light) {
    if (is_area_sampled(light)) return;  // handled by NEE below
    Vec3 l;
    float max_t = 1.0e30f;
    Vec3 radiance = light.radiance;
    if (light.kind == PreviewLight::Kind::Distant) {
      l = Normalize(Mul(light.direction, -1.0f));
    } else {
      Vec3 d = Sub(light.position, p);
      float dist = Length(d);
      if (dist <= 1.0e-6f) return;
      l = Mul(d, 1.0f / dist);
      max_t = std::max(0.0f, dist - 1.0e-3f);
      if (light.kind == PreviewLight::Kind::Mesh ||
          light.kind == PreviewLight::Kind::Rect ||
          light.kind == PreviewLight::Kind::Disk ||
          light.kind == PreviewLight::Kind::Cylinder) {
        float emit_cos = std::max(0.0f, Dot(light.normal, Mul(l, -1.0f)));
        if (emit_cos <= 0.0f) return;
        radiance = Mul(radiance, emit_cos * std::max(1.0f, light.area));
      } else if (light.kind == PreviewLight::Kind::Sphere &&
                 light.radius > 1.0e-5f) {
        // Small-sphere limit of the area integral: E = L * (projected area
        // pi*r^2) / d^2. This is what NEE converges to for a distant sphere, so
        // the punctual fallback (NEE disabled, non-bsdf modes) agrees with it
        // for both normalize settings. At or below the gate the sphere is a
        // point-light stand-in and keeps the plain I/d^2 (its radiance was
        // never area-divided at collection).
        radiance = Mul(radiance, MTLX_PI * light.radius * light.radius);
      }
      if (!light.constant_attenuation)
        radiance = Mul(radiance, 1.0f / std::max(1.0e-4f, dist * dist));
      if (light.storm_spot) {
        const float att = StormSpotAttenuation(light, l);
        if (att <= 0.0f) return;
        radiance = Mul(radiance, att);
      }
    }
    if (Dot(n, l) <= 0.0f) return;
    if (opt.shadows && light.shadow_enable && occluded(p, n, l, max_t)) {
      return;
    }
    if (opt.shadows && light.shadow_enable) radiance = Mul(radiance, VolumeTint(p, l, max_t));
    Vec3 direct_diffuse;
    c = Add(c, EvalMaterialDirect(tri, n, view, l, radiance, opt,
                                  tri_openpbr, &direct_diffuse));
    c_diffuse = Add(c_diffuse, direct_diffuse);
  };
  for (const PreviewLight &light : lights.finite) {
    eval_light(light);
  }
  for (const PreviewLight &light : lights.mesh) {
    eval_light(light);
  }
  // Area-sampled lights. Its own RNG stream: seeding from (org, dir, depth) like
  // the BSDF sampler would correlate the light sample with the BSDF sample and
  // defeat the whole point of combining them.
  {
    pcg32 lrng = MakeBsdfRng(p, n, depth + 0x5eed);
    for (const PreviewLight &light : lights.finite) {
      if (is_area_sampled(light)) nee_light(light, &lrng);
    }
  }
  c = Add(c, sample_bsdf_bounce());
  // primvars:displayOpacity < 1: see-through. Blend the surface shade with what
  // lies behind it (continuation ray), bounded recursion. Opaque hits (the
  // default opacity 1.0) skip this entirely, so opaque renders are unchanged.
  // "transparent" opacityMode blends only the diffuse half and keeps the
  // specular at full weight.
  if (transparent_opacity)
    return after_opacity(apply_opacity(c_diffuse),
                         [spec = Sub(c, c_diffuse)](const Vec3 &blended) {
                           return Add(spec, blended);
                         });
  return apply_opacity(Add(Mul(c, surface_share), subsurface_light));
}

// Trace one camera/continuation ray. A hit that needs the radiance behind or
// beyond it (see-through opacity, data AOVs through translucent surfaces, the
// MaterialX path tracer's next vertex) asks for one continuation ray rather
// than recursing, so a chain of N layers costs N heap continuations instead
// of N ShadeLevel stack frames (each tens of KB; 17 layers overflowed the
// 1 MB Windows stack). Continuations unwind deepest first.
static Vec3 Shade(lrt_tri_scene *scene, const DirectScene *direct,
           const std::vector<FlatTri> &tris, const std::vector<TriMat> &mats,
           const LightCache &lights, const IblCache *ibl,
           const CameraFrame &camera,
           const Options &opt, const Vec3 &ray_org, const Vec3 &ray_dir,
           const std::vector<Texture> *textures,
           const std::vector<float> *tri_uvs,
           const std::vector<float> *tri_uvs1,
           const lrt_tlas *tlas,
           const std::vector<Blas> *blas,
           const std::vector<InstanceRT> *instances,
           const RayDiff &rd, int depth,
           const ByteVec *tri_colors,
           const std::vector<float> *tri_normals,
           const std::vector<lightusd::tydra::LightRtOpenPBRParams>
               *openpbr_mats,
           bool indirect,
           const std::vector<TriangleSceneChunk> *triangle_chunks,
           float *primary_hit_t, std::atomic<bool>* diagnostic_exhausted,
           uint64_t path_seed, std::atomic<bool>* materialx_error,
           const std::vector<MtlxGeomPropRequest>* geomprop_requests,
           const std::vector<float>* tri_geomprops,
           const ByteVec* tri_geomprops_valid,
           const SubsurfaceBoundaries *subsurface_boundaries) {
  struct Continuation {
    std::function<Vec3(const Vec3 &, float)> finish;
    float child_hit = 0.0f;  // the next level's primary_hit_t
  };
  std::vector<std::unique_ptr<Continuation>> chain;  // no allocation if unused
  CameraFrame cur_camera = camera;
  Vec3 cur_org = ray_org;
  Vec3 cur_dir = ray_dir;
  RayDiff cur_rd = rd;
  int cur_depth = depth;
  bool cur_indirect = indirect;
  float *cur_hit = primary_hit_t;
  uint64_t cur_seed = path_seed;
  Vec3 color;
  for (;;) {
    ShadeChildRequest req;
    color = ShadeLevel(scene, direct, tris, mats, lights, ibl, cur_camera, opt,
                       cur_org, cur_dir, textures, tri_uvs, tri_uvs1, tlas, blas,
                       instances, cur_rd, cur_depth, tri_colors, tri_normals,
                       openpbr_mats, cur_indirect, triangle_chunks, cur_hit,
                       diagnostic_exhausted, cur_seed, materialx_error,
                       geomprop_requests, tri_geomprops, tri_geomprops_valid,
                       subsurface_boundaries, &req);
    if (VolumeTrace *volume = g_volume_trace; volume && opt.aov == CaptureAov::Color) {
      // What lies behind is seen through the volumes, too.
      const float at = cur_hit ? *cur_hit : 0.0f;
      if (req.pending) {
        VolumeRay next;
        next.org = req.org;
        next.dir = req.dir;
        next.camera = req.camera;
        next.rd = req.rd;
        next.depth = req.depth;
        next.indirect = req.indirect;
        next.seed = req.path_seed;
        next.inside = req.inside;
        float child_hit = req.hit_init;
        const Vec3 child = volume->radiance(next, &child_hit);
        color = req.finish(child, child_hit);
      }
      volume->surface_t = at;
      break;
    }
    if (!req.pending) break;
    chain.push_back(std::make_unique<Continuation>());
    Continuation &k = *chain.back();
    k.finish = std::move(req.finish);
    k.child_hit = req.hit_init;
    cur_camera = req.camera;
    cur_org = req.org;
    cur_dir = req.dir;
    cur_rd = req.rd;
    cur_depth = req.depth;
    cur_indirect = req.indirect;
    cur_hit = req.want_hit ? &k.child_hit : nullptr;
    cur_seed = req.path_seed;
  }
  while (!chain.empty()) {
    color = chain.back()->finish(color, chain.back()->child_hit);
    chain.pop_back();
  }
  return color;
}

bool WriteLinearPathImage(const std::string &path, const std::vector<float> &rgba,
                          int width, int height) {
  lightusd::Image img;
  img.width = width;
  img.height = height;
  img.channels = 4;
  img.bpp = 32;
  img.format = lightusd::Image::PixelFormat::Float;
  img.data.resize(rgba.size() * sizeof(float));
  std::memcpy(img.data.data(), rgba.data(), img.data.size());
  lightusd::image::WriteOption options;
  options.format = lightusd::image::WriteImageFormat::EXR;
  auto result = lightusd::image::WriteImageToFile(path, img, options);
  if (!result) std::cerr << "Linear path output: " << result.error() << '\n';
  return bool(result);
}

// Sub-pixel sample positions of -msaa: the standard 2x/4x/8x patterns of
// GL/D3D (what Storm's multisampled render buffers use), else PixelJitter.
static void MsaaSamplePosition(int s, int count, float *jx, float *jy) {
  static const float k2[2][2] = {{12, 12}, {4, 4}};
  static const float k4[4][2] = {{6, 2}, {14, 6}, {2, 10}, {10, 14}};
  static const float k8[8][2] = {{9, 5}, {7, 11}, {13, 9}, {5, 3},
                                 {3, 13}, {1, 7}, {11, 15}, {15, 1}};
  const float(*table)[2] = count == 2 ? k2 : count == 4 ? k4 : count == 8 ? k8 : nullptr;
  if (!table) {
    PixelJitter(s, count, jx, jy);
    return;
  }
  // The tables are the standard positions in GL window coordinates (y up);
  // usdrecord reads the framebuffer back flipped, so in image rows (y down)
  // the pattern is mirrored vertically.
  *jx = table[s][0] / 16.0f;
  *jy = 1.0f - table[s][1] / 16.0f;
}

uint8_t ToSRGB8(float linear, bool srgb_display_transform) {
  linear = std::max(0.0f, linear);
  const float mapped = srgb_display_transform ? linear : linear / (1.0f + linear);
  float srgb = (mapped <= 0.0031308f)
                   ? (12.92f * mapped)
                   : (1.055f * std::pow(mapped, 1.0f / 2.4f) - 0.055f);
  int v = int(std::round(std::max(0.0f, std::min(1.0f, srgb)) * 255.0f));
  return uint8_t(std::max(0, std::min(255, v)));
}

void MakeRay(const CameraFrame &camera, float aspect, float sx, float sy,
             Vec3 *org, Vec3 *dir) {
  float px = 2.0f * sx - 1.0f + camera.shift_x;
  float py = 1.0f - 2.0f * sy + camera.shift_y;
  if (camera.ortho) {
    float xmag = camera.xmag;
    float ymag = camera.ymag;
    if (xmag <= 0.0f) xmag = ymag * aspect;
    if (ymag <= 0.0f) ymag = xmag / std::max(1.0e-6f, aspect);
    *org = Add(camera.origin,
               Add(Mul(camera.right, px * xmag * 0.5f),
                   Mul(camera.up, py * ymag * 0.5f)));
    *dir = camera.forward;
    return;
  }
  // tan() per sample is measurable (5+ rays per pixel with -msaa); the field
  // of view rarely changes, so remember the last one (same value, exact).
  thread_local float last_yfov = std::numeric_limits<float>::quiet_NaN();
  thread_local float last_tan_y = 0.0f;
  if (!(camera.yfov == last_yfov)) {
    last_tan_y = std::tan(camera.yfov * 0.5f);
    last_yfov = camera.yfov;
  }
  const float tan_y = last_tan_y;
  Vec3 d = Add(camera.forward,
               Add(Mul(camera.right, px * aspect * tan_y),
                   Mul(camera.up, py * tan_y)));
  *org = camera.origin;
  *dir = Normalize(d);
}

// ===========================================================================
// UsdVol volume rendering (simple emission/absorption raymarch).
//
// Each RenderVolume's density field is a dense float grid spanning an
// object-space AABB [bmin, bmax]. We transform the primary camera ray into the
// volume's object space, ray-march front-to-back accumulating absorption +
// (albedo) single-scatter + emission, and composite over the surface color.
//
// Limitation ("simple firstly"): no depth sorting against surfaces inside the
// volume (the surface color is treated as the background behind the whole
// volume). Good for isolated volumes; refine later.
// ===========================================================================


// Fast blackbody approximation in linear-ish RGB. VDB fire fields are often
// normalized rather than Kelvin, so map [0,1] to a useful 1000..6500 K range.
static Vec3 VolumeTemperatureColor(float temperature) {
  float kelvin = temperature > 100.0f
                     ? temperature
                     : 1000.0f + 5500.0f * std::max(0.0f, temperature);
  float t = std::max(10.0f, std::min(400.0f, kelvin / 100.0f));
  float r = t <= 66.0f ? 1.0f
                       : 1.2929362f * std::pow(t - 60.0f, -0.13320476f);
  float g = t <= 66.0f
                ? 0.39008158f * std::log(t) - 0.63184144f
                : 1.1298909f * std::pow(t - 60.0f, -0.07551485f);
  float b = t >= 66.0f ? 1.0f
                       : (t <= 19.0f ? 0.0f
                                     : 0.5432068f * std::log(t - 10.0f) -
                                           1.1962541f);
  return Vec3{std::max(0.0f, std::min(1.0f, r)),
              std::max(0.0f, std::min(1.0f, g)),
              std::max(0.0f, std::min(1.0f, b))};
}

// Slab ray/AABB intersection. Returns the [t0,t1] overlap (t in `o`/`d` units).
static bool RayAABBVol(const Vec3 &o, const Vec3 &d, const Vec3 &bmin,
                       const Vec3 &bmax, float *t0, float *t1) {
  float tmin = -1e30f, tmax = 1e30f;
  const float od[3] = {o.x, o.y, o.z};
  const float dd[3] = {d.x, d.y, d.z};
  const float lo[3] = {bmin.x, bmin.y, bmin.z};
  const float hi[3] = {bmax.x, bmax.y, bmax.z};
  for (int a = 0; a < 3; a++) {
    if (std::fabs(dd[a]) < 1e-12f) {
      if (od[a] < lo[a] || od[a] > hi[a]) return false;
    } else {
      float inv = 1.0f / dd[a];
      float ta = (lo[a] - od[a]) * inv;
      float tb = (hi[a] - od[a]) * inv;
      if (ta > tb) std::swap(ta, tb);
      if (ta > tmin) tmin = ta;
      if (tb < tmax) tmax = tb;
      if (tmin > tmax) return false;
    }
  }
  *t0 = tmin;
  *t1 = tmax;
  return true;
}

// --- Level sets (UsdVol fieldClass == "levelSet") -------------------------
// The field holds signed distances in world units (negative inside), so it is
// shaded as an isosurface: sphere-trace to the first zero crossing, take the
// normal from the distance gradient and shade it as a matte surface with the
// scene's punctual lights. Fog fields keep the emission/absorption raymarch.
// Volume surfaces do not receive shadow rays or indirect light (documented
// limit of this preview path), and they replace the background only when they
// are in front of the scene geometry along the primary ray.

// One strand over part of the pixel (-curveFilter).
struct CurveLayerHit {
  lrt_curve_cover cover;
  const CurveSceneChunk *chunk;
};
using CurveLayers = std::vector<CurveLayerHit>;

// Blends the round curves in front of `surface_t` over `surf`, nearest first,
// by the part of the pixel each covers (lrt_tri_curve_cover). `shade(org, &t)`
// is the primary Shade call. The radiance is not weighted by *cover.
template <class ShadeFn>
static Vec3 BlendCurveLayers(const DirectScene &direct, const Vec3 &org, const Vec3 &dir,
                             const RayDiff &rd, float tmin, float surface_t, float scale,
                             float max_radius,
                             const Vec3 &surf, const ShadeFn &shade, CurveLayers *layers,
                             float *cover) {
  constexpr float kOpaque = 0.995f;       // what is behind is not looked for
  constexpr float kShadeWeight = 0.08f;   // layers up to this much share one shade
  constexpr size_t kMax = 256;
  *cover = 0.0f;
  lrt_ray ray{{org.x, org.y, org.z}, tmin, {dir.x, dir.y, dir.z}, surface_t};
  const float radius =
      0.5f * scale * (Length(Sub(rd.ox, org)) + Length(Sub(rd.oy, org)));
  const float spread =
      0.5f * scale * (Length(Sub(rd.dx, dir)) + Length(Sub(rd.dy, dir)));
  layers->clear();
  lrt_curve_cover found[kMax];
  for (const CurveSceneChunk &chunk : direct.round_curve_chunks) {
    if (!chunk.scene) continue;
    const size_t n = lrt_tri_curve_cover(chunk.scene.get(), &ray, radius, spread,
                                         max_radius, kOpaque, found, kMax);
    for (size_t i = 0; i < n; ++i) layers->push_back({found[i], &chunk});
  }
  if (layers->empty()) return surf;
  std::stable_sort(layers->begin(), layers->end(),
                   [](const CurveLayerHit &a, const CurveLayerHit &b) {
                     return a.cover.t < b.cover.t;
                   });
  Vec3 sum{0.0f, 0.0f, 0.0f}, last{0.0f, 0.0f, 0.0f};
  float left = 1.0f, pending = 0.0f;
  for (const CurveLayerHit &l : *layers) {
    pending += left * l.cover.coverage;
    left *= 1.0f - l.cover.coverage;
    if (left <= 1.0f - kOpaque) {
      pending += left;
      left = 0.0f;
    }
    if (pending >= kShadeWeight || left <= 0.0f || &l == &layers->back()) {
      float a[3], b[3], r0, r1;
      if (lrt_tri_curve_segment(l.chunk->scene.get(), l.cover.prim_id, a, b, &r0, &r1) !=
          LRT_RESULT_OK)
        break;
      // Move the ray sideways onto the curve where it passes beside it.
      const float u = l.cover.u, r = r0 + u * (r1 - r0);
      const Vec3 axis{a[0] + u * (b[0] - a[0]), a[1] + u * (b[1] - a[1]),
                      a[2] + u * (b[2] - a[2])};
      const Vec3 off = Sub(axis, Add(org, Mul(dir, l.cover.t)));
      const float d = Length(off), inside = std::min(d, 0.7f * r);
      const Vec3 at = d > 0.0f ? Add(org, Mul(off, (d - inside) / d)) : org;
      g_curve_layer.mode = CurveLayer::Mode::Only;
      g_curve_layer.chunk = l.chunk;
      // From the axis to the surface along the ray, longer on a slanted strand;
      // a little further out, or the strand shadows itself.
      const Vec3 tangent{b[0] - a[0], b[1] - a[1], b[2] - a[2]};
      const float len = Length(tangent) * Length(dir);
      const float sine = len > 0.0f ? Length(Cross(tangent, dir)) / len : 1.0f;
      g_curve_layer.hit.t = std::max(
          tmin, l.cover.t - 1.01f * std::sqrt(r * r - inside * inside) /
                                (std::max(sine, 0.05f) * Length(dir)));
      g_curve_layer.hit.u = u;
      g_curve_layer.hit.v = 0.0f;
      g_curve_layer.hit.prim_id = l.cover.prim_id;
      float t = l.cover.t;
      last = shade(at, &t);
      g_curve_layer = CurveLayer{};
      sum = Add(sum, Mul(last, pending));
      pending = 0.0f;
      if (left <= 0.0f) break;
    }
  }
  *cover = 1.0f - left;
  return Add(sum, Mul(surf, left));
}

static bool TraceLevelSetSurface(const VolumeData &vd, const Vec3 &o,
                                 const Vec3 &d, float t0, float t1,
                                 float *t_hit, size_t *work = nullptr) {
  if (!t_hit) return false;
  const float dir_len = Length(d);
  if (!std::isfinite(dir_len) || dir_len <= 1.0e-9f) return false;
  // t is the world-ray parameter, while the field and voxel size are in
  // object space. Convert all object-space distances to ray parameters.
  const float min_step = std::max(1.0e-6f, vd.voxel_size * 0.25f) / dir_len;
  // Capping the sphere-trace step degrades to a fine march when the stored
  // values are not world-unit distances (a mis-scaled SDF then still finds
  // the crossing instead of stepping over it).
  const float max_step = std::max(min_step, vd.voxel_size * 4.0f / dir_len);
  auto sample_at = [&](float t) {
    if (work) ++*work;
    return SampleVolumeDensity(vd, Add(o, Mul(d, t)));
  };
  float t_prev = t0;
  float v_prev = sample_at(t_prev);
  if (work && *work > 1000000) return false;
  // The first sign change along the ray is the outermost surface, whatever the
  // stored sign convention (narrow-band level sets store a positive value
  // inside the solid's core, so "negative" is not the whole interior).
  const bool entry_negative = v_prev < 0.0f;
  auto other_side = [&](float v) { return (v < 0.0f) != entry_negative; };
  const int max_steps = 4096;
  for (int i = 0; i < max_steps; ++i) {
    const float step = std::max(
        min_step,
        std::min(max_step, std::fabs(v_prev) / dir_len * 0.8f));
    const float t_next = std::min(t_prev + step, t1);
    const float v_next = sample_at(t_next);
    if (work && *work > 1000000) return false;
    if (other_side(v_next)) {
      float lo = t_prev, hi = t_next;
      for (int k = 0; k < 16; ++k) {
        const float mid = 0.5f * (lo + hi);
        const bool crossed = other_side(sample_at(mid));
        if (work && *work > 1000000) return false;
        if (crossed) {
          hi = mid;
        } else {
          lo = mid;
        }
      }
      *t_hit = hi;
      return true;
    }
    if (t_next >= t1) return false;
    t_prev = t_next;
    v_prev = v_next;
  }
  return false;
}

// Central-difference gradient of the stored field at an object-space point,
// in object-space units.
static Vec3 LevelSetObjectGradient(const VolumeData &vd, const Vec3 &p) {
  const float h = std::max(1.0e-6f, vd.voxel_size * 0.5f);
  const Vec3 dx{h, 0.0f, 0.0f}, dy{0.0f, h, 0.0f}, dz{0.0f, 0.0f, h};
  const Vec3 g{
      SampleVolumeDensity(vd, Add(p, dx)) - SampleVolumeDensity(vd, Sub(p, dx)),
      SampleVolumeDensity(vd, Add(p, dy)) - SampleVolumeDensity(vd, Sub(p, dy)),
      SampleVolumeDensity(vd, Add(p, dz)) - SampleVolumeDensity(vd, Sub(p, dz))};
  return Mul(g, 1.0f / (2.0f * h));
}

static Vec3 ShadeLevelSetSurface(const VolumeData &vd, const Vec3 &p,
                                 const Vec3 &n, const LightCache &lights,
                                 float ambient) {
  Vec3 c = Mul(vd.albedo, ambient);
  auto add_light = [&](const PreviewLight &light) {
    if (light.kind == PreviewLight::Kind::Sphere && light.radius > 1.0e-5f) {
      const float dist = Length(Sub(light.position, p));
      if (dist <= light.radius + 1.0e-5f)
        return;  // the enclosing one-sided sphere emits away from this point
      constexpr int kSphereSamples = 16;
      for (int i = 0; i < kSphereSamples; ++i) {
        const float u = (float(i / 4) + 0.5f) * 0.25f;
        const float v = (float(i % 4) + 0.5f) * 0.25f;
        LightSample sample;
        if (!SampleSphereLight(light, p, u, v, &sample)) continue;
        const float ndotl = std::max(0.0f, Dot(n, sample.wi));
        if (ndotl <= 0.0f) continue;
        const float weight = ndotl / (float(kSphereSamples) * sample.pdf);
        c = Add(c, Vec3{vd.albedo.x * sample.radiance.x * weight,
                        vd.albedo.y * sample.radiance.y * weight,
                        vd.albedo.z * sample.radiance.z * weight});
      }
      return;
    }
    Vec3 radiance = light.radiance;
    Vec3 l;
    if (light.kind == PreviewLight::Kind::Distant) {
      l = Normalize(Mul(light.direction, -1.0f));
    } else {
      const Vec3 d = Sub(light.position, p);
      const float dist = Length(d);
      if (dist <= 1.0e-6f) return;
      l = Mul(d, 1.0f / dist);
      if (light.kind == PreviewLight::Kind::Mesh ||
          light.kind == PreviewLight::Kind::Rect ||
          light.kind == PreviewLight::Kind::Disk ||
          light.kind == PreviewLight::Kind::Cylinder) {
        const float emit_cos = std::max(0.0f, Dot(light.normal, Mul(l, -1.0f)));
        if (emit_cos <= 0.0f) return;
        radiance = Mul(radiance, emit_cos * std::max(1.0f, light.area));
      }
      radiance = Mul(radiance, 1.0f / std::max(1.0e-4f, dist * dist));
    }
    const float ndotl = Dot(n, l);
    if (ndotl <= 0.0f) return;
    c = Add(c, Vec3{vd.albedo.x * radiance.x * ndotl,
                    vd.albedo.y * radiance.y * ndotl,
                    vd.albedo.z * radiance.z * ndotl});
  };
  for (const PreviewLight &light : lights.finite) add_light(light);
  for (const PreviewLight &light : lights.mesh) add_light(light);
  // The volume material's emission, as in the fog path (already scaled by
  // emission_scale when the volume was built).
  return Add(c, vd.emission);
}

// Composite all volumes along the world-space primary ray over `bg`.
// `scene_hit` is the world-space distance to the primary geometry hit (or the
// far plane); a level-set surface behind it does not replace the geometry.
struct MixedVolumeInterval {
  size_t index;
  Vec3 origin, direction;
  float begin, end, step;
};

static Vec3 CompositeMixedVolumes(
    const std::vector<VolumeData>& vols, const Vec3& worg, const Vec3& wdir,
    Vec3 background, const LightCache& lights, float ambient, float scene_hit,
    const CameraFrame& camera, Options::VolumeLevelSet level_set_shading,
    const std::vector<std::unique_ptr<lightusd::tydra::MtlxVolumeEvaluator>>* evaluators,
    std::atomic<bool>* material_error, const IblCache* ibl, lrt_tri_scene* scene,
    const std::vector<FlatTri>& tris, const DirectScene* direct,
    const lrt_tlas* tlas, const std::vector<TriangleSceneChunk>* chunks,
    const Options& opt) {
  float far_t = scene_hit;
  Vec3 result = background;
  // Surfaces first: fog in front is integrated over the nearest surface.
  for (const VolumeData& vd : vols) {
    if (!vd.level_set || level_set_shading != Options::VolumeLevelSet::Surface) continue;
    const Vec3 o = TransformPoint(vd.inv_world, worg), d = TransformVector(vd.inv_world, wdir);
    float a, b, hit = 0.0f;
    if (!RayAABBVol(o, d, vd.bmin, vd.bmax, &a, &b) ||
        b <= std::max(a, 0.0f) ||
        !TraceLevelSetSurface(vd, o, d, std::max(a, 0.0f), b, &hit) || hit >= far_t) continue;
    const Vec3 p = Add(o, Mul(d, hit)), gradient = LevelSetObjectGradient(vd, p);
    Vec3 normal = Length(gradient) > 1.0e-8f ? TransformNormal(vd.inv_world, gradient)
                                               : Normalize(Mul(wdir, -1.0f));
    if (Dot(normal, wdir) > 0.0f) normal = Mul(normal, -1.0f);
    result = ShadeLevelSetSurface(vd, TransformPoint(vd.world, p), normal, lights, ambient);
    far_t = hit;
  }
  std::vector<MixedVolumeInterval> intervals;
  std::vector<float> boundaries;
  for (size_t i = 0; i < vols.size(); ++i) {
    const VolumeData& vd = vols[i];
    if (vd.level_set && level_set_shading == Options::VolumeLevelSet::Surface) continue;
    const Vec3 o = TransformPoint(vd.inv_world, worg), d = TransformVector(vd.inv_world, wdir);
    float a, b;
    if (!RayAABBVol(o, d, vd.bmin, vd.bmax, &a, &b)) continue;
    a = std::max(a, 0.0f); b = std::min(b, far_t);
    if (b <= a) continue;
    const float speed = Length(d);
    const Vec3 extent = Sub(vd.bmax, vd.bmin);
    const float sx = vd.dim[0] > 0 ? extent.x / float(vd.dim[0]) : extent.x;
    const float sy = vd.dim[1] > 0 ? extent.y / float(vd.dim[1]) : extent.y;
    const float sz = vd.dim[2] > 0 ? extent.z / float(vd.dim[2]) : extent.z;
    const float voxel = std::min(sx, std::min(sy, sz));
    const float step = voxel > 0 ? voxel * 0.5f / speed : (b - a) / 128.0f;
    if (!(speed > 0) || !std::isfinite(speed) || !std::isfinite(a) ||
        !std::isfinite(b) || !(step > 0) || !std::isfinite(step)) {
      material_error->store(true, std::memory_order_relaxed); return background;
    }
    intervals.push_back({i, o, d, a, b, step});
    boundaries.push_back(a); boundaries.push_back(b);
    if (intervals.size() > 1024) {
      material_error->store(true, std::memory_order_relaxed); return background;
    }
  }
  if (intervals.empty()) return result;
  std::sort(boundaries.begin(), boundaries.end());
  boundaries.erase(std::unique(boundaries.begin(), boundaries.end()), boundaries.end());
  const float world_speed = Length(wdir);
  if (!(world_speed > 0) || !std::isfinite(world_speed)) {
    material_error->store(true, std::memory_order_relaxed); return background;
  }
  Vec3 trans{1, 1, 1}, radiance{0, 0, 0};
  size_t work = 0;
  // Reuse the camera's graph context when evaluating extinction along light rays.
  auto sample_material = [&](size_t index, const Vec3& world, const Vec3& local,
                             lightusd::tydra::MtlxVolumeSample* sample) -> bool {
    const VolumeData& vd = vols[index];
    if (!evaluators || index >= evaluators->size() || !(*evaluators)[index] ||
        !vd.materialx_fields) {
      material_error->store(true, std::memory_order_relaxed); return false;
    }
    const Vec3 extent = Sub(vd.bmax, vd.bmin);
    lightusd::tydra::MtlxVolumeContext context;
    context.position[0] = world.x; context.position[1] = world.y; context.position[2] = world.z;
    context.uv[0] = extent.x > 0 ? (local.x - vd.bmin.x) / extent.x : 0;
    context.uv[1] = extent.y > 0 ? (local.y - vd.bmin.y) / extent.y : 0;
    context.view[0] = -wdir.x / world_speed; context.view[1] = -wdir.y / world_speed;
    context.view[2] = -wdir.z / world_speed;
    context.frame = vd.materialx_frame; context.time = vd.materialx_time;
    context.has_space_transforms = true;
    for (size_t c = 0; c < 4; ++c) for (size_t r = 0; r < 4; ++r) {
      context.object_to_world[c * 4 + r] = float(vd.materialx_world.m[c][r]);
      context.world_to_object[c * 4 + r] = float(vd.materialx_inv_world.m[c][r]);
    }
    const Vec3 axes[3] = {camera.right, camera.up, Mul(camera.forward, -1.0f)};
    for (size_t c = 0; c < 3; ++c) {
      const float axis[3] = {axes[c].x, axes[c].y, axes[c].z};
      for (size_t r = 0; r < 3; ++r) {
        context.view_to_world[c * 4 + r] = axis[r];
        context.world_to_view[r * 4 + c] = axis[r];
      }
      context.world_to_view[12 + c] = -Dot(axes[c], camera.origin);
    }
    context.view_to_world[12] = camera.origin.x; context.view_to_world[13] = camera.origin.y;
    context.view_to_world[14] = camera.origin.z;

    if (!(*evaluators)[index]->EvaluateWithFields(vd.materialx_volume,
            *vd.materialx_fields, context, sample)) {
      if (!material_error->exchange(true, std::memory_order_relaxed))
        std::cerr << "MaterialX volume evaluation: " << (*evaluators)[index]->GetError() << "\n";
      return false;
    }
    return true;
  };
  // Integrate extinction separately in each medium. Products of their
  // transmittances give the same result as summing extinction in overlaps.
  auto light_transmittance = [&](const Vec3& origin, const Vec3& direction,
                                 float max_t, Vec3* transmittance) -> bool {
    *transmittance = Vec3{1, 1, 1};
    for (size_t index = 0; index < vols.size(); ++index) {
      if (++work > 1000000) return false;
      const VolumeData& vd = vols[index];
      const Vec3 local_origin = TransformPoint(vd.inv_world, origin);
      const Vec3 local_direction = TransformVector(vd.inv_world, direction);
      float a, b;
      if (!RayAABBVol(local_origin, local_direction, vd.bmin, vd.bmax, &a, &b)) continue;
      a = std::max(a, 0.0f); b = std::min(b, max_t);
      if (!(b > a)) continue;
      if (vd.level_set && level_set_shading == Options::VolumeLevelSet::Surface) {
        float hit;
        const bool blocked = TraceLevelSetSurface(vd, local_origin, local_direction,
                                                  a, b, &hit, &work);
        if (work > 1000000) return false;
        if (blocked) {
          *transmittance = Vec3{0, 0, 0};
          return true;
        }
        continue;
      }
      const float speed = Length(local_direction);
      const Vec3 extent = Sub(vd.bmax, vd.bmin);
      const float sx = vd.dim[0] > 0 ? extent.x / float(vd.dim[0]) : extent.x;
      const float sy = vd.dim[1] > 0 ? extent.y / float(vd.dim[1]) : extent.y;
      const float sz = vd.dim[2] > 0 ? extent.z / float(vd.dim[2]) : extent.z;
      const float voxel = std::min(sx, std::min(sy, sz));
      if (!(speed > 0) || !std::isfinite(speed) || !std::isfinite(a) || !std::isfinite(b)) return false;
      const float step = std::max(voxel > 0 ? voxel * 0.5f / speed : (b - a) / 128.0f,
                                  (b - a) / 128.0f);
      if (!(step > 0) || !std::isfinite(step)) return false;
      float optical_depth[3] = {};
      for (float t = a; t < b;) {
        if (++work > 1000000) return false;
        const float dt = std::min(step, b - t);
        if (!(dt > 0) || !(t + dt > t)) return false;
        const float midpoint = t + 0.5f * dt;
        const Vec3 local = Add(local_origin, Mul(local_direction, midpoint));
        float extinction[3];
        if (vd.materialx_volume.materialx_binding) {
          lightusd::tydra::MtlxVolumeSample sample;
          if (!sample_material(index, Add(origin, Mul(direction, midpoint)), local, &sample)) return false;
          for (int c = 0; c < 3; ++c) {
            if (!std::isfinite(sample.absorption[c]) || !std::isfinite(sample.scattering[c]) ||
                sample.absorption[c] < 0 || sample.scattering[c] < 0) return false;
            extinction[c] = sample.absorption[c] + sample.scattering[c];
          }
        } else {
          const float raw = SampleVolumeDensity(vd, local);
          if (!std::isfinite(raw) || !std::isfinite(vd.background) ||
              !std::isfinite(vd.density_scale)) return false;
          const float density = vd.level_set ? std::max(0.0f, -raw) * vd.density_scale
                                              : std::max(0.0f, raw - vd.background) * vd.density_scale;
          if (!std::isfinite(density) || density < 0) return false;
          extinction[0] = extinction[1] = extinction[2] = density;
        }
        for (int c = 0; c < 3; ++c) optical_depth[c] += extinction[c] * dt;
        t += dt;
      }
      transmittance->x *= std::exp(-optical_depth[0]);
      transmittance->y *= std::exp(-optical_depth[1]);
      transmittance->z *= std::exp(-optical_depth[2]);
    }
    return true;
  };
  for (size_t interval = 0; interval + 1 < boundaries.size(); ++interval) {
    float t = boundaries[interval];
    const float end = boundaries[interval + 1];
    float step = end - t;
    for (const auto& active : intervals) {
      if (++work > 1000000) {
        material_error->store(true, std::memory_order_relaxed); return background;
      }
      if (active.begin <= t && active.end >= end) step = std::min(step, active.step);
    }
    step = std::max(step, (end - t) / 4096.0f);
    while (t < end) {
      const float dt = std::min(step, end - t);
      if (!(dt > 0) || !(t + dt > t)) {
        material_error->store(true, std::memory_order_relaxed); return background;
      }
      const float midpoint = t + 0.5f * dt;
      float extinction[3] = {}, source[3] = {};
      for (const auto& active : intervals) {
        if (++work > 1000000) {
          material_error->store(true, std::memory_order_relaxed); return background;
        }
        if (active.begin > t || active.end < end) continue;
        const VolumeData& vd = vols[active.index];
        const Vec3 local = Add(active.origin, Mul(active.direction, midpoint));
        if (vd.materialx_volume.materialx_binding) {
          const Vec3 world = Add(worg, Mul(wdir, midpoint));
          lightusd::tydra::MtlxVolumeSample sample;
          if (!sample_material(active.index, world, local, &sample)) return background;
          for (int c = 0; c < 3; ++c) {
            if (sample.absorption[c] < 0 || sample.scattering[c] < 0 || sample.emission[c] < 0) {
              material_error->store(true, std::memory_order_relaxed); return background;
            }
            extinction[c] += sample.absorption[c] + sample.scattering[c];
            source[c] += sample.emission[c];
          }
          for (size_t lobe_index = 0; lobe_index < sample.lobe_count; ++lobe_index) {
            const auto& lobe = sample.lobes[lobe_index];
            Vec3 incident{0, 0, 0};
            if (!std::isfinite(lobe.anisotropy) || std::abs(lobe.anisotropy) >= 1.0f ||
                lobe.scattering[0] < 0 || lobe.scattering[1] < 0 || lobe.scattering[2] < 0) {
              material_error->store(true, std::memory_order_relaxed); return background;
            }
            const float g = lobe.anisotropy;
            auto add_scattered_light = [&](const PreviewLight& light) {
              auto accumulate = [&](const Vec3& l, Vec3 incoming, float max_t) {
                if (++work > 1000000) { material_error->store(true, std::memory_order_relaxed); return; }
                if (opt.shadows && light.shadow_enable &&
                    (tlas ? OccludedTLAS(tlas, world, l, l, max_t)
                          : Occluded(scene, tris, world, l, l, max_t, direct,
                                     opt.purpose_mask, chunks))) return;
                if (opt.shadows && light.shadow_enable) {
                  Vec3 transmittance;
                  if (!light_transmittance(world, l, max_t, &transmittance)) {
                    material_error->store(true, std::memory_order_relaxed); return;
                  }
                  incoming = Vec3{incoming.x * transmittance.x, incoming.y * transmittance.y,
                                  incoming.z * transmittance.z};
                }
                const float cosine = std::clamp(Dot(l, Mul(wdir, 1.0f / world_speed)), -1.0f, 1.0f);
                const float denom = 1.0f + g * g - 2.0f * g * cosine;
                const float phase = (1.0f - g * g) / (4.0f * MTLX_PI * denom * std::sqrt(denom));
                incident = Add(incident, Mul(incoming, phase));
              };
              const bool sphere = light.kind == PreviewLight::Kind::Sphere && light.radius > 1.0e-5f;
              // UsdLux SphereLight emits outward from its surface only. A
              // scattering point inside an enclosing sphere sees its back
              // faces, so the center-light fallback would invent illumination.
              if (sphere && Length(Sub(light.position, world)) <=
                                light.radius + 1.0e-5f)
                return;
              const bool shaped = light.kind == PreviewLight::Kind::Rect ||
                                  light.kind == PreviewLight::Kind::Disk ||
                                  light.kind == PreviewLight::Kind::Cylinder ||
                                  light.kind == PreviewLight::Kind::Mesh;
              if (shaped || (sphere && Length(Sub(light.position, world)) > light.radius + 1.0e-5f)) {
                // Stratified surface or solid-angle quadrature; invalid/back-facing
                // samples have zero contribution and retain their share of the PDF.
                constexpr int kAreaSamples = 16;
                for (int i = 0; i < kAreaSamples; ++i) {
                  if (++work > 1000000) {
                    material_error->store(true, std::memory_order_relaxed); return;
                  }
                  const float u = (float(i / 4) + 0.5f) * 0.25f;
                  const float v = (float(i % 4) + 0.5f) * 0.25f;
                  LightSample ls;
                  const bool valid = sphere ? SampleSphereLight(light, world, u, v, &ls)
                                            : SampleAreaLight(light, world, u, v, &ls);
                  if (valid) accumulate(ls.wi, Mul(ls.radiance, 1.0f / (float(kAreaSamples) * ls.pdf)),
                                        std::max(0.0f, ls.dist - 1.0e-3f));
                  if (material_error->load(std::memory_order_relaxed)) return;
                }
                return;
              }
              Vec3 l, incoming = light.radiance;
              float max_t = 1.0e30f;
              if (light.kind == PreviewLight::Kind::Distant) {
                l = Normalize(Mul(light.direction, -1.0f));
              } else {
                const Vec3 delta = Sub(light.position, world);
                const float dist = Length(delta);
                if (dist <= 1.0e-6f) return;
                l = Mul(delta, 1.0f / dist);
                max_t = std::max(0.0f, dist - 1.0e-3f);
                if (sphere) incoming = Mul(incoming, MTLX_PI * light.radius * light.radius);
                if (!light.constant_attenuation)
                  incoming = Mul(incoming, 1.0f / std::max(1.0e-4f, dist * dist));
              }
              accumulate(l, incoming, max_t);
            };
            if (lobe.scattering[0] > 0 || lobe.scattering[1] > 0 || lobe.scattering[2] > 0) {
              for (const PreviewLight& light : lights.finite) {
                add_scattered_light(light);
                if (material_error->load(std::memory_order_relaxed)) return background;
              }
              for (const PreviewLight& light : lights.mesh) {
                add_scattered_light(light);
                if (material_error->load(std::memory_order_relaxed)) return background;
              }
              // Importance-sample the phase function. Its PDF cancels the phase
              // factor, so averaging radiance gives the spherical integral.
              if ((ibl && ibl->valid) || lights.has_dome) {
                constexpr int kEnvSamples = 16;
                const Vec3 axis = Mul(wdir, 1.0f / world_speed);
                Vec3 u_axis, v_axis;
                OrthoBasis(axis, &u_axis, &v_axis);
                for (int i = 0; i < kEnvSamples; ++i) {
                  if (++work > 1000000) {
                    material_error->store(true, std::memory_order_relaxed); return background;
                  }
                  const float u = (float(i) + 0.5f) / float(kEnvSamples);
                  float cosine = 2.0f * u - 1.0f;
                  if (std::abs(g) > 1.0e-4f) {
                    const float q = (1.0f - g * g) / (1.0f - g + 2.0f * g * u);
                    cosine = std::clamp((1.0f + g * g - q * q) / (2.0f * g), -1.0f, 1.0f);
                  }
                  const float sine = std::sqrt(std::max(0.0f, 1.0f - cosine * cosine));
                  const float phi = float(i) * 2.39996323f;
                  const Vec3 l = Add(Mul(axis, cosine),
                      Mul(Add(Mul(u_axis, std::cos(phi)), Mul(v_axis, std::sin(phi))), sine));
                  Vec3 env = ibl && ibl->valid ? SampleEnv(ibl->env, EnvDir(*ibl, l))
                                               : lights.env_color;
                  if (opt.shadows) {
                    if (tlas ? OccludedTLAS(tlas, world, l, l, 1.0e30f)
                             : Occluded(scene, tris, world, l, l, 1.0e30f, direct,
                                        opt.purpose_mask, chunks)) continue;
                    Vec3 transmittance;
                    if (!light_transmittance(world, l, 1.0e30f, &transmittance)) {
                      material_error->store(true, std::memory_order_relaxed); return background;
                    }
                    env = Vec3{env.x * transmittance.x, env.y * transmittance.y,
                               env.z * transmittance.z};
                  }
                  incident = Add(incident, Mul(env, 1.0f / float(kEnvSamples)));
                }
              }
            }
            if (material_error->load(std::memory_order_relaxed)) return background;
            const float incident_channels[3] = {incident.x, incident.y, incident.z};
            for (int c = 0; c < 3; ++c)
              source[c] += lobe.scattering[c] * incident_channels[c];
          }
        } else {
          const float raw = SampleVolumeDensity(vd, local);
          if (!std::isfinite(raw) || !std::isfinite(vd.background) ||
              !std::isfinite(vd.density_scale)) {
            material_error->store(true, std::memory_order_relaxed); return background;
          }
          const float density = vd.level_set ? std::max(0.0f, -raw) * vd.density_scale
                                              : std::max(0.0f, raw - vd.background) * vd.density_scale;
          Vec3 emit = vd.emission;
          float weight = density;
          if (!vd.emission_field.data.empty()) {
            const float value = SampleVolumeField(vd.emission_field.data, vd.emission_field.dim,
                vd.emission_field.bmin, vd.emission_field.bmax, local) - vd.emission_field.background;
            if (!std::isfinite(value)) {
              material_error->store(true, std::memory_order_relaxed); return background;
            }
            weight = std::max(0.0f, value);
          }
          if (!vd.temperature_field.data.empty()) {
            const float value = SampleVolumeField(vd.temperature_field.data,
                vd.temperature_field.dim, vd.temperature_field.bmin, vd.temperature_field.bmax,
                local) - vd.temperature_field.background;
            if (!std::isfinite(value)) {
              material_error->store(true, std::memory_order_relaxed); return background;
            }
            const float temperature = std::max(0.0f, value);
            const Vec3 tint = VolumeTemperatureColor(temperature);
            emit = (emit.x + emit.y + emit.z) > 0 ? Vec3{emit.x * tint.x, emit.y * tint.y, emit.z * tint.z} : tint;
            weight = std::max(weight, temperature);
          }
          const float albedo[3] = {vd.albedo.x, vd.albedo.y, vd.albedo.z};
          const float emission[3] = {emit.x, emit.y, emit.z};
          for (int c = 0; c < 3; ++c) {
            extinction[c] += density;
            source[c] += density * albedo[c] + emission[c] * weight * vd.emission_scale;
          }
        }
      }
      float* tr[3] = {&trans.x, &trans.y, &trans.z};
      float* light[3] = {&radiance.x, &radiance.y, &radiance.z};
      const float distance = dt * world_speed;
      for (int c = 0; c < 3; ++c) {
        if (!std::isfinite(extinction[c]) || !std::isfinite(source[c]) ||
            extinction[c] < 0 || source[c] < 0) {
          material_error->store(true, std::memory_order_relaxed); return background;
        }
        const float attenuation = std::exp(-extinction[c] * distance);
        const float integral = extinction[c] > 0 ? -std::expm1(-extinction[c] * distance) / extinction[c] : distance;
        *light[c] += *tr[c] * source[c] * integral;
        *tr[c] *= attenuation;
        if (!std::isfinite(*light[c]) || !std::isfinite(*tr[c])) {
          material_error->store(true, std::memory_order_relaxed); return background;
        }
      }
      t += dt;
    }
  }
  return Vec3{radiance.x + trans.x * result.x, radiance.y + trans.y * result.y,
              radiance.z + trans.z * result.z};
}

Vec3 CompositeVolumes(const std::vector<VolumeData> &vols, const Vec3 &worg,
                      const Vec3 &wdir, Vec3 bg, const LightCache &lights,
                      float ambient, float scene_hit,
                      const CameraFrame& camera,
                      Options::VolumeLevelSet level_set_shading,
                      const std::vector<std::unique_ptr<lightusd::tydra::MtlxVolumeEvaluator>>* evaluators,
                      std::atomic<bool>* material_error, const IblCache* ibl,
                      lrt_tri_scene* scene, const std::vector<FlatTri>& tris, const DirectScene* direct,
                      const lrt_tlas* tlas, const std::vector<TriangleSceneChunk>* chunks,
                      const Options& opt) {
  for (const VolumeData& volume : vols)
    if (volume.materialx_volume.materialx_binding)
      return CompositeMixedVolumes(vols, worg, wdir, bg, lights, ambient, scene_hit,
                                   camera, level_set_shading, evaluators, material_error,
                                   ibl, scene, tris, direct, tlas, chunks, opt);
  Vec3 result = bg;
  float nearest_surface = scene_hit;
  for (size_t volume_index = 0; volume_index < vols.size(); ++volume_index) {
    const VolumeData &vd = vols[volume_index];
    // World -> object space.
    Vec3 o = TransformPoint(vd.inv_world, worg);
    Vec3 d = TransformVector(vd.inv_world, wdir);
    float t0, t1;
    if (!RayAABBVol(o, d, vd.bmin, vd.bmax, &t0, &t1)) continue;
    if (t0 < 0.0f) t0 = 0.0f;
    if (t1 <= t0) continue;

    if (vd.level_set && level_set_shading == Options::VolumeLevelSet::Surface) {
      float hit = 0.0f;
      if (!TraceLevelSetSurface(vd, o, d, t0, t1, &hit)) continue;
      // o + d * hit is the inverse transform of worg + wdir * hit, so
      // `hit` already uses the same world-ray parameter as scene_hit.
      if (hit >= nearest_surface) continue;  // geometry or a volume is in front
      const Vec3 p_obj = Add(o, Mul(d, hit));
      const Vec3 n_obj = LevelSetObjectGradient(vd, p_obj);
      Vec3 n = Length(n_obj) > 1.0e-8f
                   ? TransformNormal(vd.inv_world, n_obj)
                   : Normalize(Mul(wdir, -1.0f));
      if (Dot(n, wdir) > 0.0f) n = Mul(n, -1.0f);
      result = ShadeLevelSetSurface(vd, TransformPoint(vd.world, p_obj), n,
                                    lights, ambient);
      nearest_surface = hit;
      continue;
    }


    const float ex = vd.bmax.x - vd.bmin.x;
    const float ey = vd.bmax.y - vd.bmin.y;
    const float ez = vd.bmax.z - vd.bmin.z;
    float vsx = (vd.dim[0] > 0) ? ex / float(vd.dim[0]) : ex;
    float vsy = (vd.dim[1] > 0) ? ey / float(vd.dim[1]) : ey;
    float vsz = (vd.dim[2] > 0) ? ez / float(vd.dim[2]) : ez;
    float vmin = std::min(vsx, std::min(vsy, vsz));
    float step = (vmin > 0.0f) ? vmin * 0.5f : (t1 - t0) / 128.0f;
    if (step <= 0.0f) step = (t1 - t0) / 128.0f;
    // Cap iterations to keep this bounded.
    int max_steps = 4096;

    float T = 1.0f;
    Vec3 L{0.0f, 0.0f, 0.0f};
    float t = t0;
    for (int i = 0; i < max_steps && t < t1; i++, t += step) {
      Vec3 p = Add(o, Mul(d, t + 0.5f * step));
      const float raw = SampleVolumeDensity(vd, p);
      // A level set marched as fog: the stored distance becomes a density
      // inside the surface (clamp(-sdf)); other fields keep their density.
      float dens = vd.level_set
                       ? std::max(0.0f, -raw) * vd.density_scale
                       : (raw - vd.background) * vd.density_scale;
      if (dens > 1.0e-5f) {
        float a = 1.0f - std::exp(-dens * step);
        Vec3 emit = vd.emission;
        float emit_weight = dens;
        if (!vd.emission_field.data.empty()) {
          emit_weight = std::max(0.0f,
              SampleVolumeField(vd.emission_field.data, vd.emission_field.dim,
                                vd.emission_field.bmin, vd.emission_field.bmax, p) -
                  vd.emission_field.background);
        }
        if (!vd.temperature_field.data.empty()) {
          const float temperature = std::max(0.0f,
              SampleVolumeField(vd.temperature_field.data,
                                vd.temperature_field.dim,
                                vd.temperature_field.bmin,
                                vd.temperature_field.bmax, p) -
                  vd.temperature_field.background);
          const Vec3 tint = VolumeTemperatureColor(temperature);
          // A temperature field is useful even when no explicit volume
          // material was authored: use it as physically motivated emission.
          emit = (emit.x + emit.y + emit.z) > 0.0f
                     ? Vec3{emit.x * tint.x, emit.y * tint.y, emit.z * tint.z}
                     : tint;
          emit_weight = std::max(emit_weight, temperature);
        }
        Vec3 src = Add(Mul(vd.albedo, a),
                       Mul(emit, emit_weight * vd.emission_scale * step));
        L = Add(L, Mul(src, T));
        T *= (1.0f - a);
        if (T < 0.003f) break;
      }
    }
    // Composite this volume over the accumulated background.
    result = Add(L, Mul(result, T));
  }
  return result;
}

namespace {
bool SampleBackPlate(const BackPlateImage &plate, float u, float v,
                     Vec3 *color, float *alpha, float *depth) {
  const float angle = plate.rotate_degrees * (3.14159265358979323846f / 180.0f);
  const float cs = std::cos(angle), sn = std::sin(angle);
  float x = u - 0.5f - plate.translate_x;
  float y = v - 0.5f - plate.translate_y;
  const float rx = cs * x + sn * y;
  const float ry = -sn * x + cs * y;
  u = rx / std::max(std::fabs(plate.scale_x), 1.0e-8f) + 0.5f;
  v = ry / std::max(std::fabs(plate.scale_y), 1.0e-8f) + 0.5f;
  if (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f) return false;
  const int ix = std::min(plate.width - 1,
                          std::max(0, int(u * float(plate.width))));
  const int iy = std::min(plate.height - 1,
                          std::max(0, int(v * float(plate.height))));
  const size_t index = size_t(iy) * size_t(plate.width) + size_t(ix);
  Vec3 c = plate.color[index];
  auto grade = [](float value, float gain, float lift, float gamma) {
    value = std::max(0.0f, value * gain + lift);
    return std::pow(value, 1.0f / std::max(gamma, 1.0e-6f));
  };
  c.x = grade(c.x, plate.gain.x, plate.lift.x, plate.gamma.x);
  c.y = grade(c.y, plate.gain.y, plate.lift.y, plate.gamma.y);
  c.z = grade(c.z, plate.gain.z, plate.lift.z, plate.gamma.z);
  *color = c;
  *alpha = plate.alpha.empty() ? 1.0f
                               : ClampFloat(plate.alpha[index], 0.0f, 1.0f);
  *depth = plate.depth.empty()
               ? std::numeric_limits<float>::infinity()
               : plate.depth[index] * plate.depth_normalizing_factor +
                     plate.depth_min_offset + plate.depth_camera_space_offset;
  return true;
}
}  // namespace

namespace {

// Light arriving at a point in a volume from one light, chosen uniformly;
// `irradiance` is radiance over the sample's density.
bool SampleVolumeLight(const LightCache &lights, const Vec3 &p, LvRng *rng, Vec3 *wi,
                       Vec3 *irradiance, float *max_t, bool *shadows) {
  const size_t count = lights.finite.size() + lights.mesh.size();
  if (!count) return false;
  const size_t pick = std::min(count - 1, size_t(lv_rnd(rng) * float(count)));
  const PreviewLight &light = pick < lights.finite.size() ? lights.finite[pick]
                                                          : lights.mesh[pick - lights.finite.size()];
  const float u = lv_rnd(rng), v = lv_rnd(rng);
  *shadows = light.shadow_enable;
  const bool sphere = light.kind == PreviewLight::Kind::Sphere && light.radius > 1.0e-5f;
  // A sphere light emits outward only: nothing inside it is lit.
  if (sphere && Length(Sub(light.position, p)) <= light.radius + 1.0e-5f) return false;
  if (sphere || light.kind == PreviewLight::Kind::Rect || light.kind == PreviewLight::Kind::Disk ||
      light.kind == PreviewLight::Kind::Cylinder || light.kind == PreviewLight::Kind::Mesh) {
    LightSample ls;
    if (!(sphere ? SampleSphereLight(light, p, u, v, &ls) : SampleAreaLight(light, p, u, v, &ls)) ||
        !(ls.pdf > 0.0f))
      return false;
    *wi = ls.wi;
    *irradiance = Mul(ls.radiance, float(count) / ls.pdf);
    *max_t = std::max(0.0f, ls.dist * (1.0f - 1.0e-4f));
    return true;
  }
  *irradiance = Mul(light.radiance, float(count));
  *max_t = 1.0e30f;
  if (light.kind == PreviewLight::Kind::Distant) {
    *wi = Normalize(Mul(light.direction, -1.0f));
    return true;
  }
  const Vec3 d = Sub(light.position, p);
  const float dist = Length(d);
  if (dist <= 1.0e-6f) return false;
  *wi = Mul(d, 1.0f / dist);
  *max_t = dist;
  if (!light.constant_attenuation) *irradiance = Mul(*irradiance, 1.0f / std::max(1.0e-4f, dist * dist));
  return true;
}

// What arrives along a ray through the volumes (light_volume.h). `surface`
// shades what the ray hits, whose own rays come back here, or returns the
// dome; `blocked` is the opaque visibility of a stretch. *first_t: the
// distance to the first event.
Vec3 VolumePath(const VolumeTrace &trace, VolumeRay ray, LvRng *rng, const LightCache &lights, bool shadows,
                const std::function<bool(const Vec3 &, const Vec3 &, float)> &blocked,
                const std::function<Vec3(const VolumeRay &, float *, float *)> &surface, float *first_t) {
  float hit = 1.0e30f;
  if (ray.inside) return surface(ray, &hit, first_t);
  const TracedVolumes &traced = *trace.volumes;
  const LvScene &s = traced.volumes.lv;
  const float nm[3] = {0.0f, 0.0f, 0.0f};
  float T[3] = {1.0f, 1.0f, 1.0f}, rad[3] = {0.0f, 0.0f, 0.0f};
  const auto add_light = [&](const Vec3 &e, float w) {
    rad[0] += T[0] * w * e.x;
    rad[1] += T[1] * w * e.y;
    rad[2] += T[2] * w * e.z;
  };
  for (int event = 0; ; ++event) {
    const float o[3] = {ray.org.x, ray.org.y, ray.org.z}, d[3] = {ray.dir.x, ray.dir.y, ray.dir.z};
    const float pf = s.nflame && ray.pdf > 0.0f ? 1.0f / ray.pdf : 0.0f;
    const LvRng before = *rng;
    const float T0[3] = {T[0], T[1], T[2]};
    float add[3] = {0.0f, 0.0f, 0.0f}, t = 0.0f;
    int k = 0;
    // First as if nothing were in the way. Only if that is not what happens
    // is the surface needed; the same random numbers then lead up to it.
    int e = lv_track(&s, traced.lanes, nm, o, d, 1.0e30f, pf, T, add, rng, &t, &k);
    if (e != LV_SCATTER || blocked(ray.org, ray.dir, t)) {
      float seen = 1.0e30f;
      hit = 1.0e30f;
      const Vec3 c = surface(ray, &hit, &seen);
      if (event == 0) *first_t = seen;
      *rng = before;
      for (int j = 0; j < 3; ++j) { T[j] = T0[j]; add[j] = 0.0f; }
      e = lv_track(&s, traced.lanes, nm, o, d, hit, pf, T, add, rng, &t, &k);
      if (e == LV_PASS) add_light(c, 1.0f);
    }
    for (int j = 0; j < 3; ++j) rad[j] += add[j];
    if (e != LV_SCATTER || event >= traced.max_events) break;
    if (event == 0) *first_t = t;
    ray.org = Add(ray.org, Mul(ray.dir, t));
    ray.camera.znear = 0.0f;
    const auto through = [&](const Vec3 &wi, float max_t) {
      float tr[3];
      const float p[3] = {ray.org.x, ray.org.y, ray.org.z}, w[3] = {wi.x, wi.y, wi.z};
      lv_transmittance(&s, traced.lanes, p, w, max_t, tr, rng);
      return Vec3{tr[0], tr[1], tr[2]};
    };
    Vec3 wi, light;
    float max_t = 0.0f, pdf = 0.0f;
    bool casts = true;
    if (SampleVolumeLight(lights, ray.org, rng, &wi, &light, &max_t, &casts)) {
      const float phase = lv_phase(&s.v[k], Dot(ray.dir, wi));
      if (!shadows || !casts) add_light(light, phase);
      else if (!blocked(ray.org, wi, max_t)) add_light(Mul(light, through(wi, max_t)), phase);
    }
    if (SampleFlame(traced, ray.org, rng, &wi, &max_t, &light, &pdf) && !blocked(ray.org, wi, max_t)) {
      const float phase = lv_phase(&s.v[k], Dot(ray.dir, wi));
      add_light(Mul(light, through(wi, max_t)), phase * PowerHeuristic(pdf, phase) / pdf);
    }
    if (*trace.dome && trace.dome->Sample(rng, &wi, &light, &pdf) && !blocked(ray.org, wi, 1.0e30f)) {
      const float phase = lv_phase(&s.v[k], Dot(ray.dir, wi));
      add_light(Mul(light, through(wi, 1.0e30f)), phase * PowerHeuristic(pdf, phase) / pdf);
    }
    const float u0 = lv_rnd(rng), u1 = lv_rnd(rng), u2 = lv_rnd(rng);
    float w[3];
    ray.pdf = lv_phase_sample(&s.v[k], d, u0, u1, u2, w);
    ray.dir = Normalize(Vec3{w[0], w[1], w[2]});
    ray.indirect = true;
    const float m = lv_max3(T);
    if (m < 0.5f) {  // roulette; white media keep their paths
      if (!(lv_rnd(rng) < 2.0f * m)) break;
      for (float &x : T) x /= 2.0f * m;
    }
  }
  return Vec3{rad[0], rad[1], rad[2]};
}

}  // namespace

lightusd::Image RenderImage(lrt_tri_scene *scene, const DirectScene *direct,
                            const std::vector<FlatTri> &tris,
                            const std::vector<TriMat> &mats,
                            const LightCache &scene_lights, const IblCache *ibl,
                            const CameraFrame &camera, const Options &opt,
                            int height,
                            const std::vector<Texture> *textures,
                            const std::vector<float> *tri_uvs,
                            const std::vector<float> *tri_uvs1,
                            const lrt_tlas *tlas,
                            const std::vector<Blas> *blas,
                            const std::vector<InstanceRT> *instances,
                            const ByteVec *tri_colors,
                            const std::vector<float> *tri_normals,
                            const std::vector<VolumeData> *volumes,
                            const std::vector<lightusd::tydra::LightRtOpenPBRParams>
                                *openpbr_mats,
                            const std::vector<TriangleSceneChunk> *triangle_chunks,
                            const std::vector<BackPlateImage> *backplates,
                            const std::vector<MtlxGeomPropRequest>* geomprop_requests,
                            const std::vector<float>* tri_geomprops,
                            const ByteVec* tri_geomprops_valid) {
  // MSAA's coverage-only samples cannot see opacityThreshold holes; shade
  // every sample when any material cuts out (instanced BLAS materials are
  // not in `mats`, so stay conservative there).
  bool scene_has_cutout = tlas != nullptr;
  for (const TriMat &m : mats)
    if (m.opacity_threshold > 0.0f) { scene_has_cutout = true; break; }
  LightCache reference_lights;
  if (opt.reference_camera_light || opt.reference_camera_light_add) {
    if (!opt.reference_camera_light) reference_lights = scene_lights;
    PreviewLight light;
    light.kind = PreviewLight::Kind::Point;
    light.position = camera.origin;
    light.direction = camera.forward;
    // The legacy diffuse term already treats a unit light as unit irradiance
    // at normal incidence. A normalized BSDF needs Hydra's SimpleLight scale.
    constexpr float kPi = 3.14159265358979323846f;
    const float radiance =
        opt.material_shading == Options::MaterialShading::LightRtBsdf
            ? kPi
            : 1.0f;
    light.radiance = Vec3{radiance, radiance, radiance};
    light.constant_attenuation = true;
    light.shadow_enable = false;
    reference_lights.finite.push_back(light);
    if (opt.reference_camera_light) ibl = nullptr;
  }
  const LightCache &lights =
      (opt.reference_camera_light || opt.reference_camera_light_add)
          ? reference_lights : scene_lights;
  lightusd::Image img;
  img.width = opt.width;
  img.height = height;
  img.channels = 4;
  const bool data_aov = opt.aov != CaptureAov::Color;
  const bool linear_color_pfm =
      ((opt.mtlx_runtime && opt.path_trace) || opt.traced_volumes) &&
      opt.output.size() >= 4 && opt.output.substr(opt.output.size()-4) == ".pfm";
  // --gsplat-kernel cycles, path-traced volumes: .exr is scene-linear (no display transform), as
  // in the splat-only Cycles renderer and Blender's EXR output.
  std::string out_ext = opt.output.size() >= 4
                            ? opt.output.substr(opt.output.size() - 4)
                            : std::string();
  for (char &ch : out_ext) ch = char(std::tolower(static_cast<unsigned char>(ch)));
  const bool linear_color_exr = (opt.gsplat_cycles || opt.traced_volumes) && out_ext == ".exr";
  const bool float_output = data_aov || linear_color_pfm || linear_color_exr;
  img.bpp = float_output ? 32 : 8;
  img.format = float_output ? lightusd::Image::PixelFormat::Float : lightusd::Image::PixelFormat::UInt;
  img.data.resize(size_t(img.width) * size_t(img.height) * 4 * (float_output ? 4 : 1));
  float aspect = float(img.width) / float(img.height);
  // Pixel rectangle that can see a triangle: the triangles' bounding box
  // projected through the (static, perspective) camera, widened by 2 pixels.
  // A coverage test outside it skips the triangle query (analytic primitives
  // are still tested). Disabled when a box corner is not in front of the camera.
  int tri_x0 = 0, tri_x1 = img.width, tri_y0 = 0, tri_y1 = img.height;
  bool tri_rect = false;
  if (!tlas && !camera.ortho && !tris.empty() &&
      !(direct && (direct->gsplat_motion || direct->camera_keys.size() > 1))) {
    Vec3 lo = tris[0].p0, hi = tris[0].p0;
    for (const FlatTri &ft : tris)
      for (const Vec3 &p : {ft.p0, ft.p1, ft.p2}) {
        lo.x = std::min(lo.x, p.x); lo.y = std::min(lo.y, p.y); lo.z = std::min(lo.z, p.z);
        hi.x = std::max(hi.x, p.x); hi.y = std::max(hi.y, p.y); hi.z = std::max(hi.z, p.z);
      }
    const double pad = 1.0e-4 * std::max({double(hi.x) - lo.x, double(hi.y) - lo.y,
                                          double(hi.z) - lo.z, 1.0e-6});
    const double tan_y = std::tan(double(camera.yfov) * 0.5);
    double sx0 = 1e30, sx1 = -1e30, sy0 = 1e30, sy1 = -1e30;
    bool ok = std::isfinite(tan_y) && tan_y > 0.0;
    for (int c = 0; c < 8 && ok; ++c) {
      const double P[3] = {(c & 1 ? hi.x + pad : lo.x - pad), (c & 2 ? hi.y + pad : lo.y - pad),
                           (c & 4 ? hi.z + pad : lo.z - pad)};
      const double v[3] = {P[0] - camera.origin.x, P[1] - camera.origin.y, P[2] - camera.origin.z};
      const double z = v[0] * camera.forward.x + v[1] * camera.forward.y + v[2] * camera.forward.z;
      if (!(z > 1.0e-9)) { ok = false; break; }
      const double px = (v[0] * camera.right.x + v[1] * camera.right.y + v[2] * camera.right.z) /
                        (z * double(aspect) * tan_y);
      const double py = (v[0] * camera.up.x + v[1] * camera.up.y + v[2] * camera.up.z) / (z * tan_y);
      const double sx = (px - camera.shift_x + 1.0) * 0.5, sy = (1.0 + camera.shift_y - py) * 0.5;
      sx0 = std::min(sx0, sx); sx1 = std::max(sx1, sx);
      sy0 = std::min(sy0, sy); sy1 = std::max(sy1, sy);
    }
    if (ok && std::isfinite(sx0) && std::isfinite(sx1) && std::isfinite(sy0) && std::isfinite(sy1)) {
      tri_rect = true;
      tri_x0 = int(std::max(-1.0e6, std::floor(sx0 * img.width) - 2.0));
      tri_x1 = int(std::min(1.0e6, std::ceil(sx1 * img.width) + 2.0));
      tri_y0 = int(std::max(-1.0e6, std::floor(sy0 * img.height) - 2.0));
      tri_y1 = int(std::min(1.0e6, std::ceil(sy1 * img.height) + 2.0));
    }
  }
  // No analytic primitive can cover a sample: then a pixel outside the
  // triangles' screen rectangle is plain transparent background.
  const bool direct_empty =
      !direct || (!direct->spheres && !direct->has_round_curves() &&
                  !direct->has_flat_curves() && !direct->points &&
                  !direct->has_ellipses() && !direct->bez_curves && !direct->tets &&
                  direct->shapes.empty() && !direct->gsplat_scene);
  // -msaa shading per surface (as Storm): with a transparent background and no
  // cut-outs, a covered sample on another surface than the centre's is shaded
  // itself. tri_query: the triangle each sample sees can be found without
  // shading (no instancing, no analytic primitives).
  const bool per_surface = opt.msaa > 0 && opt.transparent_background && !scene_has_cutout;
  const bool tri_query = per_surface && !tlas && direct_empty;
  // Exactly `samples` anti-aliasing samples, distributed by the Halton(2,3)
  // low-discrepancy sequence (PixelJitter). This supersedes the old
  // ceil(sqrt(N))^2 regular grid, which both rounded the sample count up to a
  // square and aliased against regular geometry/texture patterns; Halton spreads
  // the same N samples evenly while staying fully deterministic in `s`.
  int spp = data_aov ? 1 : std::max(1, opt.samples);
  if (!data_aov && opt.path_trace && opt.mtlx_runtime) {
    const uint32_t requested=opt.path_trace_samples ? opt.path_trace_samples :
        (opt.path_trace_quality==Options::PathTraceQuality::Final ? 256u : 32u);
    spp=static_cast<int>(requested);
  }
  SubsurfaceBoundaries subsurface_boundaries;
  if (opt.cpu_subsurface_random_walk && !data_aov) {
    std::map<std::pair<uint32_t, uint32_t>, std::vector<float>> soups;
    auto eligible = [](const TriMat &mat, const auto &params) {
      return mat.openpbr_id < params.size() && SupportsSubsurfaceWalk(params[mat.openpbr_id]);
    };
    auto append = [&](uint32_t instance, uint32_t mat, const Vec3 &a,
                      const Vec3 &b, const Vec3 &c) {
      auto &soup = soups[{instance, mat}];
      soup.insert(soup.end(), {a.x, a.y, a.z, b.x, b.y, b.z, c.x, c.y, c.z});
    };
    if (tlas && blas && instances) {
      for (size_t id = 0; id < instances->size(); ++id) {
        const auto &instance = (*instances)[id];
        if (instance.blas_id >= blas->size()) continue;
        const auto &mesh = (*blas)[instance.blas_id];
        if (mesh.is_curve || !mesh.scene) continue;
        for (size_t i = 0; i < mesh.tris.size(); ++i) {
          const uint32_t mat = mesh.tris[i].mat_id;
          if (mat >= mesh.mat_table.size() || !eligible(mesh.mat_table[mat], mesh.openpbr_table))
            continue;
          float v[9];
          if (!lrt_tri_get_verts(mesh.scene, static_cast<uint32_t>(i), v, v + 3, v + 6))
            continue;
          auto world = [&](const float *p) {
            return TransformPointO2W(instance.o2w, Vec3{p[0], p[1], p[2]});
          };
          append(static_cast<uint32_t>(id), mat, world(v), world(v + 3), world(v + 6));
        }
      }
    } else if (openpbr_mats) {
      for (const auto &tri : tris) {
        if (tri.mat_id < mats.size() && eligible(mats[tri.mat_id], *openpbr_mats) &&
            PurposeVisible(tri.purpose_bit, opt.purpose_mask))
          append(UINT32_MAX, tri.mat_id, tri.p0, tri.p1, tri.p2);
      }
    }
    for (const auto &[key, soup] : soups) {
      auto boundary = BuildSubsurfaceBoundary(soup);
      if (boundary) subsurface_boundaries.meshes.emplace(key, std::move(boundary));
    }
  }
  const DomeSampler dome_sampler(opt.traced_volumes ? ibl : nullptr);
  const bool curve_filter = opt.curve_filter && !data_aov && opt.msaa <= 0 && direct &&
                            !opt.traced_volumes &&
                            !direct->round_curve_chunks.empty();
  if (opt.curve_filter && opt.msaa > 0)
    std::cerr << "warning: -curveFilter does nothing with -msaa.\n";
  // Half a pixel, less when more samples share it: the image then converges to
  // the unfiltered one.
  const float curve_filter_scale = 0.5f / std::sqrt(float(spp));
  // ... and at most 16 mean curve radii.
  float curve_filter_max = 0.0f;
  if (curve_filter) {
    double sum = 0.0;
    size_t n = 0;
    for (const CurveSceneChunk &chunk : direct->round_curve_chunks) {
      const size_t count = chunk.runs.count;
      for (size_t i = 0; chunk.scene && i < 64 && count; ++i) {
        float a[3], b[3], r0, r1;
        if (lrt_tri_curve_segment(chunk.scene.get(), uint32_t(count * i / 64), a, b, &r0,
                                  &r1) != LRT_RESULT_OK) continue;
        sum += 0.5 * (double(r0) + double(r1));
        ++n;
      }
    }
    if (n) curve_filter_max = float(16.0 * sum / double(n));
  }
  std::atomic<bool> diagnostic_exhausted{false};
  std::atomic<bool> materialx_error{false};
  std::atomic<bool> volume_material_error{false};
  const unsigned nthreads = std::min<unsigned>(WorkerThreadCount(opt.threads),
                                                img.height > 0 ? unsigned(img.height) : 1u);
  size_t bound_volume_count = 0;
  if (volumes) for (const VolumeData& volume : *volumes)
    if (volume.materialx_volume.materialx_binding) ++bound_volume_count;

  // Scanlines are independent and write to disjoint pixel ranges, so render
  // them in parallel. Result is deterministic regardless of thread scheduling.
  // Workers pull rows from a shared counter: the object usually covers the
  // middle of the frame, so fixed bands of rows left most threads idle.
  std::atomic<int> next_row{0};
  // -subd direct on a GPU: trace the plain (non-MSAA, static camera) primary
  // samples' patch hits in one batch; sample_at's queries pick them up.
  const bool subd_gpu_primary = g_subd_direct_scene && GetSubdGpu() != SubdGpuBackend::None &&
                                opt.msaa <= 0 && !(direct && direct->camera_keys.size() > 1) &&
                                !(direct && direct->gsplat_motion);
  if (subd_gpu_primary) SubdGpuPrimaryPass(camera, img.width, img.height, spp, opt.stats);
  auto render_rows = [&]() {
    std::vector<std::unique_ptr<lightusd::tydra::MtlxVolumeEvaluator>> volume_evaluators;
    if (volumes) {
      volume_evaluators.resize(volumes->size());
      lightusd::tydra::MtlxConverter converter;
      lightusd::tydra::MtlxConvertOptions volume_options;
      const uint64_t total_texture_budget = opt.texture_budget_mb > 0
          ? uint64_t(opt.texture_budget_mb) * 1024u * 1024u : uint64_t(256) * 1024u * 1024u;
      const uint64_t cache_count = uint64_t(std::max(1u, nthreads)) *
                                   std::max<size_t>(1, bound_volume_count);
      volume_options.volume_texture_max_decoded_bytes = static_cast<size_t>(
          std::max<uint64_t>(1, total_texture_budget / cache_count));
      converter.SetOptions(volume_options);
      for (size_t i = 0; i < volumes->size(); ++i) {
        if (!(*volumes)[i].materialx_volume.materialx_binding) continue;
        volume_evaluators[i] = converter.CreateVolumeEvaluator((*volumes)[i].materialx_volume);
        if (!volume_evaluators[i]) {
          if (!volume_material_error.exchange(true, std::memory_order_relaxed))
            std::cerr << "MaterialX volume setup: " << converter.GetError() << "\n";
          return;
        }
      }
    }
    CurveLayers curve_layers;
    for (int y = next_row.fetch_add(1, std::memory_order_relaxed); y < img.height;
         y = next_row.fetch_add(1, std::memory_order_relaxed)) {
      for (int x = 0; x < img.width; x++) {
        Vec3 color{0.0f, 0.0f, 0.0f};
        float covered = 0.0f;  // samples whose primary ray hit a surface
        float curve_cover = 0.0f;  // -curveFilter: of the last sample
        // -msaa per-surface: the centre's surface (mat_id) while its samples
        // are queried; a sample on a coincident layer of it reports
        // kSameLayerTri.
        uint32_t layer_mat = LRT_TRI_NO_HIT;
        static constexpr uint32_t kSameLayerTri = LRT_TRI_NO_HIT - 1;
        // One primary sample at sub-pixel offset (jx, jy); `s` seeds the
        // per-sample streams. Sets *hit when the primary ray hit a surface.
        // coverage_only: report *hit only (Shade's hit test, no shading).
        auto sample_at = [&](int s, float jx, float jy, float *hit_t, bool *hit,
                             bool coverage_only = false,
                             uint32_t *tri_out = nullptr) -> Vec3 {
          float fx = (float(x) + jx) / float(img.width);
          float fy = (float(y) + jy) / float(img.height);
          if (direct && direct->gsplat_motion) {
            // Stratified shutter time per pixel (Cramer-Patterson rotation);
            // it drives the camera and every splat along this sample's path.
            uint32_t hpx = (uint32_t(y) * uint32_t(img.width) + uint32_t(x)) *
                           0x9e3779b1u;
            hpx ^= hpx >> 16;
            hpx *= 0x85ebca6bu;
            hpx ^= hpx >> 13;
            const float tm = (float(s) + 0.5f) / float(spp) +
                             float(hpx >> 8) * (1.0f / 16777216.0f);
            g_gsplat_ray_time = tm - std::floor(tm);
          }
          CameraFrame lerped;
          const bool moving = direct && direct->camera_keys.size() > 1;
          if (moving) lerped = LerpCameraFrame(direct->camera_keys, g_gsplat_ray_time);
          const CameraFrame &sample_camera = moving ? lerped : camera;
          Vec3 org;
          Vec3 dir;
          MakeRay(sample_camera, aspect, fx, fy, &org, &dir);
          if (jx == 0.5f && jy == 0.5f) { g_centre_org = org; g_centre_dir = dir; }
          // One-pixel ray differentials for texture footprint / mip LOD
          // (origin + dir cover both pinhole and ortho cameras). A coverage
          // test uses them only to resolve instanced (TLAS) hits.
          RayDiff rd;
          if (!coverage_only || tlas) {
            MakeRay(sample_camera, aspect, fx + 1.0f / float(img.width), fy, &rd.ox,
                    &rd.dx);
            MakeRay(sample_camera, aspect, fx, fy + 1.0f / float(img.height), &rd.oy,
                    &rd.dy);
            rd.valid = true;
          }
          CameraFrame ray_camera=sample_camera;
          if (!sample_camera.ortho) {
            const float cosine=std::max(1.0e-6f,Dot(sample_camera.forward,dir));
            ray_camera.znear/=cosine; ray_camera.zfar/=cosine;
          }
          if (tri_out) {
            // The visible triangle Shade would pick (plain triangle scenes
            // only: no instancing, no analytic primitives), without shading.
            *tri_out = LRT_TRI_NO_HIT;
            lrt_ray ray;
            ray.org[0] = org.x; ray.org[1] = org.y; ray.org[2] = org.z;
            ray.dir[0] = dir.x; ray.dir[1] = dir.y; ray.dir[2] = dir.z;
            ray.tmin = ray_camera.znear;
            ray.tmax = ray_camera.zfar;
            lrt_hit th;
            const bool visible =
                triangle_chunks && !triangle_chunks->empty()
                    ? IntersectVisibleTriangleChunks(*triangle_chunks, tris, ray,
                                                     opt.purpose_mask, &th)
                    : IntersectVisibleTriangles(scene, tris, ray, opt.purpose_mask, &th);
            const bool visible_any = SubdDirectClosest(
                tris, ray, opt.purpose_mask, visible && th.prim_id != LRT_TRI_NO_HIT, &th);
            *hit = visible_any && th.prim_id != LRT_TRI_NO_HIT && size_t(th.prim_id) < tris.size();
            if (*hit) *tri_out = th.prim_id;
            *hit_t = *hit ? th.t : 0.0f;
            // On another surface than layer_mat (the centre's): a layer of
            // layer_mat at nearly the same depth makes it the same surface.
            if (*hit && layer_mat != LRT_TRI_NO_HIT && tris[th.prim_id].mat_id != layer_mat &&
                SurfaceHitNear(scene, triangle_chunks, tris, ray, th.t, layer_mat))
              *tri_out = kSameLayerTri;
            return Vec3{0, 0, 0};
          }
          if (coverage_only) {
            // Outside the triangles' screen rectangle only analytic
            // primitives can cover the sample.
            const bool no_tris = tri_rect && (x + 1 < tri_x0 || x > tri_x1 ||
                                              y + 1 < tri_y0 || y > tri_y1);
            *hit = PrimaryCovered(no_tris ? nullptr : scene, direct, tris, ray_camera, opt,
                                  org, dir, textures, tlas, blas, instances, rd,
                                  no_tris ? nullptr : triangle_chunks, geomprop_requests);
            *hit_t = 0.0f;
            return Vec3{0, 0, 0};
          }
          float primary_hit_t = ray_camera.zfar;
          const uint64_t sample_seed = (opt.path_trace && opt.mtlx_runtime) || opt.cpu_subsurface_random_walk ?
              Mix64(uint64_t(opt.path_trace_seed) ^
                    Mix64(uint64_t(y)*uint64_t(img.width)+uint64_t(x)) ^
                    Mix64(uint64_t(s)+0x9e3779b97f4a7c15ULL)) : 0;
          const auto shade_ray = [&](const Vec3 &from, const Vec3 &along, const CameraFrame &from_camera,
                                 const RayDiff &diff, int depth, bool indirect, uint64_t seed, float *t) {
            return Shade(scene, direct, tris, mats, lights, ibl, from_camera, opt,
                            from, along, textures, tri_uvs, tri_uvs1, tlas, blas,
                            instances, diff, depth, tri_colors, tri_normals,
                            openpbr_mats,
                            indirect, triangle_chunks, t,
                            opt.diagnostic_emission ? &diagnostic_exhausted : nullptr,
                            seed,
                            opt.mtlx_runtime ? &materialx_error : nullptr,
                            geomprop_requests, tri_geomprops,
                            tri_geomprops_valid,
                            opt.cpu_subsurface_random_walk ? &subsurface_boundaries : nullptr);
          };
          // The primary ray from another origin, for the curve filter's layers.
          const auto shade = [&](const Vec3 &from, float *hit_t_out) {
            return shade_ray(from, dir, ray_camera, rd, 0, false, sample_seed, hit_t_out);
          };
          Vec3 surf;
          if (opt.traced_volumes) {
            LvRng rng, light_rng;
            lv_seed(&rng, uint32_t(y) * uint32_t(img.width) + uint32_t(x),
                    uint32_t(s) ^ (opt.path_trace_seed << 16));
            lv_seed(&light_rng, uint32_t(y) * uint32_t(img.width) + uint32_t(x),
                    ~(uint32_t(s) ^ (opt.path_trace_seed << 16)));
            VolumeTrace trace;
            const auto path = [&](const VolumeRay &ray, LvRng *numbers, float *first) {
              return VolumePath(
                  trace, ray, numbers, lights, opt.shadows,
                  [&](const Vec3 &from, const Vec3 &along, float t) {
                    return (tlas ? OccludedTLAS(tlas, from, along, along, t)
                                 : Occluded(scene, tris, from, along, along, t, direct,
                                            opt.purpose_mask, triangle_chunks)) ||
                           OccludedGsplat(direct, from, along, along, t);
                  },
                  [&](const VolumeRay &r, float *at, float *seen) {
                    *seen = r.camera.zfar;
                    const bool both_sides = t_see_back_faces;
                    t_see_back_faces = r.indirect;
                    Vec3 c = shade_ray(r.org, r.dir, r.camera, r.rd, r.depth, r.indirect, r.seed, seen);
                    t_see_back_faces = both_sides;
                    *at = data_aov ? *seen : trace.surface_t;
                    if (*at < r.camera.zfar) return c;
                    *at = *seen = 1.0e30f;
                    if (r.indirect && ibl && ibl->valid) {
                      const float w = r.pdf > 0.0f && dome_sampler
                                          ? PowerHeuristic(r.pdf, dome_sampler.Pdf(r.dir)) : 1.0f;
                      c = Add(opt.bg, Mul(SampleEnv(ibl->env, EnvDir(*ibl, r.dir)), w));
                    } else if (r.indirect && lights.has_dome) {
                      c = Add(opt.bg, lights.env_color);
                    }
                    return c;
                  },
                  first);
            };
            trace.volumes = opt.traced_volumes.get();
            trace.dome = &dome_sampler;
            trace.rng = &light_rng;
            // A ray from a surface draws its own numbers: those of the path
            // that led there are used a second time, up to that surface.
            trace.radiance = [&](const VolumeRay &ray, float *first) {
              const uint32_t a = lv_u32(&light_rng), b = lv_u32(&light_rng);
              LvRng numbers;
              lv_seed(&numbers, a, b);
              return path(ray, &numbers, first);
            };
            const VolumeTraceScope scope(&trace);
            VolumeRay ray;
            ray.org = org;
            ray.dir = Normalize(dir);
            ray.camera = ray_camera;
            ray.rd = rd;
            ray.seed = sample_seed;
            surf = path(ray, &rng, &primary_hit_t);
          } else {
            if (curve_filter) g_curve_layer.mode = CurveLayer::Mode::Without;
            surf = shade(org, &primary_hit_t);
          }
          if (!data_aov && backplates) {
            for (const BackPlateImage &backplate : *backplates) {
              if (!backplate.valid()) continue;
              Vec3 plate_color;
              float plate_alpha = 0.0f;
              float plate_depth = 0.0f;
              if (SampleBackPlate(backplate, fx, fy, &plate_color, &plate_alpha,
                                  &plate_depth)) {
                const bool no_surface = primary_hit_t >= ray_camera.zfar;
                const bool plate_in_front = !backplate.depth.empty() &&
                                            plate_depth > 0.0f &&
                                            plate_depth < primary_hit_t;
                if (no_surface || plate_in_front) {
                  surf = Add(Mul(plate_color, plate_alpha),
                             Mul(surf, 1.0f - plate_alpha));
                }
              }
            }
          }
          if (!data_aov && !opt.diagnostic_emission && volumes && !volumes->empty()) {
            surf = CompositeVolumes(*volumes, org, dir, surf, lights,
                                    opt.ambient, primary_hit_t, ray_camera,
                                    opt.volume_level_set, &volume_evaluators,
                                    &volume_material_error, ibl, scene, tris, direct,
                                    tlas, triangle_chunks, opt);
          }
          if (curve_filter)
            surf = BlendCurveLayers(*direct, org, dir, rd, ray_camera.znear, primary_hit_t,
                                    curve_filter_scale, curve_filter_max,
                                    // a miss adds nothing to a transparent background
                                    opt.transparent_background && primary_hit_t >= ray_camera.zfar
                                        ? Vec3{0, 0, 0} : surf,
                                    shade, &curve_layers,
                                    &curve_cover);
          *hit_t = primary_hit_t;
          *hit = primary_hit_t < ray_camera.zfar;
          return surf;
        };
        int divisor = spp;
        if (opt.msaa > 0) {
          // usdrecord/Storm multisampling: coverage from opt.msaa samples, each
          // surface shaded once per pixel. Samples on the centre's triangle
          // take the centre's shade; with a transparent background (and no
          // cut-outs) a sample on another surface is shaded itself, so edges
          // between surfaces blend as in Storm. On an opaque background
          // covered samples take the centre's shade (their own only when the
          // centre misses). No depth
          // test picks between surfaces: a threshold would flip on round-off
          // between two near-identical scenes and fake a change.
          if (opt.transparent_background && direct_empty && tri_rect &&
              (x + 1 < tri_x0 || x > tri_x1 || y + 1 < tri_y0 || y > tri_y1)) {
            // Nothing can be hit anywhere in this pixel.
            divisor = opt.msaa;
            goto pixel_done;
          }
          {
          float center_t = 0.0f;
          bool center_hit = false;
          Vec3 center{0.0f, 0.0f, 0.0f};
          // A centre that hits nothing is never used (each sample then shades
          // itself); with a transparent background skip Shade for it.
          if (opt.transparent_background)
            sample_at(0, 0.5f, 0.5f, &center_t, &center_hit, /*coverage_only=*/true);
          if (!opt.transparent_background || center_hit)
            center = sample_at(0, 0.5f, 0.5f, &center_t, &center_hit);
          uint32_t center_tri = LRT_TRI_NO_HIT;
          if (per_surface && center_hit && tri_query) {
            bool h = false;
            float ct = 0.0f;
            sample_at(0, 0.5f, 0.5f, &ct, &h, false, &center_tri);
            if (center_tri != LRT_TRI_NO_HIT && !opt.msaa_per_primitive)
              layer_mat = tris[center_tri].mat_id;
          }
          for (int s = 0; s < opt.msaa; ++s) {
            float jx, jy;
            MsaaSamplePosition(s, opt.msaa, &jx, &jy);
            float t = 0.0f;
            bool hit = false;
            if (per_surface && center_hit) {
              // Storm shades each primitive covering the pixel once: a sample
              // on the centre's surface takes the centre's shade, a sample on
              // another surface its own. -msaaPerPrimitive (on with
              // -usdrecordLook) makes a surface a triangle, as Storm.
              // -msaaPerMesh makes it a mesh job (one mesh, or one geom
              // subset of it: its mat_id) plus layers coincident with it, so
              // which of two triangles owns a sample near their shared edge
              // cannot change the pixel.
              uint32_t tri = LRT_TRI_NO_HIT;
              if (tri_query) {
                sample_at(s, jx, jy, &t, &hit, false, &tri);
                if (!hit) continue;
                ++covered;
                if (tri == center_tri || tri == kSameLayerTri ||
                    (!opt.msaa_per_primitive && center_tri != LRT_TRI_NO_HIT &&
                     tris[tri].mat_id == tris[center_tri].mat_id)) {
                  color = Add(color, center);
                  continue;
                }
              }
              g_centre_attr = true;
              const Vec3 own = sample_at(s, jx, jy, &t, &hit);
              g_centre_attr = false;
              if (!hit) continue;
              if (!tri_query) ++covered;
              color = Add(color, own);
              continue;
            }
            // When the centre hit, a sample's own shade is only needed if it
            // misses on an opaque background; with a transparent one, only
            // coverage matters.
            const bool coverage_only =
                center_hit && opt.transparent_background && !scene_has_cutout;
            if (!coverage_only && opt.transparent_background) {
              // Centre missed (mostly background): a sample that hits nothing
              // adds nothing, and Shade hits only where PrimaryCovered does,
              // so test coverage first and shade only covered samples.
              sample_at(s, jx, jy, &t, &hit, /*coverage_only=*/true);
              if (!hit) continue;
            }
            // A sample covered where the centre misses (a silhouette) is a
            // fragment Storm still evaluates at the pixel centre, its
            // attributes extrapolated past the edge.
            g_centre_attr = per_surface && !center_hit && !coverage_only;
            const Vec3 surf = sample_at(s, jx, jy, &t, &hit, coverage_only);
            g_centre_attr = false;
            if (!hit) {
              if (!opt.transparent_background) color = Add(color, surf);
              continue;
            }
            ++covered;
            color = Add(color, center_hit ? center : surf);
          }
          divisor = opt.msaa;
          }
        } else {
          for (int s = 0; s < spp; s++) {
            float jx, jy;
            PixelJitter(s, spp, &jx, &jy);
            float t = 0.0f;
            bool hit = false;
            if (subd_gpu_primary)
              SubdSetPrimarySample((int64_t(y) * img.width + x) * spp + s);
            const Vec3 surf = sample_at(s, jx, jy, &t, &hit);
            SubdSetPrimarySample(-1);
            // usdrecord clears to (0,0,0,0): with a transparent background a
            // miss adds nothing and the pixel is premultiplied by coverage.
            if (!hit && opt.transparent_background && curve_cover <= 0.0f) continue;
            covered += hit ? 1.0f : curve_cover;
            color = Add(color, surf);
          }
        }
      pixel_done:
        color = Mul(color, 1.0f / float(divisor));
        const float alpha =
            opt.transparent_background ? float(covered) / float(divisor) : 1.0f;
        size_t ofs = (size_t(y) * size_t(img.width) + size_t(x)) * 4;
        if (float_output) {
          const float values[4] = {color.x, color.y, color.z, alpha};
          std::memcpy(img.data.data() + ofs * sizeof(float), values, sizeof(values));
          continue;
        }
        img.data[ofs + 0] = opt.diagnostic_emission
                                ? EncodeDiagnosticSRGB(color.x)
                                : ToSRGB8(color.x, opt.srgb_display_transform);
        img.data[ofs + 1] = opt.diagnostic_emission
                                ? EncodeDiagnosticSRGB(color.y)
                                : ToSRGB8(color.y, opt.srgb_display_transform);
        img.data[ofs + 2] = opt.diagnostic_emission
                                ? EncodeDiagnosticSRGB(color.z)
                                : ToSRGB8(color.z, opt.srgb_display_transform);
        img.data[ofs + 3] = uint8_t(std::lround(alpha * 255.0f));
      }
    }
  };
  if (nthreads <= 1) {
    render_rows();
  } else {
    std::vector<std::unique_ptr<StackThread>> pool;
    const unsigned workers = std::min<unsigned>(nthreads, unsigned(std::max(1, img.height)));
    pool.reserve(workers);
    for (unsigned t = 0; t < workers; ++t)
      pool.push_back(std::make_unique<StackThread>(render_rows));
    for (auto &th : pool) th->join();
  }
  if (subd_gpu_primary) {
    if (opt.stats) SubdGpuPrimaryReport();
    SubdGpuPrimaryClear();
  }
  if (materialx_error.load(std::memory_order_relaxed)) {
    std::cerr << "MaterialX surface evaluation failed during rendering.\n";
    return {};
  }
  if (diagnostic_exhausted.load(std::memory_order_relaxed)) {
    std::cerr << "CPU material diagnostic exceeds the maximum 16 transparency layers.\n";
    return {};
  }
  if (volume_material_error.load(std::memory_order_relaxed)) {
    std::cerr << "MaterialX volume evaluation failed, exceeded limits, or produced negative coefficients.\n";
    return {};
  }
  return img;
}

bool LoadProgress(float progress, void *) {
  int percent = int(std::round(ClampFloat(progress, 0.0f, 1.0f) * 100.0f));
  std::cerr << "\rload: " << percent << "%" << std::flush;
  if (progress >= 1.0f) std::cerr << "\n";
  return true;
}

}  // namespace lusdr
