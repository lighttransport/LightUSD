/*
 * lightrt_c_d3d12.h — Direct3D 12 GPU interop for the LightRT triangle kernel.
 *
 * Same contract as lightrt_c_d3d11.h (CPU build -> GPU trace of a whole ray
 * array), on a D3D12 compute queue. The trace shader is the shared
 * d3d/shaders/trace_bvh.hlsl (decompiled from the Vulkan trace_bvh SPIR-V), so
 * hits are identical to the Vulkan and D3D11 compute paths. Resources are bound
 * as root parameters (root constants b0, root SRVs t0..t2, root UAV u3); no
 * descriptor heaps. d3d12, dxgi and d3dcompiler ship with Windows.
 *
 * Environment: LRT_D3D12_DEBUG=1 enables the D3D12 debug layer;
 * LRT_D3D12_WARP=1 uses the WARP software adapter (CI without a GPU).
 * Windows-only; on other platforms this header declares the API but the
 * implementation compiles to nothing.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef LIGHTRT_C_D3D12_H
#define LIGHTRT_C_D3D12_H

#include <stdint.h>

#include "lightrt_c.h"     /* lrt_result */
#include "lightrt_c_tri.h" /* lrt_tri_scene, lrt_ray, lrt_hit */

#ifdef __cplusplus
extern "C" {
#endif

typedef struct lrt_d3d12_engine lrt_d3d12_engine;

/* Create a D3D12 compute engine (feature level 11_0 or later). prefer_discrete
 * picks the hardware adapter with the most dedicated memory. Returns NULL on
 * failure; err is set when non-NULL. */
lrt_d3d12_engine *lrt_d3d12_engine_create(int prefer_discrete, lrt_result *err);
void lrt_d3d12_engine_destroy(lrt_d3d12_engine *e);

/* Selected adapter name. */
const char *lrt_d3d12_engine_device_name(const lrt_d3d12_engine *e);

/* Human-readable message for the last failed call. */
const char *lrt_d3d12_engine_last_error(const lrt_d3d12_engine *e);

/* Trace n rays against a CPU-built BVH4/BVH8 scene on the GPU. Writes n hits to
 * out (prim_id == LRT_TRI_NO_HIT for misses). Returns the number of hits, or -1
 * on error (err set). Large ray counts are split into several dispatches. */
int lrt_d3d12_trace_scene(lrt_d3d12_engine *e, const lrt_tri_scene *s,
                          const lrt_ray *rays, uint32_t n, lrt_hit *out,
                          lrt_result *err);

#ifdef __cplusplus
}
#endif

#endif /* LIGHTRT_C_D3D12_H */
