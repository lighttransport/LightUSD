/* SPDX-License-Identifier: Apache-2.0 */
#include "c/offset-index.h"
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdlib.h>

static size_t allowed, outstanding;
static void *limited_alloc(size_t bytes) {
  if (!allowed) return NULL;
  --allowed;
  void *p = malloc(bytes);
  if (p) ++outstanding;
  return p;
}
static void limited_release(void *p) {
  assert(p && outstanding);
  --outstanding;
  free(p);
}
static const lu_row_allocator limited = {limited_alloc, limited_release};

static void test_rows(void) {
  lu_rows rows = {NULL, 0};
  allowed = 1;
  assert(lu_rows_reserve(&rows, 0, 3, sizeof(int), 4, NULL, &limited));
  int *first = (int *)rows.data;
  first[2] = 42;
  for (size_t n = 0; n < 4; ++n) {
    allowed = n;
    assert(!lu_rows_reserve(&rows, 3, 11, sizeof(int), 4, NULL, &limited));
    assert(rows.data == first && rows.capacity == 3 && outstanding == 1);
    assert(first[2] == 42);
  }
  allowed = 4;
  assert(lu_rows_reserve(&rows, 3, 11, sizeof(int), 4, NULL, &limited));
  assert(lu_rows_bytes(&rows, sizeof(int), 4) == 12 * sizeof(int) + 4 * sizeof(void *));
  first = (int *)lu_row_at(&rows, 2, sizeof(int), 4);
  assert(*first == 42);
  assert(!lu_rows_reserve(&rows, 3, 13, sizeof(int), 4, NULL, &limited));
  assert(rows.capacity == 12 && outstanding == 4);
  allowed = 1;
  assert(lu_rows_reserve(&rows, 3, 13, sizeof(int), 4, NULL, &limited));
  assert(first == lu_row_at(&rows, 2, sizeof(int), 4));
  assert(!lu_rows_reserve(&rows, 3, SIZE_MAX, sizeof(int), 4, NULL, &limited));
  assert(!lu_rows_reserve(&rows, 3, SIZE_MAX, 1, 4, NULL, &limited));
  assert(!lu_rows_reserve(&rows, 3, 17, 0, 4, NULL, &limited));
  lu_rows_destroy(&rows, 4, &limited);
  assert(!outstanding && !rows.data && !rows.capacity);
}

static int match(const void *owner, uint32_t row, const void *key) {
  (void)owner;
  return row == *(const uint32_t *)key;
}

static void test_index(void) {
  lu_offset_index index = {0}, copy = {0};
  allowed = 1;
  assert(lu_offset_assign(&index, 5, 1, NULL, NULL, NULL, 0, &limited));
  assert(!lu_offset_reserve(&index, 400000, &limited));
  uint32_t one = 1;
  assert(lu_offset_find(&index, 5, match, NULL, &one) == 1);
  lu_offset_destroy(&index, &limited);
  assert(!outstanding);

  /* Force probe chains across a block boundary and across slot zero. */
  const uint32_t boundary = 131072;
  assert(lu_offset_reserve(&index, boundary, &lu_row_heap));
  for (uint32_t i = 0; i < 64; ++i)
    assert(lu_offset_assign(&index, (i & 1) ? boundary - 2 : UINT32_MAX,
                            i, NULL, NULL, NULL, 0, &lu_row_heap));
  for (uint32_t i = 0; i < 64; i += 3)
    lu_offset_erase(&index, (i & 1) ? boundary - 2 : UINT32_MAX, match, NULL, &i);
  assert(lu_offset_copy(&copy, &index, &lu_row_heap));
  for (uint32_t i = 0; i < 64; ++i) {
    uint32_t tag = (i & 1) ? boundary - 2 : UINT32_MAX;
    uint32_t expected = i % 3 ? i : UINT32_MAX;
    assert(lu_offset_find(&index, tag, match, NULL, &i) == expected);
    assert(lu_offset_find(&copy, tag, match, NULL, &i) == expected);
  }
  lu_offset_clear(&index);
  assert(!index.count && copy.count);
  lu_offset_destroy(&index, &lu_row_heap);
  lu_offset_destroy(&copy, &lu_row_heap);
}
int main(void) {
  test_rows();
  test_index();
  return 0;
}
