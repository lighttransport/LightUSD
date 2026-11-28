// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cstdint>
#include <iostream>
#include <vector>

#include "tydra/kernel/triangulate.hh"

using lightusd::tydra::kernel::Triangulate;
using lightusd::tydra::kernel::TriangulateInput;
using lightusd::tydra::kernel::TriangulateFan;

int main() {
  // n==3 passthrough + identity corner map + offsets
  TriangulateInput tri; tri.point_count=3; tri.face_vertex_counts={3}; tri.face_vertex_indices={0,1,2}; tri.points={0,0,0, 1,0,0, 0,1,0};
  auto rt=Triangulate(tri);
  assert(rt.ok && rt.triangulated_indices.size()==3);
  assert(rt.triangulated_indices==tri.face_vertex_indices);
  assert(rt.triangulated_face_vertex_indices==std::vector<uint32_t>({0,1,2}));
  assert(rt.face_triangle_offsets==std::vector<uint32_t>({0,1}));
  assert(rt.triangle_count==1);

  // n==4 shorter diagonal (0-2 default for planar rect; 1-3 when shorter)
  TriangulateInput quad; quad.point_count=4; quad.face_vertex_counts={4}; quad.face_vertex_indices={0,1,2,3}; quad.points={0,0,0, 1,0,0, 1,1,0, 0,1,0};
  auto rq=Triangulate(quad); assert(rq.triangle_count==2); assert(rq.triangulated_indices.size()==6);
  // planar rectangle tie -> 0-2 split: tris (0,1,2),(0,2,3)
  assert(rq.triangulated_indices[0]==0 && rq.triangulated_indices[1]==1 && rq.triangulated_indices[2]==2);
  assert(rq.triangulated_indices[3]==0 && rq.triangulated_indices[4]==2 && rq.triangulated_indices[5]==3);
  // corner map parallel
  assert(rq.triangulated_face_vertex_indices.size()==6);

  // left-handed swaps b/c
  TriangulateInput left=tri; left.left_handed=true;
  auto rl=Triangulate(left); assert(rl.triangulated_indices[1]==2 && rl.triangulated_indices[2]==1);
  assert(rl.triangulated_face_vertex_indices[1]==2 && rl.triangulated_face_vertex_indices[2]==1);

  // hole dropped, offsets keep nfaces+1, back==tri_count
  TriangulateInput hole=tri; hole.face_vertex_counts={3}; hole.hole_faces={0};
  auto rh=Triangulate(hole); assert(rh.triangle_count==0); assert(rh.face_triangle_offsets==std::vector<uint32_t>({0,0}));

  // OOB face dropped; total on garbage
  TriangulateInput oob; oob.point_count=3; oob.face_vertex_counts={3,3}; oob.face_vertex_indices={0,1,2, 0,1,99}; oob.points=tri.points;
  auto ro=Triangulate(oob); assert(ro.triangle_count==1); assert(ro.dropped_oob_faces==1);
  TriangulateInput garbage; garbage.point_count=0; garbage.face_vertex_counts={5,3}; garbage.face_vertex_indices={};
  auto rg=Triangulate(garbage); assert(rg.triangle_count==0); assert(rg.face_triangle_offsets.back()==0);

  // material subsets remapped to triangle space (n-gon -> n-2; holes -> 0)
  TriangulateInput mat=quad; mat.material_subsets.push_back({0,1,7,"m"});
  auto rm=Triangulate(mat); assert(rm.material_subsets.size()==1); assert(rm.material_subsets[0].face_start==0); assert(rm.material_subsets[0].face_count==2); assert(rm.material_subsets[0].material_id==7);

  // face_triangle_offsets monotonic; back == triangle_count
  for(size_t i=1;i<rm.face_triangle_offsets.size();++i) assert(rm.face_triangle_offsets[i]>=rm.face_triangle_offsets[i-1]);
  assert(rm.face_triangle_offsets.back()==rm.triangle_count);

  // n-gon Earcut + corner map
  TriangulateInput ngon; ngon.point_count=5; ngon.face_vertex_counts={5}; ngon.face_vertex_indices={0,1,2,3,4};
  ngon.points={0,0,0, 1,0,0, 1.5,0.5,0, 1,1,0, 0,1,0};
  auto rn=Triangulate(ngon);
  assert(rn.ok && rn.triangle_count==3); assert(rn.triangulated_indices.size()==9); assert(rn.triangulated_face_vertex_indices.size()==9);
  assert(rn.face_triangle_offsets.size()==2 && rn.face_triangle_offsets.back()==3);
  for(uint32_t i:rn.triangulated_indices) assert(i<5);
  for(uint32_t c:rn.triangulated_face_vertex_indices) assert(c<5);

  // pure triangle fan
  std::vector<uint32_t> counts={4,3}; std::vector<uint32_t> idx={0,1,2,3, 0,1,2}; std::vector<uint32_t> fan;
  bool ok=TriangulateFan(counts.data(),counts.size(),idx.data(),idx.size(),&fan);
  assert(ok && fan.size()==9); // (4-2)+(3-2)=3 triangles
  // fan v0,v1,v2 v0,v2,v3 + 0,1,2
  assert(fan[0]==0&&fan[1]==1&&fan[2]==2 && fan[3]==0&&fan[4]==2&&fan[5]==3 && fan[6]==0&&fan[7]==1&&fan[8]==2);
  // counts overrun -> false
  std::vector<uint32_t> shortidx={0,1,2}; std::vector<uint32_t> tmp;
  assert(!TriangulateFan(counts.data(),counts.size(),shortidx.data(),shortidx.size(),&tmp));

  std::cout << "test_triangulate OK\n";
  return 0;
}
