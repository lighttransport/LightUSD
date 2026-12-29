// SPDX-License-Identifier: Apache-2.0
#include "binding-core-factory.hh"

namespace lightusd::web_core {

void* CreateObject(uint32_t kind) {
#ifndef LIGHTUSD_WASM_CORE_ONLY
  if (kind == 3) return CreateFlattenSession();
  if (kind == 4) return CreateRenderStream();
#endif
  return CreateCoreObject(kind);
}

void DestroyObject(uint32_t kind, void* object) {
#ifndef LIGHTUSD_WASM_CORE_ONLY
  if (kind == 3) {
    DestroyFlattenSession(object);
    return;
  }
  if (kind == 4) {
    DestroyRenderStream(object);
    return;
  }
#endif
  DestroyCoreObject(kind, object);
}
}  // namespace lightusd::web_core
