// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <vector>

#include "tydra/kernel/tangents.hh"

using namespace lightusd::tydra::kernel;

static void expect4(float x,float y,float z,float w,const std::vector<float>& t,size_t i){
  assert(std::fabs(t[i*4+0]-x)<1e-5f); assert(std::fabs(t[i*4+1]-y)<1e-5f);
  assert(std::fabs(t[i*4+2]-z)<1e-5f); assert(std::fabs(t[i*4+3]-w)<1e-5f);
}

int main() {
  TangentInput in;
  in.points={0,0,0, 1,0,0, 0,1,0};
  in.normals={0,0,1, 0,0,1, 0,0,1};
  in.texcoords_0={0,0, 1,0, 0,1};
  in.triangulated_indices={0,1,2};
  auto r=ComputeVertexTangentsLengyel(in);
  assert(r.ok && r.tangents.size()==12);
  expect4(1,0,0,1,r.tangents,0); expect4(1,0,0,1,r.tangents,1); expect4(1,0,0,1,r.tangents,2);

  // OOB triangle skipped; untouched point gets degenerate t=(1,0,0)
  TangentInput oob=in; oob.points.push_back(9); oob.points.push_back(9); oob.points.push_back(9);
  oob.normals.push_back(0); oob.normals.push_back(0); oob.normals.push_back(1);
  oob.texcoords_0.push_back(0); oob.texcoords_0.push_back(0);
  oob.triangulated_indices={0,1,9};
  auto ro=ComputeVertexTangentsLengyel(oob); assert(ro.ok); expect4(1,0,0,1,ro.tangents,3);

  // malformed sizes -> false
  TangentInput bad=in; bad.normals.pop_back(); assert(!ComputeVertexTangentsLengyel(bad).ok);
  TangentInput bad2=in; bad2.texcoords_0.pop_back(); assert(!ComputeVertexTangentsLengyel(bad2).ok);
  TangentInput bad3=in; bad3.triangulated_indices.pop_back(); assert(!ComputeVertexTangentsLengyel(bad3).ok);
  TangentInput empty; auto re=ComputeVertexTangentsLengyel(empty); assert(re.ok && re.tangents.empty());

  std::cout << "test_tangents OK\n";
  return 0;
}
