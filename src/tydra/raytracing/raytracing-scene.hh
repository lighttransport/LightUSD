// SPDX-License-Identifier: Apache-2.0
// Fresh USD -> raytracing output. One canonical triangle/instancing core;
// NOT the archived legacy `RaytracingScene` placeholder.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "tydra/render-data.hh"
#include "tydra/render-converter.hh"

namespace lightusd { namespace tydra {

struct RaytracingTriangle {
  uint32_t mesh_id = 0;
  uint32_t triangle_id = 0;
  uint32_t i0 = 0, i1 = 0, i2 = 0;
  int32_t material_id = -1;
  bool double_sided = false;
  bool left_handed = false;   // authored; output indices are canonicalized CCW but preserved
};

struct RaytracingMesh {
  std::string name;
  std::string prim_path;
  std::vector<Float3> vertices;        // prim-local
  std::vector<uint32_t> triangles;     // 3 per triangle, references vertices
  std::vector<int32_t> triangle_material; // per-triangle material id
  int32_t material_id = -1;
  bool double_sided = false;
  bool left_handed = false;
  bool has_skin = false;
  bool has_blend_shapes = false;
  Float3 bbox_min; Float3 bbox_max; bool has_bbox = false;
};

struct RaytracingInstance {
  int32_t mesh_id = -1;
  int32_t material_id = -1;
  Matrix4 o2w;                 // object->world
  Matrix4 w2o;                 // inverse; identity if singular
  bool invertible = true;
  bool visible = true;
  bool is_instance = false;
  std::string prototype_path;
  uint32_t source_index = 0;
};

struct RaytracingScene {
  std::vector<RaytracingMesh> meshes;
  std::vector<RaytracingInstance> instances;
  std::vector<RaytracingTriangle> triangles;  // world-independent; per-mesh
  std::vector<RenderMaterial> materials;      // reuse Tydra material model
  std::vector<RenderTexture> textures;
  std::vector<TextureImage> images;
  std::vector<RenderLight> lights;
  std::vector<RenderCamera> cameras;
  std::string working_color_space = "lin_rec709_scene";
  float meters_per_unit = 1.0f;
  int up_axis = 0; // RenderScene::UpAxis
};

// Projection of RenderScene. No second conversion pipeline; no legacy
// RaytracingScene. Triangles already canonical (CCW; left-handed handled by
// Tydra triangulation); instancing preserved. BVH not built here.
RaytracingScene BuildRaytracingScene(const RenderScene& scene);

struct RaytracingSceneResult {
  bool success = false;
  std::string error;
  RaytracingScene scene;
};

// USD -> RenderScene -> RaytracingScene convenience. Uses RenderSceneConverter.
RaytracingSceneResult ConvertToRaytracingScene(
    const ::lightusd::Stage& stage, const ConverterConfig& config = ConverterConfig());

}} // namespace lightusd::tydra
