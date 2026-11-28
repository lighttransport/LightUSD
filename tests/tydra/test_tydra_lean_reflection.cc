// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cstring>
#include <iostream>

#include "tydra/lean-reflection.hh"

int main() {
  size_t checked = 0;
  for (const auto& e : lightusd::tydra::kTydraLeanReflection) {
    assert(e.cpp_symbol && e.cpp_symbol[0]);
    assert(e.lean_decl && std::strncmp(e.lean_decl, "Tydra.", 6) == 0);
    assert(e.invariant && e.invariant[0]);
    ++checked;
  }
  assert(checked >= 89);
  std::cout << "test_tydra_lean_reflection OK (" << checked << " entries)\n";
  return 0;
}
