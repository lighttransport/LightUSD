#include "tinyvdb_bricks.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tinyvdb_thread.h"
#include "tinyvdb_tree_internal.h"
#include "tinyvdb_volume.h"

/* Lookups in a brick may round above its largest value by a few units. */
#define BRICKS_SLACK (1.0f + 2e-6f)

typedef struct {
  const tvdb_grid_t *grid[TVDB_BRICKS_FIELDS];
  tvdb_tree_index ix[TVDB_BRICKS_FIELDS];
  tvdb_value_type_t vt[TVDB_BRICKS_FIELDS];
  int comps[TVDB_BRICKS_FIELDS], grids;
  tvdb_bricks_map map;
  void *user;
  int stride, bits, keep_negative;
  int32_t lo[3], hi[3];   /* active box, inclusive, in cells of stride^3 voxels */
  int32_t vlo[3], vhi[3]; /* in voxels */
  tvdb_bricks *b;
  uint32_t *at;    /* per brick: its slot in child */
  int32_t *pos;    /* per node: its first cell */
  uint8_t *flat;   /* per brick: one value everywhere */
} bricks_job;

static tvdb_status_t bricks_error(tvdb_error_t *err, tvdb_status_t st, const char *msg) {
  if (err) {
    err->status = st;
    snprintf(err->message, sizeof(err->message), "%s", msg);
  }
  return st;
}

static int32_t floor_div(int32_t a, int32_t b) { return a >= 0 ? a / b : -((-(int64_t)a + b - 1) / b); }

typedef struct { tvdb_tree_accessor of[TVDB_BRICKS_FIELDS]; } readers;
static void readers_init(const bricks_job *j, readers *r) {
  for (int g = 0; g < j->grids; ++g) tvdb_tree_accessor_init(&r->of[g], &j->ix[g]);
}

static float voxel(const bricks_job *j, readers *in, const int32_t c[3]) {
  float value[TVDB_BRICKS_FIELDS], r;
  int any = 0;
  for (int g = 0; g < j->grids; ++g) {
    const uint8_t *bytes;
    const tvdb_value_t *v;
    float x[3] = {0, 0, 0};
    int active = 0;
    tvdb_tree_accessor_lookup(&in->of[g], c, &bytes, &v, &active);
    tvdb_volume_value(j->vt[g], bytes, v, x);
    value[g] = j->comps[g] == 1 ? x[0] : sqrtf(x[0] * x[0] + x[1] * x[1] + x[2] * x[2]);
    any |= active;
  }
  r = !j->map ? value[0] : any ? j->map(j->user, c, value) : 0.0f;
  if (!isfinite(r) || (r < 0.0f && !j->keep_negative)) r = 0.0f;
  return r;
}

/* The value of cell c: the mean of its voxels, those outside the active box being 0. */
static float cell_value(const bricks_job *j, readers *acc, const int32_t c[3]) {
  for (int a = 0; a < 3; ++a)
    if (c[a] < j->lo[a] || c[a] > j->hi[a]) return 0.0f;
  if (j->stride == 1) return voxel(j, acc, c);
  double sum = 0;
  const int s = j->stride;
  for (int z = 0; z < s; ++z)
    for (int y = 0; y < s; ++y)
      for (int x = 0; x < s; ++x) {
        const int32_t v[3] = {c[0] * s + x, c[1] * s + y, c[2] * s + z};
        int in = 1;
        for (int a = 0; a < 3; ++a) in = in && v[a] >= j->vlo[a] && v[a] <= j->vhi[a];
        if (in) sum += voxel(j, acc, v);
      }
  return (float)(sum / ((double)s * s * s));
}

