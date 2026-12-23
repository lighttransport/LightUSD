#pragma once
/* Traversal and lookup of a brick tree (tinyvdb_bricks.h) for renderers.
 *
 * A scalar grid as flat arrays with VDB's lower two levels: a dense table of
 * nodes of 128^3 voxels, nodes of 16^3 bricks, bricks of 8^3 voxels. A brick
 * stores 9^3 values, the first layer of its upper neighbours included, so a
 * trilinear lookup reads one brick, and the largest of its values bounds every
 * lookup in it. Regions of one value have no brick; tables hold the value.
 *
 * Index space: voxel centers at integers, relative to view.org. The cell of a
 * brick is [8b, 8b + 8) per axis.
 *
 * No includes and only builtin types: the same text is compiled by the host,
 * by nvcc and by NVRTC/hiprtc. */

#ifndef TVDB_BRICKS_FN
#if defined(__CUDACC__) || defined(__HIPCC__) || defined(__HIP_DEVICE_COMPILE__)
#define TVDB_BRICKS_FN static __host__ __device__ inline
#else
#define TVDB_BRICKS_FN static inline
#endif
#endif

#define TVDB_BRICKS_NONE 0xffffffffu /* no node or brick: one value, in the table of bounds */
#define TVDB_BRICKS_VALUES 729u

typedef struct {
  int org[3];             /* index coordinate of the table's first voxel */
  int dim[3];             /* nodes per axis */
  float box_lo[3], box_hi[3]; /* where values may differ from 0, relative to org */
  unsigned int bits;      /* per value: 32 (float), 16 or 8 */
  const unsigned int *top;    /* dim[0]*dim[1]*dim[2], x fastest: node or NONE */
  const float *top_max;
  const unsigned int *child;  /* 4096 per node, x fastest: brick or NONE */
  const float *child_max;
  const void *data;           /* 729 per brick, x fastest */
  const float *range;         /* 16 and 8 bits: value = range[2b] + q * range[2b + 1] */
} tvdb_bricks_view;

typedef struct {
  float t0, t1;        /* the ray is in this cell for t in [t0, t1) */
  float bound;         /* no lookup in the cell exceeds it; 0: empty */
  unsigned int brick;  /* NONE: the value is bound everywhere */
  int lo[3], size;     /* the cell, relative to org */
} tvdb_bricks_cell;

TVDB_BRICKS_FN float tvdb_bricks_value(const tvdb_bricks_view *g, unsigned int b, unsigned int i) {
  const unsigned int k = b * TVDB_BRICKS_VALUES + i;
  if (g->bits == 32u) return ((const float *)g->data)[k];
  return g->range[2u * b] +
         g->range[2u * b + 1u] * (float)(g->bits == 16u ? (unsigned int)((const unsigned short *)g->data)[k]
                                                        : (unsigned int)((const unsigned char *)g->data)[k]);
}

/* Trilinear value at x (relative to org), moved into the cell if rounding put it outside. */
TVDB_BRICKS_FN float tvdb_bricks_eval(const tvdb_bricks_view *g, const tvdb_bricks_cell *c, const float x[3]) {
  if (c->brick == TVDB_BRICKS_NONE) return c->bound;
  int i[3];
  float f[3];
  for (int a = 0; a < 3; ++a) {
    float q = x[a] - (float)c->lo[a];
    q = q > 0.0f ? (q < 8.0f ? q : 8.0f) : 0.0f;
    i[a] = (int)q;
    if (i[a] > 7) i[a] = 7;
    f[a] = q - (float)i[a];
  }
  const unsigned int k = (unsigned int)(i[0] + 9 * (i[1] + 9 * i[2]));
  float v[2];
  for (unsigned int z = 0; z < 2u; ++z) {
    const unsigned int kz = k + 81u * z;
    const float a = tvdb_bricks_value(g, c->brick, kz), b = tvdb_bricks_value(g, c->brick, kz + 1u);
    const float d = tvdb_bricks_value(g, c->brick, kz + 9u), e = tvdb_bricks_value(g, c->brick, kz + 10u);
    const float lo = a + (b - a) * f[0], hi = d + (e - d) * f[0];
    v[z] = lo + (hi - lo) * f[1];
  }
  return v[0] + (v[1] - v[0]) * f[2];
}

