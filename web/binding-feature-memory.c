// SPDX-License-Identifier: Apache-2.0
#include <stdint.h>
#include <stdlib.h>
#include <emscripten/emscripten.h>

EMSCRIPTEN_KEEPALIVE void *lu_feature_alloc(uint32_t size) { return malloc(size); }
EMSCRIPTEN_KEEPALIVE void lu_feature_free(void *data) { free(data); }
