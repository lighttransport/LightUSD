// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cmath>
#include <functional>
#include <iostream>
#include <vector>

#include "tydra/kernel/dedup.hh"

using namespace lightusd::tydra::kernel;

int main() {
  auto eq = [](const std::vector<float>& a, float eps) {
    return [&a, eps](size_t x, size_t y) { return std::fabs(a[x]-a[y]) <= eps; };
  };
  std::vector<uint32_t> pid={0,0,0,1};
  std::vector<float> attrs={1,1,2,1};
  auto r=DedupCorners(pid,{true,16},eq(attrs,0.0f));
  assert(r.ok);
  assert((r.indices==std::vector<uint32_t>{0,0,1,2}));
  assert((r.unique_corners==std::vector<uint32_t>{0,2,3}));

  // epsilon weld
  std::vector<uint32_t> pid2={0,0};
  std::vector<float> attrs2={1.0f,1.2f};
  auto r2=DedupCorners(pid2,{true,16},eq(attrs2,0.25f));
  assert((r2.indices==std::vector<uint32_t>{0,0}));
  assert((r2.unique_corners==std::vector<uint32_t>{0}));

  // deduplicate=false: every corner unique
  auto r3=DedupCorners(pid,{false,16},eq(attrs,0.0f));
  assert((r3.indices==std::vector<uint32_t>{0,1,2,3}));
  assert((r3.unique_corners==std::vector<uint32_t>{0,1,2,3}));

  // bucket cap: still stable, just fewer equality probes
  auto r4=DedupCorners(pid,{true,1},eq(attrs,0.0f));
  assert((r4.indices==std::vector<uint32_t>{0,0,1,2}));

  // empty + invalid callback
  auto r5=DedupCorners({}, {true,16}, eq(attrs,0.0f));
  assert(r5.ok && r5.indices.empty() && r5.unique_corners.empty());
  auto r6=DedupCorners(pid,{true,16},std::function<bool(size_t,size_t)>());
  assert(!r6.ok);

  std::cout << "test_dedup OK\n";
  return 0;
}
