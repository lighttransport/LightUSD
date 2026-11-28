// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <iostream>

#include "tydra/kernel/sanitize-topology.hh"

using lightusd::tydra::kernel::SanitizeTopology;
using lightusd::tydra::kernel::TopologyInput;

int main() {
  // valid quad, no change
  TopologyInput a; a.point_count=4; a.face_vertex_counts={4}; a.face_vertex_indices={0,1,2,3};
  auto r=SanitizeTopology(a); assert(!r.changed); assert(r.face_vertex_counts==a.face_vertex_counts); assert(r.face_vertex_indices==a.face_vertex_indices);

  // OOB face dropped, holes remapped
  TopologyInput b; b.point_count=3; b.face_vertex_counts={3,3}; b.face_vertex_indices={0,1,2,0,1,99}; b.hole_faces={0,1};
  auto rb=SanitizeTopology(b); assert(rb.changed); assert(rb.face_vertex_counts.size()==1); assert(rb.dropped_faces==1); assert(rb.face_remap.size()==2); assert(rb.face_remap[0]==0 && rb.face_remap[1]==-1);
  assert(rb.hole_faces.size()==1 && rb.hole_faces[0]==0);

  // counts overrunning index buffer: drop this and later faces
  TopologyInput c; c.point_count=4; c.face_vertex_counts={3,3}; c.face_vertex_indices={0,1,2,0,1};
  auto rc=SanitizeTopology(c); assert(rc.changed); assert(rc.face_vertex_counts.size()==1); assert(rc.dropped_faces==1);

  // trailing extra indices dropped, no dropped face counted
  TopologyInput d; d.point_count=3; d.face_vertex_counts={3}; d.face_vertex_indices={0,1,2,2,2};
  auto rd=SanitizeTopology(d); assert(rd.changed); assert(rd.face_vertex_indices.size()==3); assert(rd.dropped_faces==0);

  // total on garbage
  TopologyInput e; e.point_count=0; e.face_vertex_counts={5,3}; e.face_vertex_indices={};
  auto re=SanitizeTopology(e); assert(re.face_vertex_counts.empty()); assert(re.dropped_faces==2);

  std::cout << "test_sanitize_topology OK\n";
  return 0;
}
