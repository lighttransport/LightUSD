// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
//
// Tydra - Mesh triangulation and normals

#include "render-converter-internal.hh"
#include "kernel/triangulate.hh"
#include "kernel/normals.hh"
#include "core/safe-arithmetic.hh"

#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace lightusd { namespace tydra {
namespace {
constexpr size_t kMaxTempAllocBytes = 256u * 1024u * 1024u;
constexpr size_t kMaxTriangulationCornerCount = 150'000'000u;
}  // namespace

bool RenderSceneConverter::Impl::TriangulateMesh(RenderMesh* mesh) {
  if (mesh->face_vertex_counts.empty()) return false;

  // Triangulation roughly doubles index storage; bound scene + one mesh.
  if (BudgetWouldExceed(
          SaturatingMul(mesh->face_vertex_indices.size(), 2 * sizeof(uint32_t)),
          "triangulation")) {
    AddWarning("Mesh '" + mesh->prim_path +
                        "' not triangulated: memory budget reached");
    return false;
  }

  mesh->triangulated_indices.clear();  // re-entry / failure-path hardening
  mesh->triangulated_face_vertex_indices.clear();

  kernel::TriangulateInput in;
  in.point_count = static_cast<uint32_t>(mesh->point_count());
  in.face_vertex_counts = mesh->face_vertex_counts.flatten();
  in.face_vertex_indices = mesh->face_vertex_indices.flatten();
  in.points = mesh->points.flatten();
  in.hole_faces = mesh->hole_faces;
  in.left_handed = mesh->left_handed;
  in.method = (config_.mesh.triangulation_method ==
                       MeshConfig::TriangulationMethod::Earcut)
                  ? kernel::TriangulationMethod::Earcut
                  : kernel::TriangulationMethod::Fan;
  in.material_subsets.reserve(mesh->material_subsets.size());
  for (const RenderMesh::MaterialSubset& ms : mesh->material_subsets) {
    in.material_subsets.push_back(kernel::MaterialSubset{
        ms.face_start, ms.face_count, ms.material_id, ms.name});
  }

  kernel::TriangulatedMesh result = kernel::Triangulate(in);
  const size_t tri_corner_count = result.triangulated_indices.size();
  if (!result.ok ||
      tri_corner_count >= kMaxTriangulationCornerCount ||
      WouldOverflowSizeMul(tri_corner_count, sizeof(uint32_t)) ||
      (tri_corner_count * sizeof(uint32_t)) > kMaxTempAllocBytes * 4u) {
    AddWarning("Mesh '" + mesh->prim_path +
                        "' triangulation too large or invalid; skipping");
    mesh->triangulated_indices.clear();
    mesh->triangulated_face_vertex_indices.clear();
    mesh->face_triangle_offsets.clear();
    mesh->is_triangulated = false;
    return false;
  }

  // narrow memory-budget preflight before touching chunked storage
  if (!mesh->triangulated_indices.resize_exact(tri_corner_count) ||
      !mesh->triangulated_face_vertex_indices.resize_exact(tri_corner_count)) {
    AddWarning("Out of memory triangulating mesh '" +
                        mesh->prim_path + "'");
    mesh->triangulated_indices.clear();
    mesh->triangulated_face_vertex_indices.clear();
    return false;
  }
  for (size_t i = 0; i < tri_corner_count; ++i) {
    mesh->triangulated_indices.mutable_at(i) = result.triangulated_indices[i];
    mesh->triangulated_face_vertex_indices.mutable_at(i) =
        result.triangulated_face_vertex_indices[i];
  }

  mesh->face_triangle_offsets = result.face_triangle_offsets;
  std::vector<RenderMesh::MaterialSubset> subsets;
  subsets.reserve(result.material_subsets.size());
  for (const kernel::MaterialSubset& ms : result.material_subsets) {
    subsets.push_back(RenderMesh::MaterialSubset{
        ms.face_start, ms.face_count, ms.material_id, ms.name});
  }
  mesh->material_subsets = std::move(subsets);

  if (result.dropped_oob_faces > 0) {
    AddWarning("Mesh '" + mesh->prim_path + "': dropped " +
                        std::to_string(result.dropped_oob_faces) +
                        " face(s) whose faceVertexIndices are out of range for " +
                        std::to_string(in.point_count) + " points");
  }
  if (result.earcut_fallback_faces > 0) {
    AddWarning("Earcut failed for " +
                        std::to_string(result.earcut_fallback_faces) +
                        " face(s) of " + mesh->prim_path +
                        "; using triangle fan fallback");
  }

  mesh->is_triangulated = true;
  return true;
}

bool RenderSceneConverter::Impl::TriangulateFan(
    const uint32_t* face_vertex_counts, size_t face_count,
    const uint32_t* indices, size_t index_count,
    UInt32Chunked* out_indices) {
  std::vector<uint32_t> tmp;
  if (!kernel::TriangulateFan(face_vertex_counts, face_count, indices,
                              index_count, &tmp, kMaxTriangulationCornerCount)) {
    return false;
  }
  out_indices->clear();
  if (!out_indices->append_exact(tmp.data(), tmp.size())) return false;
  return true;
}

//
// Normal computation
//

bool RenderSceneConverter::Impl::ComputeVertexNormals(RenderMesh* mesh) {
  if (!mesh->is_triangulated && !config_.mesh.triangulate) {
    // Normal generation needs triangles, but the caller explicitly requested
    // polygon output. Chunk-backed copies share the source payload; only the
    // temporary triangulation and computed normal array allocate here.
    RenderMesh temporary = *mesh;
    if (!TriangulateMesh(&temporary) || !ComputeVertexNormals(&temporary))
      return false;
    mesh->normals = std::move(temporary.normals);
    mesh->normals_interp = temporary.normals_interp;
    return true;
  }
  if (mesh->points.empty() || !mesh->is_triangulated) {
    // Need triangulated mesh for normal computation
    if (!mesh->is_triangulated) {
      TriangulateMesh(mesh);
    }
    if (!mesh->is_triangulated) return false;
  }

  kernel::NormalInput in;
  in.points = mesh->points.flatten();
  in.triangulated_indices = mesh->triangulated_indices.flatten();
  kernel::NormalResult result = kernel::ComputeVertexNormals(in);
  if (!result.ok) {
    AddWarning("Invalid point/triangle data computing normals for mesh '" +
                        mesh->prim_path + "'");
    return false;
  }
  if (!mesh->normals.resize_exact(result.normals.size())) {
    AddWarning("Out of memory computing normals for mesh '" +
                        mesh->prim_path + "'");
    return false;
  }
  for (size_t i = 0; i < result.normals.size(); ++i) {
    mesh->normals.mutable_at(i) = result.normals[i];
  }

  mesh->normals_interp = Interpolation::Vertex;
  return true;
}

//
// Material conversion
//


 } }  // namespace lightusd::tydra
