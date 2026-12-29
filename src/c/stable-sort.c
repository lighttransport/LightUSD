/* SPDX-License-Identifier: Apache-2.0 */
#include "stable-sort.h"

typedef struct {
  void *rows;
  lu_row_less less;
  lu_row_swap swap;
} sort_ops;

static void reverse_rows(const sort_ops *ops, size_t lo, size_t hi) {
  while (hi - lo > 1) {
    --hi;
    ops->swap(ops->rows, lo, hi);
    ++lo;
  }
}

/* Merge adjacent sorted ranges [lo,mid) and [mid,hi). Split the longer
 * range in half to bound stack depth. A left pivot takes the lower bound
 * in the right range, a right pivot the upper bound in the left range.
 * This keeps earlier equal rows first across the rotation. */
static void merge_rows(const sort_ops *ops, size_t lo, size_t mid, size_t hi) {
  if (lo == mid || mid == hi || !ops->less(ops->rows, mid, mid - 1)) return;
  if (hi - lo == 2) {
    ops->swap(ops->rows, lo, mid);
    return;
  }
  const int left = mid - lo > hi - mid;
  const size_t pivot = left ? lo + (mid - lo) / 2 : mid + (hi - mid) / 2;
  size_t begin = left ? mid : lo, end = left ? hi : mid;
  while (begin < end) {
    const size_t i = begin + (end - begin) / 2;
    const int before = left ? ops->less(ops->rows, i, pivot)
                            : !ops->less(ops->rows, pivot, i);
    if (before) begin = i + 1;
    else end = i;
  }
  const size_t a = left ? pivot : begin, b = left ? begin : pivot;
  const size_t split = a + (b - mid);
  if (a < mid && mid < b) {
    reverse_rows(ops, a, mid);
    reverse_rows(ops, mid, b);
    reverse_rows(ops, a, b);
  }
  merge_rows(ops, lo, a, split);
  merge_rows(ops, split, b, hi);
}

/* Small lists (including per-vertex skin influences) need no scratch heap.
 * Larger lists take O(n log n) comparisons and O(n log^2 n) swaps at worst. */
static void sort_rows(const sort_ops *ops, size_t lo, size_t hi) {
  if (hi - lo <= 12) {
    for (size_t i = lo + 1; i < hi; ++i) {
      for (size_t j = i; j > lo && ops->less(ops->rows, j, j - 1); --j)
        ops->swap(ops->rows, j, j - 1);
    }
    return;
  }
  const size_t mid = lo + (hi - lo) / 2;
  sort_rows(ops, lo, mid);
  sort_rows(ops, mid, hi);
  merge_rows(ops, lo, mid, hi);
}

void lu_stable_sort(void *rows, size_t count, lu_row_less less, lu_row_swap swap) {
  const sort_ops ops = {rows, less, swap};
  sort_rows(&ops, 0, count);
}
