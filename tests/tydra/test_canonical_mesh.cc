// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <iostream>

#include "tydra/canonical-mesh.hh"

using namespace lightusd::tydra;

int main() {
  RenderMesh m; m.name="Quad"; m.prim_path="/Quad";
  m.face_vertex_counts.push_back(4);
  for (uint32_t i=0;i<4;++i) m.face_vertex_indices.push_back(i);
  for (float v : {0.f,0.f,0.f, 1.f,0.f,0.f, 1.f,1.f,0.f, 0.f,1.f,0.f}) m.points.push_back(v);
  m.material_id=0;
  m.material_subsets.push_back({0,1,7,"red"});

  std::string err;
  CanonicalMesh c = BuildCanonicalMesh(m, MeshIndexOptions{}, &err);
  assert(c.ok);
  assert(c.triangle_count()==2);
  assert(c.indices.size()==6);
  assert(c.corner_map.size()==6);
  assert(c.mesh.is_triangulated);
  assert(c.mesh.triangulated_indices.size()==6);
  assert(c.mesh.point_count()==4);
  assert(!c.material_ranges.empty());
  for (const auto& r : c.material_ranges) {
    assert(r.triangle_start + r.triangle_count <= c.triangle_count());
  }
  for (uint32_t authored : c.corner_map) assert(authored < 4);

  // Already triangulated input takes the same canonical path.
  RenderMesh t=m;
  for (uint32_t i : {0u,1u,2u,0u,2u,3u}) t.triangulated_indices.push_back(i);
  for (uint32_t i : {0u,1u,2u,0u,2u,3u}) t.triangulated_face_vertex_indices.push_back(i);
  t.face_triangle_offsets={0,2}; t.is_triangulated=true; t.material_subsets={{0,2,7,"red"}};
  CanonicalMesh ct=BuildCanonicalMesh(t);
  assert(ct.ok && ct.triangle_count()==2 && ct.corner_map.size()==6);

  // Malformed input fails cleanly.
  RenderMesh bad=m; bad.points.resize(11);
  CanonicalMesh cb=BuildCanonicalMesh(bad, MeshIndexOptions{}, &err);
  assert(!cb.ok && !cb.error.empty());

  std::cout << "test_canonical_mesh OK\n";
  return 0;
}
