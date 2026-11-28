// SPDX-License-Identifier: Apache-2.0
#include "canonical-mesh.hh"

#include "render-converter.hh"

namespace lightusd { namespace tydra {

CanonicalMesh BuildCanonicalMesh(const RenderMesh& source,
                                 const MeshIndexOptions& options,
                                 std::string* error) {
  CanonicalMesh out;
  RenderMesh copy = source;
  if (!copy.is_triangulated) {
    RenderSceneConverter converter;
    if (!converter.TriangulateMesh(&copy)) {
      out.error = "canonical mesh: triangulation failed";
      if (error) *error = out.error;
      return out;
    }
  }
  std::vector<uint32_t> authored_corner =
      copy.triangulated_face_vertex_indices.flatten();
  std::vector<uint32_t> source_corners;
  std::string build_error;
  if (!BuildVertexIndices(&copy, options, &build_error, &source_corners)) {
    out.error = build_error.empty() ? "canonical mesh: vertex indexing failed"
                                    : "canonical mesh: " + build_error;
    if (error) *error = out.error;
    return out;
  }
  out.indices = copy.triangulated_indices.flatten();
  out.corner_map.reserve(out.indices.size());
  for (uint32_t id : out.indices) {
    if (id >= source_corners.size()) {
      out.error = "canonical mesh: index map out of range";
      if (error) *error = out.error;
      return out;
    }
    const uint32_t tri_corner = source_corners[id];
    uint32_t authored = tri_corner;
    if (tri_corner < authored_corner.size()) authored = authored_corner[tri_corner];
    out.corner_map.push_back(authored);
  }
  for (const auto& s : copy.material_subsets) {
    out.material_ranges.push_back(CanonicalMaterialRange{
        s.face_start, s.face_count, s.material_id, s.name});
  }
  if (out.material_ranges.empty())
    out.material_ranges.push_back(CanonicalMaterialRange{
        0, static_cast<uint32_t>(out.triangle_count()), copy.material_id, {}});
  out.mesh = std::move(copy);
  out.ok = true;
  return out;
}

CanonicalRenderScene BuildCanonicalRenderScene(
    const RenderScene& scene, const MeshIndexOptions& options,
    std::string* error) {
  CanonicalRenderScene out;
  out.meshes.reserve(scene.meshes.size());
  for (size_t i = 0; i < scene.meshes.size(); ++i) {
    std::string mesh_error;
    CanonicalMesh mesh = BuildCanonicalMesh(scene.meshes[i], options, &mesh_error);
    if (!mesh.ok) {
      out.error = "canonical scene: mesh " + std::to_string(i) + ": " +
                  mesh_error;
      if (error) *error = out.error;
      return out;
    }
    out.meshes.push_back(std::move(mesh));
  }
  out.ok = true;
  return out;
}

}} // namespace lightusd::tydra
