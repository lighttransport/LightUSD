/* SPDX-License-Identifier: Apache-2.0 */
#ifndef LIGHTUSD_WEB_BINDING_SLOTS_H
#define LIGHTUSD_WEB_BINDING_SLOTS_H
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The low 20 bits are a one-based index. A free slot stores its next
 * generation with index zero and reuses kind as a link in the free list. */
typedef struct {
  void *object;
  uint32_t handle;
  uint32_t kind;
} lu_web_slot;

typedef struct {
  lu_web_slot *slots;
  uint32_t count, capacity, free_head;
} lu_web_table;

uint32_t lu_web_insert(lu_web_table *table, uint32_t kind, void *object);
/* A new insertion can move the table. Look up again after callbacks. */
lu_web_slot *lu_web_lookup(lu_web_table *table, uint32_t handle);
void lu_web_remove(lu_web_table *table, uint32_t handle);

#ifdef __cplusplus
}
#endif
#endif
