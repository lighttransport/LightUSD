// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cmath>
#include <iostream>

#include "tydra/kernel/transform.hh"

using namespace lightusd::tydra::kernel;

static float I[16]={1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};

int main() {
  float inv[16]; assert(InvertMatrix4(I,inv));
  for(int i=0;i<16;++i) assert(inv[i]==I[i]);
  assert(std::fabs(Determinant3x3(I)-1.0f)<1e-6f);
  assert(!HasNegativeDeterminant(I));

  // translation in row 3
  float T[16]={1,0,0,0, 0,1,0,0, 0,0,1,0, 3,4,5,1};
  float p[3]; TransformPoint(T,1,2,3,p); assert(p[0]==4&&p[1]==6&&p[2]==8);
  float d[3]; TransformDirectionNormalize(T,2,0,0,d); assert(std::fabs(d[0]-1)<1e-6f&&d[1]==0&&d[2]==0);
  // inverse restores point
  assert(InvertMatrix4(T,inv)); TransformPoint(inv,p[0],p[1],p[2],p); assert(std::fabs(p[0]-1)<1e-6f&&std::fabs(p[1]-2)<1e-6f&&std::fabs(p[2]-3)<1e-6f);
  // multiply identity
  float M[16]; MultiplyMatrix4(I,T,M); for(int i=0;i<16;++i) assert(M[i]==T[i]);
  // negative determinant
  float N[16]={-1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1}; assert(HasNegativeDeterminant(N));
  // singular -> false, total
  float S[16]={0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0}; assert(!InvertMatrix4(S,inv));
  assert(!InvertMatrix4(nullptr,inv)); assert(!InvertMatrix4(I,nullptr));
  assert(!HasNegativeDeterminant(nullptr));
  // zero direction stays zero
  TransformDirectionNormalize(I,0,0,0,d); assert(d[0]==0&&d[1]==0&&d[2]==0);

  std::cout << "test_transform OK\n";
  return 0;
}
