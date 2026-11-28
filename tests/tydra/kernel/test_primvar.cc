// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

#include "tydra/kernel/primvar.hh"

using namespace lightusd::tydra::kernel;

int main() {
  assert(ParsePrimvarInterpolation("constant")==PrimvarInterpolation::Constant);
  assert(ParsePrimvarInterpolation("uniform")==PrimvarInterpolation::Uniform);
  assert(ParsePrimvarInterpolation("faceVarying")==PrimvarInterpolation::FaceVarying);
  assert(ParsePrimvarInterpolation("varying")==PrimvarInterpolation::Varying);
  assert(ParsePrimvarInterpolation("vertex")==PrimvarInterpolation::Vertex);
  assert(ParsePrimvarInterpolation("")==PrimvarInterpolation::Vertex);

  PrimvarDomains d{8,3,12};
  assert(ExpectedPrimvarElementCount(PrimvarInterpolation::Constant,d)==1);
  assert(ExpectedPrimvarElementCount(PrimvarInterpolation::Uniform,d)==3);
  assert(ExpectedPrimvarElementCount(PrimvarInterpolation::FaceVarying,d)==12);
  assert(ExpectedPrimvarElementCount(PrimvarInterpolation::Vertex,d)==8);
  assert(ExpectedPrimvarElementCount(PrimvarInterpolation::Varying,d)==8);
  assert(ValidatePrimvarElementCount(12,PrimvarInterpolation::FaceVarying,d));
  assert(!ValidatePrimvarElementCount(11,PrimvarInterpolation::FaceVarying,d));

  // authored wins
  assert(ResolvePrimvarInterpolation(true,"uniform",8,d)==PrimvarInterpolation::Uniform);
  // unauthored inference: points, corners, faces, else constant
  assert(ResolvePrimvarInterpolation(false,"",8,d)==PrimvarInterpolation::Vertex);
  assert(ResolvePrimvarInterpolation(false,"",12,d)==PrimvarInterpolation::FaceVarying);
  assert(ResolvePrimvarInterpolation(false,"",3,d)==PrimvarInterpolation::Uniform);
  assert(ResolvePrimvarInterpolation(false,"",2,d)==PrimvarInterpolation::Vertex);
  assert(ResolvePrimvarInterpolation(false,"vertex",1,d)==PrimvarInterpolation::Vertex);

  // indexed expansion (2-component)
  std::vector<float> data={10,11, 20,21, 30,31};
  std::vector<int32_t> idx={2,0,2};
  std::vector<float> out;
  assert(ExpandIndexedPrimvar(data.data(),data.size(),2,idx.data(),idx.size(),&out));
  assert(out.size()==6 && out[0]==30 && out[1]==31 && out[2]==10 && out[3]==11 && out[4]==30 && out[5]==31);
  // invalid indices / stride / data
  std::vector<int32_t> bad={0,3}; assert(!ExpandIndexedPrimvar(data.data(),data.size(),2,bad.data(),bad.size(),&out)); assert(out.empty());
  std::vector<int32_t> neg={-1}; assert(!ExpandIndexedPrimvar(data.data(),data.size(),2,neg.data(),neg.size(),&out)); assert(out.empty());
  assert(!ExpandIndexedPrimvar(data.data(),data.size(),0,idx.data(),idx.size(),&out));
  assert(!ExpandIndexedPrimvar(data.data(),5,2,idx.data(),idx.size(),&out));
  assert(!ExpandIndexedPrimvar(nullptr,0,2,idx.data(),idx.size(),&out));
  // empty is OK
  assert(ExpandIndexedPrimvar(nullptr,0,2,nullptr,0,&out) && out.empty());
  // total on huge index count overflow path (clean false, no read)
  assert(!ExpandIndexedPrimvar(data.data(),data.size(),2,nullptr,1,&out));

  std::cout << "test_primvar OK\n";
  return 0;
}
