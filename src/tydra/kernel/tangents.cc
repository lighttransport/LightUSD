// SPDX-License-Identifier: Apache-2.0
#include "tangents.hh"

#include <cmath>

namespace lightusd { namespace tydra { namespace kernel {

TangentResult ComputeVertexTangentsLengyel(const TangentInput& in) {
  TangentResult out;
  if (in.points.size() % 3 != 0 || in.normals.size() % 3 != 0 ||
      in.texcoords_0.size() % 2 != 0 || in.triangulated_indices.size() % 3 != 0) {
    out.ok = false;
    return out;
  }
  const size_t np = in.points.size() / 3;
  if (in.normals.size() != np * 3 || in.texcoords_0.size() != np * 2) {
    out.ok = false;
    return out;
  }
  std::vector<float> tan(np * 3, 0.0f);
  std::vector<float> bit(np * 3, 0.0f);
  const size_t ntris = in.triangulated_indices.size() / 3;
  for (size_t t = 0; t < ntris; ++t) {
    const uint32_t i0 = in.triangulated_indices[t*3+0];
    const uint32_t i1 = in.triangulated_indices[t*3+1];
    const uint32_t i2 = in.triangulated_indices[t*3+2];
    if (i0 >= np || i1 >= np || i2 >= np) continue;
    const float* p0 = &in.points[size_t(i0)*3];
    const float* p1 = &in.points[size_t(i1)*3];
    const float* p2 = &in.points[size_t(i2)*3];
    const float* u0 = &in.texcoords_0[size_t(i0)*2];
    const float* u1 = &in.texcoords_0[size_t(i1)*2];
    const float* u2 = &in.texcoords_0[size_t(i2)*2];
    const float e1[3] = {p1[0]-p0[0], p1[1]-p0[1], p1[2]-p0[2]};
    const float e2[3] = {p2[0]-p0[0], p2[1]-p0[1], p2[2]-p0[2]};
    const float du1 = u1[0]-u0[0], dv1 = u1[1]-u0[1];
    const float du2 = u2[0]-u0[0], dv2 = u2[1]-u0[1];
    const float det = du1*dv2 - du2*dv1;
    const float r = (std::fabs(det) > 1e-12f) ? 1.0f/det : 0.0f;
    const float sdir[3] = {(dv2*e1[0]-dv1*e2[0])*r,
                           (dv2*e1[1]-dv1*e2[1])*r,
                           (dv2*e1[2]-dv1*e2[2])*r};
    const float tdir[3] = {(du1*e2[0]-du2*e1[0])*r,
                           (du1*e2[1]-du2*e1[1])*r,
                           (du1*e2[2]-du2*e1[2])*r};
    for (uint32_t vi : {i0, i1, i2}) {
      tan[size_t(vi)*3+0] += sdir[0];
      tan[size_t(vi)*3+1] += sdir[1];
      tan[size_t(vi)*3+2] += sdir[2];
      bit[size_t(vi)*3+0] += tdir[0];
      bit[size_t(vi)*3+1] += tdir[1];
      bit[size_t(vi)*3+2] += tdir[2];
    }
  }
  out.tangents.assign(np * 4, 0.0f);
  for (size_t v = 0; v < np; ++v) {
    const float* n = &in.normals[v*3];
    const float* tv = &tan[v*3];
    const float ndt = n[0]*tv[0] + n[1]*tv[1] + n[2]*tv[2];
    float tx = tv[0] - n[0]*ndt;
    float ty = tv[1] - n[1]*ndt;
    float tz = tv[2] - n[2]*ndt;
    const float len = std::sqrt(tx*tx + ty*ty + tz*tz);
    if (len > 1e-12f) { tx /= len; ty /= len; tz /= len; }
    else { tx = 1.0f; ty = 0.0f; tz = 0.0f; }
    const float* bv = &bit[v*3];
    const float cx = n[1]*tz - n[2]*ty;
    const float cy = n[2]*tx - n[0]*tz;
    const float cz = n[0]*ty - n[1]*tx;
    const float w = (cx*bv[0] + cy*bv[1] + cz*bv[2]) < 0.0f ? -1.0f : 1.0f;
    out.tangents[v*4+0] = tx;
    out.tangents[v*4+1] = ty;
    out.tangents[v*4+2] = tz;
    out.tangents[v*4+3] = w;
  }
  return out;
}

}}} // namespace lightusd::tydra::kernel
