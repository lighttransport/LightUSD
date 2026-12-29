/* SPDX-License-Identifier: Apache-2.0
 * Compare flat and segmented row allocations with identical logical data.
 * The allocator measures requested bytes, excluding allocator metadata. */
#include "c/offset-index.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <string.h>
#ifdef __EMSCRIPTEN__
#include <emscripten/heap.h>
#endif

typedef union header { size_t bytes; lu_offset_slot alignment; } header;
static size_t live, peak, largest;
static void *tracked_alloc(size_t bytes) {
  header *p = (header *)malloc(sizeof(*p) + bytes);
  if (!p) return NULL;
  p->bytes = bytes;
  live += bytes;
  if (live > peak) peak = live;
  if (bytes > largest) largest = bytes;
  return p + 1;
}
static void tracked_free(void *ptr) {
  header *p = (header *)ptr - 1;
  live -= p->bytes;
  free(p);
}
static const lu_row_allocator heap = {tracked_alloc, tracked_free};
static int match(const void *owner, uint32_t row, const void *key) {
  (void)owner;
  return row == *(const uint32_t *)key;
}
static void report(const char *label, clock_t start, uint32_t sum) {
  printf("%s largest=%zu peak=%zu retained=%zu ms=%.2f checksum=%u", label,
         largest, peak, live, 1000.0 * (clock() - start) / CLOCKS_PER_SEC, sum);
#ifdef __EMSCRIPTEN__
  printf(" linear=%zu", emscripten_get_heap_size());
#endif
  puts("");
}

int main(int argc, char **argv) {
  const uint32_t count = 1500000;
  uint32_t sum = 0;
  clock_t start = clock();
  if (argc > 1 && !strcmp(argv[1], "index")) {
    lu_offset_index index = {0};
    for (uint32_t i = 0; i < count; ++i)
      if (!lu_offset_assign(&index, i * 2654435761u, i, NULL, NULL, NULL, 0, &heap))
        return 1;
    report("index-build", start, 0);
    start = clock();
    for (uint32_t i = 0; i < count; ++i) {
      uint32_t row = lu_offset_find(&index, i * 2654435761u, match, NULL, &i);
      if (row != i) return 2;
      sum += row;
    }
    report("index-lookup", start, sum);
    lu_offset_destroy(&index, &heap);
  } else {
    size_t block = argc > 1 && !strcmp(argv[1], "flat") ? 0 : 1024;
    lu_rows rows = {NULL, 0};
    for (uint32_t i = 0; i < count; ++i) {
      if (i == rows.capacity) {
        size_t next = !i || (block && i >= block) ? i + 1 : i * 2;
        if (!lu_rows_reserve(&rows, i, next, 48, block, NULL, &heap)) return 1;
      }
      memset(lu_row_at(&rows, i, 48, block), (int)(i & 255), 48);
    }
    report("row-build", start, 0);
    start = clock();
    for (uint32_t i = 0; i < count; ++i)
      sum += *(unsigned char *)lu_row_at(&rows, i, 48, block);
    report("row-scan", start, sum);
    lu_rows_destroy(&rows, block, &heap);
  }
  return live != 0;
}
