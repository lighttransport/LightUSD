// SPDX-License-Identifier: Apache-2.0
#include "tydra/gltf-export.hh"
#include "core/minijson.hh"
#include <cstring>
#include <cmath>
#include <iostream>
#include <limits>

#define CHECK(x) do { if (!(x)) { std::cerr << "failed at " << __LINE__ << ": " #x "\n"; return 1; } } while (0)

// JSON chunk of a GLB.
static lightusd::minijson::Value GlbJson(const std::vector<uint8_t>& glb) {
  lightusd::minijson::Value doc;
  if (glb.size() < 20) return doc;
  uint32_t len = 0;
  std::memcpy(&len, glb.data() + 12, 4);
  if (20 + size_t(len) > glb.size()) return doc;
  lightusd::minijson::Parse(reinterpret_cast<const char*>(glb.data()) + 20, len, &doc);
  return doc;
}
static int64_t Count(const lightusd::minijson::Value& doc, const char* attr) {
  const auto& prim = doc["meshes"][size_t(0)]["primitives"][size_t(0)];
  const auto& ref = std::string(attr) == "indices" ? prim["indices"] : prim["attributes"][attr];
  int64_t accessor = -1, count = -1;
  if (!ref.as_int64(&accessor)) return -1;
  doc["accessors"][size_t(accessor)]["count"].as_int64(&count);
  return count;
}

// Two triangles sharing an edge: welding keeps 4 vertices and writes 6 indices.
static int TestWeld() {
  namespace r = lightusd::tydra;
  r::RenderScene scene;
  scene.meters_per_unit = 1;
  scene.up_axis = r::RenderScene::UpAxis::Y;
  scene.meshes.emplace_back();
  auto& mesh = scene.meshes.back();
  mesh.name = "Quad"; mesh.prim_path = "/Quad";
  for (float f : {0.f,0.f,0.f, 1.f,0.f,0.f, 1.f,1.f,0.f, 0.f,1.f,0.f}) mesh.points.push_back(f);
  for (uint32_t i : {0u,1u,2u, 0u,2u,3u}) mesh.triangulated_indices.push_back(i);
  mesh.is_triangulated = true;
  scene.nodes.emplace_back();
  scene.nodes[0].name = "Quad";
  scene.nodes[0].type = r::NodeType::Mesh;
  scene.nodes[0].data_id = 0;
  scene.root_nodes.push_back(0);
  auto welded = r::ExportGLB(scene);
  CHECK(welded.success);
  const auto doc = GlbJson(welded.glb);
  CHECK(Count(doc, "POSITION") == 4);
  CHECK(Count(doc, "indices") == 6);
  r::GltfExportOptions unwelded;
  unwelded.weld_vertices = false;
  auto plain = r::ExportGLB(scene, unwelded);
  CHECK(plain.success);
  const auto doc2 = GlbJson(plain.glb);
  CHECK(Count(doc2, "POSITION") == 6);
  CHECK(Count(doc2, "indices") == -1);
  // a face-varying UV seam keeps vertices apart: corners differing in UV are not merged
  for (float f : {0.f,0.f, 1.f,0.f, 1.f,1.f, 0.5f,0.f, 1.f,1.f, 0.f,1.f}) mesh.texcoords_0.push_back(f);
  mesh.texcoords_0_interp = r::Interpolation::FaceVarying;
  auto seam = r::ExportGLB(scene);
  CHECK(seam.success);
  CHECK(Count(GlbJson(seam.glb), "POSITION") == 5);
  return 0;
}

