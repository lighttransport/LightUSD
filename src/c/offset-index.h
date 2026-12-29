/* SPDX-License-Identifier: Apache-2.0 */
#ifndef LU_OFFSET_INDEX_H
#define LU_OFFSET_INDEX_H
#include "rows.h"
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Zero-initialize. A matching tag always requires full key equality.
 * UINT32_MAX is reserved for misses. */
typedef struct lu_offset_slot { uint32_t tag, row; } lu_offset_slot;
typedef struct lu_offset_index {
  lu_rows slots;
  size_t count;
} lu_offset_index;
typedef int (*lu_offset_match)(const void *owner, uint32_t row, const void *key);
size_t lu_offset_capacity(size_t count);
size_t lu_offset_bytes(const lu_offset_index *);
void lu_offset_destroy(lu_offset_index *, const lu_row_allocator *);
void lu_offset_clear(lu_offset_index *);
int lu_offset_reserve(lu_offset_index *, size_t count, const lu_row_allocator *);
int lu_offset_copy(lu_offset_index *, const lu_offset_index *, const lu_row_allocator *);
uint32_t lu_offset_find(const lu_offset_index *, uint64_t hash, lu_offset_match,
                        const void *owner, const void *key);
int lu_offset_assign(lu_offset_index *, uint64_t hash, uint32_t row,
                     lu_offset_match, const void *owner, const void *key,
                     int replace, const lu_row_allocator *);
void lu_offset_erase(lu_offset_index *, uint64_t hash, lu_offset_match,
                     const void *owner, const void *key);
uint64_t lu_site_hash(const char *p, size_t n);
#ifdef __cplusplus
}
#endif
#endif
