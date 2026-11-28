// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <iostream>
#include <vector>

#include "tydra/kernel/material-binding.hh"

using namespace lightusd::tydra::kernel;

int main() {
  std::vector<uint32_t> offs={0,2,5}; // 2 faces -> 2 and 3 triangles
  std::vector<MaterialSubset> in={{0,1,7,"a"},{1,1,8,"b"},{0,2,9,"c"}};
  auto out=RemapMaterialSubsetsToTriangles(in,offs);
  assert(out.size()==3);
  assert(out[0].face_start==0&&out[0].face_count==2&&out[0].material_id==7&&out[0].name=="a");
  assert(out[1].face_start==2&&out[1].face_count==3&&out[1].material_id==8);
  assert(out[2].face_start==0&&out[2].face_count==5&&out[2].material_id==9);

  // hole face contributes 0 triangles -> dropped
  std::vector<uint32_t> hole_offs={0,2,2,4};
  std::vector<MaterialSubset> hole={{1,1,5,"hole"}};
  assert(RemapMaterialSubsetsToTriangles(hole,hole_offs).empty());

  // out-of-range start dropped
  assert(RemapMaterialSubsetsToTriangles({{2,1,1,"x"}},offs).empty());
  // invalid/short/decreasing offsets -> empty, total
  assert(RemapMaterialSubsetsToTriangles(in,{}).empty());
  assert(RemapMaterialSubsetsToTriangles(in,{0}).empty());
  assert(RemapMaterialSubsetsToTriangles(in,{0,3,2}).empty());

  std::cout << "test_material_binding OK\n";
  return 0;
}
