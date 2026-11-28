// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
//
// Tydra - Mesh tangent conversion

#include "render-converter-internal.hh"
#include "core/safe-arithmetic.hh"
#include <cstring>
#include "mem-budget.hh"
#include "fast-mikktspace.hh"
#include "mikktspace-tangent.hh"
#include "tangent-quantize.hh"
#include "kernel/tangents.hh"
#include "kernel/corner-tangents.hh"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

namespace lightusd { namespace tydra {

bool RenderSceneConverter::Impl::ComputeVertexTangents(RenderMesh* mesh) {
  if (!mesh->is_triangulated) {
    if (!TriangulateMesh(mesh)) return false;
  }
  const size_t np = mesh->point_count();
  if (np == 0) return false;

  const bool vertex_normals =
      mesh->normals_interp == Interpolation::Vertex &&
      mesh->normals.size() == np * 3;
  const bool vertex_uvs =
      mesh->texcoords_0_interp == Interpolation::Vertex &&
      mesh->texcoords_0.size() == np * 2;

  const size_t authored_corner_count = mesh->face_vertex_indices.size();
  const size_t tri_corner_count = mesh->triangulated_indices.size();
  const bool facevarying_normals =
      mesh->normals_interp == Interpolation::FaceVarying &&
      (mesh->normals.size() == authored_corner_count * 3 ||
       mesh->normals.size() == tri_corner_count * 3);
  const bool facevarying_uvs =
      mesh->texcoords_0_interp == Interpolation::FaceVarying &&
      (mesh->texcoords_0.size() == authored_corner_count * 2 ||
       mesh->texcoords_0.size() == tri_corner_count * 2);

  if ((!vertex_normals && !facevarying_normals) ||
      (!vertex_uvs && !facevarying_uvs)) {
    return false;
  }

  // Pre-flight the temporary buffers. The corner-expanded MikkTSpace path holds
  // positions(12) + normals(12) + uvs(8) + tri_counts(~1.3) + tangents(12) +
  // binormals(12) simultaneously across the tangent call = ~58 B per
  // triangulated corner; kMikkBytesPerCorner adds margin for the fv_out(16)
  // phase, which overlaps only partially because the dead inputs are released
  // first (see below). The old estimate of 64 both understated the peak and
  // probed a single block rather than the sum. The Lengyel path is ~40B per
  // point. A failed probe skips tangents for this mesh (they are optional)
  // instead of abort()ing the module under -fno-exceptions.
  constexpr size_t kMikkBytesPerCorner = 80;
  size_t probe_bytes = 0;
  bool probe_overflow = false;
  if (config_.mesh.tangent_method ==
          MeshConfig::TangentComputationMethod::Lengyel &&
      vertex_normals && vertex_uvs) {
    probe_overflow = !safe::mul3(np, size_t(10), sizeof(float), &probe_bytes);
  } else {
    probe_overflow =
        !safe::mul(tri_corner_count, kMikkBytesPerCorner, &probe_bytes);
  }
  // ProbeAlloc only asks "can this ONE block be allocated"; the cumulative
  // guard additionally refuses when the scene as a whole is at the cap.
  if (probe_overflow ||
      !ProbeAlloc(probe_bytes) ||
      BudgetWouldExceed(probe_bytes, "tangent generation")) {
    AddWarning("Out of memory computing tangents for mesh '" +
                        mesh->prim_path + "'; tangents skipped");
    return false;
  }

  const size_t ntris = mesh->triangulated_indices.size() / 3;
  if (config_.mesh.tangent_method == MeshConfig::TangentComputationMethod::Lengyel &&
      vertex_normals && vertex_uvs) {
    kernel::TangentInput in;
    in.points = mesh->points.flatten();
    in.normals = mesh->normals.flatten();
    in.texcoords_0 = mesh->texcoords_0.flatten();
    in.triangulated_indices = mesh->triangulated_indices.flatten();
    kernel::TangentResult result = kernel::ComputeVertexTangentsLengyel(in);
    if (!result.ok) return false;
    mesh->tangents.clear();
    mesh->tangents.append_exact(result.tangents.data(), result.tangents.size());
    mesh->tangents_interp = Interpolation::Vertex;
    mesh->tangents_triangulated = false;
    return true;
  }

  std::vector<value::float3> fv_positions(tri_corner_count);
  std::vector<value::float3> fv_normals(tri_corner_count);
  std::vector<value::float2> fv_uvs(tri_corner_count);
  std::vector<uint32_t> tri_counts(ntris, 3);

  const bool tri_corner_remap =
      mesh->triangulated_face_vertex_indices.size() == tri_corner_count;

  for (size_t c = 0; c < tri_corner_count; ++c) {
    const uint32_t point_id = mesh->triangulated_indices[c];
    if (point_id >= np) return false;

    const size_t authored_corner =
        tri_corner_remap ? mesh->triangulated_face_vertex_indices[c] : c;

    const size_t p3 = size_t(point_id) * 3;
    fv_positions[c] = {mesh->points[p3 + 0], mesh->points[p3 + 1],
                       mesh->points[p3 + 2]};

    size_t nidx = 0;
    if (vertex_normals) {
      nidx = size_t(point_id);
    } else if (mesh->normals.size() == tri_corner_count * 3) {
      nidx = c;
    } else {
      if (authored_corner >= authored_corner_count) return false;
      nidx = authored_corner;
    }
    const size_t n3 = nidx * 3;
    if (n3 + 2 >= mesh->normals.size()) return false;
    fv_normals[c] = {mesh->normals[n3 + 0], mesh->normals[n3 + 1],
                     mesh->normals[n3 + 2]};

    size_t uvidx = 0;
    if (vertex_uvs) {
      uvidx = size_t(point_id);
    } else if (mesh->texcoords_0.size() == tri_corner_count * 2) {
      uvidx = c;
    } else {
      if (authored_corner >= authored_corner_count) return false;
      uvidx = authored_corner;
    }
    const size_t uv2 = uvidx * 2;
    if (uv2 + 1 >= mesh->texcoords_0.size()) return false;
    fv_uvs[c] = {mesh->texcoords_0[uv2 + 0], mesh->texcoords_0[uv2 + 1]};
  }

  kernel::CornerTangentInput tangent_input;
  tangent_input.positions = std::move(fv_positions);
  tangent_input.normals = std::move(fv_normals);
  tangent_input.texcoords = std::move(fv_uvs);
  tangent_input.face_vertex_counts = std::move(tri_counts);
  kernel::CornerTangentMethod method = kernel::CornerTangentMethod::Hybrid;
  switch (config_.mesh.tangent_method) {
    case MeshConfig::TangentComputationMethod::MikkTSpace:
      method = kernel::CornerTangentMethod::MikkTSpace; break;
    case MeshConfig::TangentComputationMethod::FastMikkTSpace:
      method = kernel::CornerTangentMethod::FastMikkTSpace; break;
    case MeshConfig::TangentComputationMethod::Hybrid:
    case MeshConfig::TangentComputationMethod::Lengyel:
      method = kernel::CornerTangentMethod::Hybrid; break;
  }
  kernel::CornerTangentResult tangent_result =
      kernel::ComputeCornerTangents(tangent_input, method);
  if (!tangent_result.ok) {
    if (!tangent_result.error.empty()) {
      AddWarning("Tangent computation failed for mesh '" +
                 mesh->prim_path + "': " + tangent_result.error);
    }
    return false;
  }
  std::vector<float> fv_out = std::move(tangent_result.tangents4);

  if (vertex_normals && vertex_uvs) {
    std::vector<float> vertex_out(np * 4, 0.0f);
    std::vector<uint8_t> seen(np, 0);
    for (size_t c = 0; c < tri_corner_count; ++c) {
      const uint32_t point_id = mesh->triangulated_indices[c];
      if (point_id >= np || seen[point_id]) continue;
      seen[point_id] = 1;
      vertex_out[size_t(point_id) * 4 + 0] = fv_out[c * 4 + 0];
      vertex_out[size_t(point_id) * 4 + 1] = fv_out[c * 4 + 1];
      vertex_out[size_t(point_id) * 4 + 2] = fv_out[c * 4 + 2];
      vertex_out[size_t(point_id) * 4 + 3] = fv_out[c * 4 + 3];
    }
    mesh->tangents.clear();
    mesh->tangents.append_exact(vertex_out.data(), vertex_out.size());
    mesh->tangents_interp = Interpolation::Vertex;
  mesh->tangents_triangulated = false;
  } else {
    mesh->tangents.clear();
    mesh->tangents.append_exact(fv_out.data(), fv_out.size());
    mesh->tangents_interp = Interpolation::FaceVarying;
    mesh->tangents_triangulated = true;
  }
  return true;
}


 } }  // namespace lightusd::tydra
