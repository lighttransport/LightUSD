/* SPDX-License-Identifier: Apache-2.0 */
#ifndef LU_ROWS_H
#define LU_ROWS_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Zero-initialize. Use the same stride, block length and allocator throughout.
 * A zero block length selects contiguous storage. The caller maintains the
 * initialized prefix and ends object lifetimes before destroying the store. */
typedef struct lu_rows {
  void *data;
  size_t capacity;
} lu_rows;

typedef struct lu_row_allocator {
  void *(*allocate)(size_t);
  void (*release)(void *);
} lu_row_allocator;
extern const lu_row_allocator lu_row_heap;
typedef void (*lu_row_move)(void *dst, void *src, size_t live);

static inline void *lu_row_at(const lu_rows *rows, size_t row, size_t stride,
                              size_t block) {
  if (block && rows->capacity > block)
    return (unsigned char *)((void **)rows->data)[row / block] +
           (row % block) * stride;
  return (unsigned char *)rows->data + row * stride;
}

/* Failed growth leaves the original store and live elements intact. The move
 * callback relocates live objects once all allocations have succeeded. */
int lu_rows_reserve(lu_rows *rows, size_t live, size_t requested, size_t stride,
                    size_t block, lu_row_move move, const lu_row_allocator *heap);
void lu_rows_destroy(lu_rows *rows, size_t block, const lu_row_allocator *heap);
size_t lu_rows_bytes(const lu_rows *rows, size_t stride, size_t block);
#ifdef __cplusplus
}
#endif
#endif
