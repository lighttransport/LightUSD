/*
 * lightrt_c_subd.c -- CPU build + trace for lightrt_c_subd.h.
 *
 * BVH: binned SAH (16 bins) over patch control-point boxes, built
 * iteratively with an explicit task stack, depth capped so the fixed
 * traversal stack (LRT_SUBD_BVH_STACK) can never overflow.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "lightrt_c_subd.h"

#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lightrt_subd_kernel.h"

#define SUBD_BINS 16
#define SUBD_MAX_DEPTH 48 /* < LRT_SUBD_BVH_STACK - 2 */

struct lrt_subd_scene {
  lrt_subd_node *nodes;
  uint32_t num_nodes;
  uint32_t *refs;
  uint32_t num_refs;
  float *patches;
  uint8_t *transition;
  uint32_t num_patches;
  float bmin[3], bmax[3];
  float eps, eps_cone, uv_margin;
  uint32_t max_clip_level;
  int conservative;
};

void lrt_subd_options_init(lrt_subd_options *o) {
  memset(o, 0, sizeof(*o));
  o->struct_size = (uint32_t)sizeof(*o);
  o->max_leaf = 2;
  o->max_clip_level = 16;
  o->eps = 0.0f;
  o->eps_cone = 0.0f;
  o->uv_margin = 1.0f;
  o->conservative = 1;
}

static void set_err(char *err, size_t errlen, const char *msg) {
  if (err && errlen) {
    snprintf(err, errlen, "%s", msg);
  }
}

typedef struct {
  float mn[3], mx[3];
} box3;

static void box_empty(box3 *b) {
  for (int c = 0; c < 3; ++c) {
    b->mn[c] = FLT_MAX;
    b->mx[c] = -FLT_MAX;
  }
}
static void box_grow(box3 *b, const box3 *o) {
  for (int c = 0; c < 3; ++c) {
    if (o->mn[c] < b->mn[c]) b->mn[c] = o->mn[c];
    if (o->mx[c] > b->mx[c]) b->mx[c] = o->mx[c];
  }
}
static float box_area(const box3 *b) {
  float dx = b->mx[0] - b->mn[0], dy = b->mx[1] - b->mn[1],
        dz = b->mx[2] - b->mn[2];
  if (dx < 0 || dy < 0 || dz < 0) return 0.0f;
  return 2.0f * (dx * dy + dy * dz + dz * dx);
}

typedef struct {
  uint32_t node, begin, end, depth;
} build_task;

static int finite3(const float *p) {
  return isfinite(p[0]) && isfinite(p[1]) && isfinite(p[2]);
}

