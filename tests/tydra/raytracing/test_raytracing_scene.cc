// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <iostream>

#include "tydra/raytracing/raytracing-scene.hh"
#include "load-usd.hh"

using namespace lightusd::tydra;

int main() {
  RenderScene scene;
  RenderMesh m;
  m.name="Tri"; m.prim_path="/Tri";
  m.points.push_back(0);m.points.push_back(0);m.points.push_back(0);
  m.points.push_back(1);m.points.push_back(0);m.points.push_back(0);
  m.points.push_back(0);m.points.push_back(1);m.points.push_back(0);
  m.triangulated_indices.push_back(0);m.triangulated_indices.push_back(1);m.triangulated_indices.push_back(2);
  m.is_triangulated=true; m.material_id=0; m.double_sided=true;
  m.material_subsets.push_back({0,1,0,"x"});
  scene.meshes.push_back(m);
  scene.materials.emplace_back();
  SceneNode n; n.name="Tri"; n.prim_path="/Tri"; n.type=NodeType::Mesh; n.data_id=0; n.world_transform=Matrix4::Identity(); n.visible=true;
  scene.nodes.push_back(n); scene.root_nodes.push_back(0);
  RenderPointInstanceDraw d; d.mesh_id=0; d.material_id=0; d.transform=Matrix4::Identity();
  scene.point_instance_draws.push_back(d);

  RaytracingScene rt = BuildRaytracingScene(scene);
  assert(rt.meshes.size()==1);
  assert(rt.meshes[0].vertices.size()==3);
  assert(rt.meshes[0].triangles.size()==3);
  assert(rt.meshes[0].triangle_material.size()==1 && rt.meshes[0].triangle_material[0]==0);
  assert(rt.triangles.size()==1);
  assert(rt.triangles[0].i0==0 && rt.triangles[0].i1==1 && rt.triangles[0].i2==2);
  assert(rt.triangles[0].material_id==0 && rt.triangles[0].double_sided);
  assert(rt.instances.size()==2); // native mesh + point-instance draw
  assert(rt.materials.size()==1);
  // rigid inverse of identity is identity
  assert(rt.instances[0].w2o.m[0]==1 && rt.instances[0].w2o.m[12]==0);
  // USD -> raytracing end-to-end (RenderScene -> RaytracingScene; no legacy path).
  lightusd::Stage stage; std::string warn, err;
  bool loaded = lightusd::LoadUSDComposed(std::string(LIGHTUSD_TEST_USDA_DIR) + "/cube.usda", &stage, &warn, &err);
  assert(loaded);
  RaytracingSceneResult r = ConvertToRaytracingScene(stage);
  assert(r.success);
  assert(!r.scene.meshes.empty());
  assert(!r.scene.triangles.empty());
  assert(!r.scene.instances.empty());
  std::cout << "test_raytracing_scene OK\n";
  return 0;
}
