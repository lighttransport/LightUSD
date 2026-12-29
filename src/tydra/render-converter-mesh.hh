// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "render-converter-state.hh"
#include "render-data-mesh.hh"
#include <array>

namespace lightusd::tydra {
// Mesh algorithms depend on a budget and diagnostics, never on the catalog,
// image cache, material extraction or retained/streaming assembly drivers.
class MeshConversion : public ConversionState {
 public:
  explicit MeshConversion(const ConverterConfig& config) : ConversionState(config) {}
  bool ConvertMesh(const Stage& stage, const UsdPrim& prim, RenderMesh* out);
  // Robustly triangulate an already-populated RenderMesh. Custom/lazy
  // pipelines can share the converter's earcut, quad-diagonal, winding and
  // hole handling without constructing a complete RenderScene.
  bool TriangulateMesh(RenderMesh* mesh, bool corner_remap_only = false);

  // Extract mesh data directly into chunked arrays
  bool ConvertGeomPrimitive(const UsdPrim& prim, RenderMesh* out);
  bool TessellateNurbsPatch(const UsdPrim& prim, std::vector<std::array<float, 3>>* points,
                            std::vector<int>* face_counts, std::vector<int>* face_indices,
                            std::vector<std::array<float, 2>>* uvs);
  bool ExtractMeshGeometry(const UsdPrim& prim, RenderMesh* mesh);
  bool ExtractMeshTopology(const UsdPrim& prim, RenderMesh* mesh);
  /// Drop faces with out-of-range (or negative) indices and truncate counts
  /// that overrun the index buffer; appends a warning when anything changed.
  /// `repair` (optional) then says how authored per-face / per-corner data maps
  /// onto the repaired topology.
  struct TopologyRepair {
    bool active = false;           // the topology was changed
    size_t authored_faces = 0;
    size_t authored_corners = 0;   // authored faceVertexIndices count
    size_t authored_count_sum = 0; // authored faceVertexCounts total
    std::vector<uint32_t> kept_faces;    // authored index of each kept face
    std::vector<uint32_t> kept_corners;  // authored index of each kept corner
  };
  void SanitizeMeshTopology(RenderMesh* mesh, TopologyRepair* repair = nullptr);
  bool ExtractMeshPrimvars(const UsdPrim& prim, RenderMesh* mesh,
                           bool custom_only = false,
                           const TopologyRepair* repair = nullptr);

  // Triangulation
  bool TriangulateFan(const uint32_t* face_vertex_counts, size_t face_count,
                      const uint32_t* indices, size_t index_count,
                      UInt32Chunked* out_indices);

  // Normal computation
  bool ComputeVertexNormals(RenderMesh* mesh);
  /// Tangent frame (xyzw, w=handedness) from triangulated topology, normals,
  /// and UVs. Emits vertex tangents for vertex-varying inputs and faceVarying
  /// tangents when seams/mirrors require per-corner data.
  bool ComputeVertexTangents(RenderMesh* mesh);

};
}  // namespace lightusd::tydra