lrt_subd_scene *lrt_subd_scene_build(const float *cp, const uint8_t *transition,
                                     uint32_t npatches, const lrt_subd_options *opts,
                                     char *err, size_t errlen) {
  lrt_subd_options o;
  lrt_subd_options_init(&o);
  if (opts) {
    if (opts->struct_size < sizeof(o)) {
      set_err(err, errlen, "lrt_subd: options struct_size too small");
      return NULL;
    }
    o = *opts;
  }
  if (!cp || npatches == 0) {
    set_err(err, errlen, "lrt_subd: no patches");
    return NULL;
  }
  if (npatches > (1u << 28)) {
    set_err(err, errlen, "lrt_subd: too many patches");
    return NULL;
  }
  if (o.max_leaf < 1) o.max_leaf = 1;
  if (o.max_leaf > 64) o.max_leaf = 64;
  if (o.max_clip_level < 1) o.max_clip_level = 1;
  if (o.max_clip_level > LRT_SUBD_MAX_CLIP_LEVEL)
    o.max_clip_level = LRT_SUBD_MAX_CLIP_LEVEL;
  if (!(o.uv_margin >= 0.0f) || o.uv_margin > 4.0f) o.uv_margin = 1.0f;
  if (!(o.eps_cone >= 0.0f) || !isfinite(o.eps_cone)) o.eps_cone = 0.0f;

  for (size_t k = 0; k < (size_t)npatches * 16; ++k) {
    if (!finite3(&cp[k * 3])) {
      set_err(err, errlen, "lrt_subd: non-finite control point");
      return NULL;
    }
  }

  lrt_subd_scene *s = (lrt_subd_scene *)calloc(1, sizeof(*s));
  box3 *boxes = (box3 *)malloc(sizeof(box3) * npatches);
  float *cent = (float *)malloc(sizeof(float) * 3 * (size_t)npatches);
  uint32_t *refs = (uint32_t *)malloc(sizeof(uint32_t) * npatches);
  /* a binary tree with leaves of >= 1 prim has < 2n nodes */
  lrt_subd_node *nodes =
      (lrt_subd_node *)malloc(sizeof(lrt_subd_node) * (2 * (size_t)npatches));
  build_task *tasks = (build_task *)malloc(sizeof(build_task) * (SUBD_MAX_DEPTH + 4) * 2);
  if (!s || !boxes || !cent || !refs || !nodes || !tasks) {
    free(s); free(boxes); free(cent); free(refs); free(nodes); free(tasks);
    set_err(err, errlen, "lrt_subd: out of memory");
    return NULL;
  }
  s->patches = (float *)malloc(sizeof(float) * 48 * (size_t)npatches);
  s->transition = (uint8_t *)calloc(npatches, 1);
  if (!s->patches || !s->transition) {
    free(boxes); free(cent); free(refs); free(nodes); free(tasks);
    lrt_subd_scene_free(s);
    set_err(err, errlen, "lrt_subd: out of memory");
    return NULL;
  }
  memcpy(s->patches, cp, sizeof(float) * 48 * (size_t)npatches);
  if (transition && o.conservative) {
    for (uint32_t p = 0; p < npatches; ++p) s->transition[p] = transition[p] & 15u;
  }
  s->num_patches = npatches;

  box3 all;
  box_empty(&all);
  for (uint32_t p = 0; p < npatches; ++p) {
    box3 b;
    box_empty(&b);
    for (int k = 0; k < 16; ++k) {
      const float *q = &cp[(size_t)p * 48 + k * 3];
      for (int c = 0; c < 3; ++c) {
        if (q[c] < b.mn[c]) b.mn[c] = q[c];
        if (q[c] > b.mx[c]) b.mx[c] = q[c];
      }
    }
    /* pad flat boxes by a hair so planar patches are never culled by slabs */
    for (int c = 0; c < 3; ++c) {
      float pad = (fabsf(b.mn[c]) + fabsf(b.mx[c])) * 1e-7f + 1e-30f;
      b.mn[c] -= pad;
      b.mx[c] += pad;
    }
    boxes[p] = b;
    box_grow(&all, &b);
    for (int c = 0; c < 3; ++c) cent[3 * p + c] = 0.5f * (b.mn[c] + b.mx[c]);
    refs[p] = p;
  }
  for (int c = 0; c < 3; ++c) {
    s->bmin[c] = all.mn[c];
    s->bmax[c] = all.mx[c];
  }
  float dx = all.mx[0] - all.mn[0], dy = all.mx[1] - all.mn[1],
        dz = all.mx[2] - all.mn[2];
  float diag = sqrtf(dx * dx + dy * dy + dz * dz);
  s->eps = (o.eps > 0.0f && isfinite(o.eps)) ? o.eps : 1e-5f * (diag > 0.0f ? diag : 1.0f);
  s->eps_cone = o.eps_cone;
  s->uv_margin = o.uv_margin;
  s->max_clip_level = o.max_clip_level;
  s->conservative = o.conservative;

  uint32_t nn = 1;
  int nt = 0;
  tasks[nt].node = 0;
  tasks[nt].begin = 0;
  tasks[nt].end = npatches;
  tasks[nt].depth = 0;
  nt++;
  while (nt > 0) {
    build_task t = tasks[--nt];
    lrt_subd_node *n = &nodes[t.node];
    box3 nb, cb;
    box_empty(&nb);
    box_empty(&cb);
    for (uint32_t i = t.begin; i < t.end; ++i) {
      box_grow(&nb, &boxes[refs[i]]);
      box3 c1;
      for (int c = 0; c < 3; ++c) c1.mn[c] = c1.mx[c] = cent[3 * refs[i] + c];
      box_grow(&cb, &c1);
    }
    for (int c = 0; c < 3; ++c) {
      n->bmin[c] = nb.mn[c];
      n->bmax[c] = nb.mx[c];
    }
    uint32_t cnt = t.end - t.begin;
    int force_leaf = (cnt <= o.max_leaf) || (t.depth >= SUBD_MAX_DEPTH);
    int axis = -1;
    uint32_t mid = 0;
    if (!force_leaf) {
      float best = FLT_MAX;
      int best_bin = -1;
      for (int a = 0; a < 3; ++a) {
        float ext = cb.mx[a] - cb.mn[a];
        if (!(ext > 0.0f)) continue;
        box3 bb[SUBD_BINS];
        uint32_t bc[SUBD_BINS];
        for (int b = 0; b < SUBD_BINS; ++b) {
          box_empty(&bb[b]);
          bc[b] = 0;
        }
        float scale = (float)SUBD_BINS / ext;
        for (uint32_t i = t.begin; i < t.end; ++i) {
          int b = (int)((cent[3 * refs[i] + a] - cb.mn[a]) * scale);
          if (b >= SUBD_BINS) b = SUBD_BINS - 1;
          if (b < 0) b = 0;
          box_grow(&bb[b], &boxes[refs[i]]);
          bc[b]++;
        }
        float right_area[SUBD_BINS];
        uint32_t right_cnt[SUBD_BINS];
        box3 acc;
        box_empty(&acc);
        uint32_t ac = 0;
        for (int b = SUBD_BINS - 1; b > 0; --b) {
          box_grow(&acc, &bb[b]);
          ac += bc[b];
          right_area[b] = box_area(&acc);
          right_cnt[b] = ac;
        }
        box_empty(&acc);
        ac = 0;
        for (int b = 0; b < SUBD_BINS - 1; ++b) {
          box_grow(&acc, &bb[b]);
          ac += bc[b];
          if (!ac || !right_cnt[b + 1]) continue;
          float cost = box_area(&acc) * (float)ac +
                       right_area[b + 1] * (float)right_cnt[b + 1];
          if (cost < best) {
            best = cost;
            axis = a;
            best_bin = b;
          }
        }
      }
      if (axis >= 0) {
        float leaf_cost = box_area(&nb) * (float)cnt;
        /* traversal cost ~ one patch test; keep splitting big leaves */
        if (best >= leaf_cost && cnt <= 4 * o.max_leaf) {
          axis = -1;
        } else {
          float ext = cb.mx[axis] - cb.mn[axis];
          float scale = (float)SUBD_BINS / ext;
          uint32_t i = t.begin, j = t.end;
          while (i < j) {
            int b = (int)((cent[3 * refs[i] + axis] - cb.mn[axis]) * scale);
            if (b >= SUBD_BINS) b = SUBD_BINS - 1;
            if (b < 0) b = 0;
            if (b <= best_bin) {
              i++;
            } else {
              uint32_t tmp = refs[i];
              refs[i] = refs[--j];
              refs[j] = tmp;
            }
          }
          mid = i;
          if (mid == t.begin || mid == t.end) axis = -1;
        }
      }
      if (axis < 0 && cnt > o.max_leaf && t.depth < SUBD_MAX_DEPTH) {
        /* degenerate centroids: median split by index */
        mid = t.begin + cnt / 2;
        axis = 0;
      }
    }
    if (force_leaf || axis < 0) {
      n->idx = t.begin;
      n->count = cnt;
      continue;
    }
    /* children are allocated as a sibling pair */
    uint32_t left = nn++;
    uint32_t right = nn++;
    n->count = 0;
    n->idx = left;
    tasks[nt].node = right;
    tasks[nt].begin = mid;
    tasks[nt].end = t.end;
    tasks[nt].depth = t.depth + 1;
    nt++;
    tasks[nt].node = left;
    tasks[nt].begin = t.begin;
    tasks[nt].end = mid;
    tasks[nt].depth = t.depth + 1;
    nt++;
  }
  free(boxes);
  free(cent);
  free(tasks);
  s->nodes = nodes;
  s->num_nodes = nn;
  s->refs = refs;
  s->num_refs = npatches;
  return s;
}