// Zero authored normals take the triangle's normal; the change is reported.
static int TestZeroNormals() {
  namespace r = lightusd::tydra;
  r::RenderScene scene;
  scene.meters_per_unit = 1;
  scene.up_axis = r::RenderScene::UpAxis::Y;
  scene.meshes.emplace_back();
  auto& mesh = scene.meshes.back();
  mesh.name = "T"; mesh.prim_path = "/T";
  for (float f : {0.f,0.f,0.f, 0.f,1.f,0.f, 0.f,0.f,1.f}) mesh.points.push_back(f);
  for (uint32_t i : {0u, 1u, 2u}) mesh.triangulated_indices.push_back(i);
  mesh.is_triangulated = true;
  for (int i = 0; i < 9; ++i) mesh.normals.push_back(0.f);
  mesh.normals_interp = r::Interpolation::FaceVarying;
  scene.nodes.emplace_back();
  scene.nodes[0].name = "T";
  scene.nodes[0].type = r::NodeType::Mesh;
  scene.nodes[0].data_id = 0;
  scene.root_nodes.push_back(0);
  r::GltfExportOptions options;
  options.weld_vertices = false;
  const auto result = r::ExportGLB(scene, options);
  CHECK(result.success && !result.losses.empty());
  const auto doc = GlbJson(result.glb);
  int64_t accessor = -1, view = -1, offset = 0, json_size = 0;
  CHECK(doc["meshes"][size_t(0)]["primitives"][size_t(0)]["attributes"]["NORMAL"].as_int64(&accessor));
  CHECK(doc["accessors"][size_t(accessor)]["bufferView"].as_int64(&view));
  doc["bufferViews"][size_t(view)]["byteOffset"].as_int64(&offset);
  uint32_t length = 0;
  std::memcpy(&length, result.glb.data() + 12, 4);
  json_size = 20 + int64_t(length) + 8;
  float n[9];
  CHECK(size_t(json_size + offset) + sizeof(n) <= result.glb.size());
  std::memcpy(n, result.glb.data() + json_size + offset, sizeof(n));
  for (int i = 0; i < 3; ++i) CHECK(n[i * 3] == 1.f && n[i * 3 + 1] == 0.f && n[i * 3 + 2] == 0.f);
  return 0;
}

int main() {
  if (TestWeld()) return 1;
  if (TestZeroNormals()) return 1;
  namespace r = lightusd::tydra;
  r::RenderScene scene;
  scene.meters_per_unit = 1;
  scene.up_axis = r::RenderScene::UpAxis::Y;
  scene.meshes.emplace_back();
  auto& mesh = scene.meshes.back();
  mesh.name = "Triangle"; mesh.prim_path = "/Triangle";
  for (float f : {0.f,0.f,0.f,1.f,0.f,0.f,0.f,1.f,0.f}) mesh.points.push_back(f);
  for (uint32_t i : {0u, 1u, 2u}) mesh.triangulated_indices.push_back(i);
  mesh.is_triangulated = true;
  scene.nodes.emplace_back();
  scene.nodes[0].name = "Triangle";
  scene.nodes[0].type = r::NodeType::Mesh;
  scene.nodes[0].data_id = 0;
  scene.root_nodes.push_back(0);
  auto result = r::ExportGLB(scene);
  CHECK(result.success && result.glb.size() > 20 && result.losses.empty());
  r::GltfExportOptions options;
  options.max_output_bytes = 32;
  CHECK(!r::ExportGLB(scene, options).success);
  mesh.triangulated_face_vertex_indices.push_back(0);
  CHECK(!r::ExportGLB(scene).success);
  mesh.triangulated_face_vertex_indices.clear();
  mesh.triangulated_indices.mutable_at(0) = 99;
  CHECK(!r::ExportGLB(scene).success);
  mesh.triangulated_indices.mutable_at(0) = 0;
  mesh.points.mutable_at(0) = std::numeric_limits<float>::infinity();
  CHECK(!r::ExportGLB(scene).success);
  mesh.points.mutable_at(0) = 0;
  scene.nodes[0].children.push_back(0);
  CHECK(!r::ExportGLB(scene).success);
  scene.nodes[0].children.clear();
  scene.animations.emplace_back();
  result = r::ExportGLB(scene);
  CHECK(result.success && !result.losses.empty());
  options.max_output_bytes = 1024 * 1024;
  options.fail_on_loss = true;
  result = r::ExportGLB(scene, options);
  CHECK(!result.success && result.glb.empty() && !result.losses.empty());
  return 0;
}
