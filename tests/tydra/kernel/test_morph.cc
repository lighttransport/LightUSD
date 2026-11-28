// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cmath>
#include <iostream>
#include <vector>

#include "tydra/kernel/morph.hh"

using namespace lightusd::tydra::kernel;

int main() {
  // dense, unique [0,2]
  MorphInput dense;
  dense.source_point_count=3;
  dense.point_offsets={0,1,2, 10,11,12, 20,21,22};
  dense.normal_offsets={100,101,102, 110,111,112, 120,121,122};
  dense.inbetween_offsets={{1,2,3, 11,12,13, 21,22,23}};
  auto rd=RemapMorphOffsets(dense,{0,2});
  assert(rd.ok && rd.point_indices.empty());
  assert((rd.point_offsets==std::vector<float>{0,1,2, 20,21,22}));
  assert((rd.normal_offsets==std::vector<float>{100,101,102, 120,121,122}));
  assert((rd.inbetween_offsets[0]==std::vector<float>{1,2,3, 21,22,23}));

  // sparse, unique [0,1,2], only 1 and 2 present
  MorphInput sparse;
  sparse.source_point_count=3;
  sparse.point_indices={1,2};
  sparse.point_offsets={10,11,12, 20,21,22};
  sparse.normal_offsets={110,111,112, 120,121,122};
  auto rs=RemapMorphOffsets(sparse,{0,1,2});
  assert(rs.ok);
  assert((rs.point_indices==std::vector<uint32_t>{1,2}));
  assert((rs.point_offsets==std::vector<float>{10,11,12, 20,21,22}));
  assert((rs.normal_offsets==std::vector<float>{110,111,112, 120,121,122}));

  // malformed
  MorphInput bad=dense; bad.point_offsets.pop_back(); assert(!RemapMorphOffsets(bad,{0,2}).ok);
  MorphInput dup=sparse; dup.point_indices={1,1}; assert(!RemapMorphOffsets(dup,{0,1,2}).ok);
  MorphInput oob=sparse; oob.point_indices={1,3}; assert(!RemapMorphOffsets(oob,{0,1,2}).ok);
  MorphInput ib=dense; ib.inbetween_offsets[0].pop_back(); assert(!RemapMorphOffsets(ib,{0,2}).ok);
  MorphInput um=dense; assert(!RemapMorphOffsets(um,{0,3}).ok);

  std::cout << "test_morph OK\n";
  return 0;
}
