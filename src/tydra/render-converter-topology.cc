// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
//
// Tydra - Mesh topology sanitization (adapter over pure kernel::SanitizeTopology)

#include "render-converter-internal.hh"

#include <cstdint>
#include <vector>

#include "kernel/sanitize-topology.hh"

namespace lightusd { namespace tydra {

void RenderSceneConverter::Impl::SanitizeMeshTopology(RenderMesh* mesh) {
  kernel::TopologyInput in;
  in.point_count = static_cast<uint32_t>(mesh->point_count());
  in.face_vertex_counts = mesh->face_vertex_counts.flatten();
  in.face_vertex_indices = mesh->face_vertex_indices.flatten();
  in.hole_faces = mesh->hole_faces;

  kernel::SanitizedTopology result = kernel::SanitizeTopology(in);
  if (!result.changed) return;

  mesh->sanitize_dropped_faces = result.dropped_faces;
  if (result.dropped_faces > 0 && !result.face_remap.empty()) {
    mesh->sanitize_face_remap = result.face_remap;
  } else {
    mesh->sanitize_face_remap.clear();
  }

  AddWarning("Mesh '" + mesh->prim_path +
             "': dropped invalid faces (out-of-range or negative "
             "faceVertexIndices, or counts overrunning the index "
             "buffer)");

  mesh->face_vertex_counts.clear();
  mesh->face_vertex_counts.append_exact(result.face_vertex_counts.data(),
                                        result.face_vertex_counts.size());
  mesh->face_vertex_indices.clear();
  mesh->face_vertex_indices.append_exact(result.face_vertex_indices.data(),
                                         result.face_vertex_indices.size());
  mesh->hole_faces = result.hole_faces;
}

} }  // namespace lightusd::tydra
