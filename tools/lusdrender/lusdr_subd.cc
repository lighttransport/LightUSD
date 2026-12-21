// SPDX-License-Identifier: Apache-2.0
// lusdrender -subd direct (see lusdr_subd.hh).

#include "lusdr_subd.hh"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iostream>
#include <limits>
#include <memory>
#include <string>

#include "lightrt_c_subd.h"
#include "lightrt_c_tri.h"
#include "lightrt_subd_kernel.h"
#include "lusdr_context.hh"
#include "lusdr_gpu_common.hh"
#include "lusdr_subd_gpu.hh"

namespace lusdr {

namespace {

bool g_subd_direct = false;
int g_subd_isolation = 4;
int g_subd_crease_isolation = 0;

}  // namespace

void SetPreviewSubdDirect(bool on, int isolation_level, int crease_isolation_level) {
  g_subd_direct = on;
  g_subd_isolation = std::max(1, std::min(isolation_level, 8));
  g_subd_crease_isolation = std::max(0, std::min(crease_isolation_level, 8));
}
bool PreviewSubdDirect() { return g_subd_direct; }
bool SubdDirectEnabled() { return g_subd_direct; }

thread_local SubdCapture *t_subd_capture = nullptr;

// Per patch: where its face's cage triangles are and how its (u,v) maps to
// the face parameter.
struct SubdPatchRef {
  uint32_t tri_base;   // global id of the face's first fan triangle
  uint8_t ntri;        // fan triangles emitted for the face
  uint8_t left;        // fan winding flipped (leftHanded xor mirrored world)
  uint16_t subface;    // 0xFFFF for a quad face, else the n-gon corner
  uint32_t corners;    // face corner count
  float o[2], du[2], dv[2];
};

struct SubdDirectScene {
  lrt_subd_scene *scene = nullptr;
  std::vector<SubdPatchRef> refs;
  float tmin_guard = 0.0f;  // self-intersection guard (a few convergence eps)
  ~SubdDirectScene() {
    if (scene) lrt_subd_scene_free(scene);
  }
};

const SubdDirectScene *g_subd_direct_scene = nullptr;

namespace {

SubdGpuBackend g_subd_gpu = SubdGpuBackend::None;
int g_subd_gpu_device = -1;

// GPU primary-ray hits of the current frame, indexed by (pixel, sample) as
// GenerateCameraRays orders them, plus a hash of each traced ray: a query uses
// a cached hit only when its ray is bit-identical (anything else -- secondary
// rays, MSAA patterns, moving cameras -- falls back to the CPU kernel).
struct PrimaryCache {
  const lrt_subd_scene *scene = nullptr;
  std::vector<lrt_subd_gpu_hit> hits;
  std::vector<uint64_t> keys;
  std::atomic<uint64_t> used{0}, fallback{0};
};
PrimaryCache &Primary() {
  static PrimaryCache v;
  return v;
}
thread_local int64_t t_primary_index = -1;

uint64_t RayKey(const float org[3], const float dir[3], float tmin, float tmax) {
  uint32_t w[8];
  std::memcpy(&w[0], org, 12);
  std::memcpy(&w[3], dir, 12);
  std::memcpy(&w[6], &tmin, 4);
  std::memcpy(&w[7], &tmax, 4);
  uint64_t h = 1469598103934665603ull;
  for (uint32_t x : w) {
    h ^= x;
    h *= 1099511628211ull;
    h ^= h >> 29;
  }
  return h;
}

}  // namespace

void SetSubdGpu(SubdGpuBackend backend, int device) {
  g_subd_gpu = backend;
  g_subd_gpu_device = device;
}

SubdGpuBackend GetSubdGpu() { return g_subd_gpu; }

void SubdSetPrimarySample(int64_t index) { t_primary_index = index; }

void SubdGpuPrimaryClear() {
  Primary().scene = nullptr;
  std::vector<lrt_subd_gpu_hit>().swap(Primary().hits);
  std::vector<uint64_t>().swap(Primary().keys);
}

bool SubdGpuPrimaryPass(const CameraFrame &camera, int w, int h, int spp, bool stats) {
  SubdGpuPrimaryClear();
  const SubdDirectScene *sc = g_subd_direct_scene;
  if (g_subd_gpu == SubdGpuBackend::None || !sc || !sc->scene || w <= 0 || h <= 0 ||
      spp <= 0)
    return true;
  const auto t0 = std::chrono::steady_clock::now();
  std::vector<lrt_ray> cam;
  GenerateCameraRays(camera, w, h, spp, &cam);
  std::vector<lrt_subd_ray> rays(cam.size());
  Primary().keys.resize(cam.size());
  for (size_t i = 0; i < cam.size(); ++i) {
    const lrt_ray &r = cam[i];
    lrt_subd_ray &q = rays[i];
    std::memcpy(q.org, r.org, 12);
    std::memcpy(q.dir, r.dir, 12);
    // QueryPatches' first query of a primary ray: [max(tmin, guard), tmax]
    q.tmin = std::max(r.tmin, sc->tmin_guard);
    q.tmax = r.tmax;
    Primary().keys[i] = RayKey(r.org, r.dir, r.tmin, r.tmax);
  }
  std::string err;
  if (!SubdGpuTrace(g_subd_gpu, g_subd_gpu_device, sc->scene, rays, &Primary().hits, &err)) {
    std::cerr << "-subd direct: " << SubdGpuBackendName(g_subd_gpu)
              << " primary trace failed (" << err << "); tracing patches on the CPU.\n";
    SubdGpuPrimaryClear();
    return false;
  }
  Primary().scene = sc->scene;
  Primary().used = 0;
  Primary().fallback = 0;
  if (stats) {
    const double secs =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    size_t nhit = 0;
    for (const lrt_subd_gpu_hit &hh : Primary().hits) nhit += hh.patch != LRT_SUBD_NO_HIT;
    std::cerr << "subd direct: " << SubdGpuBackendName(g_subd_gpu) << " primary pass "
              << rays.size() << " rays, " << nhit << " patch hits, " << secs << " s\n";
  }
  return true;
}

void SubdGpuPrimaryReport() {
  if (!Primary().scene) return;
  std::cerr << "subd direct: GPU primary hits used " << Primary().used.load()
            << ", CPU fallback " << Primary().fallback.load() << "\n";
}

namespace {

std::unique_ptr<SubdDirectScene> &Owned() {
  static std::unique_ptr<SubdDirectScene> v;
  return v;
}
std::vector<float> &AccBezier() {
  static std::vector<float> v;
  return v;
}
std::vector<uint8_t> &AccTransition() {
  static std::vector<uint8_t> v;
  return v;
}
std::vector<SubdPatchRef> &AccRefs() {
  static std::vector<SubdPatchRef> v;
  return v;
}

std::string TokenOr(const lightusd::UsdPrim &prim, const char *name,
                    const char *fallback) {
  const lightusd::Value *v = prim.GetPropertyValue(name);
  const auto t = v ? v->as_token() : nullptr;
  if (!t) return fallback;
  return std::string(t->data(), t->size());
}

// Face parameter (s, t) of patch `r` at (u, v) -> the cage triangle and its
// barycentrics (hit.u = weight of triangle vertex 1, hit.v = vertex 2).
void MapToCage(const SubdPatchRef &r, float u, float v, uint32_t *tri, float *bu,
               float *bv) {
  float s = r.o[0] + u * r.du[0] + v * r.dv[0];
  float t = r.o[1] + u * r.du[1] + v * r.dv[1];
  s = std::min(1.0f, std::max(0.0f, s));
  t = std::min(1.0f, std::max(0.0f, t));
  const uint32_t n = r.corners;
  uint32_t k = 1;
  float w1 = 0.0f, w2 = 0.0f;  // weights of fan corners k and k+1
  if (r.subface == 0xFFFF && n == 4) {
    if (s >= t) {
      k = 1;
      w1 = s - t;
      w2 = t;
    } else {
      k = 2;
      w1 = s;
      w2 = t - s;
    }
  } else if (n >= 3) {
    // Sub-quad j of an n-gon: corners v_j, mid(e_j), centroid, mid(e_{j-1}).
    // Its bilinear point as weights over the face corners, placed in a
    // regular n-gon, then located in the fan (linear-in-face primvars).
    const uint32_t j = r.subface % n;
    const uint32_t jn = (j + 1) % n, jp = (j + n - 1) % n;
    const float a = (1 - s) * (1 - t), b = s * (1 - t), c = s * t, d = (1 - s) * t;
    float qx = 0.0f, qy = 0.0f;
    auto add = [&](uint32_t i, float w) {
      const float ang = 6.283185307179586f * float(i) / float(n);
      qx += w * std::cos(ang);
      qy += w * std::sin(ang);
    };
    add(j, a + 0.5f * b + 0.5f * d);
    add(jn, 0.5f * b);
    add(jp, 0.5f * d);
    for (uint32_t i = 0; i < n; ++i) add(i, c / float(n));
    const float x0 = 1.0f, y0 = 0.0f;
    float best = -1e30f;
    for (uint32_t kk = 1; kk + 1 < n; ++kk) {
      const float a1 = 6.283185307179586f * float(kk) / float(n);
      const float a2 = 6.283185307179586f * float(kk + 1) / float(n);
      const float x1 = std::cos(a1), y1 = std::sin(a1);
      const float x2 = std::cos(a2), y2 = std::sin(a2);
      const float det = (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0);
      if (std::fabs(det) < 1e-12f) continue;
      const float l1 = ((qx - x0) * (y2 - y0) - (x2 - x0) * (qy - y0)) / det;
      const float l2 = ((x1 - x0) * (qy - y0) - (qx - x0) * (y1 - y0)) / det;
      const float m = std::min(std::min(l1, l2), 1.0f - l1 - l2);
      if (m > best) {
        best = m;
        k = kk;
        w1 = l1;
        w2 = l2;
      }
    }
  }
  uint32_t local = k - 1;
  if (local >= r.ntri) local = r.ntri ? uint32_t(r.ntri - 1) : 0u;
  w1 = std::min(1.0f, std::max(0.0f, w1));
  w2 = std::min(1.0f - w1, std::max(0.0f, w2));
  *tri = r.tri_base + local;
  if (r.left) {
    *bu = w2;
    *bv = w1;
  } else {
    *bu = w1;
    *bv = w2;
  }
}

struct LastHit {
  bool valid = false;
  uint32_t prim = 0;
  float t = 0.0f;
  Vec3 n{0, 0, 0};
};
thread_local LastHit t_last;

}  // namespace

bool BuildSubdCapture(const lightusd::UsdPrim &prim, const std::vector<float> &wpoints,
                      const std::vector<uint32_t> &counts,
                      const std::vector<uint32_t> &indices, double time,
                      const std::vector<char> *face_mask, SubdCapture *cap) {
  if (!g_subd_direct || !cap) return false;
  if (TokenOr(prim, "subdivisionScheme", "") != "catmullClark") return false;
  lightusd::tsd::Options options;
  options.scheme = lightusd::tsd::Scheme::CatmullClark;
  const std::string ib = TokenOr(prim, "interpolateBoundary", "edgeAndCorner");
  options.boundary = ib == "none" ? lightusd::tsd::BoundaryInterpolation::None
                     : ib == "edgeOnly" ? lightusd::tsd::BoundaryInterpolation::EdgeOnly
                                        : lightusd::tsd::BoundaryInterpolation::EdgeAndCorner;
  if (TokenOr(prim, "triangleSubdivisionRule", "catmullClark") == "smooth")
    options.triangle_subdivision = lightusd::tsd::TriangleSubdivision::Smooth;

  lightusd::tsd::MeshView view;
  view.points = wpoints.data();
  view.num_points = uint32_t(wpoints.size() / 3);
  view.face_vertex_counts = counts.data();
  view.num_faces = uint32_t(counts.size());
  view.face_vertex_indices = indices.data();
  view.num_face_vertex_indices = uint32_t(indices.size());
  const std::vector<int32_t> crease_indices = ReadIntArrayLazy(prim, "creaseIndices", time);
  const std::vector<int32_t> crease_lengths = ReadIntArrayLazy(prim, "creaseLengths", time);
  const std::vector<float> crease_sharpnesses =
      ReadFloatArrayLazy(prim, "creaseSharpnesses", time);
  const std::vector<int32_t> corner_indices = ReadIntArrayLazy(prim, "cornerIndices", time);
  const std::vector<float> corner_sharpnesses =
      ReadFloatArrayLazy(prim, "cornerSharpnesses", time);
  const std::vector<int32_t> hole_indices = ReadIntArrayLazy(prim, "holeIndices", time);
  if (!crease_indices.empty() && !crease_lengths.empty()) {
    view.crease_indices = crease_indices.data();
    view.num_crease_indices = uint32_t(crease_indices.size());
    view.crease_lengths = crease_lengths.data();
    view.num_crease_lengths = uint32_t(crease_lengths.size());
    view.crease_sharpnesses = crease_sharpnesses.data();
    view.num_crease_sharpnesses = uint32_t(crease_sharpnesses.size());
  }
  if (!corner_indices.empty() && corner_sharpnesses.size() == corner_indices.size()) {
    view.corner_indices = corner_indices.data();
    view.num_corners = uint32_t(corner_indices.size());
    view.corner_sharpnesses = corner_sharpnesses.data();
  }
  if (!hole_indices.empty()) {
    view.hole_indices = hole_indices.data();
    view.num_holes = uint32_t(hole_indices.size());
  }
  lightusd::tsd::PatchTableOptions po;
  po.isolation_level = g_subd_isolation;
  po.crease_isolation_level = g_subd_crease_isolation;
  lightusd::tsd::PatchTable table;
  std::string err;
  if (lightusd::tsd::BuildPatchTable(view, options, po, &table, &err) !=
      lightusd::tsd::Result::Success) {
    std::cerr << "-subd direct: " << prim.GetPath().str()
              << ": patch table failed (" << err << "), tessellating.\n";
    return false;
  }
  cap->Clear();
  cap->active = true;
  const size_t np = table.info.size();
  cap->bezier.reserve(np * 48);
  cap->info.reserve(np);
  const bool have_mask = face_mask && !face_mask->empty();
  for (size_t p = 0; p < np; ++p) {
    const uint32_t f = table.info[p].base_face;
    if (have_mask && (f >= face_mask->size() || !(*face_mask)[f])) continue;
    cap->bezier.insert(cap->bezier.end(), table.bezier.begin() + std::ptrdiff_t(p * 48),
                       table.bezier.begin() + std::ptrdiff_t(p * 48 + 48));
    cap->info.push_back(table.info[p]);
  }
  cap->face_first_tri.assign(counts.size(), UINT32_MAX);
  cap->face_ntri.assign(counts.size(), 0);
  cap->face_corners = counts;
  return true;
}

void SubdAccumReset() {
  AccBezier().clear();
  AccTransition().clear();
  AccRefs().clear();
}

void SubdAccumAppend(SubdCapture *cap, size_t global_tri_base) {
  if (!cap || !cap->active) return;
  for (size_t p = 0; p < cap->info.size(); ++p) {
    const lightusd::tsd::PatchInfo &pi = cap->info[p];
    const uint32_t f = pi.base_face;
    if (f >= cap->face_first_tri.size() || cap->face_first_tri[f] == UINT32_MAX ||
        cap->face_ntri[f] == 0)
      continue;  // face emitted no cage triangle (degenerate / masked)
    SubdPatchRef r;
    r.tri_base = uint32_t(global_tri_base + cap->face_first_tri[f]);
    r.ntri = cap->face_ntri[f];
    r.left = cap->left_handed ? 1 : 0;
    r.subface = pi.subface;
    r.corners = cap->face_corners[f];
    for (int c = 0; c < 2; ++c) {
      r.o[c] = pi.origin[c];
      r.du[c] = pi.du[c];
      r.dv[c] = pi.dv[c];
    }
    AccRefs().push_back(r);
    AccBezier().insert(AccBezier().end(), cap->bezier.begin() + std::ptrdiff_t(p * 48),
                        cap->bezier.begin() + std::ptrdiff_t(p * 48 + 48));
    AccTransition().push_back(pi.transition);
  }
  cap->Clear();
}

bool SubdAccumFinalize(bool stats) {
  g_subd_direct_scene = nullptr;
  Owned().reset();
  if (!g_subd_direct || AccRefs().empty()) {
    SubdAccumReset();
    return true;
  }
  lrt_subd_options so;
  lrt_subd_options_init(&so);
  char err[256] = {0};
  std::unique_ptr<SubdDirectScene> s(new SubdDirectScene());
  s->scene = lrt_subd_scene_build(AccBezier().data(), AccTransition().data(),
                                  uint32_t(AccRefs().size()), &so, err, sizeof(err));
  if (!s->scene) {
    std::cerr << "-subd direct: patch BVH build failed: " << err << "\n";
    SubdAccumReset();
    return false;
  }
  lrt_subd_image img;
  lrt_subd_scene_image(s->scene, &img);
  s->tmin_guard = 4.0f * img.eps;
  s->refs = std::move(AccRefs());
  if (stats) {
    std::cerr << "subd direct: " << s->refs.size() << " Bezier patches, "
              << (lrt_subd_scene_memory(s->scene) + s->refs.size() * sizeof(SubdPatchRef)) /
                     1024.0 / 1024.0
              << " MiB (patches + BVH + cage map), eps " << img.eps << "\n";
  }
  SubdAccumReset();
  Owned() = std::move(s);
  g_subd_direct_scene = Owned().get();
  return true;
}

namespace {

// Closest acceptable patch hit in [tmin, tmax]; skips purpose-invisible and
// back-face-culled single-sided faces like IntersectVisibleTriangles.
bool QueryPatches(const SubdDirectScene &sc, const std::vector<FlatTri> &tris,
                  const lrt_ray &ray, uint32_t purpose_mask, float tmax,
                  bool any, uint32_t *tri, float *t, float *bu, float *bv, Vec3 *n) {
  const bool cull = CullSingleSidedBackFaces();
  float tmin = std::max(ray.tmin, sc.tmin_guard);
  // GPU primary pass: the closest patch hit of this exact ray in
  // [tmin, ray.tmax] is known; the first iteration below then needs no trace.
  lrt_subd_hit gpu_h;
  bool have_gpu = false;
  if (t_primary_index >= 0 && Primary().scene == sc.scene &&
      size_t(t_primary_index) < Primary().hits.size()) {
    if (Primary().keys[size_t(t_primary_index)] ==
        RayKey(ray.org, ray.dir, ray.tmin, ray.tmax)) {
      const lrt_subd_gpu_hit &g = Primary().hits[size_t(t_primary_index)];
      Primary().used.fetch_add(1, std::memory_order_relaxed);
      if (g.patch == LRT_SUBD_NO_HIT || g.t > tmax) return false;
      lrt_subd_image img;
      lrt_subd_scene_image(sc.scene, &img);
      const float *cp = &img.patches[size_t(g.patch) * 48];
      gpu_h.t = g.t;
      gpu_h.u = g.u;
      gpu_h.v = g.v;
      gpu_h.patch = g.patch;
      lrt_subd_normal(cp, g.u, g.v, gpu_h.ng);
      have_gpu = true;
    } else {
      Primary().fallback.fetch_add(1, std::memory_order_relaxed);
    }
  }
  for (int iter = 0; iter < 8 && tmin < tmax; ++iter) {
    lrt_subd_hit h;
    if (iter == 0 && have_gpu) {
      h = gpu_h;
    } else if (!lrt_subd_intersect1(sc.scene, ray.org, ray.dir, tmin, tmax, 0.0f, &h)) {
      return false;
    }
    if (h.patch >= sc.refs.size()) return false;
    const SubdPatchRef &r = sc.refs[h.patch];
    uint32_t id = 0;
    float u = 0.0f, v = 0.0f;
    MapToCage(r, h.u, h.v, &id, &u, &v);
    if (id >= tris.size()) return false;
    const FlatTri &ft = tris[id];
    Vec3 nn{h.ng[0], h.ng[1], h.ng[2]};
    if (r.left) nn = Mul(nn, -1.0f);
    const bool visible = PurposeVisible(ft.purpose_bit, purpose_mask) &&
        !(cull && !ft.double_sided &&
          nn.x * ray.dir[0] + nn.y * ray.dir[1] + nn.z * ray.dir[2] > 0.0f);
    if (visible || any) {
      if (!visible) {
        tmin = std::nextafter(h.t, tmax);
        continue;
      }
      *tri = id;
      *t = h.t;
      *bu = u;
      *bv = v;
      *n = nn;
      return true;
    }
    tmin = std::nextafter(h.t, tmax);
  }
  return false;
}

}  // namespace

bool SubdDirectClosest(const std::vector<FlatTri> &tris, const lrt_ray &ray,
                       uint32_t purpose_mask, bool have, lrt_hit *hit) {
  t_last.valid = false;
  const SubdDirectScene *sc = g_subd_direct_scene;
  if (!sc || !hit) return have;
  const float tmax = have ? hit->t : ray.tmax;
  uint32_t tri = 0;
  float t = 0.0f, u = 0.0f, v = 0.0f;
  Vec3 n{0, 0, 0};
  if (!QueryPatches(*sc, tris, ray, purpose_mask, tmax, false, &tri, &t, &u, &v, &n))
    return have;
  hit->t = t;
  hit->u = u;
  hit->v = v;
  hit->prim_id = tri;
  t_last.valid = true;
  t_last.prim = tri;
  t_last.t = t;
  t_last.n = Normalize(n);
  return true;
}

bool SubdDirectOccluded(const std::vector<FlatTri> &tris, const lrt_ray &ray,
                        uint32_t purpose_mask) {
  const SubdDirectScene *sc = g_subd_direct_scene;
  if (!sc) return false;
  uint32_t tri = 0;
  float t = 0.0f, u = 0.0f, v = 0.0f;
  Vec3 n{0, 0, 0};
  // Occlusion ignores back-face culling only where the triangle path does
  // (PurposeAnyHitFilter): purpose visibility.
  const SubdDirectScene &s = *sc;
  float tmin = std::max(ray.tmin, s.tmin_guard);
  for (int iter = 0; iter < 8 && tmin < ray.tmax; ++iter) {
    lrt_subd_hit h;
    if (!lrt_subd_intersect1(s.scene, ray.org, ray.dir, tmin, ray.tmax, 0.0f, &h))
      return false;
    if (h.patch >= s.refs.size()) return false;
    MapToCage(s.refs[h.patch], h.u, h.v, &tri, &u, &v);
    if (tri < tris.size() && PurposeVisible(tris[tri].purpose_bit, purpose_mask))
      return true;
    tmin = std::nextafter(h.t, ray.tmax);
  }
  (void)t;
  (void)n;
  return false;
}

bool SubdDirectHitNormal(uint32_t prim_id, float t, Vec3 *n) {
  if (!t_last.valid || t_last.prim != prim_id || t_last.t != t) return false;
  if (n) *n = t_last.n;
  return true;
}

}  // namespace lusdr
