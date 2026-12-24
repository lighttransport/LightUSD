/*
 * lightrt_c_subd.h -- direct ray tracing of subdivision surfaces as bicubic
 * Bezier patches (Bezier clipping, JCGT 4(1) 2015). C11, no dependencies.
 *
 * The caller supplies Bezier patches (16 control points each, e.g. from a
 * feature-adaptive Catmull-Clark patch table, see LightUSD tsd
 * BuildPatchTable) and optional per-patch transition-edge masks. The scene
 * keeps only the patches and a BVH over their control-point boxes: memory is
 * O(patches), independent of how finely the surface is resolved; the
 * intersection is computed at ray time.
 *
 * Thread safety: a built scene is immutable; lrt_subd_intersect1 and
 * lrt_subd_occluded1 may be called concurrently from any number of threads.
 *
 * GPU backends (HIP, CUDA, Vulkan compute, Vulkan ray query + AABBs) trace
 * the same memory image: lrt_subd_scene_image() exposes it.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef LIGHTRT_C_SUBD_H
#define LIGHTRT_C_SUBD_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct lrt_subd_scene lrt_subd_scene;

typedef struct lrt_subd_options {
  uint32_t struct_size;   /* sizeof(lrt_subd_options) */
  uint32_t max_leaf;      /* patches per BVH leaf (default 2, as the paper's BC2) */
  uint32_t max_clip_level;/* Bezier clipping iterations (default 16, paper kMaxLevel) */
  float eps;              /* convergence extent in world units; 0 = 1e-5 * scene diagonal */
  float eps_cone;         /* added eps per unit distance (pixel footprint); default 0 */
  float uv_margin;        /* bilinear root margin (default 1, the reference) */
  int conservative;       /* transition-edge retry (paper BCC); default 1 */
} lrt_subd_options;

void lrt_subd_options_init(lrt_subd_options *o);

/* Build from `npatches` Bezier patches, `cp` = npatches * 48 floats (point
 * (i,j) at cp[p*48 + (4*j+i)*3]). `transition` (nullable): per-patch edge bits
 * LRT_SUBD_EDGE_* (bit0 u=0, bit1 u=1, bit2 v=0, bit3 v=1) of edges shared
 * with a patch of a different subdivision depth. The data is copied.
 * Returns NULL on bad input or allocation failure (see err). */
lrt_subd_scene *lrt_subd_scene_build(const float *cp, const uint8_t *transition,
                                     uint32_t npatches, const lrt_subd_options *opts,
                                     char *err, size_t errlen);
void lrt_subd_scene_free(lrt_subd_scene *s);

typedef struct lrt_subd_hit {
  float t;          /* in units of dir */
  float u, v;       /* patch parameters */
  uint32_t patch;
  float ng[3];      /* unit geometric normal dPdu x dPdv */
  float p[3];       /* hit position on the patch */
  int clip_level;
} lrt_subd_hit;

/* Closest hit in [tmin, tmax]. eps <= 0 uses the scene default. Returns 1 on
 * hit. */
int lrt_subd_intersect1(const lrt_subd_scene *s, const float org[3],
                        const float dir[3], float tmin, float tmax, float eps,
                        lrt_subd_hit *hit);
/* Any hit in [tmin, tmax]. */
int lrt_subd_occluded1(const lrt_subd_scene *s, const float org[3],
                       const float dir[3], float tmin, float tmax, float eps);

/* Patch evaluation (position and partials) for shading. */
void lrt_subd_patch_eval(const lrt_subd_scene *s, uint32_t patch, float u,
                         float v, float P[3], float dPdu[3], float dPdv[3]);

typedef struct lrt_subd_image {
  const void *nodes;        /* lrt_subd_node[num_nodes] (32 bytes each) */
  uint32_t num_nodes;
  const uint32_t *refs;     /* leaf patch references */
  uint32_t num_refs;
  const float *patches;     /* num_patches * 48 floats */
  const uint8_t *transition;/* num_patches */
  uint32_t num_patches;
  float bmin[3], bmax[3];
  float eps;                /* resolved default eps */
  float eps_cone;
  float uv_margin;
  uint32_t max_clip_level;
  int conservative;
} lrt_subd_image;

void lrt_subd_scene_image(const lrt_subd_scene *s, lrt_subd_image *img);
size_t lrt_subd_scene_memory(const lrt_subd_scene *s);

#ifdef __cplusplus
}
#endif
#endif
