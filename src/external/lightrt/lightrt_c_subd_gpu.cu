/*
 * lightrt_c_subd_gpu.cu -- HIP and CUDA backends of lightrt_c_subd_gpu.h.
 *
 * One source for both: built with hipcc (-x hip) it provides lrt_subd_hip_*,
 * with nvcc lrt_subd_cuda_*. The kernel is lightrt_subd_kernel.h itself
 * (LRT_SUBD_FN = __device__), so device and CPU code cannot drift; build with
 * -ffp-contract=off (hipcc) / --fmad=false (nvcc) to keep the float
 * expression order of the CPU kernel.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#if defined(__HIPCC__)
#include <hip/hip_runtime.h>
#define LRT_GPU(x) hip##x
#define LRT_GPU_SUCCESS hipSuccess
#define LRT_GPU_H2D hipMemcpyHostToDevice
#define LRT_GPU_D2H hipMemcpyDeviceToHost
#define LRT_GPU_ERRSTR hipGetErrorString
#define LRT_SUBD_GPU_API(name) lrt_subd_hip_##name
#define LRT_SUBD_GPU_T lrt_subd_hip
#else
#include <cuda_runtime.h>
#define LRT_GPU(x) cuda##x
#define LRT_GPU_SUCCESS cudaSuccess
#define LRT_GPU_H2D cudaMemcpyHostToDevice
#define LRT_GPU_D2H cudaMemcpyDeviceToHost
#define LRT_GPU_ERRSTR cudaGetErrorString
#define LRT_SUBD_GPU_API(name) lrt_subd_cuda_##name
#define LRT_SUBD_GPU_T lrt_subd_cuda
#endif

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LRT_SUBD_FN __device__ static inline
#include "lightrt_subd_kernel.h"

#include "lightrt_c_subd_gpu.h"

struct LRT_SUBD_GPU_T {
  int device;
  lrt_subd_node *nodes;
  uint32_t *refs;
  float *patches;
  uint8_t *transition; /* NULL when the scene is not conservative */
  float eps, eps_cone, uv_margin;
  int max_level;
  void *rays;  /* host-path staging buffers (grown on demand) */
  void *hits;
  size_t cap;
  char err[256];
};

__global__ void lrt_subd_trace_kernel(const lrt_subd_node *nodes, const uint32_t *refs,
                                      const float *patches, const uint8_t *wcp,
                                      const lrt_subd_ray *rays, uint32_t n,
                                      float eps, float eps_cone, float uv_margin,
                                      int max_level, int any_hit,
                                      lrt_subd_gpu_hit *hits) {
  uint32_t i = blockIdx.x * blockDim.x + threadIdx.x;
  if (i >= n) return;
  lrt_subd_ray r = rays[i];
  lrt_subd_gpu_hit h;
  h.t = 0.0f;
  h.u = 0.0f;
  h.v = 0.0f;
  h.patch = LRT_SUBD_NO_HIT;
  int ok = isfinite(r.org[0]) && isfinite(r.org[1]) && isfinite(r.org[2]) &&
           isfinite(r.dir[0]) && isfinite(r.dir[1]) && isfinite(r.dir[2]) &&
           r.tmax >= r.tmin;
  lrt_subd_trace_result res;
  if (ok && lrt_subd_trace(nodes, refs, patches, wcp, r.org, r.dir, r.tmin, r.tmax,
                           eps, eps_cone, uv_margin, max_level, any_hit, &res)) {
    h.t = res.t;
    h.u = res.u;
    h.v = res.v;
    h.patch = res.patch;
  }
  hits[i] = h;
}

static void set_err(char *dst, size_t n, const char *what, LRT_GPU(Error_t) e) {
  if (dst && n) snprintf(dst, n, "%s: %s", what, LRT_GPU_ERRSTR(e));
}

template <typename T>
static LRT_GPU(Error_t) upload(T **dst, const T *src, size_t count) {
  *dst = NULL;
  if (!count) return LRT_GPU_SUCCESS;
  LRT_GPU(Error_t) e = LRT_GPU(Malloc)((void **)dst, count * sizeof(T));
  if (e != LRT_GPU_SUCCESS) return e;
  return LRT_GPU(Memcpy)(*dst, src, count * sizeof(T), LRT_GPU_H2D);
}

extern "C" void LRT_SUBD_GPU_API(free)(LRT_SUBD_GPU_T *g) {
  if (!g) return;
  (void)LRT_GPU(Free)(g->nodes);
  (void)LRT_GPU(Free)(g->refs);
  (void)LRT_GPU(Free)(g->patches);
  (void)LRT_GPU(Free)(g->transition);
  (void)LRT_GPU(Free)(g->rays);
  (void)LRT_GPU(Free)(g->hits);
  free(g);
}