static void fill_bricks(size_t begin, size_t end, void *user) {
  bricks_job *j = (bricks_job *)user;
  tvdb_bricks *b = j->b;
  readers acc;
  readers_init(j, &acc);
  for (size_t n = begin; n < end; ++n) {
    const uint32_t slot = j->at[n], k = slot & 4095u;
    const int32_t *o = j->pos + 3 * (slot >> 12);
    const int32_t c0[3] = {o[0] + 8 * (int32_t)(k & 15u), o[1] + 8 * (int32_t)((k >> 4) & 15u), o[2] + 8 * (int32_t)(k >> 8)};
    float v[TVDB_BRICKS_VALUES], lo = INFINITY, hi = -INFINITY;
    unsigned int i = 0;
    for (int z = 0; z < 9; ++z)
      for (int y = 0; y < 9; ++y)
        for (int x = 0; x < 9; ++x) {
          const int32_t c[3] = {c0[0] + x, c0[1] + y, c0[2] + z};
          v[i] = cell_value(j, &acc, c);
          lo = fminf(lo, v[i]);
          hi = fmaxf(hi, v[i++]);
        }
    j->flat[n] = lo == hi;
    if (lo == hi) {
      b->child_max[slot] = hi;
      continue;
    }
    if (j->bits == 32) {
      memcpy((float *)b->data + n * TVDB_BRICKS_VALUES, v, sizeof(v));
    } else {
      const float qmax = j->bits == 16 ? 65535.0f : 255.0f, scale = (hi - lo) / qmax;
      b->range[2 * n] = lo;
      b->range[2 * n + 1] = scale;
      for (i = 0; i < TVDB_BRICKS_VALUES; ++i) {
        float q = scale > 0.0f ? floorf((v[i] - lo) / scale + 0.5f) : 0.0f;
        q = q < qmax ? q : qmax;
        if (j->bits == 16) ((uint16_t *)b->data)[n * TVDB_BRICKS_VALUES + i] = (uint16_t)q;
        else ((uint8_t *)b->data)[n * TVDB_BRICKS_VALUES + i] = (uint8_t)q;
      }
      hi = lo + scale * qmax;
    }
    b->child_max[slot] = hi > 0.0f ? hi * BRICKS_SLACK : 0.0f;
  }
}

/* Marks the bricks whose 9^3 values reach into the cells lo..hi. */
static int mark(bricks_job *j, uint8_t **nodes, const int64_t lo[3], const int64_t hi[3]) {
  const tvdb_bricks_view *g = &j->b->view;
  int64_t b0[3], b1[3];
  for (int a = 0; a < 3; ++a) {
    int64_t l = lo[a] > j->lo[a] ? lo[a] : j->lo[a], h = hi[a] < j->hi[a] ? hi[a] : j->hi[a];
    if (l > h) return 1;
    b0[a] = (l - g->org[a] - 1) >> 3;
    b1[a] = (h - g->org[a]) >> 3;
  }
  for (int64_t z = b0[2]; z <= b1[2]; ++z)
    for (int64_t y = b0[1]; y <= b1[1]; ++y)
      for (int64_t x = b0[0]; x <= b1[0]; ++x) {
        uint8_t **n = &nodes[(size_t)(x >> 4) + (size_t)g->dim[0] * ((size_t)(y >> 4) + (size_t)g->dim[1] * (size_t)(z >> 4))];
        if (!*n && !(*n = (uint8_t *)calloc(512, 1))) return 0;
        const unsigned int k = (unsigned int)((x & 15) + 16 * ((y & 15) + 16 * (z & 15)));
        (*n)[k >> 3] |= (uint8_t)(1u << (k & 7u));
      }
  return 1;
}

static int mark_region(bricks_job *j, uint8_t **nodes, const int64_t o[3], int64_t span) {
  int64_t lo[3], hi[3];
  const int64_t s = j->stride;
  for (int a = 0; a < 3; ++a) {
    lo[a] = o[a] >= 0 ? o[a] / s : -((-o[a] + s - 1) / s);
    const int64_t e = o[a] + span - 1;
    hi[a] = e >= 0 ? e / s : -((-e + s - 1) / s);
  }
  return mark(j, nodes, lo, hi);
}

/* Does a tile hold anything? With a map its value may vary inside, so being active is enough. */
static int tile(const bricks_job *j, int grid, readers *acc, const int32_t c[3]) {
  if (!j->map) return voxel(j, acc, c) != 0.0f;
  int active = 0;
  const uint8_t *bytes;
  const tvdb_value_t *v;
  tvdb_tree_accessor_lookup(&acc->of[grid], c, &bytes, &v, &active);
  return active;
}

