/* SPDX-License-Identifier: Apache-2.0 */
#include "rows.h"
#include <stdlib.h>
#include <string.h>

const lu_row_allocator lu_row_heap = {malloc, free};

/* Round the directory alone up to a power of two. Payload blocks are
 * committed on demand, so appending one row never doubles a large pool. */
static size_t directory_size(size_t blocks) {
  size_t n = 2;
  while (n < blocks) {
    if (n > PTRDIFF_MAX / sizeof(void *) / 2) return 0;
    n *= 2;
  }
  return n * sizeof(void *);
}

size_t lu_rows_bytes(const lu_rows *rows, size_t stride, size_t block) {
  size_t bytes = rows->capacity * stride;
  if (block && rows->capacity > block)
    bytes += directory_size(rows->capacity / block);
  return bytes;
}

void lu_rows_destroy(lu_rows *rows, size_t block, const lu_row_allocator *heap) {
  if (block && rows->capacity > block) {
    void **parts = (void **)rows->data;
    for (size_t i = 0; i < rows->capacity / block; ++i) heap->release(parts[i]);
  }
  if (rows->data) heap->release(rows->data);
  rows->data = NULL;
  rows->capacity = 0;
}

static void relocate(void *dst, lu_rows *rows, size_t live, size_t stride,
                     lu_row_move move, const lu_row_allocator *heap) {
  if (live) {
    if (move) move(dst, rows->data, live);
    else memcpy(dst, rows->data, live * stride);
  }
  if (rows->data) heap->release(rows->data);
}

int lu_rows_reserve(lu_rows *rows, size_t live, size_t requested, size_t stride,
                    size_t block, lu_row_move move, const lu_row_allocator *heap) {
  if (!stride || live > rows->capacity || requested > SIZE_MAX / stride) return 0;
  if (requested <= rows->capacity) return 1;
  if (!block || requested <= block) {
    if (requested > PTRDIFF_MAX / stride) return 0;
    void *next = heap->allocate(requested * stride);
    if (!next) return 0;
    relocate(next, rows, live, stride, move, heap);
    rows->data = next;
    rows->capacity = requested;
    return 1;
  }

  if (block > PTRDIFF_MAX / stride) return 0;
  const size_t bytes = block * stride;
  const size_t needed = 1 + (requested - 1) / block;
  const size_t dir = directory_size(needed);
  if (!dir || needed > (SIZE_MAX - dir) / bytes) return 0;
  const size_t existing = rows->capacity / block;
  const int reuse = existing > 1 && directory_size(existing) == dir;
  void **parts = reuse ? (void **)rows->data : (void **)heap->allocate(dir);
  if (!parts) return 0;
  if (existing == 1) parts[0] = rows->data;
  else if (existing && !reuse) memcpy(parts, rows->data, existing * sizeof(void *));
  for (size_t i = existing; i < needed; ++i) {
    parts[i] = heap->allocate(bytes);
    if (!parts[i]) {
      while (i > existing) heap->release(parts[--i]);
      if (!reuse) heap->release(parts);
      return 0;
    }
  }
  if (!existing) relocate(parts[0], rows, live, stride, move, heap);
  else if (existing > 1 && !reuse) heap->release(rows->data);
  rows->data = parts;
  rows->capacity = needed * block;
  return 1;
}
