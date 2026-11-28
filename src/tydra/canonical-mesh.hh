// SPDX-License-Identifier: Apache-2.0
// Canonical renderer-facing mesh view: unified vertex/index buffer, explicit
// triangle-corner map and triangle-space material ranges. Built without
// changing RenderScene/RenderMesh output.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "render-data-scene.hh"
#include "render-data-mesh.hh"
#include "mesh-index.hh"

namespace lightusd { namespace tydra {

struct CanonicalMaterialRange {
  uint32_t triangle_start = 0;
  uint32_t triangle_count = 0;
  int32_t material_id = -1;
  std::string name;
};

struct CanonicalMesh {
  bool ok = false;
  std::string error;
  RenderMesh mesh;  // canonical: triangles, unified index buffer, per-vertex attrs
  std::vector<uint32_t> indices;      // 3 per triangle into mesh points
  std::vector<uint32_t> corner_map;   // 3 per triangle -> authored face-vertex
  std::vector<CanonicalMaterialRange> material_ranges;  // triangle space
  size_t triangle_count() const { return indices.size() / 3; }
};

// Triangulates if needed, welds by the full render attribute set, and returns
// the canonical view. Missing skin/morph/material data is preserved by
// BuildVertexIndices. Existing RenderScene output is untouched.
CanonicalMesh BuildCanonicalMesh(const RenderMesh& source,
                                 const MeshIndexOptions& options = {},
                                 std::string* error = nullptr);

struct CanonicalRenderScene {
  bool ok = false;
  std::string error;
  std::vector<CanonicalMesh> meshes;  // parallel to RenderScene::meshes
};

// Scene-level migration helper. Produces canonical views for every mesh while
// leaving the source RenderScene untouched.
CanonicalRenderScene BuildCanonicalRenderScene(
    const RenderScene& scene, const MeshIndexOptions& options = {},
    std::string* error = nullptr);

}} // namespace lightusd::tydra
