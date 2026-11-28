// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cmath>
#include <iostream>
#include <vector>

#include "tydra/kernel/skinning.hh"

using namespace lightusd::tydra::kernel;

int main() {
  InfluenceInput in{2,2,{0,1, 2,3},{1,3, 0,0}};
  auto n=NormalizeInfluences(in);
  assert(n.ok && n.influences_per_vertex==2);
  assert(std::fabs(n.joint_weights[0]-0.25f)<1e-6f && std::fabs(n.joint_weights[1]-0.75f)<1e-6f);
  assert(n.joint_weights[2]==1.0f && n.joint_weights[3]==0.0f);

  // negative / non-finite clamp
  InfluenceInput neg{1,2,{0,1},{-1,2}}; auto rn=NormalizeInfluences(neg);
  assert(rn.joint_weights[0]==0.0f && rn.joint_weights[1]==1.0f);
  InfluenceInput nan{1,2,{0,1},{NAN,1}}; auto ra=NormalizeInfluences(nan);
  assert(ra.joint_weights[0]==0.0f && ra.joint_weights[1]==1.0f);

  // malformed
  assert(!NormalizeInfluences({1,2,{0,1},{1}}).ok);
  assert(!NormalizeInfluences({1,0,{}, {}}).ok);

  // top-2 reduction, stable tie keeps authored order
  InfluenceInput red{1,3,{5,6,7},{1,3,2}};
  auto rr=ReduceInfluences(red,2);
  assert(rr.ok && rr.influences_per_vertex==2);
  assert(rr.joint_indices[0]==6 && rr.joint_indices[1]==7);
  assert(std::fabs(rr.joint_weights[0]-0.6f)<1e-6f && std::fabs(rr.joint_weights[1]-0.4f)<1e-6f);
  // target > width keeps width
  auto rw=ReduceInfluences(red,8); assert(rw.ok && rw.influences_per_vertex==3);
  // invalid target
  assert(!ReduceInfluences(red,0).ok);

  // Blend identity: normalized identical joint contributions preserve the value.
  {
    InfluenceInput blend{1,3,{0,1,2},{1,3,2}};
    auto bn=NormalizeInfluences(blend);
    assert(bn.ok);
    const float c[3]={2.0f,-3.0f,4.0f};
    float out[3]={0,0,0};
    for(std::size_t i=0;i<bn.joint_weights.size();++i)
      for(int k=0;k<3;++k) out[k]+=bn.joint_weights[i]*c[k];
    for(int k=0;k<3;++k) assert(std::fabs(out[k]-c[k])<1e-6f);
  }

  std::cout << "test_skinning OK\n";
  return 0;
}