extern "C" LRT_SUBD_GPU_T *LRT_SUBD_GPU_API(create)(const lrt_subd_scene *s, int device,
                                                     char *err, size_t errlen) {
  if (!s) {
    if (err && errlen) snprintf(err, errlen, "null scene");
    return NULL;
  }
  lrt_subd_image img;
  lrt_subd_scene_image(s, &img);
  if (!img.num_nodes) {
    if (err && errlen) snprintf(err, errlen, "empty scene");
    return NULL;
  }
  LRT_GPU(Error_t) e = LRT_GPU(SetDevice)(device < 0 ? 0 : device);
  if (e != LRT_GPU_SUCCESS) {
    set_err(err, errlen, "set device", e);
    return NULL;
  }
  LRT_SUBD_GPU_T *g = (LRT_SUBD_GPU_T *)calloc(1, sizeof(LRT_SUBD_GPU_T));
  if (!g) return NULL;
  g->device = device < 0 ? 0 : device;
  g->eps = img.eps;
  g->eps_cone = img.eps_cone;
  g->uv_margin = img.uv_margin;
  g->max_level = (int)img.max_clip_level;
  e = upload(&g->nodes, (const lrt_subd_node *)img.nodes, img.num_nodes);
  if (e == LRT_GPU_SUCCESS) e = upload(&g->refs, img.refs, img.num_refs);
  if (e == LRT_GPU_SUCCESS)
    e = upload(&g->patches, img.patches, (size_t)img.num_patches * 48u);
  if (e == LRT_GPU_SUCCESS && img.conservative && img.transition)
    e = upload(&g->transition, img.transition, img.num_patches);
  if (e != LRT_GPU_SUCCESS) {
    set_err(err, errlen, "upload", e);
    LRT_SUBD_GPU_API(free)(g);
    return NULL;
  }
  return g;
}

extern "C" const char *LRT_SUBD_GPU_API(error)(const LRT_SUBD_GPU_T *g) {
  return g ? g->err : "null";
}

extern "C" int LRT_SUBD_GPU_API(trace_device)(LRT_SUBD_GPU_T *g, const void *d_rays,
                                               uint32_t n, int any_hit, float eps,
                                               void *d_hits) {
  if (!g || (!n)) return g != NULL;
  (void)LRT_GPU(SetDevice)(g->device);
  const uint32_t block = 64;
  const uint32_t grid = (n + block - 1) / block;
  lrt_subd_trace_kernel<<<grid, block>>>(
      g->nodes, g->refs, g->patches, g->transition, (const lrt_subd_ray *)d_rays, n,
      eps > 0.0f ? eps : g->eps, g->eps_cone, g->uv_margin, g->max_level, any_hit,
      (lrt_subd_gpu_hit *)d_hits);
  LRT_GPU(Error_t) e = LRT_GPU(GetLastError)();
  if (e == LRT_GPU_SUCCESS) e = LRT_GPU(DeviceSynchronize)();
  if (e != LRT_GPU_SUCCESS) {
    set_err(g->err, sizeof(g->err), "trace", e);
    return 0;
  }
  return 1;
}

extern "C" int LRT_SUBD_GPU_API(trace)(LRT_SUBD_GPU_T *g, const lrt_subd_ray *rays,
                                        uint32_t n, int any_hit, float eps,
                                        lrt_subd_gpu_hit *hits) {
  if (!g || !rays || !hits) return 0;
  if (!n) return 1;
  (void)LRT_GPU(SetDevice)(g->device);
  if (g->cap < n) {
    (void)LRT_GPU(Free)(g->rays);
    (void)LRT_GPU(Free)(g->hits);
    g->rays = g->hits = NULL;
    g->cap = 0;
    LRT_GPU(Error_t) e = LRT_GPU(Malloc)(&g->rays, (size_t)n * sizeof(lrt_subd_ray));
    if (e == LRT_GPU_SUCCESS)
      e = LRT_GPU(Malloc)(&g->hits, (size_t)n * sizeof(lrt_subd_gpu_hit));
    if (e != LRT_GPU_SUCCESS) {
      set_err(g->err, sizeof(g->err), "alloc", e);
      return 0;
    }
    g->cap = n;
  }
  LRT_GPU(Error_t) e =
      LRT_GPU(Memcpy)(g->rays, rays, (size_t)n * sizeof(lrt_subd_ray), LRT_GPU_H2D);
  if (e != LRT_GPU_SUCCESS) {
    set_err(g->err, sizeof(g->err), "upload rays", e);
    return 0;
  }
  if (!LRT_SUBD_GPU_API(trace_device)(g, g->rays, n, any_hit, eps, g->hits)) return 0;
  e = LRT_GPU(Memcpy)(hits, g->hits, (size_t)n * sizeof(lrt_subd_gpu_hit), LRT_GPU_D2H);
  if (e != LRT_GPU_SUCCESS) {
    set_err(g->err, sizeof(g->err), "download hits", e);
    return 0;
  }
  return 1;
}
