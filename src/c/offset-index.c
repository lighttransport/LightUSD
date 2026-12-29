/* SPDX-License-Identifier: Apache-2.0 */
#include "offset-index.h"
#include <string.h>

/* A 1 MiB block keeps most probes in one allocation. Native builds can
 * address large contiguous allocations cheaply. */
#ifndef LU_INDEX_BLOCK
#if defined(__wasm__)
#define LU_INDEX_BLOCK 131072u
#else
#define LU_INDEX_BLOCK 0u
#endif
#endif
#define SLOT_BYTES sizeof(lu_offset_slot)

size_t lu_offset_capacity(size_t count) {
  if (!count || count > UINT32_MAX) return 0;
  size_t cap = 4;
  while (count > cap / 4 * 3) {
    if (cap > PTRDIFF_MAX / SLOT_BYTES / 2) return 0;
    cap *= 2;
  }
  return cap;
}

static lu_offset_slot *slot(const lu_offset_index *s, size_t i) {
  return (lu_offset_slot *)lu_row_at(&s->slots, i, SLOT_BYTES, LU_INDEX_BLOCK);
}

size_t lu_offset_bytes(const lu_offset_index *s) {
  return lu_rows_bytes(&s->slots, SLOT_BYTES, LU_INDEX_BLOCK);
}

void lu_offset_destroy(lu_offset_index *s, const lu_row_allocator *heap) {
  lu_rows_destroy(&s->slots, LU_INDEX_BLOCK, heap);
  s->count = 0;
}

void lu_offset_clear(lu_offset_index *s) {
  const size_t cap = s->slots.capacity;
  const size_t step = LU_INDEX_BLOCK && cap > LU_INDEX_BLOCK ? LU_INDEX_BLOCK : cap;
  for (size_t i = 0; i < cap; i += step) memset(slot(s, i), 0xff, step * SLOT_BYTES);
  s->count = 0;
}

/* Every live index has at least one empty slot. A null matcher appends
 * a row that is already known to be distinct. */
static size_t locate(const lu_offset_index *s, uint32_t tag, lu_offset_match match,
                     const void *owner, const void *key) {
  const size_t mask = s->slots.capacity - 1;
  for (size_t i = tag & mask;; i = (i + 1) & mask) {
    const lu_offset_slot *p = slot(s, i);
    if (p->row == UINT32_MAX ||
        (p->tag == tag && match && match(owner, p->row, key))) return i;
  }
}

static int rebuild(lu_offset_index *dst, const lu_offset_index *src,
                   size_t cap, const lu_row_allocator *heap) {
  lu_offset_index next = {{NULL, 0}, 0};
  if (!lu_rows_reserve(&next.slots, 0, cap, SLOT_BYTES, LU_INDEX_BLOCK, NULL, heap))
    return 0;
  lu_offset_clear(&next);
  for (size_t i = 0; i < src->slots.capacity; ++i) {
    const lu_offset_slot *p = slot(src, i);
    if (p->row == UINT32_MAX) continue;
    *slot(&next, locate(&next, p->tag, NULL, NULL, NULL)) = *p;
  }
  next.count = src->count;
  lu_offset_destroy(dst, heap);
  *dst = next;
  return 1;
}

int lu_offset_copy(lu_offset_index *dst, const lu_offset_index *src,
                   const lu_row_allocator *heap) {
  return dst == src || rebuild(dst, src, lu_offset_capacity(src->count), heap);
}

int lu_offset_reserve(lu_offset_index *s, size_t count, const lu_row_allocator *heap) {
  if (count <= s->slots.capacity / 4 * 3) return 1;
  size_t cap = lu_offset_capacity(count);
  return cap && rebuild(s, s, cap, heap);
}

static uint32_t tag_of(uint64_t hash) { return (uint32_t)(hash ^ (hash >> 32)); }

uint32_t lu_offset_find(const lu_offset_index *s, uint64_t hash,
                        lu_offset_match match, const void *owner, const void *key) {
  if (!s->count) return UINT32_MAX;
  return slot(s, locate(s, tag_of(hash), match, owner, key))->row;
}

int lu_offset_assign(lu_offset_index *s, uint64_t hash, uint32_t row,
                     lu_offset_match match, const void *owner, const void *key,
                     int replace, const lu_row_allocator *heap) {
  if (row == UINT32_MAX || !lu_offset_reserve(s, s->count + 1, heap)) return 0;
  const uint32_t tag = tag_of(hash);
  lu_offset_slot *p = slot(s, locate(s, tag, match, owner, key));
  if (p->row == UINT32_MAX) ++s->count;
  else if (!replace) return 1;
  p->tag = tag;
  p->row = row;
  return 1;
}

void lu_offset_erase(lu_offset_index *s, uint64_t hash, lu_offset_match match,
                     const void *owner, const void *key) {
  if (!s->count) return;
  size_t pos = locate(s, tag_of(hash), match, owner, key);
  if (slot(s, pos)->row == UINT32_MAX) return;
  const size_t mask = s->slots.capacity - 1;
  slot(s, pos)->row = UINT32_MAX;
  --s->count;
  /* Shift only rows whose probe chain crosses the hole, including wrap. */
  for (size_t i = (pos + 1) & mask; slot(s, i)->row != UINT32_MAX;
       i = (i + 1) & mask) {
    size_t home = slot(s, i)->tag & mask;
    if (((pos - home) & mask) < ((i - home) & mask)) {
      *slot(s, pos) = *slot(s, i);
      slot(s, i)->row = UINT32_MAX;
      pos = i;
    }
  }
}

uint64_t lu_site_hash(const char *p, size_t n) {
  uint64_t h = UINT64_C(0xcbf29ce484222325);
  size_t i = 0;
  for (; n - i >= 8; i += 8) {
    uint64_t k;
    memcpy(&k, p + i, 8);
    h = (h ^ k) * UINT64_C(0x100000001b3);
    h = (h << 27) | (h >> 37);
  }
  for (; i < n; ++i) h = (h ^ (uint8_t)p[i]) * UINT64_C(0x100000001b3);
  h ^= h >> 33;
  return h ? h : 1;
}