static int mark_tree(bricks_job *j, int grid, uint8_t **nodes) {
  const tvdb_tree_t *t = &j->grid[grid]->tree;
  const tvdb_tree_index *ix = &j->ix[grid];
  readers acc;
  readers_init(j, &acc);
  for (size_t n = 0; n < t->num_nodes; ++n) {
    const tvdb_tree_node_t *node = &t->nodes[n];
    if (node->type == TVDB_NODE_ROOT) {
      for (uint32_t i = 0; i < node->u.root.num_tiles; ++i) {
        const int32_t *c = node->u.root.tile_origins + 3 * i;
        const int64_t o[3] = {c[0], c[1], c[2]};
        if (tile(j, grid, &acc, c) && !mark_region(j, nodes, o, ix->span[1])) return 0;
      }
      continue;
    }
    const int level = node->level;
    const int32_t *org = ix->origins[n];
    if (node->type == TVDB_NODE_LEAF) {
      const int64_t o[3] = {org[0], org[1], org[2]};
      if (!mark_region(j, nodes, o, ix->span[level])) return 0;
      continue;
    }
    const tvdb_nodemask_t *m = &node->u.internal.child_mask;
    const int L = m->log2dim;
    const int64_t span = ix->span[level + 1];
    for (int32_t i = 0; i < m->bitsize; ++i) {
      if (tvdb_tree_mask_rank(m, (size_t)i + 1) != tvdb_tree_mask_rank(m, (size_t)i)) continue;
      const int64_t o[3] = {org[0] + span * (i >> (2 * L)), org[1] + span * ((i >> L) & ((1 << L) - 1)),
                            org[2] + span * (i & ((1 << L) - 1))};
      const int32_t c[3] = {(int32_t)o[0], (int32_t)o[1], (int32_t)o[2]};
      if (tile(j, grid, &acc, c) && !mark_region(j, nodes, o, span)) return 0;
    }
  }
  return 1;
}

void tvdb_bricks_free(tvdb_bricks *b) {
  if (!b) return;
  free(b->top);
  free(b->child);
  free(b->top_max);
  free(b->child_max);
  free(b->range);
  free(b->data);
  memset(b, 0, sizeof(*b));
}

static int invert(const double m[3][4], double inv[3][4]) {
  const double det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
                     m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
  if (!isfinite(det) || det == 0.0) return 0;
  for (int r = 0; r < 3; ++r)
    for (int c = 0; c < 3; ++c) {
      const int r1 = (c + 1) % 3, r2 = (c + 2) % 3, c1 = (r + 1) % 3, c2 = (r + 2) % 3;
      inv[r][c] = (m[r1][c1] * m[r2][c2] - m[r1][c2] * m[r2][c1]) / det;
    }
  for (int r = 0; r < 3; ++r) inv[r][3] = -(inv[r][0] * m[0][3] + inv[r][1] * m[1][3] + inv[r][2] * m[2][3]);
  return 1;
}

static void drop_indices(bricks_job *j) {
  for (int g = 0; g < j->grids; ++g) tvdb_tree_index_destroy(&j->ix[g]);
}

