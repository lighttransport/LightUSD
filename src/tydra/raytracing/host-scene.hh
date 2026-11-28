// SPDX-License-Identifier: Apache-2.0
// Shared Tydra host-side raytracing scene: world-space triangles + BVH.
// This is the portable core promoted from lusdview's HostScene builder; GPU
// upload/refit/backend fields stay in the viewer layer.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "tydra/kernel/raytracing.hh"
#include "tydra/render-data.hh"

namespace lightusd { namespace tydra {

struct HostSceneInstance {
  uint32_t mesh_id = 0;
  int32_t material_id = -1;
  Matrix4 o2w;
  bool visible = true;
  bool invertible = true;
};

struct HostPrototypeMesh {
  // SoA, 1 triangle per 3/6/9/12-float run (matches the legacy host layout).
  std::vector<float> positions;   // 9/triangle
  std::vector<float> normals;     // 9/triangle
  std::vector<float> uvs;         // 6/triangle
  std::vector<float> colors;      // 12/triangle (RGBA)
  std::vector<float> tangents;    // 12/triangle (xyzw)
  std::vector<int32_t> material;  // 1/triangle
  std::vector<uint32_t> face;     // 1/triangle (authored face or triangle id)
  std::vector<kernel::Triangle> triangles;  // same geometry as positions
  uint32_t legacy_tri_offset = 0; // first triangle in the viewer SoA
  kernel::Bvh bvh;
  size_t triangle_count() const { return positions.size() / 9; }
};

struct HostScene {
  std::vector<kernel::Triangle> triangles;  // world space, instanced
  std::vector<HostSceneInstance> instances;
  std::vector<HostPrototypeMesh> prototypes;  // per source mesh, attributed
  kernel::Bvh bvh;  // over `triangles`
  size_t source_mesh_count = 0;
  size_t triangle_count = 0;
};

// RenderScene -> world-space triangles + instances + median-split BVH.
// Uses the same canonical triangulated RenderMesh data as BuildRaytracingScene.
HostScene BuildHostScene(const RenderScene& scene);

// Real-scene parity gate: brute-force vs BVH over the built HostScene.
bool VerifyHostSceneParity(const HostScene& scene,
                           const std::vector<kernel::Ray>& rays,
                           float epsilon = 1e-4f,
                           size_t* mismatches = nullptr) noexcept;

// Per-prototype BVH parity (the representation consumed by the CPU/GPU
// cutover). Compares brute force and BVH on each HostPrototypeMesh's
// positions without touching the legacy HostScene SoA.
bool VerifyHostPrototypeParity(const HostScene& scene,
                               const std::vector<kernel::Ray>& rays,
                               float epsilon = 1e-4f,
                               size_t* mismatches = nullptr) noexcept;

}} // namespace lightusd::tydra
