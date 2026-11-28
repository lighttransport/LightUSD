// SPDX-License-Identifier: Apache-2.0
#include "raytracing.hh"

#include <algorithm>
#include <cmath>
#include <limits>

namespace lightusd { namespace tydra { namespace kernel {
namespace {

bool BoxHit(const Ray& ray, const Aabb& box, float* t_enter, float* t_exit) noexcept {
  if (box.empty) return false;
  float t0 = ray.tmin, t1 = ray.tmax;
  for (int a = 0; a < 3; ++a) {
    const float o = ray.origin[a], d = ray.direction[a];
    if (std::fabs(d) < 1e-20f) {
      if (o < box.bmin[a] || o > box.bmax[a]) return false;
    } else {
      float n = (box.bmin[a] - o) / d;
      float f = (box.bmax[a] - o) / d;
      if (n > f) std::swap(n, f);
      if (n > t0) t0 = n;
      if (f < t1) t1 = f;
      if (t0 > t1) return false;
    }
  }
  if (t_enter) *t_enter = t0;
  if (t_exit) *t_exit = t1;
  return true;
}

Aabb TriangleBounds(const Triangle& t) {
  Aabb b;
  b.empty = false;
  for (int a = 0; a < 3; ++a) {
    b.bmin[a] = std::min({t.v0[a], t.v1[a], t.v2[a]});
    b.bmax[a] = std::max({t.v0[a], t.v1[a], t.v2[a]});
  }
  return b;
}

Aabb Union(const Aabb& a, const Aabb& b) {
  if (a.empty) return b;
  if (b.empty) return a;
  Aabb r; r.empty = false;
  for (int i = 0; i < 3; ++i) {
    r.bmin[i] = std::min(a.bmin[i], b.bmin[i]);
    r.bmax[i] = std::max(a.bmax[i], b.bmax[i]);
  }
  return r;
}

} // namespace

bool RayAabb(const Ray& ray, const Aabb& box, float* t_enter, float* t_exit) noexcept {
  return BoxHit(ray, box, t_enter, t_exit);
}

Aabb TriangleAabb(const Triangle& tri) noexcept {
  return TriangleBounds(tri);
}

bool RayTriangle(const Ray& ray, const Triangle& tri, float* t) noexcept {
  const float e1[3] = {tri.v1[0]-tri.v0[0], tri.v1[1]-tri.v0[1], tri.v1[2]-tri.v0[2]};
  const float e2[3] = {tri.v2[0]-tri.v0[0], tri.v2[1]-tri.v0[1], tri.v2[2]-tri.v0[2]};
  const float p[3] = {ray.direction[1]*e2[2] - ray.direction[2]*e2[1],
                      ray.direction[2]*e2[0] - ray.direction[0]*e2[2],
                      ray.direction[0]*e2[1] - ray.direction[1]*e2[0]};
  const float det = e1[0]*p[0] + e1[1]*p[1] + e1[2]*p[2];
  if (tri.double_sided) {
    if (std::fabs(det) < 1e-12f) return false;
  } else {
    if (det <= 1e-12f) return false;
  }
  const float inv = 1.0f / det;
  const float tv[3] = {ray.origin[0]-tri.v0[0], ray.origin[1]-tri.v0[1], ray.origin[2]-tri.v0[2]};
  const float u = (tv[0]*p[0] + tv[1]*p[1] + tv[2]*p[2]) * inv;
  if (u < 0.0f || u > 1.0f) return false;
  const float q[3] = {tv[1]*e1[2] - tv[2]*e1[1],
                      tv[2]*e1[0] - tv[0]*e1[2],
                      tv[0]*e1[1] - tv[1]*e1[0]};
  const float v = (ray.direction[0]*q[0] + ray.direction[1]*q[1] + ray.direction[2]*q[2]) * inv;
  if (v < 0.0f || u + v > 1.0f) return false;
  const float hit_t = (e2[0]*q[0] + e2[1]*q[1] + e2[2]*q[2]) * inv;
  if (hit_t <= ray.tmin || hit_t >= ray.tmax) return false;
  if (t) *t = hit_t;
  return true;
}

RayHit RaycastBruteForce(const std::vector<Triangle>& triangles, const Ray& ray) noexcept {
  RayHit best;
  float best_t = ray.tmax;
  for (uint32_t i = 0; i < triangles.size(); ++i) {
    const Triangle& tri = triangles[i];
    const float ty = std::min(ray.tmax, best_t);
    Ray clipped = ray; clipped.tmax = ty;
    float t = 0.0f;
    if (RayTriangle(clipped, tri, &t) && t < best_t) {
      best_t = t; best.hit = true; best.t = t; best.triangle_index = i;
      best.material_id = tri.material_id;
    }
  }
  return best;
}

Bvh BuildBvh(const std::vector<Triangle>& triangles) {
  Bvh bvh;
  if (triangles.empty()) return bvh;
  bvh.valid = true;
  bvh.order.resize(triangles.size());
  for (uint32_t i = 0; i < triangles.size(); ++i) bvh.order[i] = i;
  bvh.nodes.reserve(triangles.size() * 2);
  const auto build = [&](auto&& self, uint32_t start, uint32_t count) -> uint32_t {
    const uint32_t node_index = static_cast<uint32_t>(bvh.nodes.size());
    bvh.nodes.push_back(BvhNode{});
    Aabb bounds;
    for (uint32_t i = 0; i < count; ++i)
      bounds = Union(bounds, TriangleBounds(triangles[bvh.order[start+i]]));
    bvh.nodes[node_index].bounds = bounds;
    if (count <= 4) {
      bvh.nodes[node_index].start = start;
      bvh.nodes[node_index].count = count;
      return node_index;
    }
    float extent[3];
    for (int a = 0; a < 3; ++a) extent[a] = bounds.bmax[a] - bounds.bmin[a];
    int axis = extent[0] >= extent[1] ? (extent[0] >= extent[2] ? 0 : 2)
                                     : (extent[1] >= extent[2] ? 1 : 2);
    auto centroid = [&](uint32_t tri_index, int a) {
      const Triangle& t = triangles[tri_index];
      return (t.v0[a] + t.v1[a] + t.v2[a]) / 3.0f;
    };
    const uint32_t mid = count / 2;
    std::nth_element(bvh.order.begin() + start, bvh.order.begin() + start + mid,
                     bvh.order.begin() + start + count,
                     [&](uint32_t x, uint32_t y) { return centroid(x, axis) < centroid(y, axis); });
    const uint32_t left = self(self, start, mid);
    const uint32_t right = self(self, start + mid, count - mid);
    bvh.nodes[node_index].left = left;
    bvh.nodes[node_index].right = right;
    return node_index;
  };
  build(build, 0, static_cast<uint32_t>(bvh.order.size()));
  return bvh;
}

RayHit RaycastBvh(const std::vector<Triangle>& triangles, const Bvh& bvh,
                  const Ray& ray) noexcept {
  RayHit best;
  if (!bvh.valid || bvh.nodes.empty()) return best;
  float best_t = ray.tmax;
  std::vector<uint32_t> stack;
  stack.reserve(64);
  stack.push_back(0);
  while (!stack.empty()) {
    const uint32_t node_index = stack.back();
    stack.pop_back();
    const BvhNode& node = bvh.nodes[node_index];
    float t_enter = 0.0f, t_exit = 0.0f;
    if (!BoxHit(ray, node.bounds, &t_enter, &t_exit)) continue;
    if (t_enter > best_t) continue;
    if (node.leaf()) {
      for (uint32_t i = 0; i < node.count; ++i) {
        const uint32_t tri_index = bvh.order[node.start + i];
        Ray clipped = ray; clipped.tmax = std::min(ray.tmax, best_t);
        float t = 0.0f;
        if (RayTriangle(clipped, triangles[tri_index], &t) && t < best_t) {
          best_t = t; best.hit = true; best.t = t; best.triangle_index = tri_index;
          best.material_id = triangles[tri_index].material_id;
        }
      }
    } else {
      stack.push_back(node.left);
      stack.push_back(node.right);
    }
  }
  return best;
}

bool VerifyRayParity(const std::vector<Triangle>& triangles, const Bvh& bvh,
                     const std::vector<Ray>& rays, float epsilon,
                     size_t* mismatches) noexcept {
  size_t bad = 0;
  for (const Ray& ray : rays) {
    const RayHit a = RaycastBruteForce(triangles, ray);
    const RayHit b = RaycastBvh(triangles, bvh, ray);
    if (a.hit != b.hit || (a.hit && (std::fabs(a.t - b.t) > epsilon ||
                                   a.material_id != b.material_id))) {
      ++bad;
    }
  }
  if (mismatches) *mismatches = bad;
  return bad == 0;
}

}}} // namespace lightusd::tydra::kernel
