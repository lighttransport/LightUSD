// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cmath>
#include <iostream>
#include <string>

#include "tydra/render-scene-dump.hh"
#include "external/jsonhpp/nlohmann/json.hpp"

using lightusd::tydra::RenderScene;
using lightusd::tydra::RenderMesh;
using lightusd::tydra::SceneNode;
using lightusd::tydra::RenderMaterial;

int main() {
  RenderScene scene;
  scene.name = "dump-test";
  scene.meters_per_unit = 1.0f;

  RenderMesh mesh;
  mesh.name = "Tri";
  mesh.prim_path = "/Tri";
  mesh.face_vertex_counts.push_back(3);
  mesh.face_vertex_indices.push_back(0);
  mesh.face_vertex_indices.push_back(1);
  mesh.face_vertex_indices.push_back(2);
  mesh.points.push_back(0.0f); mesh.points.push_back(0.0f); mesh.points.push_back(0.0f);
  mesh.points.push_back(1.0f); mesh.points.push_back(0.0f); mesh.points.push_back(0.0f);
  mesh.points.push_back(0.0f); mesh.points.push_back(1.0f); mesh.points.push_back(0.0f);
  mesh.material_subsets.push_back({0, 1, -1, "default"});

  SceneNode node;
  node.name = "Tri";
  node.prim_path = "/Tri";
  node.type = lightusd::tydra::NodeType::Mesh;
  node.data_id = 0;
  scene.nodes.push_back(node);
  scene.meshes.push_back(mesh);
  scene.root_nodes.push_back(0);
  scene.node_by_path["/Tri"] = 0;
  scene.mesh_by_path["/Tri"] = 0;

  // map ordering canonicalization
  scene.mesh_by_path["/A"] = 123;
  scene.mesh_by_path["/Z"] = 124;

  scene.materials.emplace_back();

  std::string a = lightusd::tydra::DumpRenderScene(scene);
  std::string b = lightusd::tydra::DumpRenderScene(scene);
  assert(a == b);  // deterministic

  nlohmann::json j = nlohmann::json::parse(a);
  assert(j["schema_version"].get<int>() == lightusd::tydra::kRenderSceneDumpSchemaVersion);
  assert(j["kind"].get<std::string>() == "lightusd::tydra::RenderScene");
  assert(j["meshes"].size() == 1);
  assert(j["meshes"][0]["name"].get<std::string>() == "Tri");
  assert(j["meshes"][0]["face_vertex_counts"][0].get<int>() == 3);
  assert(j["meshes"][0]["material_subsets"][0]["name"].get<std::string>() == "default");
  // canonical floats are strings
  assert(j["meshes"][0]["points"][0].get<std::string>() == "0");
  // sorted map
  std::string ms = j["mesh_by_path"].dump();
  assert(ms.find("\"/A\":123") < ms.find("\"/Z\":124"));

  // signed zero + nonfinite tokens are explicit
  RenderScene s2;
  s2.meters_per_unit = -0.0f;
  std::string d2 = lightusd::tydra::DumpRenderScene(s2);
  assert(d2.find("\"-0\"") != std::string::npos);

  std::cout << "test_render_scene_dump OK\n";
  return 0;
}