void lrt_subd_scene_free(lrt_subd_scene *s) {
  if (!s) return;
  free(s->nodes);
  free(s->refs);
  free(s->patches);
  free(s->transition);
  free(s);
}

static int trace(const lrt_subd_scene *s, const float org[3], const float dir[3],
                 float tmin, float tmax, float eps, int any, lrt_subd_trace_result *r) {
  if (!s || !org || !dir) return 0;
  if (!finite3(org) || !finite3(dir) || !(tmax >= tmin)) return 0;
  return lrt_subd_trace(s->nodes, s->refs, s->patches,
                        s->conservative ? s->transition : NULL, org, dir, tmin,
                        tmax, eps > 0.0f ? eps : s->eps, s->eps_cone,
                        s->uv_margin, (int)s->max_clip_level, any, r);
}

int lrt_subd_intersect1(const lrt_subd_scene *s, const float org[3],
                        const float dir[3], float tmin, float tmax, float eps,
                        lrt_subd_hit *hit) {
  lrt_subd_trace_result r;
  if (!hit || !trace(s, org, dir, tmin, tmax, eps, 0, &r)) return 0;
  hit->t = r.t;
  hit->u = r.u;
  hit->v = r.v;
  hit->patch = r.patch;
  hit->clip_level = r.level;
  const float *cp = &s->patches[(size_t)r.patch * 48];
  lrt_subd_eval(cp, r.u, r.v, hit->p, NULL, NULL);
  lrt_subd_normal(cp, r.u, r.v, hit->ng);
  return 1;
}

