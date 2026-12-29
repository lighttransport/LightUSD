/* SPDX-License-Identifier: Apache-2.0 */
#ifndef LU_STABLE_SORT_H
#define LU_STABLE_SORT_H
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Callbacks compare and exchange live rows by index. No bytewise copies of
 * caller objects. The comparator must define a strict weak ordering. */
typedef int (*lu_row_less)(const void *rows, size_t a, size_t b);
typedef void (*lu_row_swap)(void *rows, size_t a, size_t b);
void lu_stable_sort(void *rows, size_t count, lu_row_less less, lu_row_swap swap);

#ifdef __cplusplus
}
#endif
#endif
