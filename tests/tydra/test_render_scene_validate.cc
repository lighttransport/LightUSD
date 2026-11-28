// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <limits>
#include <iostream>

#include "load-usd.hh"
#include "tydra/render-converter.hh"
#include "tydra/render-scene-validate.hh"

using namespace lightusd::tydra;

static bool has(const RenderSceneValidation& v, SceneIssueCode c) {
  for (const auto& i : v.issues) if (i.code == c) return true;
  return false;
}

int main() {
  RenderScene s;
  SceneNode n; n.name="M"; n.prim_path="/M"; n.type=NodeType::Mesh; n.data_id=0;
  s.nodes.push_back(n);
  s.root_nodes.push_back(0);
  RenderMesh m; m.name="M"; m.prim_path="/M";
  m.points.push_back(0);m.points.push_back(0);m.points.push_back(0);
  m.points.push_back(1);m.points.push_back(0);m.points.push_back(0);
  m.points.push_back(0);m.points.push_back(1);m.points.push_back(0);
  m.material_id=0;
  RenderMesh::SkinBinding skin;
  skin.influences_per_vertex=1; skin.skeleton_id=0;
  skin.joint_indices.push_back(0); skin.joint_indices.push_back(0); skin.joint_indices.push_back(0);
  skin.joint_weights.push_back(1.0f); skin.joint_weights.push_back(1.0f); skin.joint_weights.push_back(1.0f);
  m.skin=std::make_shared<RenderMesh::SkinBinding>(skin);
  RenderMesh::BlendShape b; b.name="smile"; b.weight=0.5f;
  b.point_offsets.push_back(0);b.point_offsets.push_back(0);b.point_offsets.push_back(0);
  b.point_indices.push_back(0);
  m.blend_shapes.push_back(b);
  s.meshes.push_back(m);
  s.mesh_by_path["/M"]=0;
  s.materials.emplace_back();
  s.materials[0].prim_path="/Red";
  s.material_by_path["/Red"]=0;
  Skeleton sk; sk.prim_path="/Skel"; SkeletonJoint j; j.name="root"; j.parent_id=-1; sk.joints.push_back(j); sk.root_joint=0;
  s.skeletons.push_back(sk);

  auto ok=ValidateRenderScene(s); assert(ok.ok);

  // root OOB
  RenderScene r1=s; r1.root_nodes={9}; auto v1=ValidateRenderScene(r1); assert(!v1.ok && has(v1,SceneIssueCode::RootNodeOutOfRange));
  // node data OOB
  RenderScene r2=s; r2.nodes[0].data_id=9; auto v2=ValidateRenderScene(r2); assert(has(v2,SceneIssueCode::NodeDataOutOfRange));
  // parent mismatch
  RenderScene r3=s; r3.nodes[0].parent_id=0; auto v3=ValidateRenderScene(r3); assert(has(v3,SceneIssueCode::NodeParentChildMismatch));
  // material OOB
  RenderScene r4=s; r4.meshes[0].material_id=9; auto v4=ValidateRenderScene(r4); assert(has(v4,SceneIssueCode::MaterialOutOfRange));
  // skin skeleton / sizes
  RenderScene r5=s; r5.meshes[0].skin->skeleton_id=9; auto v5=ValidateRenderScene(r5); assert(has(v5,SceneIssueCode::SkinSkeletonOutOfRange));
  RenderScene r6=s; r6.meshes[0].skin->joint_weights.clear(); auto v6=ValidateRenderScene(r6); assert(has(v6,SceneIssueCode::SkinSizeMismatch));
  // blend sparse
  RenderScene r7=s; r7.meshes[0].blend_shapes[0].point_indices={9}; auto v7=ValidateRenderScene(r7); assert(has(v7,SceneIssueCode::BlendShapeSparseIndexOutOfRange));
  // texture image
  RenderScene r8=s; RenderTexture t; t.prim_path="/T"; t.image_id=9; r8.textures.push_back(t); auto v8=ValidateRenderScene(r8); assert(has(v8,SceneIssueCode::TextureImageOutOfRange));
  // animation target
  RenderScene r9=s; AnimationClip a; a.prim_path="/A"; AnimationChannel c; c.target_node=9; a.channels.push_back(c); r9.animations.push_back(a); auto v9=ValidateRenderScene(r9); assert(has(v9,SceneIssueCode::AnimationTargetOutOfRange));
  // point instancer proto
  RenderScene r10=s; RenderPointInstancer pi; pi.prim_path="/PI"; pi.proto_indices={9}; pi.prototype_paths.push_back("/P"); r10.point_instancers.push_back(pi); auto v10=ValidateRenderScene(r10); assert(has(v10,SceneIssueCode::PointInstancerOutOfRange));
  // path map
  RenderScene r11=s; r11.mesh_by_path["/Bad"]=9; auto v11=ValidateRenderScene(r11); assert(has(v11,SceneIssueCode::PathMapOutOfRange));
  // path key mismatch
  RenderScene r12=s; r12.mesh_by_path.clear(); r12.mesh_by_path["/Wrong"]=0; auto v12=ValidateRenderScene(r12); assert(has(v12,SceneIssueCode::PathMapPathMismatch));
  // particle field / light / camera / volume invariants
  RenderScene r13=s; RenderParticleField pf; pf.prim_path="/PF"; pf.count=2; pf.positions={0,0,0}; r13.particle_fields.push_back(pf); auto v13=ValidateRenderScene(r13); assert(has(v13,SceneIssueCode::ParticleFieldArraySize));
  RenderScene r14=s; RenderLight li; li.prim_path="/L"; li.intensity=std::numeric_limits<float>::quiet_NaN(); r14.lights.push_back(li); auto v14=ValidateRenderScene(r14); assert(has(v14,SceneIssueCode::LightInvalid));
  RenderScene r15=s; RenderCamera ca; ca.prim_path="/C"; ca.near_clip=10; ca.far_clip=1; r15.cameras.push_back(ca); auto v15=ValidateRenderScene(r15); assert(has(v15,SceneIssueCode::CameraInvalid));
  RenderScene r16=s; RenderVolume vo; vo.prim_path="/V"; vo.has_extent=true; vo.extent_min[0]=2; vo.extent_max[0]=1; r16.volumes.push_back(vo); auto v16=ValidateRenderScene(r16); assert(has(v16,SceneIssueCode::VolumeExtentInvalid));

  // Real conversion must satisfy the verifier.
  lightusd::Stage stage; std::string warn, err;
  assert(lightusd::LoadUSDComposed(std::string(LIGHTUSD_TEST_USDA_DIR) + "/cube.usda", &stage, &warn, &err));
  lightusd::tydra::RenderSceneConverter converter;
  auto cr = converter.Convert(stage);
  assert(cr.success);
  auto real = ValidateRenderScene(cr.scene);
  for (const auto& i : real.issues) std::cerr << int(i.code) << " " << i.path << " " << i.message << "\n";
  assert(real.ok);

  std::cout << "test_render_scene_validate OK\n";
  return 0;
}