/* The cell that holds the voxel position i, which must be in the table. */
TVDB_BRICKS_FN void tvdb_bricks_find(const tvdb_bricks_view *g, const int i[3], tvdb_bricks_cell *c) {
  const unsigned int t = (unsigned int)((i[0] >> 7) + g->dim[0] * ((i[1] >> 7) + g->dim[1] * (i[2] >> 7)));
  const unsigned int node = g->top[t];
  c->brick = TVDB_BRICKS_NONE;
  if (node == TVDB_BRICKS_NONE || !(g->top_max[t] > 0.0f)) {
    c->bound = g->top_max[t];
    c->size = 128;
  } else {
    const unsigned int k = node * 4096u + (unsigned int)(((i[0] >> 3) & 15) + 16 * (((i[1] >> 3) & 15) + 16 * ((i[2] >> 3) & 15)));
    c->bound = g->child_max[k];
    c->brick = g->child[k];
    c->size = 8;
  }
  for (int a = 0; a < 3; ++a) c->lo[a] = i[a] & ~(c->size - 1);
}

/* Trilinear value at x (relative to org); 0 outside the table. */
TVDB_BRICKS_FN float tvdb_bricks_sample(const tvdb_bricks_view *g, const float x[3]) {
  int i[3];
  for (int a = 0; a < 3; ++a) {
    if (!(x[a] >= g->box_lo[a] && x[a] <= g->box_hi[a])) return 0.0f;
    i[a] = (int)x[a];
  }
  tvdb_bricks_cell c;
  tvdb_bricks_find(g, i, &c);
  return tvdb_bricks_eval(g, &c, x);
}

/* The part [*t0, *t1] of a ray (o relative to org, d of any length) in the box; 0 if none. */
TVDB_BRICKS_FN int tvdb_bricks_clip(const tvdb_bricks_view *g, const float o[3], const float d[3], float *t0, float *t1) {
  float a0 = *t0, a1 = *t1;
  for (int a = 0; a < 3; ++a) {
    if (d[a] == 0.0f) {
      if (!(o[a] >= g->box_lo[a] && o[a] <= g->box_hi[a])) return 0;
      continue;
    }
    const float inv = 1.0f / d[a];
    float n = (g->box_lo[a] - o[a]) * inv, f = (g->box_hi[a] - o[a]) * inv;
    if (n > f) { const float s = n; n = f; f = s; }
    if (n > a0) a0 = n;
    if (f < a1) a1 = f;
  }
  *t0 = a0;
  *t1 = a1;
  return a0 < a1;
}

/* The cell of the ray at t, for t in the interval of tvdb_bricks_clip; c->t1 > t always, so
 * repeating with t = c->t1 crosses the grid. An empty node of 128^3 voxels is one step. */
TVDB_BRICKS_FN void tvdb_bricks_step(const tvdb_bricks_view *g, const float o[3], const float d[3], float t, tvdb_bricks_cell *c) {
  int i[3];
  float m = 0.0f;
  for (int a = 0; a < 3; ++a) {
    const float x = o[a] + t * d[a], n = (float)(g->dim[a] * 128);
    i[a] = x > 0.0f ? (x < n ? (int)x : g->dim[a] * 128 - 1) : 0;
    if (d[a] < 0.0f && x == (float)i[a] && i[a] > 0) --i[a]; /* leaving through the lower face */
    const float l = d[a] < 0.0f ? -d[a] : d[a];
    if (l > m) m = l;
  }
  tvdb_bricks_find(g, i, c);
  float t1 = 3.0e38f;
  for (int a = 0; a < 3; ++a) {
    if (d[a] == 0.0f) continue;
    const float e = ((float)(d[a] > 0.0f ? c->lo[a] + c->size : c->lo[a]) - o[a]) / d[a];
    if (e < t1) t1 = e;
  }
  /* rounding can put x on the wrong side of a face: go on by a millionth of a voxel or of t */
  const float least = t + (t < 0.0f ? -t : t) * 1e-6f + 1e-6f / m;
  c->t0 = t;
  c->t1 = t1 > least ? t1 : least;
}
