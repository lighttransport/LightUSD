// SPDX-License-Identifier: Apache-2.0
// lusdrender -subd direct GPU tracing (see lusdr_subd_gpu.hh).

#include "lusdr_subd_gpu.hh"

#include <algorithm>
#include <cstring>
#include <mutex>

#if defined(HAVE_HIP)
#include "hipew.h"
#endif
#if defined(HAVE_CUDA_RT)
#include "cuew.h"
#endif
#if defined(HAVE_VULKAN)
#include "lightrt_c_vk.h"
#endif

#if defined(HAVE_HIP) || defined(HAVE_CUDA_RT)
// lightrt_subd_kernel.h as a byte array (generated at configure time from the
// vendored header, so the device code is the CPU kernel verbatim).
#include "lusdr_subd_kernel_src.h"
#endif

namespace lusdr {

const char *SubdGpuBackendName(SubdGpuBackend b) {
  switch (b) {
    case SubdGpuBackend::Hip: return "HIP";
    case SubdGpuBackend::Cuda: return "CUDA";
    case SubdGpuBackend::Vulkan: return "Vulkan compute";
    case SubdGpuBackend::VulkanRtx: return "Vulkan ray query";
    default: return "CPU";
  }
}

bool SubdGpuBackendBuilt(SubdGpuBackend b) {
  switch (b) {
#if defined(HAVE_HIP)
    case SubdGpuBackend::Hip: return true;
#endif
#if defined(HAVE_CUDA_RT)
    case SubdGpuBackend::Cuda: return true;
#endif
#if defined(HAVE_VULKAN)
    case SubdGpuBackend::Vulkan:
    case SubdGpuBackend::VulkanRtx: return true;
#endif
    default: return b == SubdGpuBackend::None;
  }
}

namespace {

#if defined(HAVE_HIP) || defined(HAVE_CUDA_RT)
// Device prologue + kernel header + entry point. The kernel header pulls in
// <math.h>/<stdint.h> only when LRT_SUBD_FN is undefined; runtime compilers
// have no system headers, so the few types it needs are declared here
// (re-declaring an identical typedef is legal C++).
const char *kPrologue =
    "typedef unsigned int uint32_t;\n"
    "typedef unsigned char uint8_t;\n"
    "#ifndef __CUDACC_RTC__\n"  // nvrtc predefines size_t
    "typedef __SIZE_TYPE__ size_t;\n"
    "#endif\n"
    "#define LRT_SUBD_FN __device__ static inline\n"
    "#define LRT_SUBD_SQRTF sqrtf\n";

const char *kEntry = R"KERNEL(
struct lrt_subd_ray_d { float org[3]; float tmin; float dir[3]; float tmax; };
extern "C" __global__ void lusdr_subd_trace(
    const lrt_subd_node *nodes, const uint32_t *refs, const float *patches,
    const uint8_t *wcp, const lrt_subd_ray_d *rays, uint32_t n, float eps,
    float eps_cone, float uv_margin, int max_level, float *hits) {
  uint32_t i = blockIdx.x * blockDim.x + threadIdx.x;
  if (i >= n) return;
  lrt_subd_ray_d r = rays[i];
  float t = 0.0f, u = 0.0f, v = 0.0f;
  uint32_t patch = 0xFFFFFFFFu;
  int ok = isfinite(r.org[0]) && isfinite(r.org[1]) && isfinite(r.org[2]) &&
           isfinite(r.dir[0]) && isfinite(r.dir[1]) && isfinite(r.dir[2]) &&
           r.tmax >= r.tmin;
  lrt_subd_trace_result res;
  if (ok && lrt_subd_trace(nodes, refs, patches, wcp, r.org, r.dir, r.tmin, r.tmax,
                           eps, eps_cone, uv_margin, max_level, 0, &res)) {
    t = res.t; u = res.u; v = res.v; patch = res.patch;
  }
  hits[i * 4 + 0] = t;
  hits[i * 4 + 1] = u;
  hits[i * 4 + 2] = v;
  hits[i * 4 + 3] = __uint_as_float(patch);
}
)KERNEL";

std::string KernelSource() {
  std::string s = kPrologue;
  s.append(reinterpret_cast<const char *>(kLusdrSubdKernelSrc), kLusdrSubdKernelSrcSize);
  s += kEntry;
  return s;
}

#endif

#if defined(HAVE_HIP)
struct HipState {
  bool tried = false;
  bool ok = false;
  std::string err;
  hipModule_t module = nullptr;
  hipFunction_t fn = nullptr;
  const lrt_subd_scene *scene = nullptr;
  hipDeviceptr_t nodes = nullptr, refs = nullptr, patches = nullptr, wcp = nullptr;
};

bool HipInit(HipState *st, int device) {
  if (st->tried) return st->ok;
  st->tried = true;
  if (hipewInit(HIPEW_INIT_HIP | HIPEW_INIT_HIPRTC) != HIPEW_SUCCESS) {
    st->err = "HIP runtime / hiprtc not found";
    return false;
  }
  int count = 0;
  if (hipInit(0) != hipSuccess || hipGetDeviceCount(&count) != hipSuccess || count <= 0) {
    st->err = "no HIP device";
    return false;
  }
  if (hipSetDevice(device >= 0 && device < count ? device : 0) != hipSuccess) {
    st->err = "hipSetDevice failed";
    return false;
  }
  const std::string src = KernelSource();
  hiprtcProgram prog = nullptr;
  if (hiprtcCreateProgram(&prog, src.c_str(), "lusdr_subd.hip", 0, nullptr, nullptr) !=
      HIPRTC_SUCCESS) {
    st->err = "hiprtcCreateProgram failed";
    return false;
  }
  // -ffp-contract=off: bit-identical to the CPU kernel.
  const char *opts[] = {"-ffp-contract=off", "-O3"};
  if (hiprtcCompileProgram(prog, 2, opts) != HIPRTC_SUCCESS) {
    size_t n = 0;
    hiprtcGetProgramLogSize(prog, &n);
    std::string log(n, '\0');
    if (n) hiprtcGetProgramLog(prog, &log[0]);
    st->err = "hiprtc compile failed: " + log;
    hiprtcDestroyProgram(&prog);
    return false;
  }
  size_t code_n = 0;
  hiprtcGetCodeSize(prog, &code_n);
  std::vector<char> code(code_n);
  hiprtcGetCode(prog, code.data());
  hiprtcDestroyProgram(&prog);
  if (hipModuleLoadData(&st->module, code.data()) != hipSuccess ||
      hipModuleGetFunction(&st->fn, st->module, "lusdr_subd_trace") != hipSuccess) {
    st->err = "hipModuleLoadData / GetFunction failed";
    return false;
  }
  st->ok = true;
  return true;
}

void HipFreeScene(HipState *st) {
  for (hipDeviceptr_t *p : {&st->nodes, &st->refs, &st->patches, &st->wcp})
    if (*p) { hipFree(*p); *p = nullptr; }
  st->scene = nullptr;
}

bool HipUpload(hipDeviceptr_t *dst, const void *src, size_t bytes) {
  if (bytes == 0) bytes = 16;
  if (hipMalloc(dst, bytes) != hipSuccess) return false;
  return src == nullptr || hipMemcpyHtoD(*dst, const_cast<void *>(src), bytes) == hipSuccess;
}

bool HipTrace(HipState *st, int device, const lrt_subd_scene *scene,
              const std::vector<lrt_subd_ray> &rays, std::vector<lrt_subd_gpu_hit> *hits,
              std::string *err) {
  if (!HipInit(st, device)) {
    *err = st->err;
    return false;
  }
  lrt_subd_image img;
  lrt_subd_scene_image(scene, &img);
  if (st->scene != scene) {
    HipFreeScene(st);
    if (!HipUpload(&st->nodes, img.nodes, size_t(img.num_nodes) * 32u) ||
        !HipUpload(&st->refs, img.refs, size_t(img.num_refs) * 4u) ||
        !HipUpload(&st->patches, img.patches, size_t(img.num_patches) * 48u * 4u) ||
        (img.transition && !HipUpload(&st->wcp, img.transition, img.num_patches))) {
      HipFreeScene(st);
      *err = "HIP scene upload failed";
      return false;
    }
    st->scene = scene;
  }
  hipDeviceptr_t drays = nullptr, dhits = nullptr;
  const size_t n = rays.size();
  bool ok = HipUpload(&drays, rays.data(), n * sizeof(lrt_subd_ray)) &&
            HipUpload(&dhits, nullptr, n * sizeof(lrt_subd_gpu_hit));
  if (ok) {
    uint32_t nn = uint32_t(n);
    float eps = img.eps, cone = img.eps_cone, uvm = img.uv_margin;
    int maxl = int(img.max_clip_level);
    float *h = static_cast<float *>(dhits);
    void *args[] = {&st->nodes, &st->refs, &st->patches, &st->wcp, &drays, &nn,
                    &eps,       &cone,     &uvm,         &maxl,    &h};
    ok = hipModuleLaunchKernel(st->fn, uint32_t((n + 63) / 64), 1, 1, 64, 1, 1, 0, nullptr,
                               args, nullptr) == hipSuccess &&
         hipDeviceSynchronize() == hipSuccess;
    if (ok) {
      hits->resize(n);
      ok = hipMemcpyDtoH(hits->data(), dhits, n * sizeof(lrt_subd_gpu_hit)) == hipSuccess;
    }
  }
  if (drays) hipFree(drays);
  if (dhits) hipFree(dhits);
  if (!ok) *err = "HIP subd trace failed";
  return ok;
}
#endif

#if defined(HAVE_CUDA_RT)
struct CudaState {
  bool tried = false;
  bool ok = false;
  std::string err;
  CUcontext ctx = nullptr;
  CUmodule module = nullptr;
  CUfunction fn = nullptr;
  const lrt_subd_scene *scene = nullptr;
  CUdeviceptr nodes = 0, refs = 0, patches = 0, wcp = 0;
};

bool CudaInit(CudaState *st, int device) {
  if (st->tried) return st->ok;
  st->tried = true;
  if (cuewInit(CUEW_INIT_CUDA | CUEW_INIT_NVRTC) != CUEW_SUCCESS) {
    st->err = "CUDA driver / nvrtc not found";
    return false;
  }
  int count = 0;
  CUdevice dev = 0;
  if (cuInit(0) != CUDA_SUCCESS || cuDeviceGetCount(&count) != CUDA_SUCCESS || count <= 0 ||
      cuDeviceGet(&dev, device >= 0 && device < count ? device : 0) != CUDA_SUCCESS) {
    st->err = "no CUDA device";
    return false;
  }
  if (cuDevicePrimaryCtxRetain(&st->ctx, dev) != CUDA_SUCCESS ||
      cuCtxSetCurrent(st->ctx) != CUDA_SUCCESS) {
    st->err = "CUDA context failed";
    return false;
  }
  int major = 0, minor = 0;
  cuDeviceComputeCapability(&major, &minor, dev);
  const std::string arch = "--gpu-architecture=compute_" + std::to_string(major * 10 + minor);
  const std::string src = KernelSource();
  nvrtcProgram prog = nullptr;
  if (nvrtcCreateProgram(&prog, src.c_str(), "lusdr_subd.cu", 0, nullptr, nullptr) !=
      NVRTC_SUCCESS) {
    st->err = "nvrtcCreateProgram failed";
    return false;
  }
  // --fmad=false: bit-identical to the CPU kernel.
  const char *opts[] = {arch.c_str(), "--fmad=false"};
  if (nvrtcCompileProgram(prog, 2, opts) != NVRTC_SUCCESS) {
    size_t n = 0;
    nvrtcGetProgramLogSize(prog, &n);
    std::string log(n, '\0');
    if (n) nvrtcGetProgramLog(prog, &log[0]);
    st->err = "nvrtc compile failed: " + log;
    nvrtcDestroyProgram(&prog);
    return false;
  }
  size_t ptx_n = 0;
  nvrtcGetPTXSize(prog, &ptx_n);
  std::vector<char> ptx(ptx_n);
  nvrtcGetPTX(prog, ptx.data());
  nvrtcDestroyProgram(&prog);
  if (cuModuleLoadData(&st->module, ptx.data()) != CUDA_SUCCESS ||
      cuModuleGetFunction(&st->fn, st->module, "lusdr_subd_trace") != CUDA_SUCCESS) {
    st->err = "cuModuleLoadData / GetFunction failed";
    return false;
  }
  st->ok = true;
  return true;
}

void CudaFreeScene(CudaState *st) {
  for (CUdeviceptr *p : {&st->nodes, &st->refs, &st->patches, &st->wcp})
    if (*p) { cuMemFree(*p); *p = 0; }
  st->scene = nullptr;
}

bool CudaUpload(CUdeviceptr *dst, const void *src, size_t bytes) {
  if (bytes == 0) bytes = 16;
  if (cuMemAlloc(dst, bytes) != CUDA_SUCCESS) return false;
  return src == nullptr || cuMemcpyHtoD(*dst, src, bytes) == CUDA_SUCCESS;
}

bool CudaTrace(CudaState *st, int device, const lrt_subd_scene *scene,
               const std::vector<lrt_subd_ray> &rays, std::vector<lrt_subd_gpu_hit> *hits,
               std::string *err) {
  if (!CudaInit(st, device)) {
    *err = st->err;
    return false;
  }
  cuCtxSetCurrent(st->ctx);
  lrt_subd_image img;
  lrt_subd_scene_image(scene, &img);
  if (st->scene != scene) {
    CudaFreeScene(st);
    if (!CudaUpload(&st->nodes, img.nodes, size_t(img.num_nodes) * 32u) ||
        !CudaUpload(&st->refs, img.refs, size_t(img.num_refs) * 4u) ||
        !CudaUpload(&st->patches, img.patches, size_t(img.num_patches) * 48u * 4u) ||
        (img.transition && !CudaUpload(&st->wcp, img.transition, img.num_patches))) {
      CudaFreeScene(st);
      *err = "CUDA scene upload failed";
      return false;
    }
    st->scene = scene;
  }
  CUdeviceptr drays = 0, dhits = 0;
  const size_t n = rays.size();
  bool ok = CudaUpload(&drays, rays.data(), n * sizeof(lrt_subd_ray)) &&
            CudaUpload(&dhits, nullptr, n * sizeof(lrt_subd_gpu_hit));
  if (ok) {
    uint32_t nn = uint32_t(n);
    float eps = img.eps, cone = img.eps_cone, uvm = img.uv_margin;
    int maxl = int(img.max_clip_level);
    void *args[] = {&st->nodes, &st->refs, &st->patches, &st->wcp, &drays, &nn,
                    &eps,       &cone,     &uvm,         &maxl,    &dhits};
    ok = cuLaunchKernel(st->fn, uint32_t((n + 63) / 64), 1, 1, 64, 1, 1, 0, nullptr, args,
                        nullptr) == CUDA_SUCCESS &&
         cuCtxSynchronize() == CUDA_SUCCESS;
    if (ok) {
      hits->resize(n);
      ok = cuMemcpyDtoH(hits->data(), dhits, n * sizeof(lrt_subd_gpu_hit)) == CUDA_SUCCESS;
    }
  }
  if (drays) cuMemFree(drays);
  if (dhits) cuMemFree(dhits);
  if (!ok) *err = "CUDA subd trace failed";
  return ok;
}
#endif

#if defined(HAVE_VULKAN)
struct VkState {
  bool tried = false;
  lrt_vk_engine *engine = nullptr;
  std::string err;
  const lrt_subd_scene *scene = nullptr;
  int rtx = -1;
  lrt_vk_subd_scene *gscene = nullptr;
};

bool VkTrace(VkState *st, int device, bool rtx, const lrt_subd_scene *scene,
             const std::vector<lrt_subd_ray> &rays, std::vector<lrt_subd_gpu_hit> *hits,
             std::string *err) {
  if (!st->tried) {
    st->tried = true;
    lrt_vk_engine_options o;
    std::memset(&o, 0, sizeof(o));
    o.device_index = device;
    o.prefer_discrete = 1;
    o.want_ray_tracing = 1;
    lrt_result r = LRT_RESULT_OK;
    st->engine = lrt_vk_engine_create(&o, &r);
    if (!st->engine) st->err = "no Vulkan device";
  }
  if (!st->engine) {
    *err = st->err;
    return false;
  }
  if (rtx && !(lrt_vk_engine_caps(st->engine) & LRT_VK_CAP_RAY_QUERY)) {
    *err = "Vulkan device has no ray query";
    return false;
  }
  lrt_result r = LRT_RESULT_OK;
  if (st->scene != scene || st->rtx != int(rtx)) {
    if (st->gscene) lrt_vk_subd_scene_free(st->engine, st->gscene);
    st->gscene = lrt_vk_subd_scene_build(st->engine, scene, rtx ? 1 : 0, &r);
    st->scene = st->gscene ? scene : nullptr;
    st->rtx = int(rtx);
    if (!st->gscene) {
      *err = std::string("Vulkan subd scene build failed: ") +
             lrt_vk_engine_last_error(st->engine);
      return false;
    }
  }
  hits->resize(rays.size());
  // The trace call takes at most 65535 * 64 rays.
  const size_t kSlice = size_t(65535) * 64u;
  for (size_t base = 0; base < rays.size(); base += kSlice) {
    const uint32_t n = uint32_t(std::min(kSlice, rays.size() - base));
    if (lrt_vk_subd_scene_trace(st->engine, st->gscene, rays.data() + base, n, 0, 0.0f,
                                hits->data() + base, &r) != 0) {
      *err = std::string("Vulkan subd trace failed: ") + lrt_vk_engine_last_error(st->engine);
      return false;
    }
  }
  return true;
}
#endif

std::mutex &GpuMutex() {
  static std::mutex v;
  return v;
}

}  // namespace

bool SubdGpuTrace(SubdGpuBackend b, int device, const lrt_subd_scene *scene,
                  const std::vector<lrt_subd_ray> &rays,
                  std::vector<lrt_subd_gpu_hit> *hits, std::string *err) {
  std::lock_guard<std::mutex> lock(GpuMutex());
  if (!scene || !hits || !err) return false;
  if (rays.empty()) {
    hits->clear();
    return true;
  }
  switch (b) {
#if defined(HAVE_HIP)
    case SubdGpuBackend::Hip: {
      static HipState st;
      return HipTrace(&st, device, scene, rays, hits, err);
    }
#endif
#if defined(HAVE_CUDA_RT)
    case SubdGpuBackend::Cuda: {
      static CudaState st;
      return CudaTrace(&st, device, scene, rays, hits, err);
    }
#endif
#if defined(HAVE_VULKAN)
    case SubdGpuBackend::Vulkan:
    case SubdGpuBackend::VulkanRtx: {
      static VkState st;
      return VkTrace(&st, device, b == SubdGpuBackend::VulkanRtx, scene, rays, hits, err);
    }
#endif
    default:
      *err = std::string(SubdGpuBackendName(b)) + " backend not built into lusdrender";
      return false;
  }
}

}  // namespace lusdr
