// SPDX-License-Identifier: Apache-2.0
// Single-threaded WASM summary handles. Each module instance owns its table.
#include "binding-slots.h"
#include <emscripten/emscripten.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

extern uint8_t *lu_tydra_convert(const uint8_t *, uint32_t, uint32_t);

static lu_web_table streams;

EMSCRIPTEN_KEEPALIVE uint32_t lu_tydra_stream_create(void) {
  return lu_web_insert(&streams, 1, NULL);
}

EMSCRIPTEN_KEEPALIVE void lu_tydra_stream_destroy(uint32_t handle) {
  lu_web_slot *slot = lu_web_lookup(&streams, handle);
  if (!slot) return;
  free(slot->object);
  lu_web_remove(&streams, handle);
}

EMSCRIPTEN_KEEPALIVE int lu_tydra_stream_begin(uint32_t handle,
    const uint8_t *data, uint32_t size, uint32_t limit_mb) {
  if (!lu_web_lookup(&streams, handle)) return -1;
  uint8_t *next = lu_tydra_convert(data, size, limit_mb);
  lu_web_slot *slot = lu_web_lookup(&streams, handle);
  if (!slot) {
    free(next);
    return -1;
  }
  free(slot->object);
  slot->object = next;
  return next && !strncmp((const char *)next, "{\"ok\":true", 10) ? 0 : -2;
}

EMSCRIPTEN_KEEPALIVE uint8_t *lu_tydra_stream_summary(uint32_t handle) {
  lu_web_slot *slot = lu_web_lookup(&streams, handle);
  if (!slot) return NULL;
  const char *text = slot->object ? (const char *)slot->object : "";
  size_t bytes = strlen(text) + 1;
  uint8_t *copy = malloc(bytes);
  if (copy) memcpy(copy, text, bytes);
  return copy;
}

EMSCRIPTEN_KEEPALIVE void lu_tydra_stream_end(uint32_t handle) {
  lu_web_slot *slot = lu_web_lookup(&streams, handle);
  if (!slot) return;
  free(slot->object);
  slot->object = NULL;
}
