// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstdint>

// Handle table shared by the core object-dispatch TU and the render C exports.
// Both TUs are linked into the same WASM module (Tydra feature); splitting the
// table would make handles created by lightusd_wasm_create invisible to the
// render functions.
namespace lightusd::web_core::wasm_slots {

struct Slot {
  void* object;
  uint32_t generation;
  uint32_t kind;
};

extern Slot* slots;
extern uint32_t slot_count;

constexpr uint32_t index_bits = 20;
constexpr uint32_t index_mask = (1u << index_bits) - 1u;
constexpr uint32_t max_generation = (1u << (32u - index_bits)) - 1u;

inline Slot* Lookup(uint32_t handle) {
  const uint32_t index = handle & index_mask;
  if (!index || index > slot_count) return nullptr;
  Slot* slot = &slots[index - 1];
  return slot->object && slot->generation == (handle >> index_bits) ? slot : nullptr;
}

}  // namespace lightusd::web_core::wasm_slots
