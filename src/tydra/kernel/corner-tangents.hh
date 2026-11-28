// SPDX-License-Identifier: Apache-2.0
// Pure corner-expanded MikkTSpace / FastMikkTSpace / Hybrid tangent path.
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace lightusd { namespace tydra { namespace kernel {

enum class CornerTangentMethod { MikkTSpace = 0, FastMikkTSpace = 1, Hybrid = 2 };

struct CornerTangentInput {
  std::vector<std::array<float, 3>> positions;       // per face-vertex
  std::vector<std::array<float, 3>> normals;         // per face-vertex
  std::vector<std::array<float, 2>> texcoords;       // per face-vertex
  std::vector<uint32_t> face_vertex_counts;          // triangles after triangulation
};

struct CornerTangentResult {
  bool ok = true;
  std::vector<float> tangents4;  // xyzw per face-vertex, w = handedness
  std::string error;
};

// Runs the selected corner-expanded algorithm and produces the render-facing
// xyzw tangent frame (cross(n,t) . binormal sign). This is the exact math the
// converter previously performed inline, now a pure kernel.
CornerTangentResult ComputeCornerTangents(const CornerTangentInput& in,
                                          CornerTangentMethod method);

}}} // namespace lightusd::tydra::kernel
