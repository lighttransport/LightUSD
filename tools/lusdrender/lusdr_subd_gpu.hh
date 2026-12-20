// SPDX-License-Identifier: Apache-2.0
// lusdrender -subd direct on the GPU: the lrt_subd Bezier-clipping kernel run
// on HIP / CUDA (runtime-compiled with hiprtc / nvrtc from the vendored
// lightrt_subd_kernel.h, loaded via hipew / cuew like the other lusdrender GPU
// paths) or Vulkan (lightrt_c_vk.h: compute BVH or hardware ray query over
// procedural AABBs). Used to trace the primary rays of a frame in one batch;
// shading stays on the CPU (see lusdr_subd.cc).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "lightrt_c_subd.h"
#include "lightrt_c_subd_gpu.h"  // lrt_subd_ray, lrt_subd_gpu_hit (types only)

namespace lusdr {

enum class SubdGpuBackend { None, Hip, Cuda, Vulkan, VulkanRtx };

const char *SubdGpuBackendName(SubdGpuBackend b);

// Whether `b` was compiled into this lusdrender.
bool SubdGpuBackendBuilt(SubdGpuBackend b);

// Traces `rays` against `scene` (closest hit, scene default eps). On success
// `hits` has one entry per ray (patch = LRT_SUBD_NO_HIT on a miss). The device
// state (compiled module / Vulkan engine) is created on first use and kept
// for the process. `device` is the device index (-1 = default).
bool SubdGpuTrace(SubdGpuBackend b, int device, const lrt_subd_scene *scene,
                  const std::vector<lrt_subd_ray> &rays,
                  std::vector<lrt_subd_gpu_hit> *hits, std::string *err);

}  // namespace lusdr
