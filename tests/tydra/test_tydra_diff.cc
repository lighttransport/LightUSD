// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <string>
#include <iostream>

#include "diff_harness.hh"

int main() {
  std::string a = "{\n  \"x\": \"1\"\n}";
  std::string b = "{\n  \"x\": \"1\"\n}";
  std::string c = "{\n  \"x\": \"2\"\n}";
  assert(lightusd::tydra::DiffRenderSceneDumps(a, b).empty());
  assert(!lightusd::tydra::DiffRenderSceneDumps(a, c).empty());
  std::cout << "test_tydra_diff OK\n";
  return 0;
}
