// SPDX-License-Identifier: Apache-2.0
#include "normals.hh"

#include <cmath>

namespace lightusd { namespace tydra { namespace kernel {

NormalResult ComputeVertexNormals(const NormalInput& in) {
  NormalResult out;
  if (in.points.size() % 3 != 0 || in.triangulated_indices.size() % 3 != 0) {
    out.ok = false;
    return out;
  }
  const size_t num_points = in.points.size() / 3;
  out.normals.assign(num_points * 3, 0.0f);
  const size_t num_tris = in.triangulated_indices.size() / 3;
  for (size_t t = 0; t < num_tris; ++t) {
    const uint32_t i0 = in.triangulated_indices[t * 3 + 0];
    const uint32_t i1 = in.triangulated_indices[t * 3 + 1];
    const uint32_t i2 = in.triangulated_indices[t * 3 + 2];
    if (i0 >= num_points || i1 >= num_points || i2 >= num_points) continue;
    const float* p0 = &in.points[size_t(i0) * 3];
    const float* p1 = &in.points[size_t(i1) * 3];
    const float* p2 = &in.points[size_t(i2) * 3];
    const float e1[3] = {p1[0]-p0[0], p1[1]-p0[1], p1[2]-p0[2]};
    const float e2[3] = {p2[0]-p0[0], p2[1]-p0[1], p2[2]-p0[2]};
    const float n[3] = {
        e1[1]*e2[2] - e1[2]*e2[1],
        e1[2]*e2[0] - e1[0]*e2[2],
        e1[0]*e2[1] - e1[1]*e2[0]};
    for (uint32_t idx : {i0, i1, i2}) {
      out.normals[size_t(idx)*3+0] += n[0];
      out.normals[size_t(idx)*3+1] += n[1];
      out.normals[size_t(idx)*3+2] += n[2];
    }
  }
  for (size_t v = 0; v < num_points; ++v) {
    const float nx = out.normals[v*3+0];
    const float ny = out.normals[v*3+1];
    const float nz = out.normals[v*3+2];
    const float len = std::sqrt(nx*nx + ny*ny + nz*nz);
    if (len > 1e-8f) {
      out.normals[v*3+0] = nx / len;
      out.normals[v*3+1] = ny / len;
      out.normals[v*3+2] = nz / len;
    } else {
      out.normals[v*3+0] = 0.0f;
      out.normals[v*3+1] = 1.0f;
      out.normals[v*3+2] = 0.0f;
    }
  }
  return out;
}

}}} // namespace lightusd::tydra::kernel
