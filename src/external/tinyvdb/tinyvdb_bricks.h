#pragma once
/* Brick trees: scalar grids as flat arrays for ray tracing on the CPU and on
 * GPUs, with bounds for tracking. Layout and traversal: tinyvdb_bricks_device.h. */
#include <stddef.h>
#include <stdint.h>

#include "tinyvdb_bricks_device.h"
#include "tinyvdb_io.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TVDB_BRICKS_FIELDS 8

/* The value of a voxel from the values of the grids there (unfiltered: negative values and NaN
 * included). Called from several threads at once. */
typedef float (*tvdb_bricks_map)(void *user, const int32_t ijk[3], const float *values);

typedef struct {
  int bits;         /* per value: 0 or 32 (float), 16 or 8 (quantized per brick) */
  int stride;       /* voxels averaged per axis; 0 or 1: all, 2: half the resolution */
  int keep_negative;/* else negative values read 0; NaN and infinities always do */
  size_t max_bytes; /* fail with TVDB_ERROR_OUT_OF_MEMORY above it; 0: no limit */
  /* A grid computed from others: map is called for every voxel that is active in one of them, and
   * others read 0. values[0] is the grid argument's, the rest are of `more`, which must have the
   * same transform. */
  tvdb_bricks_map map;
  void *map_user;
  const tvdb_grid_t *const *more;
  int num_more;     /* at most TVDB_BRICKS_FIELDS - 1 */
} tvdb_bricks_options;

typedef struct {
  tvdb_bricks_view view;    /* pointers into the arrays below, which this struct owns */
  unsigned int *top, *child;
  float *top_max, *child_max, *range;
  void *data;
  size_t tops, nodes, bricks;
  size_t bytes;             /* of all arrays */
  float max_value;
  /* 3x4, row-major: world = index_to_world * (x, 1), x relative to view.org */
  double index_to_world[3][4], world_to_index[3][4];
} tvdb_bricks;

/* Values outside the active box, and the grid's background, read 0. Vector grids give the
 * length. The grid needs a decoded tree and an invertible linear map. */
tvdb_status_t tvdb_bricks_create(const tvdb_grid_t *grid, const tvdb_bricks_options *options,
                                 tvdb_bricks *out, tvdb_error_t *err);
void tvdb_bricks_free(tvdb_bricks *b);

#ifdef __cplusplus
}
#endif
