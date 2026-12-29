// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "binding-slots.h"

namespace lightusd::web_core::wasm_slots {
using Slot = lu_web_slot;
extern lu_web_table objects;

inline Slot* Lookup(uint32_t handle) {
  return lu_web_lookup(&objects, handle);
}
}  // namespace lightusd::web_core::wasm_slots
