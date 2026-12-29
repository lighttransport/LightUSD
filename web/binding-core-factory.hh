// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstdint>

namespace lightusd::web_core {
void* CreateCoreObject(uint32_t kind);
void DestroyCoreObject(uint32_t kind, void* object);
void* CreateFlattenSession();
void DestroyFlattenSession(void* object);
void* CreateRenderStream();
void DestroyRenderStream(void* object);
}  // namespace lightusd::web_core
