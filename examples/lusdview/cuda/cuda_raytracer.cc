#include "optix_launch_abi.hh"
// SPDX-License-Identifier: Apache-2.0
#include "cuda_raytracer.hh"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <thread>
#include <sstream>
#include <vector>

#if defined(_WIN32)
#include <direct.h>
#include <sys/stat.h>
#else
#include <sys/stat.h>
#include <sys/types.h>
#endif

#include "cuew.h"
#include "preview_gpu_budget.hh"
#include "displacement_bake.hh"
#include "log.hh"
#include "lightrt_mtlx_bridge.hh"
#include "rt_scene_build.hh"  // Node, Inst, HostScene, BuildHostScene (shared)
#if defined(LUSDVIEW_HAVE_OPTIX)
#include "lusdview_optix_device_ir.hh"
#endif

#if defined(_MSC_VER)
#include "kernel_resource.hh"
#endif

namespace lusdview {

namespace {
CUresult PreviewCudaAlloc(CUdeviceptr* pointer,size_t bytes) {
  if (!ScenePreviewGpuBudget().reserve(bytes)) return CUDA_ERROR_OUT_OF_MEMORY;
  const CUresult result=cuMemAlloc(pointer,bytes);
  if(result==CUDA_SUCCESS)ScenePreviewGpuBudget().record(static_cast<uint64_t>(*pointer),bytes);
  else ScenePreviewGpuBudget().cancel(bytes);
  return result;
}
CUresult PreviewCudaFree(CUdeviceptr pointer) {
  const CUresult result=cuMemFree(pointer);
  if(result==CUDA_SUCCESS)ScenePreviewGpuBudget().release(static_cast<uint64_t>(pointer));
  return result;
}
}
// cuew maps these names to the _v2 entry points with macros; route them to
// the budgeted wrappers instead.
#undef cuMemAlloc
#undef cuMemFree
#define cuMemAlloc PreviewCudaAlloc
#define cuMemFree PreviewCudaFree

namespace {

// Camera/light block passed by value to the kernel (must match `Cam` there).
struct Cam {
  float invVP[16];
  float camPos[4];
  float lightDir[4];   // xyz light, w depthScale
  float clear[4];      // rgb clear, w RenderMode
  float sceneMin[4];   // position AOV bbox
  float sceneExtent[4];
  float vp[16];        // world->clip (wireframe edge projection)
  float lens[4];       // focus distance, aperture radius, enabled, reserved
  float pathLimits[4]; // SSS events, volume events, motion segments, variance
  float context[4];    // MaterialX time, frame, reserved, reserved
  float sampleBatch[4];  // path tracing: samples this launch (x), reserved
  float sampleJitter[2 * kRtMaxSampleBatch];  // their Halton offsets (x, y)
};

#if defined(LUSDVIEW_HAVE_OPTIX)
struct alignas(8) OptixPreviewParams {
  uintptr_t output;
  uint64_t traversable;
  uintptr_t normals;
  uintptr_t colors;
  uintptr_t materials;
  uintptr_t materialPbr;
  uintptr_t materialBase;
  uintptr_t materialOpenPbr;
  uintptr_t uvs;
  uintptr_t materialTextures;
  uintptr_t materialTextureParams;
  uintptr_t texels;
  uintptr_t textures;
  uintptr_t accumulation;
  uintptr_t lights;
  uintptr_t triangles;
  uintptr_t instances;
  uintptr_t faces;
  uint32_t width;
  uint32_t height;
  uint32_t background;
  uint32_t validationMode;
  float invViewProjection[16];
  float lightDirection[4];
  float sceneMin[4];
  float sceneExtent[4];
  uint32_t renderMode;
  uint32_t numMaterials;
  uint32_t maxDepth;
  uint32_t numTextures;
  uint32_t sampleIndex;
  uint32_t totalSamples;
  uint32_t pathMode;
  uint32_t pathSeed;
  uint32_t numLights;
  uint32_t numInstances;
  uintptr_t volumeDensity;
  uintptr_t volumes;
  uint32_t numVolumes;
  uint32_t volumePadding;
};
static_assert(sizeof(OptixPreviewParams) == kOptixLaunchParamsBytes,
              "OptiX launch parameter ABI changed");
#endif

// Trace kernel source, shared with the HIP backend (compiled at runtime by
// NVRTC here, hiprtc there).
//
// MSVC caps a single string literal at ~16,380 bytes (C2026), well under this
// kernel's size, so it loads the source from an embedded Win32 resource
// instead (see raytracer_kernel_resource.rc / kernel_resource.cc). GCC/Clang
// have no such limit; they compile the CMake-generated raw-string literal
// (see raytracer_kernel_src.txt in CMakeLists.txt).
#if defined(_MSC_VER)
static const char* kKernelSrc = GetEmbeddedKernelSource().c_str();
#else
#include "raytracer_kernel.inc"
#endif

// raytracer_kernel_src.txt also serves as the source of C++ raw-string chunks:
// three `)CUDA" ... R"CUDA(` boundaries keep each MSVC literal below C2026's
// size limit. The C++ compiler removes those wrappers from kKernelSrc; do the
// equivalent when a developer asks NVRTC to compile the on-disk file directly.
void NormalizeKernelSource(std::string* source) {
  constexpr const char* close = ")CUDA\"";
  constexpr const char* open = "R\"CUDA(";
  for (size_t at = source->find(close); at != std::string::npos;
       at = source->find(close, at)) {
    const size_t next = source->find(open, at + std::strlen(close));
    if (next == std::string::npos) break;
    source->erase(at, next + std::strlen(open) - at);
  }
}

char CachePathSeparator() {
#if defined(_WIN32)
  return '\\';
#else
  return '/';
#endif
}

bool IsPathSeparator(char c) { return c == '/' || c == '\\'; }

std::string JoinCachePath(const std::string& base, const std::string& child) {
  if (base.empty()) return child;
  if (child.empty()) return base;
  return IsPathSeparator(base.back()) ? base + child
                                      : base + CachePathSeparator() + child;
}

std::string CacheParentPath(const std::string& path) {
  const size_t separator = path.find_last_of("/\\");
  return separator == std::string::npos ? std::string() : path.substr(0, separator);
}

bool CachePathIsDirectory(const std::string& path) {
#if defined(_WIN32)
  struct _stat info {};
  if (_stat(path.c_str(), &info) != 0) return false;
  return (info.st_mode & _S_IFDIR) != 0;
#else
  struct stat info {};
  if (stat(path.c_str(), &info) != 0) return false;
  return S_ISDIR(info.st_mode);
#endif
}

bool CachePathIsRegularFile(const std::string& path) {
#if defined(_WIN32)
  struct _stat info {};
  if (_stat(path.c_str(), &info) != 0) return false;
  return (info.st_mode & _S_IFREG) != 0;
#else
  struct stat info {};
  if (stat(path.c_str(), &info) != 0) return false;
  return S_ISREG(info.st_mode);
#endif
}

bool CreateCacheDirectory(const std::string& path) {
#if defined(_WIN32)
  const int result = _mkdir(path.c_str());
#else
  const int result = mkdir(path.c_str(), 0700);
#endif
  return result == 0 || (errno == EEXIST && CachePathIsDirectory(path));
}

bool CreateCacheDirectories(const std::string& path, std::string* warning) {
  if (path.empty()) return true;
  for (size_t i = 0; i <= path.size(); ++i) {
    if (i != path.size() && !IsPathSeparator(path[i])) continue;
    const std::string prefix = path.substr(0, i);
    if (prefix.empty() || prefix.back() == ':') continue;
    if (!CreateCacheDirectory(prefix)) {
      *warning = "cannot create " + prefix + ": " + std::strerror(errno);
      return false;
    }
  }
  return true;
}

std::string DefaultCudaCacheDirectory() {
  auto envPath = [](const char* name) -> std::string {
    const char* value = std::getenv(name);
    return (value && *value) ? std::string(value) : std::string();
  };
#if defined(_WIN32)
  std::string base = envPath("LOCALAPPDATA");
  if (base.empty()) base = envPath("USERPROFILE");
  return base.empty() ? std::string()
                      : JoinCachePath(JoinCachePath(base, "lusdview"), "cuda");
#elif defined(__APPLE__)
  const std::string home = envPath("HOME");
  return home.empty()
             ? std::string()
             : JoinCachePath(
                   JoinCachePath(
                       JoinCachePath(JoinCachePath(home, "Library"), "Caches"),
                       "lusdview"),
                   "cuda");
#else
  std::string base = envPath("XDG_CACHE_HOME");
  if (!base.empty()) return JoinCachePath(JoinCachePath(base, "lusdview"), "cuda");
  const std::string home = envPath("HOME");
  return home.empty()
             ? std::string()
             : JoinCachePath(JoinCachePath(JoinCachePath(home, ".cache"),
                                           "lusdview"),
                             "cuda");
#endif
}

// Extra NVRTC options from LUSDVIEW_CUDA_COMPILE_FLAGS (space separated), for
// tuning experiments; part of the PTX cache key.
const std::vector<std::string>& ExtraCompileFlags() {
  static const std::vector<std::string> flags = [] {
    std::vector<std::string> out;
    if (const char* e = std::getenv("LUSDVIEW_CUDA_COMPILE_FLAGS")) {
      std::istringstream in(e);
      for (std::string f; in >> f;) out.push_back(f);
    }
    return out;
  }();
  return flags;
}

uint64_t HashBytes(uint64_t hash, const void* data, size_t size) {
  const auto* bytes = static_cast<const uint8_t*>(data);
  for (size_t i = 0; i < size; ++i) {
    hash ^= bytes[i];
    hash *= UINT64_C(1099511628211);
  }
  return hash;
}

std::string CacheKey(int nvrtcMajor, int nvrtcMinor, int compileArch,
                     const char* stage) {
  // Increment when the host/kernel launch ABI or packed GPU records change.
  // The source hash normally invalidates PTX, but an explicit schema keeps a
  // loadable kernel compiled against an older argument/record contract from
  // surviving an ABI migration through copied or otherwise stale caches.
  constexpr const char* kCacheSchema = "lusdview-cuda-ptx-v4";  // v4: path stage LU_PT_GLOBAL
  uint64_t hash = UINT64_C(14695981039346656037);
  hash = HashBytes(hash, kKernelSrc, std::strlen(kKernelSrc));
  const std::string settings = std::string(kCacheSchema) + ":" +
      std::to_string(nvrtcMajor) + "." +
      std::to_string(nvrtcMinor) + ":compute_" + std::to_string(compileArch) +
      ":--use_fast_math:" + stage;
  hash = HashBytes(hash, settings.data(), settings.size());
  for (const std::string& f : ExtraCompileFlags()) hash = HashBytes(hash, f.data(), f.size() + 1);
  char hex[17] = {};
  std::snprintf(hex, sizeof(hex), "%016llx",
                static_cast<unsigned long long>(hash));
  return "trace-" + std::string(stage) + "-nvrtc" + std::to_string(nvrtcMajor) + "." +
      std::to_string(nvrtcMinor) + "-compute" + std::to_string(compileArch) +
      "-" + hex + ".ptx";
}

// The kernel source compiles as separate stage programs (see LU_STAGE_* in
// raytracer_kernel_src.txt): a smaller program per stage keeps NVRTC and the
// driver's PTX JIT fast, and the stages compile in parallel.
// Stages 2-17 are the wavefront phase programs (LU_WF_KERNEL 1-16).
struct KernelStage { const char* name; const char* define; const char* entry; };
constexpr KernelStage kKernelStages[] = {
    {"preview", "-DLU_STAGE_PREVIEW", "trace"},
    {"path", "-DLU_STAGE_PATH", "trace"},
    {"wf-intersect", "-DLU_WF_KERNEL=1", "pt_wf_intersect"},
    {"wf-material", "-DLU_WF_KERNEL=2", "pt_wf_material"},
    {"wf-light", "-DLU_WF_KERNEL=3", "pt_wf_light"},
    {"wf-env", "-DLU_WF_KERNEL=4", "pt_wf_env"},
    {"wf-bsdf", "-DLU_WF_KERNEL=5", "pt_wf_bsdf"},
    {"wf-graph-math", "-DLU_WF_KERNEL=6", "pt_wf_graph_math"},
    {"wf-graph-tex", "-DLU_WF_KERNEL=7", "pt_wf_graph_tex"},
    {"wf-graph-noise", "-DLU_WF_KERNEL=8", "pt_wf_graph_noise"},
    {"wf-cutout", "-DLU_WF_KERNEL=9", "pt_wf_cutout"},
    {"wf-graph-vec", "-DLU_WF_KERNEL=10", "pt_wf_graph_vec"},
    {"wf-shadow", "-DLU_WF_KERNEL=11", "pt_wf_shadow_light"},
    {"wf-eval", "-DLU_WF_KERNEL=12", "pt_wf_eval_light"},
    {"wf-arrive", "-DLU_WF_KERNEL=13", "pt_wf_arrive"},
    {"wf-finish", "-DLU_WF_KERNEL=14", "pt_wf_finish"},
    {"wf-finish-vol", "-DLU_WF_KERNEL=15", "pt_wf_finish"},
    {"wf-splat", "-DLU_WF_KERNEL=16", "pt_wf_splat"},
};
constexpr int kWfPhaseStage = 2;
constexpr int kKernelStageCount =
    static_cast<int>(sizeof(kKernelStages) / sizeof(kKernelStages[0]));
// The wavefront phase programs are compiled only when the wavefront is on.
bool WavefrontEnabled() {
  static const bool on = [] {
    const char* v = std::getenv("LUSDVIEW_CUDA_WAVEFRONT");
    return v && std::atoi(v) != 0;
  }();
  return on;
}
// LUSDVIEW_CUDA_WF2=1: path tracing as the queue-driven wavefront (pt_wf2_*
// in the path program; scenes without splats or volumes).
bool Wf2Enabled() {
  static const bool on = [] {
    const char* v = std::getenv("LUSDVIEW_CUDA_WF2");
    return v && std::atoi(v) != 0;
  }();
  return on && !WavefrontEnabled();
}
// With the wavefront on, the path program only starts paths (LU_WF_START):
// it leaves out the megakernel integrator, the slowest program to compile.
// With WF2 it also holds the pt_wf2_* kernels.
// Each other pt_wf2_* kernel is a program of its own (stages 2-7, in
// wfModules_[0..5]), so its callees are allocated registers for that kernel
// alone, not for the megakernel the path program also holds.
constexpr KernelStage kWf2Stages[] = {
    {"wf2-intersect", "-DLU_WF2_ONLY=1", "pt_wf2_intersect"},
    {"wf2-shade", "-DLU_WF2_ONLY=2", "pt_wf2_shade"},
    {"wf2-shadow", "-DLU_WF2_ONLY=3", "pt_wf2_shadow"},
    {"wf2-intersect-lean", "-DLU_WF2_ONLY=4", "pt_wf2_intersect_lean"},
    {"wf2-shadow-plain", "-DLU_WF2_ONLY=5", "pt_wf2_shadow"},
    {"wf2-regen", "-DLU_WF2_ONLY=6", "pt_wf2_regen"},
};
constexpr int kWf2StageCount = static_cast<int>(sizeof(kWf2Stages) / sizeof(kWf2Stages[0]));
const KernelStage& StageAt(int i) {
  static const KernelStage kWfStart = {"path-wfstart", "-DLU_WF_START", "trace"};
  static const KernelStage kWf2Path = {"path-wf2", "-DLU_STAGE_PATH_WF2", "trace"};
  if (i == 1 && WavefrontEnabled()) return kWfStart;
  if (i == 1 && Wf2Enabled()) return kWf2Path;
  if (i >= kWfPhaseStage && Wf2Enabled()) return kWf2Stages[i - kWfPhaseStage];
  return kKernelStages[i];
}
int ActiveKernelStages() {
  if (Wf2Enabled()) return kWfPhaseStage + kWf2StageCount;
  return WavefrontEnabled() ? kKernelStageCount : kWfPhaseStage;
}

// PTX -> SASS for the device with the toolkit's nvJitLink, loaded at run time
// like NVRTC. The driver's own PTX JIT can take many minutes on the large
// stage programs where nvJitLink takes seconds; without the library the
// driver JIT stays the fallback (cubin left empty).
bool LinkPtxToCubin(const std::string& ptx, int smArch, std::string* cubin) {
  typedef void* Handle;
  struct Api {
    int (*create)(Handle*, unsigned, const char**) = nullptr;
    int (*addData)(Handle, int, const void*, size_t, const char*) = nullptr;
    int (*complete)(Handle) = nullptr;
    int (*cubinSize)(Handle, size_t*) = nullptr;
    int (*getCubin)(Handle, void*) = nullptr;
    int (*destroy)(Handle*) = nullptr;
    bool ok = false;
  };
  static const Api api = [] {
    Api a;
    if (const char* off = std::getenv("LUSDVIEW_CUDA_NO_JITLINK"))
      if (std::atoi(off) != 0) return a;
#ifdef _WIN32
    const char* names[] = {"nvJitLink_130_0.dll", "nvJitLink_120_0.dll"};
    HMODULE lib = nullptr;
    for (const char* n : names) if ((lib = LoadLibraryA(n)) != nullptr) break;
    auto sym = [&](const char* n) { return lib ? reinterpret_cast<void*>(GetProcAddress(lib, n)) : nullptr; };
#else
    // The toolkit directory too, as cuew searches for NVRTC.
    const char* names[] = {"libnvJitLink.so.13", "libnvJitLink.so.12", "libnvJitLink.so",
                           "/usr/local/cuda/lib64/libnvJitLink.so.13",
                           "/usr/local/cuda/lib64/libnvJitLink.so"};
    void* lib = nullptr;
    for (const char* n : names) if ((lib = dlopen(n, RTLD_NOW)) != nullptr) break;
    auto sym = [&](const char* n) { return lib ? dlsym(lib, n) : nullptr; };
#endif
    a.create = reinterpret_cast<decltype(a.create)>(sym("nvJitLinkCreate"));
    a.addData = reinterpret_cast<decltype(a.addData)>(sym("nvJitLinkAddData"));
    a.complete = reinterpret_cast<decltype(a.complete)>(sym("nvJitLinkComplete"));
    a.cubinSize = reinterpret_cast<decltype(a.cubinSize)>(sym("nvJitLinkGetLinkedCubinSize"));
    a.getCubin = reinterpret_cast<decltype(a.getCubin)>(sym("nvJitLinkGetLinkedCubin"));
    a.destroy = reinterpret_cast<decltype(a.destroy)>(sym("nvJitLinkDestroy"));
    a.ok = a.create && a.addData && a.complete && a.cubinSize && a.getCubin && a.destroy;
    return a;
  }();
  cubin->clear();
  if (!api.ok || smArch <= 0) return false;
  const std::string arch = "-arch=sm_" + std::to_string(smArch);
  const char* opts[] = {arch.c_str()};
  Handle h = nullptr;
  if (api.create(&h, 1, opts) != 0) return false;
  size_t size = 0;
  const int kInputPtx = 2;  // NVJITLINK_INPUT_PTX
  bool ok = api.addData(h, kInputPtx, ptx.c_str(), ptx.size() + 1, "trace.ptx") == 0 &&
            api.complete(h) == 0 && api.cubinSize(h, &size) == 0 && size > 0;
  if (ok) {
    cubin->resize(size);
    ok = api.getCubin(h, &(*cubin)[0]) == 0;
  }
  api.destroy(&h);
  if (!ok) cubin->clear();
  return ok;
}

bool CompileKernelStage(const char* source, const char* sourceName,
                        int compileArch, const KernelStage& stage,
                        std::string* ptx, std::string* log) {
  nvrtcProgram prog = nullptr;
  if (nvrtcCreateProgram(&prog, source, sourceName, 0, nullptr, nullptr) !=
      NVRTC_SUCCESS) {
    *log = "nvrtcCreateProgram failed";
    return false;
  }
  const std::string arch =
      "--gpu-architecture=compute_" + std::to_string(compileArch);
  // The path stage reads its phases' scene inputs from luPtScene, written by
  // the host before a path-traced launch (RtPathScene).
  const bool pathStage = std::strcmp(stage.name, "path") == 0 ||
                         std::strncmp(stage.name, "path-wf2", 8) == 0 ||
                         std::strncmp(stage.name, "wf2-", 4) == 0;
  std::vector<const char*> opts = {arch.c_str(), "--use_fast_math", stage.define};
  if (pathStage) opts.push_back("-DLU_PT_GLOBAL");
  for (const std::string& f : ExtraCompileFlags()) opts.push_back(f.c_str());
  if (nvrtcCompileProgram(prog, static_cast<int>(opts.size()), opts.data()) != NVRTC_SUCCESS) {
    size_t logSize = 0;
    nvrtcGetProgramLogSize(prog, &logSize);
    log->assign(logSize, '\0');
    if (logSize) nvrtcGetProgramLog(prog, &(*log)[0]);
    if (!log->empty() && log->back() == '\0') log->pop_back();
    nvrtcDestroyProgram(&prog);
    return false;
  }
  size_t ptxSize = 0;
  nvrtcGetPTXSize(prog, &ptxSize);
  ptx->assign(ptxSize, '\0');
  if (ptxSize) nvrtcGetPTX(prog, &(*ptx)[0]);
  nvrtcDestroyProgram(&prog);
  if (ptxSize == 0) { *log = "NVRTC produced no PTX"; return false; }
  return true;
}

bool ReadCacheFile(const std::string& path, std::string* data) {
  std::ifstream stream(path, std::ios::binary);
  if (!stream) return false;
  stream.seekg(0, std::ios::end);
  const std::streamoff size = stream.tellg();
  if (size <= 0 || size > 64 * 1024 * 1024) return false;
  stream.seekg(0, std::ios::beg);
  data->resize(static_cast<size_t>(size));
  return static_cast<bool>(stream.read(data->data(),
                                       static_cast<std::streamsize>(size)));
}

bool ReadableFile(const std::string& path) {
  std::ifstream stream(path, std::ios::binary);
  return static_cast<bool>(stream);
}

bool WriteCacheFile(const std::string& path, const std::string& data,
                    std::string* warning) {
  if (!CreateCacheDirectories(CacheParentPath(path), warning)) return false;
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  const std::string temporary = path + ".tmp." + std::to_string(stamp);
  {
    std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
    if (!stream || !stream.write(data.data(),
                                 static_cast<std::streamsize>(data.size()))) {
      *warning = "cannot write " + temporary;
      std::remove(temporary.c_str());
      return false;
    }
  }
  if (std::rename(temporary.c_str(), path.c_str()) != 0) {
    const int renameError = errno;
    // Another process may have won the same atomic cache population race.
    if (!CachePathIsRegularFile(path)) {
      *warning = "cannot install " + path + ": " + std::strerror(renameError);
      std::remove(temporary.c_str());
      return false;
    }
    std::remove(temporary.c_str());
  }
  return true;
}

#define CU_OK(call, what)                                          \
  do {                                                             \
    CUresult _r = (call);                                          \
    if (_r != CUDA_SUCCESS) {                                      \
      const char* _s = nullptr;                                    \
      if (cuGetErrorString) cuGetErrorString(_r, &_s);             \
      if (err) *err = std::string("CUDA ") + (what) + ": " + (_s ? _s : "error"); \
      return false;                                                \
    }                                                              \
  } while (0)


}  // namespace

namespace {

// Optional SM limit through a CUDA green context (driver 12.4+), so a path
// trace leaves part of the GPU to the desktop / other jobs, like
// HSA_CU_MASK on HIP. LUSDVIEW_CUDA_SM_COUNT=<n> or
// LUSDVIEW_CUDA_SM_FRACTION=<0..1> (e.g. 0.25 .. 0.5). The entry points are
// resolved from the driver at run time (cuew predates them); the structs
// mirror cuda.h's fixed-size ABI (CUdevResource is 144 bytes).
struct GcSmResource { unsigned int smCount; unsigned int pad[11]; };
struct GcDevResource {
  int type;  // CU_DEV_RESOURCE_TYPE_SM = 1
  unsigned char internalPadding[92];
  union { GcSmResource sm; unsigned char oversize[48]; };
};
static_assert(sizeof(GcDevResource) == 144, "CUdevResource ABI");
using PfnGetDevResource = CUresult (*)(CUdevice, GcDevResource*, int);
using PfnSmSplitByCount = CUresult (*)(GcDevResource*, unsigned*, const GcDevResource*,
                                       GcDevResource*, unsigned, unsigned);
using PfnGenerateDesc = CUresult (*)(void**, GcDevResource*, unsigned);
using PfnGreenCtxCreate = CUresult (*)(void**, void*, CUdevice, unsigned);
using PfnCtxFromGreenCtx = CUresult (*)(CUcontext*, void*);

void* CudaDriverSymbol(const char* name) {
#if defined(_WIN32)
  HMODULE lib = GetModuleHandleA("nvcuda.dll");
  return lib ? reinterpret_cast<void*>(GetProcAddress(lib, name)) : nullptr;
#else
  static void* lib = dlopen("libcuda.so.1", RTLD_NOW | RTLD_NOLOAD);
  if (!lib) lib = dlopen("libcuda.so", RTLD_NOW | RTLD_NOLOAD);
  return lib ? dlsym(lib, name) : nullptr;
#endif
}

unsigned RequestedSmCount(unsigned total) {
  if (const char* e = std::getenv("LUSDVIEW_CUDA_SM_COUNT")) {
    long n = std::strtol(e, nullptr, 10);
    if (n > 0) return static_cast<unsigned>(std::min<long>(n, total));
  }
  if (const char* e = std::getenv("LUSDVIEW_CUDA_SM_FRACTION")) {
    double f = std::strtod(e, nullptr);
    if (f > 0.0 && f < 1.0)
      return std::max(1u, static_cast<unsigned>(f * total + 0.5));
  }
  return 0;
}

// Returns true and a context limited to ~`want` SMs, or false (caller then
// creates a normal context). `outGreen` receives the CUgreenCtx to destroy.
bool CreateSmLimitedContext(CUdevice dev, CUcontext* outCtx, void** outGreen) {
  auto getRes = reinterpret_cast<PfnGetDevResource>(CudaDriverSymbol("cuDeviceGetDevResource"));
  auto split = reinterpret_cast<PfnSmSplitByCount>(CudaDriverSymbol("cuDevSmResourceSplitByCount"));
  auto gen = reinterpret_cast<PfnGenerateDesc>(CudaDriverSymbol("cuDevResourceGenerateDesc"));
  auto create = reinterpret_cast<PfnGreenCtxCreate>(CudaDriverSymbol("cuGreenCtxCreate"));
  auto toCtx = reinterpret_cast<PfnCtxFromGreenCtx>(CudaDriverSymbol("cuCtxFromGreenCtx"));
  GcDevResource all{};
  if (!getRes || getRes(dev, &all, 1) != CUDA_SUCCESS) return false;
  const unsigned total = all.sm.smCount;
  const unsigned want = RequestedSmCount(total);
  if (want == 0 || want >= total) return false;
  if (!split || !gen || !create || !toCtx) {
    LOGW("CUDA SM limit requested but the driver lacks green contexts; using all %u SMs", total);
    return false;
  }
  GcDevResource group{}, rest{};
  unsigned groups = 1;
  if (split(&group, &groups, &all, &rest, 0, want) != CUDA_SUCCESS || groups < 1) {
    LOGW("CUDA SM limit: cannot split %u SMs into a %u-SM group; using all SMs", total, want);
    return false;
  }
  void* desc = nullptr;
  void* green = nullptr;
  CUcontext ctx = nullptr;
  if (gen(&desc, &group, 1) != CUDA_SUCCESS ||
      create(&green, desc, dev, 1u /* CU_GREEN_CTX_DEFAULT_STREAM */) != CUDA_SUCCESS ||
      toCtx(&ctx, green) != CUDA_SUCCESS) {
    LOGW("CUDA SM limit: green context creation failed; using all %u SMs", total);
    return false;
  }
  cuCtxSetCurrent(ctx);
  LOGI("CUDA SM limit: %u of %u SMs (green context)", group.sm.smCount, total);
  *outCtx = ctx;
  *outGreen = green;
  return true;
}

}  // namespace

CudaRayTracer::~CudaRayTracer() {
  freeRuntime();
}

void CudaRayTracer::freeRuntime() {
#if defined(LUSDVIEW_HAVE_OPTIX)
  // OptiX borrows ctx_, so destroy its device context before the CUDA context.
  optixRuntime_.unload();
  optixStatus_ = "not initialized";
#endif
  if (ctx_) {
    freeScene();
    if (stream_) cuStreamDestroy(reinterpret_cast<CUstream>(stream_));
    if (hostOut_) cuMemFreeHost(hostOut_);
    if (module_) cuModuleUnload(reinterpret_cast<CUmodule>(module_));
    if (pathModule_) cuModuleUnload(reinterpret_cast<CUmodule>(pathModule_));
    for (void*& m : wfModules_) {
      if (m) cuModuleUnload(reinterpret_cast<CUmodule>(m));
      m = nullptr;
    }
    if (wfShade_) cuMemFree(static_cast<CUdeviceptr>(wfShade_));
    wfShade_ = 0;
    if (wfCutout_) cuMemFree(static_cast<CUdeviceptr>(wfCutout_));
    wfCutout_ = 0;
    if (wfGraph_) cuMemFree(static_cast<CUdeviceptr>(wfGraph_));
    wfGraph_ = 0;
    if (wfQueue_) cuMemFree(static_cast<CUdeviceptr>(wfQueue_));
    wfQueue_ = 0;
    wfQueueBytesAlloc_ = 0;
    if (wfStates_) cuMemFree(static_cast<CUdeviceptr>(wfStates_));
    wfStates_ = 0;
    wfStatesBytes_ = 0;
    if (wf2Buffer_) cuMemFree(static_cast<CUdeviceptr>(wf2Buffer_));
    wf2Buffer_ = 0;
    wf2BufferBytes_ = 0;
    if (greenCtx_) {
      using PfnGreenCtxDestroy = CUresult (*)(void*);
      if (auto destroy = reinterpret_cast<PfnGreenCtxDestroy>(CudaDriverSymbol("cuGreenCtxDestroy")))
        destroy(greenCtx_);
      greenCtx_ = nullptr;
    } else {
      cuCtxDestroy(reinterpret_cast<CUcontext>(ctx_));
    }
  }
  kernel_ = nullptr;
  module_ = nullptr;
  pathKernel_ = nullptr;
  pathModule_ = nullptr;
  stream_ = nullptr;
  hostOut_ = nullptr;
  hostOutCap_ = 0;
  ctx_ = nullptr;
}

bool CudaRayTracer::enumerateDevices(std::vector<std::string>* names,
                                     std::string* err) {
  if (names) names->clear();
  if (cuewInit(CUEW_INIT_CUDA) != CUEW_SUCCESS) {
    if (err) *err = "cuew: CUDA driver not available";
    return false;
  }
  CU_OK(cuInit(0), "cuInit");
  int count = 0;
  CU_OK(cuDeviceGetCount(&count), "cuDeviceGetCount");
  for (int i = 0; i < count; ++i) {
    CUdevice dev = 0;
    if (cuDeviceGet(&dev, i) != CUDA_SUCCESS) continue;
    char name[256] = {};
    if (cuDeviceGetName(name, sizeof(name), dev) != CUDA_SUCCESS)
      std::snprintf(name, sizeof(name), "CUDA device %d", i);
    if (names) names->push_back(std::to_string(i) + ": " + name);
  }
  if (!names || names->empty()) {
    if (err) *err = "no CUDA device";
    return false;
  }
  return true;
}

bool CudaRayTracer::selectDevice(int index, std::string* err) {
  std::vector<std::string> names;
  if (!enumerateDevices(&names, err)) return false;
  if (index < 0 || static_cast<size_t>(index) >= names.size()) {
    if (err) *err = "CUDA device index is out of range";
    return false;
  }
  if (ctx_ && index == device_) return true;
  const int previous = device_;
  const bool hadRuntime = ctx_ != nullptr;
  freeRuntime();
  device_ = index;
  if (init(err)) return true;
  freeRuntime();
  device_ = previous;
  if (hadRuntime) {
    std::string restoreError;
    if (!init(&restoreError) && err)
      *err += "; restoring previous CUDA device also failed: " + restoreError;
  }
  return false;
}

void CudaRayTracer::freeScene() {
  auto F = [](uintptr_t& p) { if (p) { cuMemFree(static_cast<CUdeviceptr>(p)); p = 0; } };
  F(dTris_); F(dNrms_); F(dCols_); F(dGeo_); F(dEmask_); F(dMat_); F(dBackMat_);
  F(dMatPbr_); F(dMatBase_);
  F(dMatLightRt_); F(dMatGraph_); F(dGeomPropDesc_); F(dGeomPropValues_); F(dMatTex_);
  F(dMatTexParam_); F(dLightParams_);
  F(dTexels_); F(dTextures_); F(dUV_); F(dUV1_); F(dInfl_); F(dFace_); F(dDomW_); F(dDomJoint_);
  F(dBlasNodes_); F(dTlasNodes_); F(dInstances_); F(dOut_); F(dAccum_);
  for (uintptr_t gas : dOptixGases_) {
    if (gas) cuMemFree(static_cast<CUdeviceptr>(gas));
  }
  dOptixGases_.clear();
  optixGasHandles_.clear();
  optixGasOutputBytes_.clear();
  optixGasBytes_ = 0;
  optixGasUpdateEnabled_ = false;
  optixRefitLogged_ = false;
  F(dOptixInstances_);
  F(dOptixIas_);
  F(dOptixSbt_);
  optixSbtMissOffset_ = 0;
  optixSbtHitOffset_ = 0;
  optixSbtHitStride_ = 0;
  optixSbtHitCount_ = 0;
  optixIasHandle_ = 0;
  optixIasBytes_ = 0;
  optixCameraProbeDone_ = false;
  F(dVolDens_); F(dVolParams_);
  F(dPointCenters_); F(dPointMajorAxes_); F(dPointNormals_);
  F(dPointRadii_); F(dPointColors_);
  F(dPointOrder_); F(dPointBvh_); F(dPointChunks_);
  F(dPointDepth_);
  numVols_ = 0;
  sceneAllLevelSetVolumes_ = true;
  numMats_ = 0;
  numLights_ = 0;
  numTextures_ = 0;
  sceneHasMaterialGraphs_ = false;
  pointCount_ = 0;
  pointChunkCount_ = 0;
  outCap_ = 0; accumCap_ = 0; pointDepthCap_ = 0;
  triCount_ = 0; nodeCount_ = 0;
  instCount_ = 0; blasNodeCount_ = 0; tlasNodeCount_ = 0;
  pointPaging_ = false;
  pointHost_.reset();
  retained_.reset();
  refitMap_ = RefitMap{};
}

bool CudaRayTracer::init(std::string* err) {
  if (ctx_) return true;
  if (cuewInit(CUEW_INIT_CUDA) != CUEW_SUCCESS) {
    if (err) *err = "cuew: CUDA driver not available";
    return false;
  }
  if (cuewInit(CUEW_INIT_NVRTC) != CUEW_SUCCESS) {
    if (err) *err = "cuew: NVRTC not available (needed for runtime kernel compile)";
    return false;
  }
  CU_OK(cuInit(0), "cuInit");
  int count = 0;
  CU_OK(cuDeviceGetCount(&count), "cuDeviceGetCount");
  if (count < 1) { if (err) *err = "no CUDA device"; return false; }
  CUdevice dev;
  if (device_ < 0 || device_ >= count) device_ = 0;
  CU_OK(cuDeviceGet(&dev, device_), "cuDeviceGet");
  device_ = dev;
  char name[256] = {0};
  cuDeviceGetName(name, sizeof(name), dev);
  deviceName_ = name;
  int major = 0, minor = 0;
  cuDeviceGetAttribute(&major, CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MAJOR, dev);
  cuDeviceGetAttribute(&minor, CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MINOR, dev);
  CUcontext ctx = nullptr;
  if (!CreateSmLimitedContext(dev, &ctx, &greenCtx_))
    CU_OK(cuCtxCreate(&ctx, 0, dev), "cuCtxCreate");
  ctx_ = ctx;
  CUstream stream = nullptr;
  CU_OK(cuStreamCreate(&stream, CU_STREAM_NON_BLOCKING), "cuStreamCreate");
  stream_ = stream;
#if defined(LUSDVIEW_HAVE_OPTIX)
  // OptiX is an optional acceleration transport. A missing/incompatible OptiX
  // runtime must never make the software CUDA BVH unavailable in AUTO mode.
  std::string optixError;
  if (optixRuntime_.attachCudaContext(ctx_, &optixError)) {
    if (!optixRuntime_.createPreviewPipeline(
            kLusdviewOptixDeviceIr, kLusdviewOptixDeviceIrSize,
            &optixError)) {
      optixStatus_ = "context available, pipeline failed: " + optixError;
    } else {
      optixStatus_ = "available (ABI " +
                     std::to_string(optixRuntime_.abiVersion()) + ")";
    }
    LOGI("CUDA device %d OptiX transport probe: %s", device_,
         optixStatus_.c_str());
  } else {
    optixStatus_ = optixError.empty() ? "unavailable" : optixError;
    LOGW("CUDA device %d OptiX transport probe: %s; software BVH remains active",
         device_, optixStatus_.c_str());
  }
#else
  optixStatus_ = "not built";
#endif

  int compileArch = major * 10 + minor;
  deviceArch_ = compileArch;
  int nvrtcMajor = 0;
  int nvrtcMinor = 0;
  if (nvrtcVersion) nvrtcVersion(&nvrtcMajor, &nvrtcMinor);
  // The CUDA driver may support a newer GPU than the separately installed
  // runtime compiler. PTX is forward-compatible, so ask NVRTC for the newest
  // virtual architecture it actually supports without exceeding the device.
  // Otherwise a machine with (for example) a new driver/GPU and an older NVRTC
  // fails compilation even though that compiler can produce valid PTX for it.
  std::vector<int> supported;
  if (nvrtcGetNumSupportedArchs && nvrtcGetSupportedArchs) {
    int countArchs = 0;
    if (nvrtcGetNumSupportedArchs(&countArchs) == NVRTC_SUCCESS &&
        countArchs > 0) {
      supported.resize(static_cast<size_t>(countArchs));
      if (nvrtcGetSupportedArchs(supported.data()) == NVRTC_SUCCESS) {
        int compatible = 0;
        for (int candidate : supported) {
          if (candidate <= compileArch) compatible = std::max(compatible, candidate);
        }
        if (compatible > 0) compileArch = compatible;
      } else {
        supported.clear();
      }
    }
  }
  // NVRTC 13.x has a severe optimizer regression for virtual architectures
  // 100 and newer on this kernel (>90 s and >1 GiB versus ~4 s for compute_90).
  // The kernel uses no architecture-specific features, and PTX is explicitly
  // forward-compatible, so retain optimized code while this compiler release is
  // in use by targeting the newest pre-regression architecture it advertises.
  if (nvrtcMajor == 13 && compileArch >= 100 &&
      std::find(supported.begin(), supported.end(), 90) != supported.end()) {
    compileArch = 90;
  }
  compileArch_ = compileArch;

  const std::string cacheDirectory =
      cacheDirectory_.empty() ? DefaultCudaCacheDirectory() : cacheDirectory_;
  // Per stage: a validated cache hit, else NVRTC; the PTX JIT runs inside
  // cuModuleLoadData. Stages run on their own threads (context made current
  // on each), so the slowest stage sets the start-up time.
  struct StageResult {
    std::string cachePath, ptx, cubin, log;
    CUmodule module = nullptr;
    CUfunction function = nullptr;
    bool cached = false, ok = false;
  };
  StageResult results[kKernelStageCount];
  auto runStage = [&](int i) {
    StageResult& r = results[i];
    const auto stageStart = std::chrono::steady_clock::now();
    auto stageLog = [&](const char* what) {
      if (std::getenv("LUSDVIEW_CUDA_STAGE_LOG"))
        LOGI("CUDA kernel stage %s: %s at %.1f s", StageAt(i).name, what,
             std::chrono::duration<double>(std::chrono::steady_clock::now() - stageStart).count());
    };
    stageLog("start");
    cuCtxSetCurrent(reinterpret_cast<CUcontext>(ctx_));
    r.cachePath = cacheDirectory.empty()
        ? std::string()
        : JoinCachePath(cacheDirectory,
                        CacheKey(nvrtcMajor, nvrtcMinor, compileArch,
                                 StageAt(i).name));
    const std::string cubinPath =
        r.cachePath.empty() ? std::string()
                            : r.cachePath + ".sm" + std::to_string(deviceArch_) + ".cubin";
    auto load = [&]() -> bool {
      // SASS from nvJitLink (cached next to the PTX), else the driver JIT.
      if (r.cubin.empty() && !(!cubinPath.empty() && ReadCacheFile(cubinPath, &r.cubin)))
        LinkPtxToCubin(r.ptx, deviceArch_, &r.cubin);
      stageLog(r.cubin.empty() ? "no SASS (driver JIT)" : "SASS ready");
      if (!r.cubin.empty() &&
          cuModuleLoadData(&r.module, r.cubin.data()) != CUDA_SUCCESS) {
        r.module = nullptr;
        r.cubin.clear();
        if (!cubinPath.empty()) std::remove(cubinPath.c_str());
      }
      if (!r.module && cuModuleLoadData(&r.module, r.ptx.c_str()) != CUDA_SUCCESS) {
        r.module = nullptr;
        return false;
      }
      if (cuModuleGetFunction(&r.function, r.module, StageAt(i).entry) !=
          CUDA_SUCCESS) {
        cuModuleUnload(r.module);
        r.module = nullptr;
        return false;
      }
      return true;
    };
    if (!r.cachePath.empty() && ReadCacheFile(r.cachePath, &r.ptx)) {
      stageLog("PTX cache read");
      if (load()) { r.cached = r.ok = true; stageLog("loaded"); return; }
      r.ptx.clear();
      std::remove(r.cachePath.c_str());
    }
    if (!CompileKernelStage(kKernelSrc, "trace.cu", compileArch,
                            StageAt(i), &r.ptx, &r.log)) return;
    stageLog("NVRTC done");
    r.ok = load();
    stageLog("loaded");
    if (!r.ok) r.log = "CUDA compiled PTX failed module validation";
  };
  LOGI("CUDA kernel: NVRTC %d.%d, compute_%d, %d stage programs", nvrtcMajor,
       nvrtcMinor, compileArch, ActiveKernelStages());
  const auto started = std::chrono::steady_clock::now();
  {
    std::vector<std::thread> workers;
    for (int i = 1; i < ActiveKernelStages(); ++i) workers.emplace_back(runStage, i);
    runStage(0);
    for (auto& w : workers) w.join();
  }
  cuCtxSetCurrent(reinterpret_cast<CUcontext>(ctx_));
  for (int i = 0; i < ActiveKernelStages(); ++i) {
    if (!results[i].ok) {
      for (auto& r : results) if (r.module) cuModuleUnload(r.module);
      if (err) *err = std::string("CUDA kernel stage '") +
                      StageAt(i).name + "' failed:\n" + results[i].log;
      freeRuntime();
      return false;
    }
  }
  module_ = results[0].module;
  kernel_ = results[0].function;
  pathModule_ = results[1].module;
  pathKernel_ = results[1].function;
  for (int k = 0; k < kWfPhaseCount; ++k) {
    wfModules_[k] = results[kWfPhaseStage + k].module;
    wfKernels_[k] = results[kWfPhaseStage + k].function;
  }
  bindWavefront();
  bindWf2();
  kernelGeneration_ = 1;
  for (int i = 0; i < ActiveKernelStages(); ++i) {
    const StageResult& r = results[i];
    if (r.cached) {
      LOGI("CUDA kernel stage %s: cache hit %s", StageAt(i).name,
           r.cachePath.c_str());
      continue;
    }
    std::string warning;
    if (!r.cachePath.empty() && !WriteCacheFile(r.cachePath, r.ptx, &warning))
      LOGW("CUDA kernel cache write skipped: %s", warning.c_str());
  }
  for (int i = 0; i < ActiveKernelStages(); ++i) {
    const StageResult& r = results[i];
    std::string warning;
    const std::string cubinPath =
        r.cachePath + ".sm" + std::to_string(deviceArch_) + ".cubin";
    if (!r.cachePath.empty() && !r.cubin.empty() && !ReadableFile(cubinPath) &&
        !WriteCacheFile(cubinPath, r.cubin, &warning))
      LOGW("CUDA kernel cache write skipped: %s", warning.c_str());
  }
  LOGI("CUDA kernel SASS: %s", results[0].cubin.empty() ? "driver JIT" : "nvJitLink");
  LOGI("CUDA kernel stages ready in %.1f s",
       std::chrono::duration<double>(std::chrono::steady_clock::now() - started)
           .count());
  return true;
}

void CudaRayTracer::bindWf2() {
  wf2Ready_ = false;
  wf2StateWords_ = 0;
  for (auto& f : wf2Kernels_) f = nullptr;
  for (auto& v : wf2Vars_) v = 0;
  for (auto& v : wf2SceneVars_) v = 0;
  if (!pathModule_ || !Wf2Enabled()) return;
  // init: path program; the others: their own programs.
  void* modules[kWf2Kernels] = {pathModule_,   wfModules_[0], wfModules_[1], wfModules_[2],
                                wfModules_[3], wfModules_[4], wfModules_[5]};
  static const char* const kNames[kWf2Kernels] = {
      "pt_wf2_init",           "pt_wf2_intersect", "pt_wf2_shade", "pt_wf2_shadow",
      "pt_wf2_intersect_lean", "pt_wf2_shadow",    "pt_wf2_regen"};
  for (int k = 0; k < kWf2Kernels; ++k) {
    CUmodule module = reinterpret_cast<CUmodule>(modules[k]);
    CUfunction f = nullptr;
    CUdeviceptr var = 0, scene = 0;
    size_t size = 0, sceneSize = 0;
    if (!module || cuModuleGetFunction(&f, module, kNames[k]) != CUDA_SUCCESS ||
        cuModuleGetGlobal(&var, &size, module, "luWf2") != CUDA_SUCCESS ||
        size != sizeof(Wf2Desc) ||
        cuModuleGetGlobal(&scene, &sceneSize, module, "luPtScene") != CUDA_SUCCESS)
      return;
    unsigned words = 0;
    CUdeviceptr wordsVar = 0;
    if (cuModuleGetGlobal(&wordsVar, &size, module, "luWf2StateWords") != CUDA_SUCCESS ||
        cuMemcpyDtoH(&words, wordsVar, sizeof(words)) != CUDA_SUCCESS || words == 0 ||
        (k > 0 && words != wf2StateWords_))
      return;
    wf2StateWords_ = words;
    wf2Kernels_[k] = f;
    wf2Vars_[k] = static_cast<uint64_t>(var);
    wf2SceneVars_[k] = static_cast<uint64_t>(scene);
    wf2SceneBytes_ = sceneSize;
  }
  CUfunction compact = nullptr;
  if (cuModuleGetFunction(&compact, reinterpret_cast<CUmodule>(wfModules_[3]),
                          "pt_wf2_compact") != CUDA_SUCCESS)
    return;
  wf2Compact_ = compact;
  // The drain threshold: as many paths as pt_wf2_drain keeps resident on
  // the GPU (its occupancy times the SMs in use).
  CUfunction drain = nullptr;
  if (cuModuleGetFunction(&drain, reinterpret_cast<CUmodule>(pathModule_), "pt_wf2_drain") !=
      CUDA_SUCCESS)
    return;
  wf2Drain_ = drain;
  int blocksPerSm = 0, sms = 0;
  CUdevice dev = 0;
  if (cuOccupancyMaxActiveBlocksPerMultiprocessor(&blocksPerSm, drain, 64, 0) != CUDA_SUCCESS ||
      cuCtxGetDevice(&dev) != CUDA_SUCCESS ||
      cuDeviceGetAttribute(&sms, CU_DEVICE_ATTRIBUTE_MULTIPROCESSOR_COUNT, dev) != CUDA_SUCCESS)
    return;
  if (const unsigned limited = RequestedSmCount(static_cast<unsigned>(sms)))
    sms = static_cast<int>(limited);
  wf2DrainThreads_ = static_cast<unsigned>(std::max(blocksPerSm, 1) * std::max(sms, 1) * 64);
  LOGI("CUDA WF2 drain at <= %u live paths (%d blocks/SM x %d SMs)", wf2DrainThreads_,
       blocksPerSm, sms);
  wf2Ready_ = true;
  LOGI("CUDA path tracing: queue-driven wavefront (%u B path state)", wf2StateWords_ * 4u);
}

// One launch's samples (cam.sampleBatch[0] per pixel) through the pt_wf2_*
// kernels. pt_wf2_init starts every pixel; then each iteration builds a
// kernel's queue from the slots' kind words (pt_wf2_compact, slot order)
// right before the kernel: intersect (lean, full) -> shade -> shadow ->
// regen. The host reads the intersect queues' sizes each iteration: none
// left ends the launch, few enough goes to pt_wf2_drain.
bool CudaRayTracer::launchWf2(int w, int h, void** args, std::string* err) {
  CUstream stream = reinterpret_cast<CUstream>(stream_);
  const int tilesX = (w + 7) / 8, tilesY = (h + 7) / 8;
  const size_t cap = static_cast<size_t>(tilesX) * static_cast<size_t>(tilesY) * 64u;
  auto ok = [&](CUresult r, const char* what) {
    if (r == CUDA_SUCCESS) return true;
    if (err) *err = std::string("CUDA wavefront (wf2): ") + what + " failed";
    return false;
  };
  // state | records | samples | kinds | queues (lean, full, shade, dead: a
  // slot each; shadow: two records per path) | counters
  const size_t stateBytes = cap * wf2StateWords_ * 4;
  const size_t recBytes = cap * 2 * 12 * 4;
  const size_t slotBytes = cap * 4;
  enum { kLean, kFull, kShade, kShadow, kDead, kCounters };
  const size_t need = stateBytes + recBytes + 2 * slotBytes + 6 * slotBytes + kCounters * 4;
  if (wf2BufferBytes_ < need) {
    if (wf2Buffer_) cuMemFree(static_cast<CUdeviceptr>(wf2Buffer_));
    wf2Buffer_ = 0;
    wf2BufferBytes_ = 0;
    CUdeviceptr p = 0;
    if (!ok(cuMemAlloc(&p, need), "allocation")) return false;
    wf2Buffer_ = static_cast<uint64_t>(p);
    wf2BufferBytes_ = need;
  }
  const uint64_t state = wf2Buffer_, rec = state + stateBytes, sample = rec + recBytes,
                 kind = sample + slotBytes, q0 = kind + slotBytes;
  const uint64_t queue[kCounters] = {q0, q0 + slotBytes, q0 + 2 * slotBytes,
                                     q0 + 3 * slotBytes /* 2 slots */, q0 + 5 * slotBytes};
  const uint64_t counts = q0 + 6 * slotBytes;
  auto count = [&](int i) { return counts + 4u * static_cast<uint64_t>(i); };
  static Wf2Desc desc;  // static: the copies below are asynchronous
  desc.state = state; desc.rec = rec; desc.sample = sample; desc.kind = kind;
  desc.qLean = queue[kLean]; desc.qFull = queue[kFull]; desc.qShade = queue[kShade];
  desc.qShadow = queue[kShadow]; desc.qDead = queue[kDead];
  desc.leanCount = count(kLean); desc.fullCount = count(kFull); desc.shadeCount = count(kShade);
  desc.shadowCount = count(kShadow); desc.deadCount = count(kDead);
  desc.cap = static_cast<unsigned>(cap);
  desc.leanOk = sceneMaybeCutouts_ ? 0 : 1;
  desc.tilesX = tilesX;
  desc.pad = 0;
  for (uint64_t var : wf2Vars_)
    if (!ok(cuMemcpyHtoDAsync(static_cast<CUdeviceptr>(var), &desc, sizeof(Wf2Desc), stream),
            "bind"))
      return false;
  const unsigned gx = static_cast<unsigned>(tilesX), gy = static_cast<unsigned>(tilesY);
  const unsigned blocks1d = static_cast<unsigned>((cap + 63) / 64);
  auto launch1d = [&](int k, unsigned blocks, const char* what) {
    return ok(cuLaunchKernel(reinterpret_cast<CUfunction>(wf2Kernels_[k]), blocks, 1, 1, 64, 1, 1,
                             0, stream, args, nullptr),
              what);
  };
  auto reset = [&](int first, int n) {
    return ok(cuMemsetD32Async(static_cast<CUdeviceptr>(count(first)), 0, n, stream), "reset");
  };
  // pt_wf2_compact over n words: the matching slots to queue q.
  auto compact = [&](uint64_t words, unsigned mask, unsigned want, size_t n, int q) {
    CUdeviceptr wordsPtr = static_cast<CUdeviceptr>(words), qPtr = queue[q], countPtr = count(q);
    unsigned count32 = static_cast<unsigned>(n);
    void* params[] = {&wordsPtr, &mask, &want, &count32, &qPtr, &countPtr};
    return ok(cuLaunchKernel(reinterpret_cast<CUfunction>(wf2Compact_),
                             static_cast<unsigned>((n + 255) / 256), 1, 1, 256, 1, 1, 0, stream,
                             params, nullptr),
              "compact");
  };
  constexpr unsigned kAll = ~0u, kNone = 0, kKindLean = 1, kKindFull = 2, kKindShade = 3,
                     kKindDead = 4;
  constexpr unsigned kRecEmit = 1u << 28, kRecVisible = 1u << 29;  // LU_WF2_REC_*
  const uint64_t recFlags = rec + 7u * 2u * cap * 4u;  // record word 7 of each of the 2*cap
  // The shadow program without cutout evaluation when the scene has none.
  const int shadowKernel = sceneMaybeCutouts_ ? 3 : 5;
  auto regen = [&]() {
    return reset(kDead, 1) && compact(kind, kAll, kKindDead, cap, kDead) &&
           launch1d(6, blocks1d, "regen");
  };
  auto intersectQueues = [&]() {
    return reset(kLean, 2) && compact(kind, kAll, kKindLean, cap, kLean) &&
           compact(kind, kAll, kKindFull, cap, kFull);
  };
  (void)kNone;
  // Kinds and record flags start clear: slots past the image's edge (whole
  // tiles) are never written, and pt_wf2_compact scans every slot.
  if (!ok(cuMemsetD32Async(static_cast<CUdeviceptr>(kind), 0, cap, stream), "reset") ||
      !ok(cuMemsetD32Async(static_cast<CUdeviceptr>(recFlags), 0, 2 * cap, stream), "reset") ||
      !reset(0, kCounters) ||
      !ok(cuLaunchKernel(reinterpret_cast<CUfunction>(wf2Kernels_[0]), gx, gy, 1, 8, 8, 1, 0,
                         stream, args, nullptr),
          "init") ||
      !regen() ||  // pixels whose first sample ended at once
      !intersectQueues())
    return false;
  unsigned live[2] = {};
  for (int iteration = 0; iteration < (1 << 20); ++iteration) {
    if (!ok(cuMemcpyDtoHAsync(live, static_cast<CUdeviceptr>(count(kLean)), sizeof(live), stream),
            "count") ||
        !ok(cuStreamSynchronize(stream), "sync"))
      return false;
    const unsigned n = live[0] + live[1];
    if (n == 0) break;
    if (n <= wf2DrainThreads_) {
      if (!ok(cuLaunchKernel(reinterpret_cast<CUfunction>(wf2Drain_), (n + 63) / 64, 1, 1, 64, 1,
                             1, 0, stream, args, nullptr),
              "drain"))
        return false;
      break;
    }
    if ((live[0] && !launch1d(4, (live[0] + 63) / 64, "intersect lean")) ||
        (live[1] && !launch1d(1, (live[1] + 63) / 64, "intersect")) ||
        !reset(kShade, 2) || !compact(kind, kAll, kKindShade, cap, kShade) ||
        !launch1d(2, blocks1d, "shade") ||
        !compact(recFlags, kRecEmit | kRecVisible, kRecEmit, 2 * cap, kShadow) ||
        !launch1d(shadowKernel, 2 * blocks1d, "shadow") || !regen() || !intersectQueues())
      return false;
  }
  return true;
}

void CudaRayTracer::bindWavefront() {
  wfFinish_ = nullptr;
  wfReady_ = false;
  wfStateBytes_ = wfShadeBytes_ = 0;
  for (auto& v : wfStatesVars_) v = 0;
  for (auto& v : wfShadeVars_) v = 0;
  for (auto& v : wfCutoutVars_) v = 0;
  for (auto& v : wfGraphVars_) v = 0;
  for (auto& v : wfQueueVars_) v = 0;
  for (auto& v : wfTileVars_) v = 0;
  wfCompact_ = nullptr;
  wfShadowEnv_ = nullptr;
  wfEvalEnv_ = nullptr;
  wfEvalBsdf_ = nullptr;
  wfMiss_ = nullptr;
  wfShadowSplatLight_ = nullptr;
  wfShadowSplatEnv_ = nullptr;
  wfCutoutKernel_ = nullptr;
  wfAliveVar_ = 0;
  if (!pathModule_) return;
  size_t size = 0;
  auto global = [&](void* module, const char* name, uint64_t* out) {
    CUdeviceptr p = 0;
    if (cuModuleGetGlobal(&p, &size, reinterpret_cast<CUmodule>(module), name) !=
        CUDA_SUCCESS)
      return false;
    *out = static_cast<uint64_t>(p);
    return true;
  };
  auto u32 = [&](void* module, const char* name, unsigned* out) {
    uint64_t p = 0;
    return global(module, name, &p) &&
           cuMemcpyDtoH(out, static_cast<CUdeviceptr>(p), sizeof(*out)) == CUDA_SUCCESS &&
           *out != 0;
  };
  CUfunction finish = static_cast<CUfunction>(wfKernels_[kWfFinishPhase]);
  if (!finish ||
      !global(pathModule_, "luWfStates", &wfStatesVars_[0]) ||
      !global(pathModule_, "luWfTile", &wfTileVars_[0]) ||
      !u32(pathModule_, "luWfStateBytes", &wfStateBytes_) ||
      !u32(pathModule_, "luWfShadeBytes", &wfShadeBytes_) ||
      !u32(pathModule_, "luWfCutoutBytes", &wfCutoutBytes_) ||
      !u32(pathModule_, "luWfGraphBytes", &wfGraphBytes_))
    return;
  for (int k = 0; k < kWfPhaseCount; ++k) {
    unsigned stateBytes = 0, shadeBytes = 0;
    if (!wfModules_[k] || !wfKernels_[k] ||
        !global(wfModules_[k], "luWfStates", &wfStatesVars_[k + 1]) ||
        !global(wfModules_[k], "luWfShade", &wfShadeVars_[k]) ||
        !global(wfModules_[k], "luWfCutout", &wfCutoutVars_[k]) ||
        !global(wfModules_[k], "luWfGraph", &wfGraphVars_[k]) ||
        !global(wfModules_[k], "luWfQ", &wfQueueVars_[k]) ||
        !global(wfModules_[k], "luWfTile", &wfTileVars_[k + 1]) ||
        !u32(wfModules_[k], "luWfStateBytes", &stateBytes) ||
        !u32(wfModules_[k], "luWfShadeBytes", &shadeBytes) ||
        stateBytes != wfStateBytes_ || shadeBytes != wfShadeBytes_)
      return;
  }
  if (!global(wfModules_[kWfBsdfPhase], "luWfAlive", &wfAliveVar_) ||
      !global(wfModules_[0], "luWfGraphs", &wfGraphsVar_))
    return;
  CUfunction compact = nullptr;
  // From the bsdf program: its stage-5 pass also counts live paths (luWfAlive).
  if (cuModuleGetFunction(&compact, reinterpret_cast<CUmodule>(wfModules_[kWfBsdfPhase]),
                          "pt_wf_compact") !=
      CUDA_SUCCESS)
    return;
  wfCompact_ = compact;
  CUfunction shadowEnv = nullptr;
  if (cuModuleGetFunction(&shadowEnv, reinterpret_cast<CUmodule>(wfModules_[kWfShadowPhase]),
                          "pt_wf_shadow_env") != CUDA_SUCCESS)
    return;
  wfShadowEnv_ = shadowEnv;
  CUfunction evalEnv = nullptr, evalBsdf = nullptr;
  CUmodule evalModule = reinterpret_cast<CUmodule>(wfModules_[kWfEvalPhase]);
  if (cuModuleGetFunction(&evalEnv, evalModule, "pt_wf_eval_env") != CUDA_SUCCESS ||
      cuModuleGetFunction(&evalBsdf, evalModule, "pt_wf_eval_bsdf") != CUDA_SUCCESS)
    return;
  wfEvalEnv_ = evalEnv;
  wfEvalBsdf_ = evalBsdf;
  CUfunction miss = nullptr;
  if (cuModuleGetFunction(&miss, reinterpret_cast<CUmodule>(wfModules_[3]), "pt_wf_miss") !=
      CUDA_SUCCESS)
    return;
  wfMiss_ = miss;
  CUfunction splatLight = nullptr, splatEnv = nullptr;
  CUmodule splatModule = reinterpret_cast<CUmodule>(wfModules_[kWfSplatPhase]);
  if (cuModuleGetFunction(&splatLight, splatModule, "pt_wf_shadow_splat_light") != CUDA_SUCCESS ||
      cuModuleGetFunction(&splatEnv, splatModule, "pt_wf_shadow_splat_env") != CUDA_SUCCESS)
    return;
  wfShadowSplatLight_ = splatLight;
  wfShadowSplatEnv_ = splatEnv;
  wfCutoutKernel_ = wfKernels_[kWfCutoutPhase];
  wfFinish_ = finish;
  wfReady_ = true;
}

// One path-traced sample as a wavefront: trace() starts every path into the
// state buffer; each iteration then launches the path step phases
// (pt_wf_intersect, pt_wf_material, pt_wf_graph_{math,tex,noise} for scenes
// with material graphs, pt_wf_light, pt_wf_env, pt_wf_bsdf, then pt_wf_cutout
// when graph cutouts can defer: separate programs) until no
// path is live; pt_wf_finish accumulates. LUSDVIEW_CUDA_WAVEFRONT=1.
// The wavefront runs tile by tile so its per-path buffers (path state, shade
// input, cutout and graph records: ~5 KB a pixel) stay bounded:
// LUSDVIEW_CUDA_WF_TILE=<n> pixels a side (default 512).
bool CudaRayTracer::launchWavefront(unsigned gx, unsigned gy, int w, int h, void** args,
                                    std::string* err) {
  (void)gx;
  (void)gy;
  static const int tileSide = [] {
    const char* v = std::getenv("LUSDVIEW_CUDA_WF_TILE");
    const int n = v ? std::atoi(v) : 512;
    return n >= 8 ? n : 512;
  }();
  for (int y0 = 0; y0 < h; y0 += tileSide)
    for (int x0 = 0; x0 < w; x0 += tileSide)
      if (!launchWavefrontTile(w, h, x0, y0, std::min(tileSide, w - x0),
                               std::min(tileSide, h - y0), args, err))
        return false;
  return true;
}

bool CudaRayTracer::launchWavefrontTile(int w, int h, int x0, int y0, int tw, int th,
                                        void** args, std::string* err) {
  CUstream stream = reinterpret_cast<CUstream>(stream_);
  const unsigned gx = static_cast<unsigned>((tw + 7) / 8), gy = static_cast<unsigned>((th + 7) / 8);
  const size_t pixels = static_cast<size_t>(gx) * 8 * gy * 8;
  static bool logged = false;
  if (!logged) {
    logged = true;
    std::fprintf(stderr,
                 "[lusdview] CUDA wavefront path tracing (%u B path state, %u B shade input)\n",
                 wfStateBytes_, wfShadeBytes_);
  }
  auto grow = [&](uint64_t* buffer, size_t* have, size_t need) {
    if (*have >= need) return true;
    if (*buffer) cuMemFree(static_cast<CUdeviceptr>(*buffer));
    *buffer = 0;
    *have = 0;
    CUdeviceptr p = 0;
    if (cuMemAlloc(&p, need) != CUDA_SUCCESS) return false;
    *buffer = static_cast<uint64_t>(p);
    *have = need;
    return true;
  };
  if (!grow(&wfStates_, &wfStatesBytes_, pixels * wfStateBytes_) ||
      !grow(&wfShade_, &wfShadeBytesAlloc_, pixels * wfShadeBytes_) ||
      !grow(&wfCutout_, &wfCutoutBytesAlloc_, pixels * wfCutoutBytes_) ||
      !grow(&wfGraph_, &wfGraphBytesAlloc_, pixels * wfGraphBytes_) ||
      !grow(&wfQueue_, &wfQueueBytesAlloc_,
            (kWfQueueStages * pixels + kWfQueueStages + kWfWarnKinds) * 4)) {
    if (err) *err = "CUDA wavefront buffer allocation failed";
    return false;
  }
  const CUdeviceptr states = static_cast<CUdeviceptr>(wfStates_);
  const CUdeviceptr shade = static_cast<CUdeviceptr>(wfShade_);
  const CUdeviceptr aliveVar = static_cast<CUdeviceptr>(wfAliveVar_);
  unsigned zero = 0, alive = 0;
  auto ok = [&](CUresult r, const char* what) {
    if (r == CUDA_SUCCESS) return true;
    if (err) *err = std::string("CUDA wavefront: ") + what + " failed";
    return false;
  };
  auto launch = [&](void* fn, const char* what) {
    return ok(cuLaunchKernel(reinterpret_cast<CUfunction>(fn), gx, gy, 1, 8, 8, 1, 0, stream,
                             args, nullptr),
              what);
  };
  for (uint64_t var : wfStatesVars_)
    if (!ok(cuMemcpyHtoDAsync(static_cast<CUdeviceptr>(var), &states, sizeof(states), stream),
            "bind"))
      return false;
  static int tile[4];  // LuWfTile; static: the async copies read it later
  tile[0] = x0; tile[1] = y0; tile[2] = tw; tile[3] = th;
  for (uint64_t var : wfTileVars_)
    if (!ok(cuMemcpyHtoDAsync(static_cast<CUdeviceptr>(var), tile, sizeof(tile), stream),
            "bind"))
      return false;
  for (uint64_t var : wfShadeVars_)
    if (!ok(cuMemcpyHtoDAsync(static_cast<CUdeviceptr>(var), &shade, sizeof(shade), stream),
            "bind"))
      return false;
  // Graph-cutout decisions (see PtCutout): bound in every phase program,
  // cleared per sample.
  const CUdeviceptr cutout = static_cast<CUdeviceptr>(wfCutout_);
  for (uint64_t var : wfCutoutVars_)
    if (!ok(cuMemcpyHtoDAsync(static_cast<CUdeviceptr>(var), &cutout, sizeof(cutout), stream),
            "bind"))
      return false;
  if (!ok(cuMemsetD8Async(cutout, 0, pixels * wfCutoutBytes_, stream), "clear")) return false;
  // Deferred MaterialX graph calls of the material phase (see PtGraphRec).
  const CUdeviceptr graph = static_cast<CUdeviceptr>(wfGraph_);
  for (uint64_t var : wfGraphVars_)
    if (!ok(cuMemcpyHtoDAsync(static_cast<CUdeviceptr>(var), &graph, sizeof(graph), stream),
            "bind"))
      return false;
  if (!ok(cuMemsetD8Async(graph, 0, pixels * wfGraphBytes_, stream), "clear")) return false;
  // Stage queues (see LuWfQueue); LUSDVIEW_CUDA_WF_COMPACT=0 leaves them
  // unbound, and every phase runs over the whole launch grid.
  static const bool compactEnv = [] {
    const char* v = std::getenv("LUSDVIEW_CUDA_WF_COMPACT");
    return !v || std::atoi(v) != 0;
  }();
  // LUSDVIEW_CUDA_WF_COMPACT_MASK=<hex>: compact only the stages whose bit is
  // set (debugging: bisects a compaction-dependent difference).
  static const long compactMask = [] {
    const char* v = std::getenv("LUSDVIEW_CUDA_WF_COMPACT_MASK");
    return v ? std::strtol(v, nullptr, 16) : -1L;
  }();
  const bool compactOn = compactEnv;
  struct QueueDesc { uint64_t items, count, warn; unsigned cap, pad; } qd{};
  const CUdeviceptr warnings = static_cast<CUdeviceptr>(wfQueue_) +
                               (kWfQueueStages * pixels + kWfQueueStages) * 4;
  qd.warn = static_cast<uint64_t>(warnings);
  if (!ok(cuMemsetD32Async(warnings, 0, kWfWarnKinds, stream), "clear")) return false;
  const CUdeviceptr counts = static_cast<CUdeviceptr>(wfQueue_) + kWfQueueStages * pixels * 4;
  if (compactOn) {
    qd.items = wfQueue_;
    qd.count = static_cast<uint64_t>(counts);
    qd.cap = static_cast<unsigned>(pixels);
  }
  for (uint64_t var : wfQueueVars_)
    if (!ok(cuMemcpyHtoDAsync(static_cast<CUdeviceptr>(var), &qd, sizeof(qd), stream), "bind"))
      return false;
  int qw = w, qh = h;
  auto compactStage = [&](int stage) {
    if (!compactOn) return true;
    if (compactMask >= 0 && !((compactMask >> stage) & 1))
      return ok(cuMemsetD32Async(counts + stage * 4, 0xffffffffu, 1, stream), "reset");
    int countAlive = stage == 5 ? 1 : 0;
    void* cargs[] = {&qw, &qh, &stage, &countAlive};
    // A stage can be compacted twice in one iteration (stage 0: pt_wf_splat,
    // then pt_wf_intersect): start its list over.
    return ok(cuMemsetD32Async(counts + stage * 4, 0, 1, stream), "reset") &&
           ok(cuLaunchKernel(reinterpret_cast<CUfunction>(wfCompact_), gx, gy, 1, 8, 8, 1, 0,
                             stream, cargs, nullptr),
              "compact");
  };
  // Without graph-driven mask cutouts nothing can defer: skip the per-step state
  // commit in pt_wf_intersect and the pt_wf_cutout launches.
  static int graphs = 0;
  graphs = sceneHasGraphCutouts_ ? 1 : 0;
  if (!ok(cuMemcpyHtoDAsync(static_cast<CUdeviceptr>(wfGraphsVar_), &graphs, sizeof(graphs),
                            stream),
          "bind"))
    return false;
  if (!launch(pathKernel_, "start")) return false;
  // The graph op-family programs: a call alternating families advances one
  // family run per launch, so they cycle a few times per iteration.
  auto launchGraph = [&]() {
    if (!compactStage(9)) return false;
    for (int round = 0; round < 3; ++round)
      for (int k : kWfGraphPhases)
        if (!launch(wfKernels_[k], "graph")) return false;
    return true;
  };
  // The live count (pt_wf_bsdf) is read back every other iteration; an
  // iteration with no live path costs one empty grid per phase.
  // Splat scenes trace splats in their own program (pt_wf_splat).
  const bool splats = pointCount_ < 0 && pointChunkCount_ > 0;
  for (int iteration = 0; iteration < 65536; ++iteration) {
    const bool check = (iteration & 1) == 0;
    if (check && iteration > 0) {
      if (!ok(cuMemcpyDtoHAsync(&alive, aliveVar, sizeof(alive), stream), "count") ||
          !ok(cuStreamSynchronize(stream), "sync"))
        return false;
      if (alive == 0) break;
    }
    if (!ok(cuMemcpyHtoDAsync(aliveVar, &zero, sizeof(zero), stream), "reset") ||
        (compactOn && !ok(cuMemsetD32Async(counts, 0, kWfQueueStages, stream), "reset")) ||
        (splats && (!compactStage(0) || !launch(wfKernels_[kWfSplatPhase], "splat"))) ||
        !compactStage(0) || !launch(wfKernels_[0], "intersect") ||
        !compactStage(17) || !launch(wfKernels_[kWfArrivePhase], "arrive") ||
        !compactStage(16) || !launch(wfMiss_, "miss") ||
        !compactStage(1) || !launch(wfKernels_[1], "material") ||
        (sceneHasMaterialGraphs_ && !launchGraph()) ||
        !compactStage(2) || !launch(wfKernels_[2], "light") ||
        !compactStage(13) || !launch(wfKernels_[kWfEvalPhase], "light eval") ||
        !compactStage(11) || !launch(wfKernels_[kWfShadowPhase], "light shadow") ||
        (splats && (!compactStage(19) || !launch(wfShadowSplatLight_, "light shadow splat"))) ||
        !compactStage(7) || !launch(wfKernels_[3], "env") ||
        !compactStage(14) || !launch(wfEvalEnv_, "env eval") ||
        !compactStage(12) || !launch(wfShadowEnv_, "env shadow") ||
        (splats && (!compactStage(20) || !launch(wfShadowSplatEnv_, "env shadow splat"))) ||
        !compactStage(5) || !launch(wfKernels_[4], "bsdf") ||
        !compactStage(15) || !launch(wfEvalBsdf_, "bsdf eval") ||
        (graphs && !launch(wfCutoutKernel_, "cutout")))
      return false;
  }
  CUdeviceptr none = 0;
  unsigned warned[kWfWarnKinds] = {};
  if (!launch(numVols_ > 0 ? wfKernels_[kWfFinishVolPhase] : wfFinish_, "finish") ||
      !ok(cuMemcpyHtoDAsync(static_cast<CUdeviceptr>(wfStatesVars_[0]), &none, sizeof(none),
                            stream),
          "unbind") ||
      !ok(cuMemcpyDtoHAsync(warned, warnings, sizeof(warned), stream), "warnings") ||
      !ok(cuStreamSynchronize(stream), "sync"))
    return false;
  // The wavefront's fallbacks, once per kind (LU_WF_WARN_* in the kernel).
  static const char* const kWarnText[kWfWarnKinds] = {
      "MaterialX graph call slots full: some graph inputs evaluated as 0",
      "MaterialX graph rounds capped: some graph inputs evaluated as 0",
      "graph cutout decision list full: some cutouts treated as opaque"};
  for (int k = 0; k < kWfWarnKinds; ++k)
    if (warned[k] && !wfWarned_[k]) {
      wfWarned_[k] = true;
      LOGW("CUDA wavefront: %s (%u paths in this sample)", kWarnText[k], warned[k]);
    }
  return true;
}

bool CudaRayTracer::reloadKernel(const std::string& sourcePath,
                                 std::string* err) {
  if (!ctx_ || !module_ || compileArch_ <= 0) {
    if (err) *err = "CUDA runtime must be initialized before kernel reload";
    return false;
  }
  std::string source;
  if (!ReadCacheFile(sourcePath, &source)) {
    if (err) *err = "cannot read CUDA kernel source: " + sourcePath;
    return false;
  }
  NormalizeKernelSource(&source);
  cuCtxSetCurrent(reinterpret_cast<CUcontext>(ctx_));
  const auto started = std::chrono::steady_clock::now();
  CUmodule modules[kKernelStageCount] = {};
  CUfunction functions[kKernelStageCount] = {};
  for (int i = 0; i < ActiveKernelStages(); ++i) {
    std::string ptx, log;
    bool ok = CompileKernelStage(source.c_str(), sourcePath.c_str(),
                                 compileArch_, StageAt(i), &ptx, &log);
    std::string cubin;
    LinkPtxToCubin(ptx, deviceArch_, &cubin);
    if (ok && cuModuleLoadData(&modules[i], cubin.empty() ? static_cast<const void*>(ptx.c_str())
                                                          : static_cast<const void*>(cubin.data())) !=
                  CUDA_SUCCESS) {
      modules[i] = nullptr; ok = false; log = "CUDA driver rejected live-compiled PTX";
    }
    if (ok && cuModuleGetFunction(&functions[i], modules[i], StageAt(i).entry) !=
                  CUDA_SUCCESS) {
      ok = false; log = std::string("live CUDA module has no ") + StageAt(i).entry;
    }
    if (!ok) {
      for (auto* m : modules) if (m) cuModuleUnload(m);
      if (err) *err = std::string("NVRTC live compile failed (") +
                      StageAt(i).name + "):\n" + log;
      return false;
    }
  }
  if (cuCtxSynchronize() != CUDA_SUCCESS) {
    for (auto* m : modules) if (m) cuModuleUnload(m);
    if (err) *err = "CUDA synchronization failed before kernel swap";
    return false;
  }
  if (pathModule_) cuModuleUnload(reinterpret_cast<CUmodule>(pathModule_));
  pathModule_ = modules[1];
  pathKernel_ = functions[1];
  for (int k = 0; k < kWfPhaseCount; ++k) {
    if (wfModules_[k]) cuModuleUnload(reinterpret_cast<CUmodule>(wfModules_[k]));
    wfModules_[k] = modules[kWfPhaseStage + k];
    wfKernels_[k] = functions[kWfPhaseStage + k];
  }
  bindWavefront();
  bindWf2();
  CUmodule replacement = modules[0];
  CUfunction replacementKernel = functions[0];
  CUmodule previous = reinterpret_cast<CUmodule>(module_);
  module_ = replacement;
  kernel_ = replacementKernel;
  cuModuleUnload(previous);
  ++kernelGeneration_;
  lastKernelCompileMs_ = std::chrono::duration<double, std::milli>(
                             std::chrono::steady_clock::now() - started)
                             .count();
  LOGI("CUDA kernel live reload committed: generation %llu, %.1f ms (%s)",
       static_cast<unsigned long long>(kernelGeneration_),
       lastKernelCompileMs_, sourcePath.c_str());
  return true;
}


bool CudaRayTracer::build(const DrawScene& scene, size_t maxTris,
                          size_t maxInstances, std::string* err,
                          float displacementScale, BuildProgress* progress,
                          bool retainForRefit,
                          uint32_t purposeVisibleMask, GsplatGpuData* packedSplats) {
  previewAlbedo_=std::any_of(scene.points.begin(),scene.points.end(),[](const DrawPointsCPU& points){return points.previewAlbedo;});

  if (!ctx_) { if (err) *err = "CUDA not initialized"; return false; }
  cuCtxSetCurrent(reinterpret_cast<CUcontext>(ctx_));
  freeScene();
  deviceUsedBytes_ = 0;
  deviceTotalBytes_ = 0;

  // Build the host scene (parallel per-mesh geometry + TLAS) -- shared with HIP.
  retained_.reset();
  refitMap_ = RefitMap{};
  HostScene local;
  if (retainForRefit) retained_.reset(new HostScene());
  HostScene& hs = retained_ ? *retained_ : local;
  if (!BuildHostScene(scene, maxTris, maxInstances, displacementScale, &hs, err,
                      progress, retained_ ? &refitMap_ : nullptr,
                      textureBudgetBytes_, nullptr,
                      purposeVisibleMask)) {
    if (err) *err = "CUDA: " + *err;
    retained_.reset();
    refitMap_ = RefitMap{};
    return false;
  }
  truncated_ = hs.truncated;
  triCount_ = hs.triCount;
  instCount_ = hs.instCount;
  blasNodeCount_ = hs.blasNodeCount;
  tlasNodeCount_ = hs.tlasNodeCount;
  nodeCount_ = blasNodeCount_ + tlasNodeCount_;
  numMats_ = hs.numMats;
  numLights_ = hs.numLights;
  numTextures_ = hs.numTextures;
  numVols_ = hs.numVols;
  sceneAllLevelSetVolumes_ = true;
  for (const HostVolParam& volume : hs.volParams)
    if (volume.bmin[3] <= .5f) sceneAllLevelSetVolumes_ = false;
  if (hs.pointCount > static_cast<size_t>(std::numeric_limits<int>::max())) {
    if (err) *err = "CUDA: Gaussian point count exceeds kernel limit (" +
                    std::to_string(hs.pointCount) + ")";
    return false;
  }
  // Keep an oversized analytic-point field on the host and page one BVH chunk
  // at trace time. The normal path still keeps all records resident for speed.
  // --gsplat-kernel cycles: the point arrays carry the LightRT splat encoding
  // (rt_scene_build.hh GsplatGpuData); the kernel sees pointCount < 0.
  gsActive_ = false;
  int gsChunkCount = 0;
  if (gsplatCycles_) {
    GsplatGpuData localSplats;
    GsplatGpuData& gs = packedSplats ? *packedSplats : localSplats;
    if (packedSplats ? gs.splatCount != 0 : BuildGsplatGpuData(scene.points, gsplatSrgb_, &gs)) {
      if (gs.bytes() > GsplatGpuBudgetBytes()) {
        if (packedSplats) {
          if (err) *err = "packed Cycles splats exceed the GPU buffer budget";
          return false;
        }
        std::fprintf(stderr,
                     "CUDA Cycles gsplat buffers %.1f MiB exceed the %.1f MiB "
                     "budget (LUSDVIEW_GSPLAT_VRAM_MB); splats not traced\n",
                     double(gs.bytes()) / (1024.0 * 1024.0),
                     double(GsplatGpuBudgetBytes()) / (1024.0 * 1024.0));
      } else {
        gsChunkCount = ApplyCyclesGsplats(&gs, &hs);
        gsActive_ = true;
        std::fprintf(stderr, "CUDA Cycles gsplat kernel: %u splat(s) in %u chunk(s)\n",
                     gs.splatCount, gs.chunkCount);
      }
    }
  }
  const uint64_t gaussianBytes = GaussianHostBytes(hs);
  uint64_t gaussianBudget = GaussianGpuBudgetOverrideBytes();
  if (gaussianBudget == 0 && cuMemGetInfo) {
    size_t freeBytes = 0, totalBytes = 0;
    if (cuMemGetInfo(&freeBytes, &totalBytes) == CUDA_SUCCESS)
      gaussianBudget = GaussianGpuBudgetBytes(freeBytes);
  }
  if (!gsActive_ && gaussianBudget != 0 && gaussianBytes > gaussianBudget) {
    pointPaging_ = true;
    pointHost_.reset(new HostScene());
    MoveGaussianPoints(&hs, pointHost_.get());
    std::fprintf(stderr,
                 "CUDA Gaussian buffers: %.1f MiB exceed %.1f MiB; paging %zu chunk(s)\n",
                 double(gaussianBytes) / (1024.0 * 1024.0),
                 double(gaussianBudget) / (1024.0 * 1024.0),
                 pointHost_->pointChunks.size());
  }
  if (gaussianBytes > 0) {
    std::fprintf(stderr, "CUDA Gaussian buffers: %.1f MiB%s\n",
                 double(gaussianBytes) / (1024.0 * 1024.0),
                 pointPaging_ ? " (paged)"
                              : (gaussianBudget ? " (within GPU budget)" : ""));
  }
  pointCount_ = static_cast<int>(pointPaging_ ? pointHost_->pointCount
                                              : hs.pointCount);

  if (progress) { progress->phase = 3; progress->done = 0; progress->total = 0; }  // upload
  // Upload every array to the device.
  auto up = [&](const void* host, size_t bytes, uintptr_t* dptr) -> bool {
    size_t freeBytes = 0, totalBytes = 0;
    const bool haveMemInfo = cuMemGetInfo &&
                             cuMemGetInfo(&freeBytes, &totalBytes) == CUDA_SUCCESS;
    CUdeviceptr p;
    const CUresult ar = cuMemAlloc(&p, bytes ? bytes : 1);
    if (ar != CUDA_SUCCESS) {
      const char* s = nullptr;
      if (cuGetErrorString) cuGetErrorString(ar, &s);
      if (err) {
        *err = "CUDA scene upload allocation failed (" +
               std::to_string(bytes) + " bytes";
        if (haveMemInfo)
          *err += ", " + std::to_string(freeBytes) + " bytes free / " +
                  std::to_string(totalBytes) + " total";
        *err += std::string("): ") + (s ? s : "error");
      }
      freeScene();
      return false;
    }
    if (bytes) {
      const CUresult cr = cuMemcpyHtoD(p, host, bytes);
      if (cr != CUDA_SUCCESS) {
        const char* s = nullptr;
        if (cuGetErrorString) cuGetErrorString(cr, &s);
        cuMemFree(p);
        if (err) *err = std::string("CUDA scene upload copy failed: ") +
                        (s ? s : "error");
        freeScene();
        return false;
      }
    }
    *dptr = static_cast<uintptr_t>(p);
    return true;
  };
  if (!up(hs.tris.data(), hs.tris.size() * sizeof(float), &dTris_)) return false;
  if (!up(hs.nrms.data(), hs.nrms.size() * sizeof(float), &dNrms_)) return false;
  if (!up(hs.cols.data(), hs.cols.size() * sizeof(float), &dCols_)) return false;
  if (!up(hs.geo.data(), hs.geo.size(), &dGeo_)) return false;
  if (!up(hs.emask.data(), hs.emask.size(), &dEmask_)) return false;
  if (!up(hs.mat.data(), hs.mat.size() * sizeof(int), &dMat_)) return false;
  if (!hs.backMat.empty() &&
      !up(hs.backMat.data(), hs.backMat.size() * sizeof(int), &dBackMat_))
    return false;
  if (!up(hs.face.data(), hs.face.size() * sizeof(int), &dFace_)) return false;
  if (!up(hs.uv.data(), hs.uv.size() * sizeof(float), &dUV_)) return false;
  if (!up(hs.uv1.data(), hs.uv1.size() * sizeof(float), &dUV1_)) return false;
  if (!up(hs.infl.data(), hs.infl.size() * sizeof(float), &dInfl_)) return false;
  if (!up(hs.domw.data(), hs.domw.size() * sizeof(float), &dDomW_)) return false;
  if (!up(hs.domj.data(), hs.domj.size() * sizeof(int), &dDomJoint_)) return false;
  if (!up(hs.blas.data(), hs.blas.size() * sizeof(Node), &dBlasNodes_)) return false;
  if (!up(hs.tlas.data(), hs.tlas.size() * sizeof(Node), &dTlasNodes_)) return false;
  if (!up(hs.instances.data(), hs.instances.size() * sizeof(Inst), &dInstances_)) return false;
  if (!up(hs.matTex.data(), hs.matTex.size() * sizeof(int), &dMatTex_)) return false;
  if (!up(hs.matTexParam.data(), hs.matTexParam.size() * sizeof(float),
          &dMatTexParam_)) return false;
  if (!up(hs.texels.data(), hs.texels.size(), &dTexels_)) return false;
  if (!up(hs.textures.data(), hs.textures.size() * sizeof(HostTextureDesc), &dTextures_)) return false;
  if (hs.numVols > 0) {
    if (!up(hs.volDens.data(), hs.volDens.size() * sizeof(float), &dVolDens_)) return false;
    if (!up(hs.volParams.data(), hs.volParams.size() * sizeof(HostVolParam), &dVolParams_))
      return false;
  }
  if (!pointPaging_) {
    if (!up(hs.pointCenters.data(), hs.pointCenters.size() * sizeof(float), &dPointCenters_)) return false;
    if (!up(hs.pointMajorAxes.data(), hs.pointMajorAxes.size() * sizeof(float), &dPointMajorAxes_)) return false;
    if (!up(hs.pointNormals.data(), hs.pointNormals.size() * sizeof(float), &dPointNormals_)) return false;
    if (!up(hs.pointRadii.data(), hs.pointRadii.size() * sizeof(float), &dPointRadii_)) return false;
    if (!up(hs.pointColors.data(), hs.pointColors.size() * sizeof(float), &dPointColors_)) return false;
    if (!up(hs.pointOrder.data(), hs.pointOrder.size() * sizeof(int), &dPointOrder_)) return false;
    if (!up(hs.pointBvh.data(), hs.pointBvh.size() * sizeof(Node), &dPointBvh_)) return false;
    pointChunkCount_ = static_cast<int>(hs.pointChunks.size());
    if (gsActive_) {
      pointCount_ = -pointCount_;
      pointChunkCount_ = gsChunkCount;
    }
    if (!up(hs.pointChunks.data(), hs.pointChunks.size() * sizeof(PointBvhChunk),
            &dPointChunks_)) return false;
  }
  if (!up(hs.matPbr.data(), hs.matPbr.size() * sizeof(float), &dMatPbr_)) return false;
  if (!up(hs.matBase.data(), hs.matBase.size() * sizeof(float), &dMatBase_)) return false;
  if (!up(hs.matLightRt.data(), hs.matLightRt.size() * sizeof(float),
          &dMatLightRt_)) return false;
  if (!up(hs.matGraph.data(), hs.matGraph.size() * sizeof(float),
          &dMatGraph_)) return false;
  sceneHasMaterialGraphs_ = false;
  for (int material = 0; material < hs.numMats && !sceneHasMaterialGraphs_;
       ++material) {
    const size_t base = static_cast<size_t>(material) *
                        static_cast<size_t>(kRtMaterialGraphFloats);
    for (int route = 0; route < kRtMaterialGraphOutputCount; ++route) {
      if (hs.matGraph[base + 1u + static_cast<size_t>(route)] >= 0.0f) {
        sceneHasMaterialGraphs_ = true;
        break;
      }
    }
  }
  // Mask-mode materials with a graph opacity route: the only cutouts the
  // wavefront intersect/shade programs defer (see cutoutAllowsHit).
  // Any cutout test at all: a mask-mode material or a back-face material.
  sceneMaybeCutouts_ = false;
  for (int material = 0; material < hs.numMats; ++material) {
    const size_t l = static_cast<size_t>(material) * LIGHTUSD_GPU_OPENPBR_FLOATS + 54u;
    if (l < hs.matLightRt.size() && hs.matLightRt[l] > 0.5f && hs.matLightRt[l] < 1.5f)
      sceneMaybeCutouts_ = true;
  }
  for (int b : hs.backMat)
    if (b >= 0) { sceneMaybeCutouts_ = true; break; }
  sceneHasGraphCutouts_ = false;
  for (int material = 0; material < hs.numMats; ++material) {
    const size_t g = static_cast<size_t>(material) * kRtMaterialGraphFloats + 4u;
    const size_t l = static_cast<size_t>(material) * LIGHTUSD_GPU_OPENPBR_FLOATS + 54u;
    if (g < hs.matGraph.size() && l < hs.matLightRt.size() && hs.matGraph[g] >= 0.0f &&
        hs.matLightRt[l] > 0.5f && hs.matLightRt[l] < 1.5f) {
      sceneHasGraphCutouts_ = true;
      break;
    }
  }
  {
    std::vector<HostGeomPropDesc> desc;
    std::vector<float> values;
    PackGeomProps(hs.geomProps, hs.triCount * 3u, &desc, &values);
    geomPropCount_ = static_cast<int>(desc.size());
    if (geomPropCount_ > 0) {
      if (!up(desc.data(), desc.size() * sizeof(HostGeomPropDesc), &dGeomPropDesc_) ||
          !up(values.data(), values.size() * sizeof(float), &dGeomPropValues_)) return false;
    }
  }
  if (!up(hs.lightParams.data(), hs.lightParams.size() * sizeof(float),
          &dLightParams_)) return false;
#if defined(LUSDVIEW_HAVE_OPTIX)
  if (optixRuntime_.attached() && triCount_ > 0) {
    optixGasUpdateEnabled_ = retainForRefit;
    size_t originalGasBytes = 0;
    bool complete = !hs.prototypes.empty();
    dOptixGases_.reserve(hs.prototypes.size());
    optixGasHandles_.reserve(hs.prototypes.size());
    for (const HostPrototype& prototype : hs.prototypes) {
      const uintptr_t vertices = dTris_ + prototype.triOffset * 9u * sizeof(float);
      OptixAccelSizes gasSizes;
      std::string gasError;
      if (prototype.triCount == 0 ||
          !optixRuntime_.triangleGasSizes(vertices, prototype.triCount,
                                          &gasSizes, &gasError,
                                          optixGasUpdateEnabled_)) {
        complete = false;
        LOGW("OptiX prototype GAS sizing failed: %s",
             gasError.empty() ? "empty prototype" : gasError.c_str());
        break;
      }
      CUdeviceptr temporary = 0;
      CUdeviceptr gas = 0;
      CUdeviceptr compactedSizeDevice = 0;
      const CUresult tempResult = cuMemAlloc(&temporary, gasSizes.temporaryBytes);
      const CUresult gasResult = tempResult == CUDA_SUCCESS
                                     ? cuMemAlloc(&gas, gasSizes.outputBytes)
                                     : CUDA_ERROR_OUT_OF_MEMORY;
      const CUresult sizeResult = gasResult == CUDA_SUCCESS &&
                                          !optixGasUpdateEnabled_
                                      ? cuMemAlloc(&compactedSizeDevice,
                                                   sizeof(uint64_t))
                                      : gasResult;
      if (tempResult == CUDA_SUCCESS && gasResult == CUDA_SUCCESS &&
          sizeResult == CUDA_SUCCESS &&
          optixRuntime_.buildTriangleGas(
              reinterpret_cast<uintptr_t>(stream_), vertices,
              prototype.triCount,
              static_cast<uintptr_t>(temporary), gasSizes.temporaryBytes,
              static_cast<uintptr_t>(gas), gasSizes.outputBytes,
              static_cast<uintptr_t>(compactedSizeDevice),
              &optixGasHandles_.emplace_back(),
              &gasError, optixGasUpdateEnabled_)) {
        uint64_t compactedBytes = 0;
        const bool haveCompactedSize = optixGasUpdateEnabled_
            ? (cuStreamSynchronize(reinterpret_cast<CUstream>(stream_)) ==
               CUDA_SUCCESS)
            : (cuStreamSynchronize(reinterpret_cast<CUstream>(stream_)) ==
                   CUDA_SUCCESS &&
               cuMemcpyDtoH(&compactedBytes, compactedSizeDevice,
                            sizeof(compactedBytes)) == CUDA_SUCCESS);
        bool compacted = false;
        if (!optixGasUpdateEnabled_ && haveCompactedSize && compactedBytes > 0 &&
            compactedBytes < gasSizes.outputBytes) {
          CUdeviceptr compactedGas = 0;
          uint64_t compactedHandle = 0;
          std::string compactError;
          if (cuMemAlloc(&compactedGas, static_cast<size_t>(compactedBytes)) ==
                  CUDA_SUCCESS &&
              optixRuntime_.compactGas(
                  reinterpret_cast<uintptr_t>(stream_), optixGasHandles_.back(),
                  static_cast<uintptr_t>(compactedGas),
                  static_cast<size_t>(compactedBytes), &compactedHandle,
                  &compactError) &&
              cuStreamSynchronize(reinterpret_cast<CUstream>(stream_)) ==
                  CUDA_SUCCESS) {
            cuMemFree(gas);
            gas = compactedGas;
            optixGasHandles_.back() = compactedHandle;
            compactedGas = 0;
            compacted = true;
          }
          if (compactedGas) cuMemFree(compactedGas);
        }
        dOptixGases_.push_back(static_cast<uintptr_t>(gas));
        optixGasOutputBytes_.push_back(gasSizes.outputBytes);
        originalGasBytes += gasSizes.outputBytes;
        optixGasBytes_ += compacted ? static_cast<size_t>(compactedBytes)
                                    : gasSizes.outputBytes;
      } else {
        if (optixGasHandles_.size() > dOptixGases_.size())
          optixGasHandles_.pop_back();
        if (gas) cuMemFree(gas);
        complete = false;
        LOGW("OptiX prototype GAS build failed: %s",
             gasError.empty() ? "CUDA allocation failed" : gasError.c_str());
      }
      if (compactedSizeDevice) cuMemFree(compactedSizeDevice);
      if (temporary) cuMemFree(temporary);
      if (!complete) break;
    }
    if (!complete) {
      for (uintptr_t gas : dOptixGases_) {
        if (gas) cuMemFree(static_cast<CUdeviceptr>(gas));
      }
      dOptixGases_.clear();
      optixGasHandles_.clear();
      optixGasOutputBytes_.clear();
      optixGasBytes_ = 0;
      optixGasUpdateEnabled_ = false;
      LOGW("OptiX prototype acceleration incomplete; software BVH remains active");
    } else {
      const double ratio = originalGasBytes > 0
                               ? 100.0 * double(optixGasBytes_) /
                                     double(originalGasBytes)
                               : 100.0;
      LOGI("OptiX prototype GAS: %zu structure(s), %zu tris, %.2f MiB "
           "(%.1f%% of %.2f MiB, %s)",
           dOptixGases_.size(), triCount_,
           double(optixGasBytes_) / (1024.0 * 1024.0), ratio,
           double(originalGasBytes) / (1024.0 * 1024.0),
           optixGasUpdateEnabled_ ? "update-capable" : "compacted");

      std::vector<OptixInstanceInput> instanceInputs(hs.instances.size());
      bool validInstances =
          hs.instancePrototype.size() == hs.instances.size();
      for (size_t i = 0; validInstances && i < hs.instances.size(); ++i) {
        const uint32_t prototype = hs.instancePrototype[i];
        if (prototype >= optixGasHandles_.size()) {
          validInstances = false;
          break;
        }
        std::memcpy(instanceInputs[i].transform, hs.instances[i].o2w,
                    sizeof(instanceInputs[i].transform));
        instanceInputs[i].instanceId =
            static_cast<uint32_t>(hs.instances[i].instId);
        instanceInputs[i].sbtOffset = prototype;
        instanceInputs[i].traversable = optixGasHandles_[prototype];
      }
      std::vector<uint8_t> packedInstances;
      std::string iasError;
      if (validInstances &&
          optixRuntime_.packInstances(instanceInputs, &packedInstances,
                                      &iasError)) {
        CUdeviceptr instancesDevice = 0;
        CUdeviceptr temporary = 0;
        CUdeviceptr ias = 0;
        if (cuMemAlloc(&instancesDevice, packedInstances.size()) == CUDA_SUCCESS &&
            cuMemcpyHtoD(instancesDevice, packedInstances.data(),
                         packedInstances.size()) == CUDA_SUCCESS) {
          OptixAccelSizes iasSizes;
          if (optixRuntime_.instanceAccelSizes(
                  static_cast<uintptr_t>(instancesDevice), hs.instances.size(),
                  &iasSizes, &iasError) &&
              cuMemAlloc(&temporary, iasSizes.temporaryBytes) == CUDA_SUCCESS &&
              cuMemAlloc(&ias, iasSizes.outputBytes) == CUDA_SUCCESS &&
              optixRuntime_.buildInstanceAccel(
                  reinterpret_cast<uintptr_t>(stream_),
                  static_cast<uintptr_t>(instancesDevice), hs.instances.size(),
                  static_cast<uintptr_t>(temporary), iasSizes.temporaryBytes,
                  static_cast<uintptr_t>(ias), iasSizes.outputBytes,
                  &optixIasHandle_, &iasError) &&
              cuStreamSynchronize(reinterpret_cast<CUstream>(stream_)) ==
                  CUDA_SUCCESS) {
            dOptixInstances_ = static_cast<uintptr_t>(instancesDevice);
            dOptixIas_ = static_cast<uintptr_t>(ias);
            optixIasBytes_ = iasSizes.outputBytes;
            instancesDevice = 0;
            ias = 0;
            LOGI("OptiX IAS built: %zu instance(s), %.2f MiB",
                 hs.instances.size(),
                 double(optixIasBytes_) / (1024.0 * 1024.0));

            std::vector<uint8_t> sbt;
            std::vector<uint64_t> triangleOffsets;
            triangleOffsets.reserve(hs.prototypes.size());
            for (const HostPrototype& prototype : hs.prototypes)
              triangleOffsets.push_back(prototype.triOffset);
            if (optixRuntime_.packPreviewSbt(
                    triangleOffsets, &sbt, &optixSbtMissOffset_,
                    &optixSbtHitOffset_, &optixSbtHitStride_, &iasError)) {
              optixSbtHitCount_ = static_cast<uint32_t>(triangleOffsets.size());
              CUdeviceptr sbtDevice = 0;
              CUdeviceptr paramsDevice = 0;
              CUdeviceptr previewOutput = 0;
              constexpr uint32_t kPreviewWidth = 32;
              constexpr uint32_t kPreviewHeight = 32;
              constexpr uint32_t kBackground = 0x00101010u;
              OptixPreviewParams params{};
              params.traversable = optixIasHandle_;
              params.normals = dNrms_;
              params.colors = dCols_;
              params.materials = dMat_;
              params.materialPbr = dMatPbr_;
              params.materialBase = dMatBase_;
              params.materialOpenPbr = dMatLightRt_;
              params.uvs = dUV_;
              params.materialTextures = dMatTex_;
              params.materialTextureParams = dMatTexParam_;
              params.texels = dTexels_;
              params.textures = dTextures_;
              params.triangles = dTris_;
              params.numMaterials = static_cast<uint32_t>(numMats_);
              params.maxDepth = 6;
              params.lightDirection[0] = 0.0f;
              params.lightDirection[1] = 0.0f;
              params.lightDirection[2] = 1.0f;
              params.renderMode = 2;
              params.width = kPreviewWidth;
              params.height = kPreviewHeight;
              params.background = kBackground;
              params.validationMode = 1;
              const size_t previewBytes =
                  static_cast<size_t>(kPreviewWidth) * kPreviewHeight * 4u;
              bool launched =
                  cuMemAlloc(&sbtDevice, sbt.size()) == CUDA_SUCCESS &&
                  cuMemcpyHtoD(sbtDevice, sbt.data(), sbt.size()) ==
                      CUDA_SUCCESS &&
                  cuMemAlloc(&previewOutput, previewBytes) == CUDA_SUCCESS;
              params.output = static_cast<uintptr_t>(previewOutput);
              launched = launched &&
                  cuMemAlloc(&paramsDevice, sizeof(params)) == CUDA_SUCCESS &&
                  cuMemcpyHtoD(paramsDevice, &params, sizeof(params)) ==
                      CUDA_SUCCESS &&
                  optixRuntime_.launchPreview(
                      reinterpret_cast<uintptr_t>(stream_),
                      static_cast<uintptr_t>(paramsDevice), sizeof(params),
                      static_cast<uintptr_t>(sbtDevice), optixSbtMissOffset_,
                      optixSbtHitOffset_, optixSbtHitStride_,
                      optixSbtHitCount_, kPreviewWidth, kPreviewHeight,
                      &iasError) &&
                  cuStreamSynchronize(reinterpret_cast<CUstream>(stream_)) ==
                      CUDA_SUCCESS;
              std::vector<uint32_t> previewPixels(
                  static_cast<size_t>(kPreviewWidth) * kPreviewHeight);
              launched = launched &&
                  cuMemcpyDtoH(previewPixels.data(), previewOutput,
                               previewBytes) == CUDA_SUCCESS;
              size_t hitPixels = 0;
              if (launched) {
                for (uint32_t pixel : previewPixels) {
                  if ((pixel & 0x00ffffffu) != kBackground) ++hitPixels;
                }
              }
              if (launched && hitPixels > 0) {
                dOptixSbt_ = static_cast<uintptr_t>(sbtDevice);
                sbtDevice = 0;
                LOGI("OptiX traversal launch verified: %zu/%u hit pixels",
                     hitPixels, kPreviewWidth * kPreviewHeight);
              } else {
                if (iasError.empty())
                  iasError = launched ? "validation launch produced no hits"
                                      : "CUDA launch allocation/copy failed";
                LOGW("OptiX traversal validation failed: %s; software BVH "
                     "remains active", iasError.c_str());
              }
              if (previewOutput) cuMemFree(previewOutput);
              if (paramsDevice) cuMemFree(paramsDevice);
              if (sbtDevice) cuMemFree(sbtDevice);
            }
          }
        }
        if (temporary) cuMemFree(temporary);
        if (ias) cuMemFree(ias);
        if (instancesDevice) cuMemFree(instancesDevice);
      }
      if (!optixIasHandle_) {
        LOGW("OptiX IAS build skipped: %s; software BVH remains active",
             iasError.empty() ? "invalid prototype mapping or CUDA allocation failure"
                              : iasError.c_str());
      }
    }
  }
#endif
  if (cuMemGetInfo) {
    size_t freeBytes = 0, totalBytes = 0;
    if (cuMemGetInfo(&freeBytes, &totalBytes) == CUDA_SUCCESS) {
      deviceUsedBytes_ = totalBytes - freeBytes;
      deviceTotalBytes_ = totalBytes;
      std::fprintf(stderr,
                   "CUDA RT VRAM: %.1f MiB used / %.1f MiB total, "
                   "%.1f MiB free\n",
                   double(totalBytes - freeBytes) / (1024.0 * 1024.0),
                   double(totalBytes) / (1024.0 * 1024.0),
                   double(freeBytes) / (1024.0 * 1024.0));
    }
  }
  if (progress) progress->phase = 4;  // done
  return true;
}

bool CudaRayTracer::updateMaterialConstants(
    int materialId, const DrawMaterialCPU& material, std::string* err) {
  if (!ctx_ || materialId < 0 || materialId >= numMats_ || !dMatPbr_ ||
      !dMatBase_ || !dMatLightRt_) {
    if (err) *err = "CUDA material index is out of range or scene is not built";
    return false;
  }
  CU_OK(cuCtxSetCurrent(reinterpret_cast<CUcontext>(ctx_)),
        "cuCtxSetCurrent(material update)");
  float pbr[6], base[3], lightRt[kLightRtOpenPBRFloats];
  PackRtMaterialConstants(material, pbr, base, lightRt);
  const CUdeviceptr pbrDst = static_cast<CUdeviceptr>(dMatPbr_) +
                             static_cast<size_t>(materialId) * sizeof(pbr);
  const CUdeviceptr baseDst = static_cast<CUdeviceptr>(dMatBase_) +
                              static_cast<size_t>(materialId) * sizeof(base);
  const CUdeviceptr lightRtDst = static_cast<CUdeviceptr>(dMatLightRt_) +
      static_cast<size_t>(materialId) * sizeof(lightRt);
  CU_OK(cuMemcpyHtoD(pbrDst, pbr, sizeof(pbr)), "material PBR upload");
  CU_OK(cuMemcpyHtoD(baseDst, base, sizeof(base)), "material base upload");
  CU_OK(cuMemcpyHtoD(lightRtDst, lightRt, sizeof(lightRt)),
        "material OpenPBR upload");
  return true;
}

bool CudaRayTracer::refit(const DrawScene& scene, std::string* err) {
  if (!ctx_ || !dTris_) {
    if (err) *err = "CUDA scene not built";
    return false;
  }
  if (!canRefit()) {
    if (err) *err = "scene was not built with refit retained";
    return false;
  }
  CU_OK(cuCtxSetCurrent(reinterpret_cast<CUcontext>(ctx_)),
        "cuCtxSetCurrent(refit)");
  HostScene& hs = *retained_;
  if (!RefitHostScene(scene, refitMap_, &hs, err)) return false;
  CU_OK(cuMemcpyHtoD(static_cast<CUdeviceptr>(dTris_), hs.tris.data(),
                     hs.tris.size() * sizeof(float)),
        "cuMemcpyHtoD(refit tris)");
  CU_OK(cuMemcpyHtoD(static_cast<CUdeviceptr>(dNrms_), hs.nrms.data(),
                     hs.nrms.size() * sizeof(float)),
        "cuMemcpyHtoD(refit normals)");
  CU_OK(cuMemcpyHtoD(static_cast<CUdeviceptr>(dBlasNodes_), hs.blas.data(),
                     hs.blas.size() * sizeof(Node)),
        "cuMemcpyHtoD(refit BLAS)");
  CU_OK(cuMemcpyHtoD(static_cast<CUdeviceptr>(dTlasNodes_), hs.tlas.data(),
                     hs.tlas.size() * sizeof(Node)),
        "cuMemcpyHtoD(refit TLAS)");
  CU_OK(cuMemcpyHtoD(static_cast<CUdeviceptr>(dInstances_), hs.instances.data(),
                     hs.instances.size() * sizeof(Inst)),
        "cuMemcpyHtoD(refit instances)");
#if defined(LUSDVIEW_HAVE_OPTIX)
  if (optixIasHandle_) {
    bool updated = optixGasUpdateEnabled_ &&
                   hs.prototypes.size() == dOptixGases_.size() &&
                   dOptixGases_.size() == optixGasOutputBytes_.size();
    std::string updateError;
    for (size_t i = 0; updated && i < hs.prototypes.size(); ++i) {
      const HostPrototype& prototype = hs.prototypes[i];
      const uintptr_t vertices =
          dTris_ + prototype.triOffset * 9u * sizeof(float);
      OptixAccelSizes sizes;
      CUdeviceptr temporary = 0;
      updated = optixRuntime_.triangleGasSizes(
                    vertices, prototype.triCount, &sizes, &updateError, true) &&
                cuMemAlloc(&temporary, sizes.temporaryBytes) == CUDA_SUCCESS &&
                optixRuntime_.updateTriangleGas(
                    reinterpret_cast<uintptr_t>(stream_), vertices,
                    prototype.triCount, static_cast<uintptr_t>(temporary),
                    sizes.temporaryBytes, dOptixGases_[i],
                    optixGasOutputBytes_[i], &optixGasHandles_[i],
                    &updateError);
      if (temporary) cuMemFree(temporary);
    }
    // Child bounds changed even though instance transforms did not. Rebuild
    // the small IAS in-place so it encloses the updated GAS bounds.
    if (updated) {
      std::vector<OptixInstanceInput> instanceInputs(hs.instances.size());
      updated = hs.instancePrototype.size() == hs.instances.size();
      for (size_t i = 0; updated && i < hs.instances.size(); ++i) {
        const uint32_t prototype = hs.instancePrototype[i];
        if (prototype >= optixGasHandles_.size()) {
          updated = false;
          break;
        }
        std::memcpy(instanceInputs[i].transform, hs.instances[i].o2w,
                    sizeof(instanceInputs[i].transform));
        instanceInputs[i].instanceId =
            static_cast<uint32_t>(hs.instances[i].instId);
        instanceInputs[i].sbtOffset = prototype;
        instanceInputs[i].traversable = optixGasHandles_[prototype];
      }
      std::vector<uint8_t> packedInstances;
      updated = updated && optixRuntime_.packInstances(
                               instanceInputs, &packedInstances, &updateError) &&
                cuMemcpyHtoD(static_cast<CUdeviceptr>(dOptixInstances_),
                             packedInstances.data(), packedInstances.size()) ==
                    CUDA_SUCCESS;
    }
    if (updated) {
      OptixAccelSizes sizes;
      CUdeviceptr temporary = 0;
      updated = optixRuntime_.instanceAccelSizes(
                    dOptixInstances_, hs.instances.size(), &sizes,
                    &updateError) &&
                sizes.outputBytes <= optixIasBytes_ &&
                cuMemAlloc(&temporary, sizes.temporaryBytes) == CUDA_SUCCESS &&
                optixRuntime_.buildInstanceAccel(
                    reinterpret_cast<uintptr_t>(stream_), dOptixInstances_,
                    hs.instances.size(), static_cast<uintptr_t>(temporary),
                    sizes.temporaryBytes, dOptixIas_, optixIasBytes_,
                    &optixIasHandle_, &updateError) &&
                cuStreamSynchronize(reinterpret_cast<CUstream>(stream_)) ==
                    CUDA_SUCCESS;
      if (temporary) cuMemFree(temporary);
    }
    if (updated) {
      if (!optixRefitLogged_) {
        LOGI("OptiX refit active: updating %zu GAS and rebuilding IAS in place",
             dOptixGases_.size());
        optixRefitLogged_ = true;
      }
    } else {
      // Never retain partially updated acceleration. Software BVH was already
      // refitted above and is the authoritative safe fallback.
      for (uintptr_t gas : dOptixGases_)
        if (gas) cuMemFree(static_cast<CUdeviceptr>(gas));
      dOptixGases_.clear();
      optixGasHandles_.clear();
      optixGasOutputBytes_.clear();
      optixGasBytes_ = 0;
      optixGasUpdateEnabled_ = false;
      if (dOptixInstances_)
        cuMemFree(static_cast<CUdeviceptr>(dOptixInstances_));
      if (dOptixIas_) cuMemFree(static_cast<CUdeviceptr>(dOptixIas_));
      if (dOptixSbt_) cuMemFree(static_cast<CUdeviceptr>(dOptixSbt_));
      dOptixInstances_ = dOptixIas_ = dOptixSbt_ = 0;
      optixIasHandle_ = 0;
      optixIasBytes_ = 0;
      optixSbtHitCount_ = 0;
      LOGW("OptiX deformation update failed (%s); Auto uses the updated CUDA "
           "software BVH until the next scene rebuild",
           updateError.empty() ? "update-capable GAS unavailable"
                               : updateError.c_str());
    }
  }
#endif
  return true;
}

bool CudaRayTracer::trace(const float invViewProj[16], const float viewProj[16],
                          const float camPos[3],
                          const float lightDir[3], const float clearColor[3],
                          float exposure,
                          int renderMode, float depthScale, const float sceneMin[3],
                          const float sceneExtent[3], int w, int h,
                          std::vector<uint8_t>* rgba, std::string* err, int spp,
                          const RtCameraLens* lens,
                          const PathTraceSettings* pathTrace,
                          std::vector<float>* linearRgba,
                          uint32_t* renderedSamples,
                          float sceneTime, float sceneFrame,
                          uint32_t accumulationStart) {
  const auto traceStarted = std::chrono::steady_clock::now();
  if (!ctx_ || (!dTris_ && pointCount_ == 0)) { if (err) *err = "CUDA scene not built"; return false; }
  cuCtxSetCurrent(reinterpret_cast<CUcontext>(ctx_));
#if defined(LUSDVIEW_HAVE_OPTIX)
  if (!optixCameraProbeDone_ && optixIasHandle_ && dOptixSbt_) {
    optixCameraProbeDone_ = true;
    constexpr uint32_t kProbeWidth = 32;
    constexpr uint32_t kProbeHeight = 32;
    constexpr uint32_t kProbeBackground = 0x00101010u;
    const size_t probeBytes =
        static_cast<size_t>(kProbeWidth) * kProbeHeight * 4u;
    CUdeviceptr probeOutput = 0;
    CUdeviceptr probeParams = 0;
    OptixPreviewParams params{};
    params.traversable = optixIasHandle_;
    params.normals = dNrms_;
    params.colors = dCols_;
    params.materials = dMat_;
    params.materialPbr = dMatPbr_;
    params.materialBase = dMatBase_;
    params.materialOpenPbr = dMatLightRt_;
    params.uvs = dUV_;
    params.materialTextures = dMatTex_;
    params.materialTextureParams = dMatTexParam_;
    params.texels = dTexels_;
    params.textures = dTextures_;
    params.triangles = dTris_;
    params.numMaterials = static_cast<uint32_t>(numMats_);
    params.maxDepth = 6;
    params.width = kProbeWidth;
    params.height = kProbeHeight;
    params.background = kProbeBackground;
    params.lightDirection[0] = lightDir[0];
    params.lightDirection[1] = lightDir[1];
    params.lightDirection[2] = lightDir[2];
    params.lightDirection[3] = depthScale;
    for (int axis = 0; axis < 3; ++axis) {
      params.sceneMin[axis] = sceneMin[axis];
      params.sceneExtent[axis] = sceneExtent[axis];
    }
    params.renderMode = static_cast<uint32_t>(renderMode);
    std::memcpy(params.invViewProjection, invViewProj,
                sizeof(params.invViewProjection));
    std::string probeError;
    bool launched = cuMemAlloc(&probeOutput, probeBytes) == CUDA_SUCCESS;
    params.output = static_cast<uintptr_t>(probeOutput);
    launched = launched &&
        cuMemAlloc(&probeParams, sizeof(params)) == CUDA_SUCCESS &&
        cuMemcpyHtoD(probeParams, &params, sizeof(params)) == CUDA_SUCCESS &&
        optixRuntime_.launchPreview(
            reinterpret_cast<uintptr_t>(stream_),
            static_cast<uintptr_t>(probeParams), sizeof(params), dOptixSbt_,
            optixSbtMissOffset_, optixSbtHitOffset_, optixSbtHitStride_,
            optixSbtHitCount_, kProbeWidth, kProbeHeight, &probeError) &&
        cuStreamSynchronize(reinterpret_cast<CUstream>(stream_)) == CUDA_SUCCESS;
    std::vector<uint32_t> pixels(
        static_cast<size_t>(kProbeWidth) * kProbeHeight);
    launched = launched &&
        cuMemcpyDtoH(pixels.data(), probeOutput, probeBytes) == CUDA_SUCCESS;
    if (launched) {
      size_t hits = 0;
      for (uint32_t pixel : pixels) {
        if ((pixel & 0x00ffffffu) != kProbeBackground) ++hits;
      }
      LOGI("OptiX real-camera traversal verified: %zu/%u hit pixels",
           hits, kProbeWidth * kProbeHeight);
    } else {
      LOGW("OptiX real-camera traversal failed: %s; software BVH remains active",
           probeError.empty() ? "CUDA allocation/copy failure"
                              : probeError.c_str());
    }
    if (probeParams) cuMemFree(probeParams);
    if (probeOutput) cuMemFree(probeOutput);
  }
#endif
  const size_t bytes = size_t(w) * h * 4;
  if (outCap_ < bytes) {
    if (dOut_) cuMemFree(static_cast<CUdeviceptr>(dOut_));
    CUdeviceptr p;
    CU_OK(cuMemAlloc(&p, bytes), "cuMemAlloc(out)");
    dOut_ = static_cast<uintptr_t>(p);
    outCap_ = bytes;
  }
  // Supersample accumulator (float per channel), only for spp > 1.
  const bool productionPath = pathTrace && pathTrace->enabled;
  const size_t accumBytes = (spp > 1 || productionPath) ? bytes * sizeof(float) : 0;
  if (accumBytes && accumCap_ < accumBytes) {
    if (dAccum_) cuMemFree(static_cast<CUdeviceptr>(dAccum_));
    CUdeviceptr p;
    CU_OK(cuMemAlloc(&p, accumBytes), "cuMemAlloc(accum)");
    dAccum_ = static_cast<uintptr_t>(p);
    accumCap_ = accumBytes;
  }
  Cam cam{};
  std::memcpy(cam.invVP, invViewProj, 16 * sizeof(float));
  std::memcpy(cam.vp, viewProj, 16 * sizeof(float));  // world->clip (wireframe projection)
  for (int i = 0; i < 3; ++i) {
    cam.camPos[i] = camPos[i];
    cam.lightDir[i] = lightDir[i];
    cam.clear[i] = clearColor[i];
  }
  cam.clear[3] = static_cast<float>(renderMode);
  cam.context[0] = sceneTime;
  cam.context[1] = sceneFrame;
  cam.context[2] = previewAlbedo_?1.0f:0.0f;
  // Cycles splat shutter segment: 4 * segments + centre (-1 = whole shutter).
  cam.context[3] = gsSegCenter_ >= 0.0f
                       ? 4.0f * std::round(1.0f / std::max(gsSegWidth_, 1e-3f)) +
                             std::min(gsSegCenter_, 0.999f)
                       : -1.0f;
  cam.camPos[3] = exposure;
  cam.lightDir[3] = depthScale;  // depth AOV normalizer
  for (int i = 0; i < 3; ++i) { cam.sceneMin[i] = sceneMin[i]; cam.sceneExtent[i] = sceneExtent[i]; }
  if (lens && lens->enabled()) {
    cam.lens[0] = lens->focusDistance;
    cam.lens[1] = lens->apertureRadius;
    cam.lens[2] = 1.0f;
  }
  if (pathTrace && pathTrace->enabled) {
    cam.lens[3] = static_cast<float>(
        0x800000u | (pathTrace->maxDepth & 255u) |
        ((pathTrace->russianRouletteDepth & 255u) << 8u) |
        ((pathTrace->seed & 127u) << 16u));
    cam.pathLimits[0] = static_cast<float>(pathTrace->maxSubsurfaceEvents);
    cam.pathLimits[1] = static_cast<float>(pathTrace->maxVolumeEvents);
    cam.pathLimits[2] = static_cast<float>(pathTrace->motionSegments);
    cam.pathLimits[3] = pathTrace->varianceThreshold;
  }
  CUdeviceptr dT = triCount_ ? dTris_ : 0,
              dN = triCount_ ? dNrms_ : 0, dC = triCount_ ? dCols_ : 0,
              dG = triCount_ ? dGeo_ : 0, dM = triCount_ ? dMat_ : 0,
              dBM = dBackMat_,
              dMP = dMatPbr_, dMB = dMatBase_, dML = dMatLightRt_, dMG = dMatGraph_, dMT = dMatTex_,
              dTx = dTexels_, dTD = dTextures_,
              dU = dUV_, dU1 = dUV1_, dIn = dInfl_, dF = dFace_,
              dDw = dDomW_, dDj = dDomJoint_, dBl = dBlasNodes_, dTl = dTlasNodes_,
              dI = instCount_ ? dInstances_ : 0, dO = dOut_;
  CUdeviceptr dMTP = dMatTexParam_;
  CUdeviceptr dLP = dLightParams_;
  CUdeviceptr dVD = dVolDens_, dVP = dVolParams_, dEm = dEmask_;
  CUdeviceptr dPC = dPointCenters_, dPA = dPointMajorAxes_, dPN = dPointNormals_,
              dPR = dPointRadii_, dPCol = dPointColors_, dPO = dPointOrder_,
              dPB = dPointBvh_;
  CUdeviceptr dPChunks = dPointChunks_;
  CUdeviceptr dDepth = 0;
  int numMats = numMats_;
  int numLights = numLights_;
  int numTextures = numTextures_;
  int numVols = numVols_;
  const int samples = spp < 1 ? 1 : spp;
  if (renderedSamples) *renderedSamples = static_cast<uint32_t>(samples);
  CUdeviceptr dAcc = (samples > 1 || productionPath) ? dAccum_ : 0;
  int sampleIdx = 0;
  const uint32_t start = productionPath ? accumulationStart : 0u;
  const uint32_t total = start + static_cast<uint32_t>(samples);
  int numSamples = static_cast<int>(std::min<uint32_t>(
      total, static_cast<uint32_t>(std::numeric_limits<int>::max())));
  // ORDER MUST MATCH the kernel signature: tris,nrms,cols,geo,mats,backMats,matPbr,matBase,
  // matLightRt,numMats,lightParams,numLights,matTex,matTexParam,texels,textures,
  // numTextures,uvs,uvs1,infls,faces,domw,domj,blas,tlas,insts,out,W,H,cam,
  // volDens,volParams,numVols,emask,accum,sampleIdx,numSamples,hitDepth.
  void* args[] = {&dT,  &dN,  &dC, &dG, &dM, &dBM, &dMP, &dMB, &dML, &dMG, &numMats, &dLP,
                  &numLights, &dMT, &dMTP, &dTx, &dTD, &numTextures, &dU, &dU1,
                  &dIn, &dF,  &dDw,
                  &dDj, &dBl, &dTl, &dI, &dO, &w, &h, &cam,
                  &dVD, &dVP, &numVols, &dEm, &dPC, &dPA, &dPN, &dPR, &dPCol,
                  &dPO, &dPB, &pointCount_, &dPChunks, &pointChunkCount_,
                  &dAcc, &sampleIdx, &numSamples, &dDepth,
                  &dGeomPropDesc_, &dGeomPropValues_, &geomPropCount_};
  unsigned gx = (w + 7) / 8, gy = (h + 7) / 8;
  rgba->resize(bytes);
  if (hostOutCap_ < bytes) {
    if (hostOut_) cuMemFreeHost(hostOut_);
    hostOut_ = nullptr;
    CU_OK(cuMemAllocHost(&hostOut_, bytes), "cuMemAllocHost(output)");
    hostOutCap_ = bytes;
  }
  lastUsedOptix_ = false;
  optixFallbackReason_.clear();
  const auto optixSupportsMode = [](int mode) {
    switch (mode) {
      case 0: case 1: case 2: case 3: case 4: case 5: case 6: case 7:
      case 8: case 9: case 10: case 11: case 12: case 13: case 14:
      case 15: case 16: case 23: case 26: case 30: case 34: case 39:
      case 40: return true;
      default: return false;
    }
  };
  const bool optixCompatible = optixSupportsMode(renderMode) &&
                               !sceneHasMaterialGraphs_;
  bool optixReady = false;
#if defined(LUSDVIEW_HAVE_OPTIX)
  optixReady = optixIasHandle_ && dOptixSbt_ && optixRuntime_.pipelineReady();
#endif
  if (rtBackend_ == CudaRtBackend::SoftwareBvh) {
    optixFallbackReason_ = "software BVH explicitly selected";
  } else if (rtBackend_ == CudaRtBackend::Auto) {
    if (sceneHasMaterialGraphs_) {
      optixFallbackReason_ = "MaterialX graph evaluation requires software BVH";
    } else if (!optixSupportsMode(renderMode)) {
      optixFallbackReason_ = "selected AOV is not implemented by OptiX";
    } else if (pointCount_ != 0) {
      optixFallbackReason_ = "analytic point/curve carriers require software BVH";
    } else if (numVols_ != 0 && !sceneAllLevelSetVolumes_) {
      optixFallbackReason_ = "density volume traversal uses software BVH";
    } else if (!optixReady) {
      optixFallbackReason_ = optixStatus_.empty()
                                 ? "OptiX pipeline or acceleration is unavailable"
                                 : optixStatus_;
    }
  }
  const bool useOptix = rtBackend_ == CudaRtBackend::Optix ||
                        (rtBackend_ == CudaRtBackend::Auto && optixCompatible &&
                         optixReady && pointCount_ == 0 &&
                         (numVols_ == 0 || sceneAllLevelSetVolumes_));
  if (useOptix) {
#if defined(LUSDVIEW_HAVE_OPTIX)
    if (!optixIasHandle_ || !dOptixSbt_ || !optixRuntime_.pipelineReady()) {
      optixFallbackReason_ = "forced OptiX pipeline/IAS unavailable";
      if (err) *err = "OptiX transport was forced but its pipeline/IAS is unavailable: " +
                      optixStatus_;
      return false;
    }
    if (!optixSupportsMode(renderMode)) {
      optixFallbackReason_ = "forced OptiX does not support the selected AOV";
      if (err) *err = "OptiX transport does not yet support the selected AOV; "
                      "use --cuda-rt-backend auto/software for this mode";
      return false;
    }
    if (sceneHasMaterialGraphs_) {
      optixFallbackReason_ = "forced OptiX does not support MaterialX graphs";
      if (err) *err = "OptiX transport was forced for a MaterialX graph scene; "
                      "use auto/software until graph callables are enabled";
      return false;
    }
    lastUsedOptix_ = true;
    auto byteColor = [](float value) {
      return static_cast<uint32_t>(
          std::max(0.0f, std::min(255.0f, value * 255.0f)));
    };
    const uint32_t background = byteColor(clearColor[0]) |
                                (byteColor(clearColor[1]) << 8u) |
                                (byteColor(clearColor[2]) << 16u);
    OptixPreviewParams params{};
    params.output = dOut_;
    params.traversable = optixIasHandle_;
    params.normals = dNrms_;
    params.colors = dCols_;
    params.materials = dMat_;
    params.materialPbr = dMatPbr_;
    params.materialBase = dMatBase_;
    params.materialOpenPbr = dMatLightRt_;
    params.uvs = dUV_;
    params.materialTextures = dMatTex_;
    params.materialTextureParams = dMatTexParam_;
    params.texels = dTexels_;
    params.textures = dTextures_;
    params.numMaterials = static_cast<uint32_t>(numMats_);
    params.numTextures = static_cast<uint32_t>(numTextures_);
    params.maxDepth = productionPath && pathTrace
                          ? std::max<uint32_t>(1u, pathTrace->maxDepth)
                          : 8u;
    params.accumulation = productionPath ? dAccum_ : 0;
    params.lights = dLightParams_;
    params.triangles = dTris_;
    params.instances = dInstances_;
    params.faces = dFace_;
    params.totalSamples = total;
    params.pathMode = productionPath ? 1u : 0u;
    params.pathSeed = pathTrace ? pathTrace->seed : 0u;
    params.numLights = static_cast<uint32_t>(numLights_);
    params.numInstances = static_cast<uint32_t>(instCount_);
    params.volumeDensity = dVolDens_;
    params.volumes = dVolParams_;
    params.numVolumes = static_cast<uint32_t>(numVols_);
    params.width = static_cast<uint32_t>(w);
    params.height = static_cast<uint32_t>(h);
    params.background = background;
    params.lightDirection[0] = lightDir[0];
    params.lightDirection[1] = lightDir[1];
    params.lightDirection[2] = lightDir[2];
    params.lightDirection[3] = depthScale;
    for (int axis = 0; axis < 3; ++axis) {
      params.sceneMin[axis] = sceneMin[axis];
      params.sceneExtent[axis] = sceneExtent[axis];
    }
    params.renderMode = static_cast<uint32_t>(renderMode);
    std::memcpy(params.invViewProjection, invViewProj,
                sizeof(params.invViewProjection));
    CUdeviceptr paramsDevice = 0;
    CU_OK(cuMemAlloc(&paramsDevice, sizeof(params)),
          "cuMemAlloc(OptiX launch params)");
    const CUresult copyResult = cuMemcpyHtoD(paramsDevice, &params, sizeof(params));
    if (copyResult != CUDA_SUCCESS) {
      cuMemFree(paramsDevice);
      if (err) *err = "CUDA OptiX launch-parameter upload failed";
      return false;
    }
    bool launched = true;
    const int launchCount = productionPath ? samples : 1;
    for (int sample = 0; sample < launchCount; ++sample) {
      params.sampleIndex = start + static_cast<uint32_t>(sample);
      if (cuMemcpyHtoDAsync(paramsDevice, &params, sizeof(params),
                            reinterpret_cast<CUstream>(stream_)) != CUDA_SUCCESS ||
          !optixRuntime_.launchPreview(
              reinterpret_cast<uintptr_t>(stream_),
              static_cast<uintptr_t>(paramsDevice), sizeof(params), dOptixSbt_,
              optixSbtMissOffset_, optixSbtHitOffset_, optixSbtHitStride_,
              optixSbtHitCount_, static_cast<unsigned int>(w),
              static_cast<unsigned int>(h), err)) {
        launched = false;
        break;
      }
    }
    if (!launched) {
      cuMemFree(paramsDevice);
      return false;
    }
    const CUresult readbackResult = cuMemcpyDtoHAsync(
        hostOut_, static_cast<CUdeviceptr>(dOut_), bytes,
        reinterpret_cast<CUstream>(stream_));
    if (readbackResult != CUDA_SUCCESS) {
      cuMemFree(paramsDevice);
      if (err) *err = "CUDA OptiX output readback failed";
      return false;
    }
    const CUresult syncResult =
        cuStreamSynchronize(reinterpret_cast<CUstream>(stream_));
    if (syncResult != CUDA_SUCCESS) {
      cuMemFree(paramsDevice);
      if (err) *err = "CUDA OptiX output synchronization failed";
      return false;
    }
    cuMemFree(paramsDevice);
    std::memcpy(rgba->data(), hostOut_, bytes);
    if (renderedSamples)
      *renderedSamples = productionPath ? total : 1u;
    if (linearRgba && productionPath) {
      linearRgba->resize(size_t(w) * size_t(h) * 4u);
      const CUresult linearResult = cuMemcpyDtoH(
          linearRgba->data(), static_cast<CUdeviceptr>(dAccum_),
          linearRgba->size() * sizeof(float));
      if (linearResult != CUDA_SUCCESS) {
        if (err) *err = "CUDA OptiX linear accumulation readback failed";
        return false;
      }
      const float inverseSamples = 1.0f / static_cast<float>(total);
      for (size_t i = 0; i < linearRgba->size(); i += 4) {
        (*linearRgba)[i] *= inverseSamples;
        (*linearRgba)[i + 1] *= inverseSamples;
        (*linearRgba)[i + 2] *= inverseSamples;
        (*linearRgba)[i + 3] = 1.0f;
      }
    } else if (linearRgba) {
      linearRgba->clear();
    }
    lastTraceMs_ = std::chrono::duration<double, std::milli>(
                       std::chrono::steady_clock::now() - traceStarted)
                       .count();
    if (std::getenv("LUSDVIEW_RT_TIMING"))
      std::fprintf(stderr, "[cuda_optix_rt] trace %.3f ms (%.1f fps, %d spp)\n",
                   lastTraceMs_, lastTraceMs_ > 0.0 ? 1000.0 / lastTraceMs_ : 0.0,
                   productionPath ? samples : 1);
    return true;
#else
    if (err) *err = "OptiX transport was requested but this build has no OptiX support";
    return false;
#endif
  }
  if (pointPaging_ && pointHost_ && !pointHost_->pointChunks.empty()) {
    const size_t pixels = size_t(w) * size_t(h);
    if (pointDepthCap_ < pixels) {
      if (dPointDepth_) cuMemFree(static_cast<CUdeviceptr>(dPointDepth_));
      CUdeviceptr p = 0;
      if (cuMemAlloc(&p, pixels * sizeof(float)) != CUDA_SUCCESS) {
        if (err) *err = "CUDA Gaussian paging depth allocation failed";
        freeScene();
        return false;
      }
      dPointDepth_ = static_cast<uintptr_t>(p);
      pointDepthCap_ = pixels;
    }
    dDepth = static_cast<CUdeviceptr>(dPointDepth_);
    std::vector<uint8_t> best(bytes), chunkRgba(bytes);
    std::vector<uint8_t> bestSet(pixels);
    std::vector<float> bestDepth(pixels), chunkDepth(pixels);
    std::vector<uint32_t> sums(pixels * 3, 0);
    auto allocCopy = [&](const void* src, size_t n, CUdeviceptr* dst) {
      *dst = 0;
      if (cuMemAlloc(dst, n ? n : 1) != CUDA_SUCCESS) return false;
      if (n && cuMemcpyHtoD(*dst, src, n) != CUDA_SUCCESS) {
        cuMemFree(*dst); *dst = 0; return false;
      }
      return true;
    };
    auto freePointChunk = [&]() {
      if (dPC) cuMemFree(dPC);
      if (dPA) cuMemFree(dPA);
      if (dPN) cuMemFree(dPN);
      if (dPR) cuMemFree(dPR);
      if (dPCol) cuMemFree(dPCol);
      if (dPO) cuMemFree(dPO);
      if (dPB) cuMemFree(dPB);
      if (dPChunks) cuMemFree(dPChunks);
      dPC = dPA = dPN = dPR = dPCol = dPO = dPB = dPChunks = 0;
    };
    const int totalPointCount = pointCount_;
    const int totalPointChunks = pointChunkCount_;
    dAcc = 0;
    numSamples = 1;
    pointChunkCount_ = 1;
    for (int s = 0; s < samples; ++s) {
      std::fill(bestDepth.begin(), bestDepth.end(),
                std::numeric_limits<float>::infinity());
      std::fill(bestSet.begin(), bestSet.end(), uint8_t{0});
      RtPixelJitter(s, samples, &cam.sceneMin[3], &cam.sceneExtent[3]);
      for (const PointBvhChunk& srcChunk : pointHost_->pointChunks) {
        const size_t first = static_cast<size_t>(srcChunk.first);
        const size_t count = static_cast<size_t>(srcChunk.count);
        const size_t orderFirst = static_cast<size_t>(srcChunk.orderFirst);
        const size_t bvhFirst = static_cast<size_t>(srcChunk.bvhFirst);
        const size_t bvhCount = static_cast<size_t>(srcChunk.bvhCount);
        std::vector<int> localOrder(count);
        for (size_t i = 0; i < count; ++i)
          localOrder[i] = pointHost_->pointOrder[orderFirst + i] -
                          static_cast<int>(first);
        std::vector<Node> localBvh(
            pointHost_->pointBvh.begin() + bvhFirst,
            pointHost_->pointBvh.begin() + bvhFirst + bvhCount);
        const PointBvhChunk localChunk{0, static_cast<int>(count), 0, 0,
                                       static_cast<int>(bvhCount)};
        freePointChunk();
        if (!allocCopy(pointHost_->pointCenters.data() + first * 3,
                       count * 3 * sizeof(float), &dPC) ||
            !allocCopy(pointHost_->pointMajorAxes.data() + first * 3,
                       count * 3 * sizeof(float), &dPA) ||
            !allocCopy(pointHost_->pointNormals.data() + first * 3,
                       count * 3 * sizeof(float), &dPN) ||
            !allocCopy(pointHost_->pointRadii.data() + first * 2,
                       count * 2 * sizeof(float), &dPR) ||
            !allocCopy(pointHost_->pointColors.data() + first * 4,
                       count * 4 * sizeof(float), &dPCol) ||
            !allocCopy(localOrder.data(), localOrder.size() * sizeof(int), &dPO) ||
            !allocCopy(localBvh.data(), localBvh.size() * sizeof(Node), &dPB) ||
            !allocCopy(&localChunk, sizeof(localChunk), &dPChunks)) {
          if (err) *err = "CUDA Gaussian paging chunk upload failed";
          freePointChunk(); freeScene(); return false;
        }
        pointCount_ = static_cast<int>(count);
        sampleIdx = s;
        CU_OK(cuLaunchKernel(reinterpret_cast<CUfunction>(StageKernel(cam)), gx, gy, 1,
                             8, 8, 1, 0, nullptr, args, nullptr),
              "cuLaunchKernel Gaussian paging");
        CU_OK(cuCtxSynchronize(), "cuCtxSynchronize Gaussian paging");
        CU_OK(cuMemcpyDtoH(chunkRgba.data(), static_cast<CUdeviceptr>(dOut_), bytes),
              "cuMemcpyDtoH Gaussian paging color");
        CU_OK(cuMemcpyDtoH(chunkDepth.data(), dDepth,
                           pixels * sizeof(float)),
              "cuMemcpyDtoH Gaussian paging depth");
        for (size_t pidx = 0; pidx < pixels; ++pidx) {
          if (!bestSet[pidx] || chunkDepth[pidx] < bestDepth[pidx]) {
            bestDepth[pidx] = chunkDepth[pidx];
            bestSet[pidx] = 1;
            std::memcpy(&best[pidx * 4], &chunkRgba[pidx * 4], 4);
          }
        }
      }
      for (size_t pidx = 0; pidx < pixels; ++pidx) {
        sums[pidx * 3 + 0] += best[pidx * 4 + 0];
        sums[pidx * 3 + 1] += best[pidx * 4 + 1];
        sums[pidx * 3 + 2] += best[pidx * 4 + 2];
      }
    }
    freePointChunk();
    pointCount_ = totalPointCount;
    pointChunkCount_ = totalPointChunks;
    for (size_t pidx = 0; pidx < pixels; ++pidx) {
      (*rgba)[pidx * 4 + 0] = static_cast<uint8_t>(sums[pidx * 3 + 0] / samples);
      (*rgba)[pidx * 4 + 1] = static_cast<uint8_t>(sums[pidx * 3 + 1] / samples);
      (*rgba)[pidx * 4 + 2] = static_cast<uint8_t>(sums[pidx * 3 + 2] / samples);
      (*rgba)[pidx * 4 + 3] = 255;
    }
    lastTraceMs_ = std::chrono::duration<double, std::milli>(
                       std::chrono::steady_clock::now() - traceStarted).count();
    if (std::getenv("LUSDVIEW_RT_TIMING"))
      std::fprintf(stderr, "[cuda_rt] trace %.3f ms (%.1f fps, %d spp)\n",
                   lastTraceMs_, lastTraceMs_ > 0.0 ? 1000.0 / lastTraceMs_ : 0.0,
                   samples);
    return true;
  }
  // Launch one kernel per Halton-jittered sample; the kernel accumulates on the
  // device. Normally this is one synchronize + one readback for the whole
  // frame. Production renders optionally checkpoint at a coarse interval so a
  // converged CUDA render can stop before its maximum sample budget.
  int completedSamples = samples;
  std::vector<float> convergencePrevious;
  std::vector<float> convergenceCurrent;
  const bool adaptive = start == 0 && productionPath && linearRgba && pathTrace &&
                        pathTrace->varianceThreshold > 0.0f &&
                        samples > static_cast<int>(pathTrace->minSamples);
  const int convergenceInterval =
      std::max(8, static_cast<int>(pathTrace ? pathTrace->minSamples / 4u : 8u));
  if (StageKernel(cam) == pathKernel_) {
    // Same values trace() passes its path phases (kernel: LU_PT_GLOBAL).
    RtPathScene ps{};
    ps.tris = dT; ps.nrms = dN; ps.cols = dC; ps.mats = dM; ps.backMats = dBM;
    ps.matPbr = dMP; ps.matLightRt = dML; ps.matGraph = dMG; ps.numMats = numMats;
    ps.lightParams = dLP; ps.numLights = numLights;
    ps.matTex = dMT; ps.matTexParam = dMTP; ps.texels = dTx; ps.textures = dTD;
    ps.numTextures = numTextures;
    ps.uvs = dU; ps.uvs1 = dU1; ps.blas = dBl; ps.tlas = dTl; ps.insts = dI;
    ps.geomProps = dGeomPropDesc_; ps.geomPropValues = dGeomPropValues_;
    ps.geomPropCount = geomPropCount_;
    ps.gsS = dPC; ps.gsN = dPR; ps.gsC = dPO; ps.gsF = dPA;
    RtFillPathSceneLimits(&ps, cam.clear, cam.lens, cam.pathLimits, cam.context,
                          pointCount_, pointChunkCount_);
    // Only the megakernel path stage reads it; the wavefront start program
    // (and its stage kernels) take these as arguments and have no luPtScene.
    CUdeviceptr dScene = 0;
    size_t sceneBytes = 0;
    if (cuModuleGetGlobal(&dScene, &sceneBytes, reinterpret_cast<CUmodule>(pathModule_),
                          "luPtScene") == CUDA_SUCCESS) {
      if (sceneBytes != sizeof(ps)) {
        if (err) *err = "CUDA path module luPtScene size does not match RtPathScene";
        freeScene();
        return false;
      }
      CU_OK(cuMemcpyHtoD(dScene, &ps, sizeof(ps)), "cuMemcpyHtoD(luPtScene)");
      if (wf2Ready_ && wf2SceneBytes_ == sizeof(ps))
        for (int k = 1; k < kWf2Kernels; ++k)
          CU_OK(cuMemcpyHtoD(static_cast<CUdeviceptr>(wf2SceneVars_[k]), &ps, sizeof(ps)),
                "cuMemcpyHtoD(luPtScene, wf2)");
    } else if (!WavefrontEnabled()) {
      if (err) *err = "CUDA path module has no luPtScene";
      freeScene();
      return false;
    }
  }
  // Megakernel path tracing without convergence checks takes several samples
  // per launch (RtSampleBatch, sized from the first launch's time); the
  // wavefront traces one.
  const bool wavefront = WavefrontEnabled() && wfReady_ && StageKernel(cam) == pathKernel_;
  const bool wf2 = !wavefront && wf2Ready_ && wf2SceneBytes_ == sizeof(RtPathScene) && productionPath && StageKernel(cam) == pathKernel_ &&
                   !(pointCount_ < 0 && pointChunkCount_ > 0) && numVols_ == 0;
  const bool batched = productionPath && !adaptive && !wavefront && samples > 1;
  int batch = 1;
  for (int s = 0; s < samples;) {
    const int n = batched ? std::min(batch, samples - s) : 1;
    float jx, jy;
    const int absoluteSample = static_cast<int>(start) + s;
    RtPixelJitter(absoluteSample, numSamples, &jx, &jy);
    cam.sceneMin[3] = jx;
    cam.sceneExtent[3] = jy;
    cam.sampleBatch[0] = static_cast<float>(n);
    RtSampleJitter(absoluteSample, n, numSamples, cam.sampleJitter);
    sampleIdx = absoluteSample;
    const auto t0 = std::chrono::steady_clock::now();
    if (wavefront) {
      if (!launchWavefront(gx, gy, w, h, args, err)) { freeScene(); return false; }
    } else if (wf2) {
      if (!launchWf2(w, h, args, err)) { freeScene(); return false; }
    } else {
      CU_OK(cuLaunchKernel(reinterpret_cast<CUfunction>(StageKernel(cam)), gx, gy, 1, 8, 8, 1, 0,
                           reinterpret_cast<CUstream>(stream_), args, nullptr),
            "cuLaunchKernel");
    }
    if (batched && s == 0) {
      CU_OK(cuCtxSynchronize(), "cuCtxSynchronize batch sizing");
      batch = RtSampleBatch(std::chrono::duration<double, std::milli>(
                                std::chrono::steady_clock::now() - t0).count() / n);
      // LUSDVIEW_RT_SAMPLE_BATCH=<n>: a fixed batch (profiling, where the
      // first launch's time is not the real one).
      if (const char* e = std::getenv("LUSDVIEW_RT_SAMPLE_BATCH"))
        batch = std::min(std::max(std::atoi(e), 1), kRtMaxSampleBatch);
    }
    s += n;
    const int completed = absoluteSample + n;
    if (adaptive && completed >= static_cast<int>(pathTrace->minSamples) &&
        completed % convergenceInterval == 0) {
      CU_OK(cuCtxSynchronize(), "cuCtxSynchronize convergence");
      convergenceCurrent.resize(size_t(w) * size_t(h) * 4u);
      CU_OK(cuMemcpyDtoH(convergenceCurrent.data(),
                         static_cast<CUdeviceptr>(dAccum_),
                         convergenceCurrent.size() * sizeof(float)),
            "cuMemcpyDtoH convergence");
      const float inv = 1.0f / static_cast<float>(completed);
      for (size_t i = 0; i < convergenceCurrent.size(); i += 4) {
        convergenceCurrent[i] *= inv;
        convergenceCurrent[i + 1] *= inv;
        convergenceCurrent[i + 2] *= inv;
        convergenceCurrent[i + 3] = 1.0f;
      }
      const double change =
          PathTraceRelativeChange(convergenceCurrent, convergencePrevious);
      convergencePrevious.swap(convergenceCurrent);
      if (change <= static_cast<double>(pathTrace->varianceThreshold)) {
        completedSamples = completed;
        LOGI("CUDA path trace converged at %d samples "
             "(relative RMS %.6f <= %.6f)",
             completed, change, pathTrace->varianceThreshold);
        break;
      }
    }
  }
  CU_OK(cuMemcpyDtoHAsync(hostOut_, static_cast<CUdeviceptr>(dOut_), bytes,
                          reinterpret_cast<CUstream>(stream_)),
        "cuMemcpyDtoHAsync");
  CU_OK(cuStreamSynchronize(reinterpret_cast<CUstream>(stream_)),
        "cuStreamSynchronize");
  std::memcpy(rgba->data(), hostOut_, bytes);
  if (linearRgba && pathTrace && pathTrace->enabled) {
    linearRgba->resize(size_t(w) * size_t(h) * 4u);
    CU_OK(cuMemcpyDtoH(linearRgba->data(), static_cast<CUdeviceptr>(dAccum_),
                       linearRgba->size() * sizeof(float)),
          "cuMemcpyDtoH(linear accumulation)");
    const float inv = 1.0f / static_cast<float>(start + completedSamples);
    for (size_t i = 0; i < linearRgba->size(); i += 4) {
      (*linearRgba)[i] *= inv;
      (*linearRgba)[i + 1] *= inv;
      (*linearRgba)[i + 2] *= inv;
      (*linearRgba)[i + 3] = 1.0f;
    }
  }
  if (renderedSamples)
    *renderedSamples = start + static_cast<uint32_t>(completedSamples);
  lastTraceMs_ = std::chrono::duration<double, std::milli>(
                     std::chrono::steady_clock::now() - traceStarted).count();
  if (std::getenv("LUSDVIEW_RT_TIMING"))
    std::fprintf(stderr, "[cuda_rt] trace %.3f ms (%.1f fps, %d spp)\n",
                 lastTraceMs_, lastTraceMs_ > 0.0 ? 1000.0 / lastTraceMs_ : 0.0,
                 completedSamples);
  return true;
}

}  // namespace lusdview
