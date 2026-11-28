// SPDX-License-Identifier: Apache-2.0
#include <array>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <vector>

#include "tydra/kernel/corner-tangents.hh"

using namespace lightusd::tydra::kernel;

static CornerTangentInput quad() {
  CornerTangentInput in;
  in.positions={{0,0,0},{1,0,0},{1,1,0},{0,0,0},{1,1,0},{0,1,0}};
  in.normals={{0,0,1},{0,0,1},{0,0,1},{0,0,1},{0,0,1},{0,0,1}};
  in.texcoords={{0,0},{1,0},{1,1},{0,0},{1,1},{0,1}};
  in.face_vertex_counts={3,3};
  return in;
}

static void check(const CornerTangentInput& in, CornerTangentMethod m) {
  auto r=ComputeCornerTangents(in,m);
  assert(r.ok);
  assert(r.tangents4.size()==in.positions.size()*4);
  for(size_t i=0;i<in.positions.size();++i){
    const float x=r.tangents4[i*4+0], y=r.tangents4[i*4+1], z=r.tangents4[i*4+2], w=r.tangents4[i*4+3];
    assert(std::isfinite(x)&&std::isfinite(y)&&std::isfinite(z));
    assert(std::fabs(std::sqrt(x*x+y*y+z*z)-1.0f)<1e-4f);
    assert(w==1.0f||w==-1.0f);
  }
}

int main() {
  auto in=quad();
  check(in,CornerTangentMethod::MikkTSpace);
  check(in,CornerTangentMethod::FastMikkTSpace);
  check(in,CornerTangentMethod::Hybrid);

  // malformed -> total failure with error
  auto bad=in; bad.normals.pop_back();
  auto rb=ComputeCornerTangents(bad,CornerTangentMethod::Hybrid);
  assert(!rb.ok && !rb.error.empty());

  std::cout << "test_corner_tangents OK\n";
  return 0;
}
