// SPDX-License-Identifier: Apache-2.0
#include "binding-slots.h"
#include <stdlib.h>

enum { index_bits = 20, index_mask = (1u << index_bits) - 1u };

lu_web_slot *lu_web_lookup(lu_web_table *table, uint32_t handle) {
  uint32_t index = handle & index_mask;
  if (!index || index > table->count) return NULL;
  lu_web_slot *slot = table->slots + index - 1;
  return slot->handle == handle ? slot : NULL;
}

uint32_t lu_web_insert(lu_web_table *table, uint32_t kind, void *object) {
  if (table->free_head) {
    lu_web_slot *slot = table->slots + table->free_head - 1;
    slot->handle |= table->free_head;
    table->free_head = slot->kind;
    slot->object = object;
    slot->kind = kind;
    return slot->handle;
  }
  if (table->count == index_mask) return 0;
  if (table->count == table->capacity) {
    uint32_t size = table->capacity ? table->capacity * 2 : 16;
    lu_web_slot *grown = realloc(table->slots, sizeof(lu_web_slot) * size);
    if (!grown) return 0;
    table->slots = grown;
    table->capacity = size;
  }
  uint32_t index = ++table->count;
  uint32_t handle = (1u << index_bits) | index;
  table->slots[index - 1] = (lu_web_slot){object, handle, kind};
  return handle;
}

void lu_web_remove(lu_web_table *table, uint32_t handle) {
  lu_web_slot *slot = lu_web_lookup(table, handle);
  if (!slot) return;
  slot->object = NULL;
  // A wrapped generation retires this index permanently.
  slot->handle = (handle & ~(uint32_t)index_mask) + (1u << index_bits);
  if (slot->handle) {
    slot->kind = table->free_head;
    table->free_head = handle & index_mask;
  }
}
