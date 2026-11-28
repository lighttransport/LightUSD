// SPDX-License-Identifier: Apache-2.0
// Pure ray/triangle + BVH parity primitives for Tydra raytracing verification.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace lightusd { namespace tydra { namespace kernel {

struct Ray {
  float origin[3] = {0, 0, 0};
  float direction[3] = {0, 0, 1};
  float tmin = 0.0f;
  float tmax = 1.0e30f;
};

struct Triangle {
  float v0[3] = {0, 0, 0};
  float v1[3] = {0, 0, 0};
  float v2[3] = {0, 0, 0};
  int32_t material_id = -1;
  bool double_sided = false;
};

struct RayHit {
  bool hit = false;
  float t = 0.0f;
  uint32_t triangle_index = 0;
  int32_t material_id = -1;
};

struct Aabb {
  float bmin[3] = {0, 0, 0};
  float bmax[3] = {0, 0, 0};
  bool empty = true;
  bool valid() const { return !empty; }
};

bool RayAabb(const Ray& ray, const Aabb& box, float* t_enter, float* t_exit) noexcept;
Aabb TriangleAabb(const Triangle& tri) noexcept;

// Möller–Trumbore. Double-sided uses |det|; front-only rejects backfaces.
bool RayTriangle(const Ray& ray, const Triangle& tri, float* t) noexcept;

RayHit RaycastBruteForce(const std::vector<Triangle>& triangles, const Ray& ray) noexcept;

struct BvhNode {
  Aabb bounds;
  uint32_t start = 0;   // leaf: first index in Bvh::order
  uint32_t count = 0;   // leaf: triangle count (0 for interior)
  uint32_t left = 0;    // interior child node indices
  uint32_t right = 0;
  bool leaf() const { return count > 0; }
};

struct Bvh {
  std::vector<BvhNode> nodes;
  std::vector<uint32_t> order;  // triangle indices, permuted
  bool valid = false;
};

// Median-split BVH. Total on empty input (valid=false, no nodes).
Bvh BuildBvh(const std::vector<Triangle>& triangles);

RayHit RaycastBvh(const std::vector<Triangle>& triangles, const Bvh& bvh,
                  const Ray& ray) noexcept;

// Compares brute force vs BVH for every ray. `epsilon` bounds |t difference|.
// Returns false on any hit/miss or t/material mismatch.
bool VerifyRayParity(const std::vector<Triangle>& triangles, const Bvh& bvh,
                     const std::vector<Ray>& rays, float epsilon = 1e-4f,
                     size_t* mismatches = nullptr) noexcept;

}}} // namespace lightusd::tydra::kernel