int lrt_subd_occluded1(const lrt_subd_scene *s, const float org[3],
                       const float dir[3], float tmin, float tmax, float eps) {
  lrt_subd_trace_result r;
  return trace(s, org, dir, tmin, tmax, eps, 1, &r);
}

void lrt_subd_patch_eval(const lrt_subd_scene *s, uint32_t patch, float u,
                         float v, float P[3], float dPdu[3], float dPdv[3]) {
  if (!s || patch >= s->num_patches) return;
  lrt_subd_eval(&s->patches[(size_t)patch * 48], u, v, P, dPdu, dPdv);
}

void lrt_subd_scene_image(const lrt_subd_scene *s, lrt_subd_image *img) {
  memset(img, 0, sizeof(*img));
  if (!s) return;
  img->nodes = s->nodes;
  img->num_nodes = s->num_nodes;
  img->refs = s->refs;
  img->num_refs = s->num_refs;
  img->patches = s->patches;
  img->transition = s->transition;
  img->num_patches = s->num_patches;
  for (int c = 0; c < 3; ++c) {
    img->bmin[c] = s->bmin[c];
    img->bmax[c] = s->bmax[c];
  }
  img->eps = s->eps;
  img->eps_cone = s->eps_cone;
  img->uv_margin = s->uv_margin;
  img->max_clip_level = s->max_clip_level;
  img->conservative = s->conservative;
}

size_t lrt_subd_scene_memory(const lrt_subd_scene *s) {
  if (!s) return 0;
  return sizeof(*s) + sizeof(lrt_subd_node) * (size_t)s->num_nodes +
         sizeof(uint32_t) * (size_t)s->num_refs +
         (sizeof(float) * 48 + 1) * (size_t)s->num_patches;
}

#include "lightrt_c_subd_gpu.h"

void lrt_subd_cpu_trace(const lrt_subd_scene *s, const lrt_subd_ray *rays,
                        uint32_t n, int any_hit, float eps, lrt_subd_gpu_hit *hits) {
  for (uint32_t i = 0; i < n; ++i) {
    lrt_subd_trace_result r;
    hits[i].t = hits[i].u = hits[i].v = 0.0f;
    hits[i].patch = LRT_SUBD_NO_HIT;
    if (trace(s, rays[i].org, rays[i].dir, rays[i].tmin, rays[i].tmax, eps,
              any_hit, &r)) {
      hits[i].t = r.t;
      hits[i].u = r.u;
      hits[i].v = r.v;
      hits[i].patch = r.patch;
    }
  }
}
