// SPDX-License-Identifier: Apache-2.0
#include "corner-tangents.hh"

#include <cmath>
#include <vector>

#include "tydra/mikktspace-tangent.hh"
#include "tydra/fast-mikktspace.hh"

namespace lightusd { namespace tydra { namespace kernel {

CornerTangentResult ComputeCornerTangents(const CornerTangentInput& in,
                                          CornerTangentMethod method) {
  CornerTangentResult out;
  size_t corner_count = 0;
  for (uint32_t count : in.face_vertex_counts) {
    if (count < 3) { out.ok = false; out.error = "face with fewer than 3 corners"; return out; }
    if (corner_count > (SIZE_MAX - count)) { out.ok = false; out.error = "corner count overflow"; return out; }
    corner_count += count;
  }
  if (in.positions.empty() || in.normals.size() != in.positions.size() ||
      in.texcoords.size() != in.positions.size() ||
      corner_count != in.positions.size()) {
    out.ok = false;
    out.error = "corner input size mismatch";
    return out;
  }
  std::vector<value::float3> tangents;
  std::vector<value::float3> binormals;
  std::string error;
  bool ok = false;
  switch (method) {
    case CornerTangentMethod::MikkTSpace:
      ok = ::lightusd::tydra::ComputeTangentsMikkTSpace(
          in.positions, in.normals, in.texcoords, in.face_vertex_counts,
          &tangents, &binormals, &error);
      break;
    case CornerTangentMethod::FastMikkTSpace:
      ok = ::lightusd::tydra::fast_mikkt::ComputeTangentsFastMikkTSpace(
          in.positions, in.normals, in.texcoords, in.face_vertex_counts,
          &tangents, &binormals, &error);
      break;
    case CornerTangentMethod::Hybrid: {
      ::lightusd::tydra::fast_mikkt::HybridStats stats = {};
      ok = ::lightusd::tydra::fast_mikkt::ComputeTangentsHybrid(
          in.positions, in.normals, in.texcoords, in.face_vertex_counts,
          &tangents, &binormals, &stats, &error);
      break;
    }
  }
  if (!ok) {
    out.ok = false;
    out.error = error.empty() ? "tangent computation failed" : error;
    return out;
  }
  if (tangents.size() != in.positions.size() ||
      binormals.size() != in.positions.size()) {
    out.ok = false;
    out.error = "tangent output size mismatch";
    return out;
  }
  out.tangents4.resize(in.positions.size() * 4);
  for (size_t i = 0; i < in.positions.size(); ++i) {
    const value::float3& n = in.normals[i];
    const value::float3& t = tangents[i];
    const value::float3& b = binormals[i];
    const float cx = n[1] * t[2] - n[2] * t[1];
    const float cy = n[2] * t[0] - n[0] * t[2];
    const float cz = n[0] * t[1] - n[1] * t[0];
    const float sign = (cx * b[0] + cy * b[1] + cz * b[2]) < 0.0f ? -1.0f : 1.0f;
    out.tangents4[i * 4 + 0] = t[0];
    out.tangents4[i * 4 + 1] = t[1];
    out.tangents4[i * 4 + 2] = t[2];
    out.tangents4[i * 4 + 3] = sign;
  }
  return out;
}

}}} // namespace lightusd::tydra::kernel
