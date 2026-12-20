/*
 * lightrt_c_subd_gpu.h -- GPU (HIP / CUDA / Vulkan) tracing of an
 * lrt_subd_scene (Bezier-clipping subdivision patches, lightrt_c_subd.h).
 *
 * Every backend runs the portable kernel of lightrt_subd_kernel.h (HIP and
 * CUDA compile the header itself; Vulkan runs its GLSL port) over the scene's
 * memory image (lrt_subd_scene_image), one thread per ray. Results match the
 * CPU lrt_subd_intersect1 / lrt_subd_occluded1 up to floating-point
 * differences of the device math library (sqrt / division rounding).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef LIGHTRT_C_SUBD_GPU_H
#define LIGHTRT_C_SUBD_GPU_H

#include <stddef.h>
#include <stdint.h>

#include "lightrt_c_subd.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 32 bytes, the layout of lrt_ray. dir need not be unit; t is in units of
 * |dir|. */
typedef struct lrt_subd_ray {
  float org[3];
  float tmin;
  float dir[3];
  float tmax;
} lrt_subd_ray;

#define LRT_SUBD_NO_HIT 0xFFFFFFFFu

/* 16 bytes. patch == LRT_SUBD_NO_HIT on a miss (t, u, v then undefined). For
 * an any-hit query only `patch` is meaningful (hit / miss). */
typedef struct lrt_subd_gpu_hit {
  float t, u, v;
  uint32_t patch;
} lrt_subd_gpu_hit;

/* ---- HIP (ROCm) ---------------------------------------------------------- */
typedef struct lrt_subd_hip lrt_subd_hip;
/* Uploads the scene (a copy; `s` may be freed afterwards). device < 0 = 0. */
lrt_subd_hip *lrt_subd_hip_create(const lrt_subd_scene *s, int device, char *err,
                                  size_t errlen);
/* Host arrays in and out. eps <= 0 uses the scene default. Returns 1 on
 * success. */
int lrt_subd_hip_trace(lrt_subd_hip *g, const lrt_subd_ray *rays, uint32_t n,
                       int any_hit, float eps, lrt_subd_gpu_hit *hits);
/* Device pointers (rays: n lrt_subd_ray, hits: n lrt_subd_gpu_hit). */
int lrt_subd_hip_trace_device(lrt_subd_hip *g, const void *d_rays, uint32_t n,
                              int any_hit, float eps, void *d_hits);
const char *lrt_subd_hip_error(const lrt_subd_hip *g);
void lrt_subd_hip_free(lrt_subd_hip *g);

/* ---- CUDA ---------------------------------------------------------------- */
typedef struct lrt_subd_cuda lrt_subd_cuda;
lrt_subd_cuda *lrt_subd_cuda_create(const lrt_subd_scene *s, int device, char *err,
                                    size_t errlen);
int lrt_subd_cuda_trace(lrt_subd_cuda *g, const lrt_subd_ray *rays, uint32_t n,
                        int any_hit, float eps, lrt_subd_gpu_hit *hits);
int lrt_subd_cuda_trace_device(lrt_subd_cuda *g, const void *d_rays, uint32_t n,
                               int any_hit, float eps, void *d_hits);
const char *lrt_subd_cuda_error(const lrt_subd_cuda *g);
void lrt_subd_cuda_free(lrt_subd_cuda *g);

/* CPU reference over the same ray/hit records (for parity tests). */
void lrt_subd_cpu_trace(const lrt_subd_scene *s, const lrt_subd_ray *rays,
                        uint32_t n, int any_hit, float eps, lrt_subd_gpu_hit *hits);

#ifdef __cplusplus
}
#endif

#endif /* LIGHTRT_C_SUBD_GPU_H */
