// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <iostream>

#include "tydra/render-mesh-validate.hh"
#include "tydra/render-scene-validate.hh"

using namespace lightusd::tydra;

static bool has(const RenderMeshValidation& v, MeshIssueCode c) {
  for (const auto& i : v.issues) if (i.code == c) return true;
  return false;
}

static RenderMesh valid_mesh() {
  RenderMesh m; m.name="M"; m.prim_path="/M";
  m.face_vertex_counts.push_back(3);
  m.face_vertex_indices.push_back(0);m.face_vertex_indices.push_back(1);m.face_vertex_indices.push_back(2);
  m.points.push_back(0);m.points.push_back(0);m.points.push_back(0);
  m.points.push_back(1);m.points.push_back(0);m.points.push_back(0);
  m.points.push_back(0);m.points.push_back(1);m.points.push_back(0);
  m.triangulated_indices.push_back(0);m.triangulated_indices.push_back(1);m.triangulated_indices.push_back(2);
  m.triangulated_face_vertex_indices.push_back(0);m.triangulated_face_vertex_indices.push_back(1);m.triangulated_face_vertex_indices.push_back(2);
  m.face_triangle_offsets={0,1}; m.is_triangulated=true;
  m.material_subsets.push_back({0,1,0,"m"}); m.material_id=0;
  m.subdivision_face_source={0};
  m.has_bbox=true; m.bbox_min=Float3(0,0,0); m.bbox_max=Float3(1,1,0);
  auto skin=std::make_shared<RenderMesh::SkinBinding>();
  skin->influences_per_vertex=1; skin->skeleton_id=0;
  for(int i=0;i<3;++i){skin->joint_indices.push_back(0);skin->joint_weights.push_back(1.0f);}
  m.skin=skin;
  RenderMesh::BlendShape b; b.name="s";
  b.point_offsets.push_back(0);b.point_offsets.push_back(0);b.point_offsets.push_back(0);
  b.point_indices={0}; b.inbetweens.push_back({"inb",FloatChunked{},0.5f});
  b.inbetweens[0].point_offsets.push_back(0);b.inbetweens[0].point_offsets.push_back(0);b.inbetweens[0].point_offsets.push_back(0);
  m.blend_shapes.push_back(b);
  return m;
}

int main() {
  RenderMesh m=valid_mesh();
  auto ok=ValidateRenderMesh(m); assert(ok.ok);
  assert(CornerCountFromFaceCounts({3,4,5})==12);

  RenderMesh a=m; a.face_vertex_indices.resize(2); auto va=ValidateRenderMesh(a); assert(has(va,MeshIssueCode::FaceCornerCountMismatch));
  RenderMesh b=m; b.face_vertex_indices.mutable_at(2)=9; auto vb=ValidateRenderMesh(b); assert(has(vb,MeshIssueCode::PointIndexOutOfRange));
  RenderMesh c=m; c.triangulated_indices.mutable_at(2)=9; auto vc=ValidateRenderMesh(c); assert(has(vc,MeshIssueCode::TriangleIndexOutOfRange));
  RenderMesh d=m; d.triangulated_face_vertex_indices.resize(2); auto vd=ValidateRenderMesh(d); assert(has(vd,MeshIssueCode::CornerMapSize));
  RenderMesh e=m; e.face_triangle_offsets={0,2}; auto ve=ValidateRenderMesh(e); assert(has(ve,MeshIssueCode::FaceTriangleOffsetsMismatch));
  RenderMesh f=m; f.face_triangle_offsets={1,1}; auto vf=ValidateRenderMesh(f); assert(has(vf,MeshIssueCode::FaceTriangleOffsetsMismatch));
  RenderMesh g=m; g.material_subsets.push_back({0,1,0,"n"}); auto vg=ValidateRenderMesh(g); assert(has(vg,MeshIssueCode::MaterialSubsetOverlap));
  RenderMesh h=m; h.skin->joint_weights.resize(2); auto vh=ValidateRenderMesh(h); assert(has(vh,MeshIssueCode::SkinSize));
  RenderMesh i=m; i.blend_shapes[0].point_indices={9}; auto vi=ValidateRenderMesh(i); assert(has(vi,MeshIssueCode::BlendShapeSparseIndexOutOfRange));
  RenderMesh j=m; j.subdivision_face_source={9}; auto vj=ValidateRenderMesh(j); assert(has(vj,MeshIssueCode::SubdivisionSourceOutOfRange));
  RenderMesh k=m; k.bbox_min=Float3(2,0,0); auto vk=ValidateRenderMesh(k); assert(has(vk,MeshIssueCode::BoundsInvalid));
  RenderMesh l=m; l.sanitize_dropped_faces=1; auto vl=ValidateRenderMesh(l); assert(has(vl,MeshIssueCode::SanitizeRemapSize));
  RenderMesh n=m; n.normals.push_back(0); auto vn=ValidateRenderMesh(n); assert(has(vn,MeshIssueCode::AttributeSize));

  // Scene verifier wires mesh invariants.
  RenderScene s; SceneNode node; node.name="M"; node.prim_path="/M"; node.type=NodeType::Mesh; node.data_id=0;
  s.nodes.push_back(node); s.root_nodes.push_back(0); s.meshes.push_back(c); s.mesh_by_path["/M"]=0;
  auto vs=ValidateRenderScene(s); assert(!vs.ok);
  bool found=false; for(const auto& iss:vs.issues) if(iss.code==SceneIssueCode::MeshInvariant) found=true;
  assert(found);

  std::cout << "test_render_mesh_validate OK\n";
  return 0;
}