tvdb_status_t tvdb_bricks_create(const tvdb_grid_t *grid, const tvdb_bricks_options *options, tvdb_bricks *out,
                                 tvdb_error_t *err) {
  const tvdb_bricks_options none = {0}, *opt = options ? options : &none;
  if (!out) return bricks_error(err, TVDB_ERROR_INVALID_ARGUMENT, "null output");
  memset(out, 0, sizeof(*out));
  const int bits = opt->bits ? opt->bits : 32, stride = opt->stride ? opt->stride : 1;
  if (!grid || (bits != 32 && bits != 16 && bits != 8) || stride < 1 || stride > 64)
    return bricks_error(err, TVDB_ERROR_INVALID_ARGUMENT, "invalid brick options");
  tvdb_grid_info_t info;
  tvdb_status_t st = tvdb_grid_get_info(grid, &info, err);
  if (st != TVDB_OK) return st;
  if (!info.has_tree) return bricks_error(err, TVDB_ERROR_INVALID_ARGUMENT, "grid tree not decoded (tvdb_read_grid)");
  double m[3][4];
  for (int r = 0; r < 3; ++r)
    for (int c = 0; c < 4; ++c) m[r][c] = info.index_to_world[r][c];
  double inv[3][4];
  if (!info.has_transform || !invert((const double(*)[4])m, inv))
    return bricks_error(err, TVDB_ERROR_UNSUPPORTED_TRANSFORM, "grid transform is not invertible");
  if (!info.has_bounds) return bricks_error(err, TVDB_ERROR_INVALID_ARGUMENT, "grid has no active voxels");
  if (opt->num_more < 0 || opt->num_more >= TVDB_BRICKS_FIELDS || (opt->num_more && (!opt->map || !opt->more)))
    return bricks_error(err, TVDB_ERROR_INVALID_ARGUMENT, "invalid brick options");
  tvdb_bricks b;
  memset(&b, 0, sizeof(b));
  bricks_job j;
  memset(&j, 0, sizeof(j));
  j.map = opt->map;
  j.user = opt->map_user;
  for (int g = 0; g <= opt->num_more; ++g) {
    tvdb_grid_info_t more = info;
    tvdb_volume_sampler_t *check = NULL; /* rejects value types without a scalar or vector value */
    j.grid[g] = g ? opt->more[g - 1] : grid;
    if (g) {
      st = j.grid[g] ? tvdb_grid_get_info(j.grid[g], &more, err) : bricks_error(err, TVDB_ERROR_INVALID_ARGUMENT, "null grid");
      if (st == TVDB_OK && (!more.has_tree || !more.has_transform))
        st = bricks_error(err, TVDB_ERROR_INVALID_ARGUMENT, "grid tree not decoded (tvdb_read_grid)");
      for (int k = 0; st == TVDB_OK && k < 12; ++k) {
        const double p = info.index_to_world[k / 4][k % 4], q = more.index_to_world[k / 4][k % 4];
        if (fabs(p - q) > 1e-6 * (fabs(p) + fabs(q))) st = bricks_error(err, TVDB_ERROR_UNSUPPORTED_TRANSFORM, "the grids have different transforms");
      }
      for (int a = 0; a < 3 && more.has_bounds; ++a) {
        if (more.index_min[a] < info.index_min[a]) info.index_min[a] = more.index_min[a];
        if (more.index_max[a] > info.index_max[a]) info.index_max[a] = more.index_max[a];
      }
    }
    if (st == TVDB_OK) st = tvdb_volume_sampler_create(j.grid[g], &check, err);
    tvdb_volume_sampler_destroy(check);
    if (st == TVDB_OK) st = tvdb_tree_index_create(j.grid[g], 0, &j.ix[g], err);
    if (st != TVDB_OK) {
      drop_indices(&j);
      return st;
    }
    j.vt[g] = more.value_type;
    j.comps[g] = more.components;
    j.grids = g + 1;
  }
  j.stride = stride;
  j.bits = bits;
  j.keep_negative = opt->keep_negative;
  j.b = &b;
  b.tops = 1;
  for (int a = 0; a < 3; ++a) {
    j.vlo[a] = info.index_min[a];
    j.vhi[a] = info.index_max[a];
    j.lo[a] = floor_div(info.index_min[a], stride);
    j.hi[a] = floor_div(info.index_max[a], stride);
    /* room for the interpolation towards 0 on either side */
    b.view.org[a] = floor_div(j.lo[a] - 1, 8) * 8;
    b.view.dim[a] = (int)(((int64_t)j.hi[a] + 1 - b.view.org[a]) / 128 + 1);
    b.view.box_lo[a] = (float)(j.lo[a] - 1 - b.view.org[a]);
    b.view.box_hi[a] = (float)(j.hi[a] + 1 - b.view.org[a]);
    b.tops *= (size_t)b.view.dim[a];
    if (b.tops > ((size_t)1 << 26)) {
      drop_indices(&j);
      return bricks_error(err, TVDB_ERROR_OUT_OF_MEMORY, "grid extent too large for a brick tree");
    }
  }
  const size_t tops = b.tops;
  uint8_t **marks = (uint8_t **)calloc(tops, sizeof(*marks));
  tvdb_thread_pool_t *pool = NULL;
  st = TVDB_ERROR_OUT_OF_MEMORY;
  if (!marks) goto done;
  for (int g = 0; g < j.grids; ++g)
    if (!mark_tree(&j, g, marks)) goto done;
  for (size_t t = 0; t < b.tops; ++t) {
    if (!marks[t]) continue;
    b.nodes++;
    for (int k = 0; k < 4096; ++k) b.bricks += (marks[t][k >> 3] >> (k & 7)) & 1u;
  }
  b.top = (unsigned int *)malloc(b.tops * sizeof(*b.top));
  b.top_max = (float *)calloc(b.tops, sizeof(*b.top_max));
  b.child = (unsigned int *)malloc((b.nodes ? b.nodes : 1) * 4096 * sizeof(*b.child));
  b.child_max = (float *)calloc((b.nodes ? b.nodes : 1) * 4096, sizeof(*b.child_max));
  const size_t value = (size_t)bits / 8, count = b.bricks ? b.bricks : 1;
  b.bytes = b.tops * 8 + (b.nodes ? b.nodes : 1) * 4096 * 8 + count * TVDB_BRICKS_VALUES * value + (bits == 32 ? 8 : count * 8);
  if (opt->max_bytes && b.bytes > opt->max_bytes) {
    bricks_error(err, st, "brick tree exceeds the memory limit");
    goto done;
  }
  b.data = malloc(count * TVDB_BRICKS_VALUES * value);
  b.range = (float *)calloc(bits == 32 ? 2 : count * 2, sizeof(float));
  j.at = (uint32_t *)malloc(count * sizeof(*j.at));
  j.pos = (int32_t *)malloc((b.nodes ? b.nodes : 1) * 3 * sizeof(*j.pos));
  j.flat = (uint8_t *)calloc(count, 1);
  if (!b.top || !b.top_max || !b.child || !b.child_max || !b.data || !b.range || !j.at || !j.pos || !j.flat || b.nodes > ((size_t)1 << 20)) goto done;
  memset(b.child, 0xff, (b.nodes ? b.nodes : 1) * 4096 * sizeof(*b.child));
  size_t node = 0, n = 0;
  for (size_t t = 0; t < b.tops; ++t) {
    b.top[t] = TVDB_BRICKS_NONE;
    if (!marks[t]) continue;
    b.top[t] = (unsigned int)node;
    const int tx = (int)(t % (size_t)b.view.dim[0]), ty = (int)(t / (size_t)b.view.dim[0] % (size_t)b.view.dim[1]),
              tz = (int)(t / (size_t)b.view.dim[0] / (size_t)b.view.dim[1]);
    j.pos[3 * node] = b.view.org[0] + 128 * tx;
    j.pos[3 * node + 1] = b.view.org[1] + 128 * ty;
    j.pos[3 * node + 2] = b.view.org[2] + 128 * tz;
    for (unsigned int k = 0; k < 4096; ++k)
      if ((marks[t][k >> 3] >> (k & 7u)) & 1u) j.at[n++] = (uint32_t)(node * 4096 + k);
    node++;
  }
  size_t workers = b.bricks < 256 ? 1 : tvdb_thread_default_count();
  st = tvdb_thread_pool_create(workers > 8 ? 8 : workers ? workers : 1, &pool, err);
  if (st == TVDB_OK) st = tvdb_thread_pool_for(pool, 0, b.bricks, 64, fill_bricks, &j, err);
  if (st != TVDB_OK) goto done;

  /* leave out the bricks of one value */
  size_t kept = 0;
  const size_t brick_bytes = TVDB_BRICKS_VALUES * value;
  for (size_t i = 0; i < b.bricks; ++i) {
    const float hi = b.child_max[j.at[i]];
    if (hi > b.max_value) b.max_value = hi;
    if (j.flat[i]) continue;
    b.child[j.at[i]] = (unsigned int)kept;
    if (kept != i) {
      memcpy((uint8_t *)b.data + kept * brick_bytes, (uint8_t *)b.data + i * brick_bytes, brick_bytes);
      if (bits != 32) memcpy(b.range + 2 * kept, b.range + 2 * i, 2 * sizeof(float));
    }
    kept++;
  }
  b.bricks = kept;
  b.bytes = b.tops * 8 + (b.nodes ? b.nodes : 1) * 4096 * 8 + (kept ? kept : 1) * brick_bytes + (bits == 32 ? 8 : (kept ? kept : 1) * 8);
  void *shrunk = realloc(b.data, (kept ? kept : 1) * brick_bytes);
  if (shrunk) b.data = shrunk;
  for (size_t t = 0; t < b.tops; ++t) {
    if (b.top[t] == TVDB_BRICKS_NONE) continue;
    const float *c = b.child_max + (size_t)b.top[t] * 4096;
    for (int k = 0; k < 4096; ++k) b.top_max[t] = fmaxf(b.top_max[t], c[k]);
  }
  /* cell c covers the voxels stride c .. stride c + stride - 1 */
  for (int r = 0; r < 3; ++r) {
    for (int c = 0; c < 3; ++c) {
      b.index_to_world[r][c] = m[r][c] * stride;
      m[r][3] += m[r][c] * ((double)stride * b.view.org[c] + 0.5 * (stride - 1));
    }
    b.index_to_world[r][3] = m[r][3];
  }
  invert((const double(*)[4])b.index_to_world, b.world_to_index);
  b.view.bits = (unsigned int)bits;
  b.view.top = b.top;
  b.view.top_max = b.top_max;
  b.view.child = b.child;
  b.view.child_max = b.child_max;
  b.view.data = b.data;
  b.view.range = b.range;
  *out = b;
  memset(&b, 0, sizeof(b));
done:
  if (st == TVDB_ERROR_OUT_OF_MEMORY && err && err->status != st) bricks_error(err, st, "brick tree allocation failed");
  tvdb_thread_pool_destroy(pool);
  if (marks)
    for (size_t t = 0; t < tops; ++t) free(marks[t]);
  free(marks);
  free(j.at);
  free(j.pos);
  free(j.flat);
  tvdb_bricks_free(&b);
  drop_indices(&j);
  return st;
}
