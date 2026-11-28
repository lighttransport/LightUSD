// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <vector>

#include "tydra/kernel/normals.hh"

using namespace lightusd::tydra::kernel;

static void expect_vec(float x,float y,float z,const std::vector<float>& n,size_t i){
  assert(std::fabs(n[i*3+0]-x)<1e-6f); assert(std::fabs(n[i*3+1]-y)<1e-6f); assert(std::fabs(n[i*3+2]-z)<1e-6f);
}

int main() {
  NormalInput tri;
  tri.points={0,0,0, 1,0,0, 0,1,0};
  tri.triangulated_indices={0,1,2};
  auto r=ComputeVertexNormals(tri);
  assert(r.ok && r.normals.size()==9);
  expect_vec(0,0,1,r.normals,0); expect_vec(0,0,1,r.normals,1); expect_vec(0,0,1,r.normals,2);

  // shared quad: two triangles, diagonal vertices get 2x accumulation then normalize
  NormalInput quad; quad.points={0,0,0, 1,0,0, 1,1,0, 0,1,0}; quad.triangulated_indices={0,1,2, 0,2,3};
  auto rq=ComputeVertexNormals(quad); assert(rq.ok && rq.normals.size()==12);
  for(size_t i=0;i<4;++i) expect_vec(0,0,1,rq.normals,i);

  // OOB triangle skipped; untouched point gets (0,1,0) fallback
  NormalInput oob; oob.points={0,0,0, 1,0,0, 0,1,0, 5,5,5}; oob.triangulated_indices={0,1,2, 0,1,9};
  auto ro=ComputeVertexNormals(oob); assert(ro.ok); expect_vec(0,0,1,ro.normals,0); expect_vec(0,1,0,ro.normals,3);

  // degenerate triangle -> fallback
  NormalInput deg; deg.points={0,0,0, 0,0,0, 0,0,0}; deg.triangulated_indices={0,1,2};
  auto rd=ComputeVertexNormals(deg); assert(rd.ok); expect_vec(0,1,0,rd.normals,0);

  // malformed arrays -> false, total
  NormalInput bad; bad.points={0,0}; auto rb=ComputeVertexNormals(bad); assert(!rb.ok);
  NormalInput bad2; bad2.points={0,0,0}; bad2.triangulated_indices={0,1}; assert(!ComputeVertexNormals(bad2).ok);
  NormalInput empty; auto re=ComputeVertexNormals(empty); assert(re.ok && re.normals.empty());

  std::cout << "test_normals OK\n";
  return 0;
}
